// SPDX-License-Identifier: MIT
// The devices a Wii game finds on its IOS (gcrecomp/ios.h). /dev/di serves the game's data partition from an extracted
// disc (sys/ and files/); the rest are added as games open them.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <chrono>
#include <fstream>
#include <thread>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "gcrecomp/ios.h"
#include "gcrecomp/runtime.h"

namespace gcrecomp::ios {

namespace {

uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

bool slurp(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

// The game's data partition as an address space: the files of an extracted disc placed where the FST says. Wii FST offsets
// are in units of 4 bytes.
class Disc {
public:
    bool load(const std::string& dir) {
        std::vector<uint8_t> fst;
        if (!slurp(dir + "/sys/boot.bin", boot_) || boot_.size() < 0x440 || !slurp(dir + "/sys/bi2.bin", bi2_) ||
            !slurp(dir + "/sys/apploader.img", apploader_) || !slurp(dir + "/sys/fst.bin", fst) || !slurp(dir + "/sys/main.dol", dol_))
            return false;
        dir_ = dir;
        segments_.push_back({0, boot_.size(), &boot_, ""});
        segments_.push_back({0x440, bi2_.size(), &bi2_, ""});
        segments_.push_back({0x2440, apploader_.size(), &apploader_, ""});
        segments_.push_back({uint64_t(be32(&boot_[0x424])) << 2, fst.size(), &fst_, ""});
        segments_.push_back({uint64_t(be32(&boot_[0x420])) << 2, dol_.size(), &dol_, ""});
        fst_ = fst;
        const uint32_t count = be32(&fst[8]);
        const uint8_t* names = fst.data() + 12 * count;
        std::vector<std::string> dirs(count + 1);
        std::vector<uint32_t> ends(count + 1, count);
        std::vector<uint32_t> stack;
        for (uint32_t i = 1; i < count; ++i) {
            while (!stack.empty() && i >= ends[stack.back()]) stack.pop_back();
            const uint8_t* e = fst.data() + 12 * i;
            const bool is_dir = e[0] != 0;
            const std::string name(reinterpret_cast<const char*>(names + (be32(e) & 0xFFFFFF)));
            const std::string parent = stack.empty() ? std::string() : dirs[stack.back()];
            const std::string path = parent.empty() ? name : parent + "/" + name;
            if (is_dir) {
                dirs[i] = path;
                ends[i] = be32(e + 8);
                stack.push_back(i);
            } else {
                segments_.push_back({uint64_t(be32(e + 4)) << 2, be32(e + 8), nullptr, path});
            }
        }
        std::sort(segments_.begin(), segments_.end(), [](const Seg& a, const Seg& b) { return a.off < b.off; });
        return true;
    }

    const std::vector<uint8_t>& bi2() const { return bi2_; }
    const std::vector<uint8_t>& fst() const { return fst_; }
    // The 0x20 bytes of the disc header the game reads as its disc ID.
    const std::vector<uint8_t>& boot() const { return boot_; }

    // The path (below files/) of the file that holds byte `off` of the partition, "" for the system area.
    const std::string& file_at(uint64_t off) const {
        static const std::string none;
        auto it = std::upper_bound(segments_.begin(), segments_.end(), off, [](uint64_t v, const Seg& s) { return v < s.off; });
        if (it == segments_.begin()) return none;
        const Seg& s = *(it - 1);
        return !s.mem && off < s.off + s.size ? s.path : none;
    }

    // Reads [off, off+len) of the partition; bytes no file covers read as zero. Returns false only when a file is missing.
    bool read(uint64_t off, uint8_t* dst, size_t len) {
        std::memset(dst, 0, len);
        // First segment that may overlap: the last one starting at or before `off`, and its predecessors whose end passes it.
        auto it = std::upper_bound(segments_.begin(), segments_.end(), off, [](uint64_t v, const Seg& s) { return v < s.off; });
        size_t k = size_t(it - segments_.begin());
        while (k > 0 && segments_[k - 1].off + segments_[k - 1].size > off) --k;
        bool ok = true;
        for (; k < segments_.size() && segments_[k].off < off + len; ++k) {
            const Seg& s = segments_[k];
            const uint64_t lo = std::max(off, s.off), hi = std::min<uint64_t>(off + len, s.off + s.size);
            if (lo >= hi) continue;
            if (s.mem) {
                std::memcpy(dst + (lo - off), s.mem->data() + (lo - s.off), hi - lo);
            } else {
                std::ifstream f(dir_ + "/files/" + s.path, std::ios::binary);
                if (!f) {
                    std::fprintf(stderr, "[di] missing file %s\n", s.path.c_str());
                    ok = false;
                    continue;
                }
                f.seekg(std::streamoff(lo - s.off));
                f.read(reinterpret_cast<char*>(dst + (lo - off)), std::streamsize(hi - lo));
            }
        }
        return ok;
    }

private:
    struct Seg {
        uint64_t off;
        uint64_t size;
        const std::vector<uint8_t>* mem;
        std::string path;
    };
    std::string dir_;
    std::vector<uint8_t> boot_, bi2_, apploader_, dol_, fst_;
    std::vector<Seg> segments_;
};

Disc& disc() {
    static Disc d;
    return d;
}
bool g_disc_ok = false;

constexpr int32_t kDiOk = 1;      // the interrupt a successful DI command ends with: transfer complete
constexpr int32_t kDiError = 2;

// /dev/di: DVDLow* in the SDK. The command is the first word of the input buffer (cmd << 24), the ioctl number repeats it.
class DiDevice : public Device {
public:
    int32_t ioctl(const Request& r) override {
        uint8_t in[0x20] = {};
        for (uint32_t i = 0; i < 0x20 && i < r.in_len; ++i) in[i] = g_mem.read8(r.in_ptr + i);
        const uint32_t cmd = r.ioctl;
        switch (cmd) {
            case 0x70: {  // ReadDiskID
                const uint32_t n = std::min<uint32_t>(r.out_len, 0x20);
                for (uint32_t i = 0; i < n; ++i) g_mem.write8(r.out_ptr + i, disc().boot()[i]);
                return kDiOk;
            }
            case 0x71: {  // Read: size in bytes, offset in words
                const uint32_t size = be32(in + 4);
                const uint64_t off = uint64_t(be32(in + 8)) << 2;
                if (std::getenv("GCRECOMP_IOS_TRACE")) std::fprintf(stderr, "[di] read 0x%X bytes at 0x%llX into 0x%08X (out_len 0x%X)\n", size, (unsigned long long)off, r.out_ptr, r.out_len);
                if (size > r.out_len) return kDiError;
                {   // the scripted input's `wait-file`: a read that starts in another file than the last one is its open
                    static std::string last_file;
                    const std::string& f = disc().file_at(off);
                    if (!f.empty() && f != last_file) {
                        last_file = f;
                        note_opened_disc_file(f);
                    }
                }
                // GCRECOMP_DI_LATENCY_MS=N: every read takes N ms (the drive is not instant; a game that races its loader thread
                // against the drawing sees the real ordering).
                if (const char* lat = std::getenv("GCRECOMP_DI_LATENCY_MS"))
                    std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(lat)));
                std::vector<uint8_t> buf(size);
                // GCRECOMP_DI_SLOW_MS=N: a read that took N ms or more is reported (where a game that streams from the disc waits).
                static const double slow_ms = [] {
                    const char* v = std::getenv("GCRECOMP_DI_SLOW_MS");
                    return v && *v ? std::atof(v) : -1.0;
                }();
                const auto read_start = std::chrono::steady_clock::now();
                if (!std::getenv("GCRECOMP_DI_ZERO")) disc().read(off, buf.data(), size);
                if (slow_ms >= 0) {
                    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - read_start).count();
                    if (ms >= slow_ms) std::fprintf(stderr, "[di] slow read: 0x%X bytes at 0x%llX (%s) took %.2f ms\n", size, (unsigned long long)off, disc().file_at(off).c_str(), ms);
                }
                for (uint32_t i = 0; i < size; ++i) g_mem.write8(r.out_ptr + i, buf[i]);
                g_mem.mark_written(r.out_ptr, size);
                return kDiOk;
            }
            case 0x7A:  // GetCoverReg: cover closed
                if (r.out_len >= 4) g_mem.write32(r.out_ptr, 0);
                return kDiOk;
            default:
                // Inquiry (0x12), WaitForCoverClose (0x79), NotifyReset (0x7E), SetSpinupFlag (0x7F), Reset (0x8A), StopMotor
                // (0xE3), audio configuration (0xE4), SetMaxRotation (0xDD) ...: the drive does what it is told, nothing
                // comes back. The output buffer is cleared.
                if (std::getenv("GCRECOMP_IOS_TRACE")) std::fprintf(stderr, "[di] command 0x%X in 0x%08X/%u out 0x%08X/%u arg %08X %08X\n", cmd, r.in_ptr, r.in_len, r.out_ptr, r.out_len, be32(in + 4), be32(in + 8));
                for (uint32_t i = 0; i < r.out_len; ++i) g_mem.write8(r.out_ptr + i, 0);
                return kDiOk;
        }
    }
    int32_t ioctlv(const Request&) override { return kDiOk; }
};

// The console's system settings (/shared2/sys/SYSCONF, 0x4000 bytes): "SCv0", the item count, one offset per item, the
// items, and "SCed" at the end. An item is a byte (type << 5 | name length - 1), the name, then the value by type:
// 1 big array (u16 length + data), 2 small array (u8 length - 1 + data), 3 byte, 4 short, 5 long, 6 long long, 7 bool.
// The SDK's SC library reads the language, aspect ratio, sound mode, progressive scan and EuRGB60 flags from it, and the
// Wii Remote settings (BT.*) from it too. A fresh NAND gets one made from the game's region.
struct ScItem {
    const char* name;
    int type;
    uint64_t value;       // for the integer types
    size_t array_size;    // for the array types: a zero-filled array of this many bytes
};

std::vector<uint8_t> make_sysconf(char region) {
    // Language: 0 Japanese, 1 English, 2 German, 3 French, 4 Spanish, 5 Italian, 6 Dutch ... The first language of the region.
    int language = region == 'J' ? 0 : 1;
    if (const char* l = std::getenv("GCRECOMP_WII_LANGUAGE")) language = std::atoi(l);
    const ScItem items[] = {
        {"BT.DINF", 1, 0, 0x46},   // paired Wii Remotes: none
        {"BT.SENS", 5, 3, 0},      // sensor bar sensitivity
        {"BT.BAR", 3, 1, 0},       // sensor bar position (1 = on top)
        {"BT.SPKV", 3, 0x58, 0},   // speaker volume
        {"BT.MOT", 3, 1, 0},       // rumble on
        {"IPL.LNG", 3, uint64_t(language), 0},
        {"IPL.AR", 3, 0, 0},       // 4:3
        {"IPL.SND", 3, 1, 0},      // stereo
        {"IPL.PGS", 3, 0, 0},      // progressive scan off
        {"IPL.E60", 3, 0, 0},      // EuRGB60 off
        {"IPL.CB", 5, 0, 0},       // counter bias
        {"IPL.SSV", 3, 1, 0},      // screen saver
        {"IPL.UPT", 5, 0, 0},
        {"IPL.IDL", 1, 0, 0x10},
        {"IPL.NIK", 1, 0, 0x16},
        {"IPL.CD", 3, 0, 0},
        {"IPL.EULA", 7, 1, 0},
    };
    std::vector<uint8_t> f(0x4000, 0);
    const uint16_t n = uint16_t(sizeof(items) / sizeof(items[0]));
    std::memcpy(f.data(), "SCv0", 4);
    f[4] = uint8_t(n >> 8), f[5] = uint8_t(n);
    size_t pos = 6 + 2 * n;
    for (uint16_t i = 0; i < n; ++i) {
        const ScItem& it = items[i];
        f[6 + 2 * i] = uint8_t(pos >> 8), f[7 + 2 * i] = uint8_t(pos);
        const size_t len = std::strlen(it.name);
        f[pos++] = uint8_t(it.type << 5 | (len - 1));
        std::memcpy(&f[pos], it.name, len);
        pos += len;
        switch (it.type) {
            case 1:
                f[pos++] = uint8_t(it.array_size >> 8), f[pos++] = uint8_t(it.array_size);
                pos += it.array_size;
                break;
            case 3: case 7: f[pos++] = uint8_t(it.value); break;
            case 4: f[pos++] = uint8_t(it.value >> 8), f[pos++] = uint8_t(it.value); break;
            case 5:
                for (int k = 3; k >= 0; --k) f[pos++] = uint8_t(it.value >> (8 * k));
                break;
            default: break;
        }
    }
    std::memcpy(&f[0x4000 - 4], "SCed", 4);
    return f;
}

// /dev/stm/immediate and /dev/stm/eventhook: the power and reset button service. Nothing presses them.
class StmImmediate : public Device {
public:
    int32_t ioctl(const Request&) override { return kOk; }  // hot reset, shutdown, LED mode, release of the event hook
};
class StmEventHook : public Device {
public:
    // IOCTL_STM_EVENTHOOK (0x1000) completes when the console wants the game to reset or shut down: never.
    int32_t ioctl(const Request& r) override { return r.ioctl == 0x1000 ? kNoReply : kOk; }
};

// /dev/usb/oh1/57e/305: the Bluetooth controller of the console, which the Wii Remote library (WPAD) drives with HCI commands over
// USB control transfers and reads events and ACL data from. No remote is ever paired here: commands are accepted, events and
// incoming data never arrive, so WPAD sits in its initialisation and reports no controller (the game runs without remotes).
class UsbBluetooth : public Device {
public:
    int32_t ioctl(const Request&) override { return kOk; }
    int32_t ioctlv(const Request& r) override {
        // 0 control transfer (HCI command out), 1 bulk (ACL), 2 interrupt (HCI events in). The reads wait for data that never comes.
        if (r.ioctl == 2) return kNoReply;
        if (r.ioctl == 1 && !r.vec.empty() && r.vec[0].size >= 16 && (g_mem.read8(r.vec[0].addr + 14) & 0x80)) return kNoReply;
        return kOk;
    }
};

std::string g_title_hex;  // "52543445": the 4 characters of the game id, which is the low half of the Wii title id
uint64_t g_title_id = 0;

std::string gstr(uint32_t addr, uint32_t max) {
    std::string s;
    for (uint32_t i = 0; i < max; ++i) {
        const char c = char(g_mem.read8(addr + i));
        if (!c) break;
        s.push_back(c);
    }
    return s;
}
void put_bytes(uint32_t addr, const void* p, size_t n) {
    for (size_t i = 0; i < n; ++i) g_mem.write8(addr + i, static_cast<const uint8_t*>(p)[i]);
}
void put_str(uint32_t addr, const std::string& s, size_t n) {
    for (size_t i = 0; i < n; ++i) g_mem.write8(addr + i, i < s.size() ? uint8_t(s[i]) : 0);
}

// /dev/es: the title service. A disc game is title 00010000:<game id>; the data directory is where its saves live.
class EsDevice : public Device {
public:
    int32_t ioctlv(const Request& r) override {
        switch (r.ioctl) {
            case 0x20:  // GetTitleID
                g_mem.write32(r.vec[r.in_count].addr, uint32_t(g_title_id >> 32));
                g_mem.write32(r.vec[r.in_count].addr + 4, uint32_t(g_title_id));
                return kOk;
            case 0x1D: {  // GetDataDir: title id in, path out
                const uint64_t hi = (uint64_t(g_mem.read32(r.vec[0].addr)) << 32) | g_mem.read32(r.vec[0].addr + 4);
                char path[64];
                std::snprintf(path, sizeof path, "/title/%08x/%08x/data", uint32_t(hi >> 32), uint32_t(hi));
                put_str(r.vec[r.in_count].addr, path, r.vec[r.in_count].size);
                return kOk;
            }
            default:
                std::fprintf(stderr, "[es] ioctlv 0x%X (in %u out %u) not implemented\n", r.ioctl, r.in_count, r.out_count);
                for (uint32_t i = r.in_count; i < r.in_count + r.out_count && i < r.vec.size(); ++i)
                    for (uint32_t k = 0; k < r.vec[i].size; ++k) g_mem.write8(r.vec[i].addr + k, 0);
                return kOk;
        }
    }
    int32_t ioctl(const Request& r) override {
        std::fprintf(stderr, "[es] ioctl 0x%X not implemented\n", r.ioctl);
        for (uint32_t k = 0; k < r.out_len; ++k) g_mem.write8(r.out_ptr + k, 0);
        return kOk;
    }
};

// The NAND is a host folder. IOS paths are absolute ("/title/00010000/52543445/data/x.bin").
std::filesystem::path g_nand;

std::filesystem::path nand_path(const std::string& p) { return g_nand / (p.size() && p[0] == '/' ? p.substr(1) : p); }

// /dev/fs: the file system service (ISFS_*). Paths come in 64-byte buffers.
class FsDevice : public Device {
public:
    int32_t ioctl(const Request& r) override {
        namespace fs = std::filesystem;
        std::error_code ec;
        switch (r.ioctl) {
            case 0x02:  // GetStats: cluster and inode counts of a big, mostly empty NAND
                for (uint32_t i = 0; i < r.out_len; ++i) g_mem.write8(r.out_ptr + i, 0);
                g_mem.write32(r.out_ptr + 0, 0x4000);   // cluster size
                g_mem.write32(r.out_ptr + 4, 0x2000);   // free clusters
                g_mem.write32(r.out_ptr + 8, 0x4000);   // used clusters
                g_mem.write32(r.out_ptr + 0x10, 0x3000);  // free inodes
                return kOk;
            case 0x03:  // CreateDir
                fs::create_directories(nand_path(gstr(r.in_ptr + 6, 64)), ec);
                return ec ? kEIo : kOk;
            case 0x09: {  // CreateFile
                const fs::path p = nand_path(gstr(r.in_ptr + 6, 64));
                if (fs::exists(p)) return -105;  // FS_EEXIST
                fs::create_directories(p.parent_path(), ec);
                std::ofstream(p, std::ios::binary).put('\0');
                std::ofstream(p, std::ios::binary | std::ios::trunc);
                return kOk;
            }
            case 0x06: {  // GetAttr: owner, group, path, permissions, attributes
                const std::string name = gstr(r.in_ptr, 64);
                if (!fs::exists(nand_path(name))) return kFsEnoent;
                for (uint32_t i = 0; i < r.out_len; ++i) g_mem.write8(r.out_ptr + i, 0);
                put_str(r.out_ptr + 6, name, 64);
                g_mem.write8(r.out_ptr + 0x46, 3);
                g_mem.write8(r.out_ptr + 0x47, 3);
                g_mem.write8(r.out_ptr + 0x48, 3);
                return kOk;
            }
            case 0x05:  // SetAttr
                return fs::exists(nand_path(gstr(r.in_ptr + 6, 64))) ? kOk : kFsEnoent;
            case 0x07: {  // Delete
                const fs::path p = nand_path(gstr(r.in_ptr, 64));
                if (!fs::exists(p)) return kFsEnoent;
                fs::remove_all(p, ec);
                return ec ? kEIo : kOk;
            }
            case 0x08: {  // Rename
                const fs::path a = nand_path(gstr(r.in_ptr, 64)), b = nand_path(gstr(r.in_ptr + 64, 64));
                if (!fs::exists(a)) return kFsEnoent;
                fs::create_directories(b.parent_path(), ec);
                fs::rename(a, b, ec);
                return ec ? kEIo : kOk;
            }
            case 0x0D:  // Shutdown
                return kOk;
            default:
                std::fprintf(stderr, "[fs] ioctl 0x%X not implemented\n", r.ioctl);
                return kEInval;
        }
    }
    int32_t ioctlv(const Request& r) override {
        namespace fs = std::filesystem;
        switch (r.ioctl) {
            case 0x04: {  // ReadDir: path in; optionally a maximum count; names out (13 bytes each), then the count
                const fs::path p = nand_path(gstr(r.vec[0].addr, 64));
                std::error_code ec;
                if (!fs::is_directory(p, ec)) return kFsEnoent;
                std::vector<std::string> names;
                for (auto& e : fs::directory_iterator(p, ec)) names.push_back(e.path().filename().string());
                std::sort(names.begin(), names.end());
                if (r.in_count == 2) {
                    const uint32_t max = g_mem.read32(r.vec[1].addr);
                    if (names.size() > max) names.resize(max);
                    for (size_t i = 0; i < names.size(); ++i) put_str(r.vec[r.in_count].addr + 13 * i, names[i], 13);
                    g_mem.write32(r.vec[r.in_count + 1].addr, uint32_t(names.size()));
                } else {
                    g_mem.write32(r.vec[r.in_count].addr, uint32_t(names.size()));
                }
                return kOk;
            }
            case 0x0C: {  // GetUsage: clusters and inodes a directory uses
                const fs::path p = nand_path(gstr(r.vec[0].addr, 64));
                std::error_code ec;
                uint32_t clusters = 0, inodes = 1;
                if (fs::is_directory(p, ec)) {
                    for (auto& e : fs::recursive_directory_iterator(p, ec)) {
                        ++inodes;
                        if (e.is_regular_file(ec)) clusters += uint32_t((e.file_size(ec) + 0x3FFF) / 0x4000);
                    }
                } else if (fs::is_regular_file(p, ec)) {
                    clusters = uint32_t((fs::file_size(p, ec) + 0x3FFF) / 0x4000);
                } else {
                    if (std::getenv("GCRECOMP_IOS_TRACE")) std::fprintf(stderr, "[fs] GetUsage \"%s\": not found\n", p.string().c_str());
                    return kFsEnoent;
                }
                g_mem.write32(r.vec[r.in_count].addr, clusters);
                g_mem.write32(r.vec[r.in_count + 1].addr, inodes);
                return kOk;
            }
            default:
                std::fprintf(stderr, "[fs] ioctlv 0x%X not implemented\n", r.ioctl);
                return kEInval;
        }
    }
};

// A NAND file opened by path (mode 1 read, 2 write, 3 both).
class NandFile : public Device {
public:
    int32_t open(const std::string& path, uint32_t mode) override {
        const auto p = nand_path(path);
        if (!std::filesystem::is_regular_file(p)) return kFsEnoent;
        file_.open(p, std::ios::binary | std::ios::in | ((mode & 2) ? std::ios::out : std::ios::openmode()));
        return file_ ? kOk : kEIo;
    }
    int32_t read(const Request& r) override {
        std::vector<char> buf(r.length);
        file_.clear();
        file_.read(buf.data(), std::streamsize(r.length));
        const int32_t n = int32_t(file_.gcount());
        put_bytes(r.buffer, buf.data(), size_t(n));
        g_mem.mark_written(r.buffer, uint32_t(n));
        return n;
    }
    int32_t write(const Request& r) override {
        std::vector<char> buf(r.length);
        for (uint32_t i = 0; i < r.length; ++i) buf[i] = char(g_mem.read8(r.buffer + i));
        file_.clear();
        file_.write(buf.data(), std::streamsize(r.length));
        file_.flush();
        return file_ ? int32_t(r.length) : kEIo;
    }
    int32_t seek(const Request& r) override {
        file_.clear();
        const auto dir = r.whence == 0 ? std::ios::beg : r.whence == 1 ? std::ios::cur : std::ios::end;
        file_.seekg(r.offset, dir);
        file_.seekp(file_.tellg());
        return int32_t(file_.tellg());
    }
    int32_t ioctl(const Request& r) override {
        if (r.ioctl != 1) return kEInval;  // GetFileStats: length, then position
        file_.clear();
        const auto pos = file_.tellg();
        file_.seekg(0, std::ios::end);
        const auto len = file_.tellg();
        file_.seekg(pos);
        g_mem.write32(r.out_ptr, uint32_t(len));
        g_mem.write32(r.out_ptr + 4, uint32_t(pos));
        return kOk;
    }

private:
    std::fstream file_;
};

}  // namespace

bool install_boot_data(Memory* mem) {
    constexpr uint32_t hw_wii_mem1_arena_hi = 0x80003110;  // hw::WII_MEM1_ARENA_HI
    if (!g_disc_ok) return false;
    constexpr uint32_t kBi2 = 0x817FE000;
    const auto& bi2 = disc().bi2();
    const auto& fst = disc().fst();
    for (size_t i = 0; i < bi2.size() && i < 0x2000; ++i) mem->write8(kBi2 + uint32_t(i), bi2[i]);
    // The size the disc header allows for the FST (boot.bin 0x42C) may exceed the table: keep room for it.
    const uint32_t max_len = std::max<uint32_t>(be32(disc().boot().data() + 0x42C), uint32_t(fst.size()));
    const uint32_t fst_addr = (kBi2 - max_len) & ~31u;
    for (size_t i = 0; i < fst.size(); ++i) mem->write8(fst_addr + uint32_t(i), fst[i]);
    mem->mark_written(fst_addr, uint32_t(fst.size()));
    mem->write32(0x800000F4, kBi2);
    mem->write32(0x80000038, fst_addr);
    mem->write32(0x8000003C, max_len);
    mem->write32(0x80000034, fst_addr);   // OS_ARENA_HI
    mem->write32(hw_wii_mem1_arena_hi, fst_addr);
    mem->write32(0x800000EC, kBi2);       // end of RAM the OS may use
    return true;
}

void register_default_devices(const std::string& game_dir, const std::string& nand_dir) {
    g_nand = nand_dir;
    std::filesystem::create_directories(g_nand);
    // The directories of a console's NAND: the games measure the room they use (ISFS_GetUsage), and a missing one is a
    // NAND error to them.
    for (const char* d : {"meta", "ticket", "import", "tmp", "sys", "shared1", "shared2/sys", "shared2/title", "shared2/menu", "shared2/wc24",
                          "title/00000001", "title/00010000", "title/00010001", "title/00010002", "title/00010003", "title/00010004",
                          "title/00010005", "title/00010006", "title/00010007", "title/00010008"})
        std::filesystem::create_directories(g_nand / d);
    const std::filesystem::path sysconf = g_nand / "shared2/sys/SYSCONF";
    if (!std::filesystem::exists(sysconf)) {
        // The region is the fourth character of the game id, read from sys/boot.bin below; a missing disc falls back to USA.
        std::vector<uint8_t> boot;
        const char region = slurp(game_dir + "/sys/boot.bin", boot) && boot.size() > 3 ? char(boot[3]) : 'E';
        std::filesystem::create_directories(sysconf.parent_path());
        const auto f = make_sysconf(region);
        std::ofstream(sysconf, std::ios::binary).write(reinterpret_cast<const char*>(f.data()), std::streamsize(f.size()));
    }
    g_disc_ok = disc().load(game_dir);
    if (!g_disc_ok) std::fprintf(stderr, "[ios] %s has no sys/{boot,bi2,fst}.bin, apploader.img, main.dol: /dev/di will not open\n", game_dir.c_str());
    else {
        register_device("/dev/di", [] { return std::make_unique<DiDevice>(); });
        g_title_id = (uint64_t(0x00010000) << 32) | be32(disc().boot().data());
        // The system creates the data directory of a title when it launches it: the game lists and opens its saves there.
        char data_dir[64];
        std::snprintf(data_dir, sizeof data_dir, "title/%08x/%08x/data", uint32_t(g_title_id >> 32), uint32_t(g_title_id));
        std::filesystem::create_directories(g_nand / data_dir);
    }
    register_device("/dev/stm/immediate", [] { return std::make_unique<StmImmediate>(); });
    register_device("/dev/stm/eventhook", [] { return std::make_unique<StmEventHook>(); });
    register_device("/dev/usb/oh1/57e/305", [] { return std::make_unique<UsbBluetooth>(); });
    register_device("/dev/es", [] { return std::make_unique<EsDevice>(); });
    register_device("/dev/fs", [] { return std::make_unique<FsDevice>(); });
    for (const char* prefix : {"/title/", "/shared1/", "/shared2/", "/tmp/", "/sys/", "/import/", "/ticket/", "/meta/"})
        register_prefix_device(prefix, [] { return std::make_unique<NandFile>(); });
}

}  // namespace gcrecomp::ios
