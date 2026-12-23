// SPDX-License-Identifier: MIT
// Wii IPC and IOS (gcrecomp/hw/hollywood.h, gcrecomp/ios.h): a request written the way the SDK writes it reaches a device, the
// reply comes back through ARMMSG and the interrupt state, and /dev/di serves an extracted disc.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "gcrecomp/hw/gc_hw.h"
#include "gcrecomp/hw/hollywood.h"
#include "gcrecomp/ios.h"
#include "gcrecomp/runtime.h"

using namespace gcrecomp;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

static constexpr uint32_t kIpc = 0xCD000000;
static constexpr uint32_t kReq = 0x10001000;  // a request in MEM2, as a physical address

struct Echo : ios::Device {
    int32_t ioctl(const ios::Request& r) override {
        g_mem.write32(r.out_ptr, g_mem.read32(r.in_ptr) + r.ioctl);
        return 7;
    }
    int32_t ioctlv(const ios::Request& r) override {
        // sums the sizes of the input vectors into the first output vector
        uint32_t sum = 0;
        for (uint32_t i = 0; i < r.in_count; ++i) sum += r.vec[i].size;
        g_mem.write32(r.vec[r.in_count].addr, sum);
        return int32_t(r.out_count);
    }
};

static void send(uint32_t ctrl_extra = 0x30) {
    g_mem.write32(kIpc + 0, kReq);                 // PPCMSG
    g_mem.write32(kIpc + 4, 1 | ctrl_extra);        // X1 | IY1 | IY2
}

static void ack() { g_mem.write32(kIpc + 4, 0x30 | 4 | 2); }  // clear Y1 and Y2, keep the enables

int main() {
    CHECK(runtime_init(hw::WII_MEM2_SIZE));
    ios::reset();
    hollywood::reset();
    ios::register_device("/dev/echo", [] { return std::make_unique<Echo>(); });

    // Open: path in MEM2, request in MEM2.
    const uint32_t path = 0x10002000;
    const char* name = "/dev/echo";
    for (size_t i = 0; i <= std::strlen(name); ++i) g_mem.write8(path + i, uint8_t(name[i]));
    g_mem.write32(kReq + 0, ios::kOpen);
    g_mem.write32(kReq + 0xC, path);
    g_mem.write32(kReq + 0x10, 0);
    g_mem.write32(0xCD800034, hollywood::kIrqIpc);           // unmask the IPC interrupt
    CHECK(!hollywood::interrupt_pending());
    send();
    uint32_t ctrl = g_mem.read32(kIpc + 4);
    CHECK((ctrl & 2) && (ctrl & 4));                         // Y2 (request taken) and Y1 (reply ready)
    CHECK(g_mem.read32(kIpc + 8) == kReq);                   // ARMMSG: the reply is the request's address
    CHECK(g_mem.read32(kReq) == ios::kReply);
    const int32_t fd = int32_t(g_mem.read32(kReq + 4));      // the new fd
    CHECK(fd >= 3);
    CHECK(g_mem.read32(kReq + 8) == ios::kOpen);             // the command answered, in the fd field
    CHECK(hollywood::interrupt_pending());
    CHECK((g_mem.read32(0xCC003000) & 0x4000) != 0);         // PI_INTSR: Hollywood
    CHECK((g_mem.read32(0xCD800030) & hollywood::kIrqIpc) != 0);
    ack();
    CHECK(!hollywood::interrupt_pending());
    CHECK((g_mem.read32(0xCC003000) & 0x4000) == 0);

    // Ioctl: input and output buffers in MEM2, the device's result is the reply's result.
    g_mem.write32(0x10003000, 100);
    g_mem.write32(kReq + 0, ios::kIoctl);
    g_mem.write32(kReq + 8, uint32_t(fd));
    g_mem.write32(kReq + 0xC, 5);
    g_mem.write32(kReq + 0x10, 0x10003000);
    g_mem.write32(kReq + 0x14, 4);
    g_mem.write32(kReq + 0x18, 0x10003100);
    g_mem.write32(kReq + 0x1C, 4);
    send();
    CHECK(int32_t(g_mem.read32(kReq + 4)) == 7);
    CHECK(g_mem.read32(0x10003100) == 105);
    CHECK(g_mem.read32(kReq + 8) == ios::kIoctl);
    ack();

    // Ioctlv: two inputs and one output vector.
    const uint32_t vec = 0x10004000;
    g_mem.write32(vec + 0, 0x10005000); g_mem.write32(vec + 4, 12);
    g_mem.write32(vec + 8, 0x10005100); g_mem.write32(vec + 12, 30);
    g_mem.write32(vec + 16, 0x10005200); g_mem.write32(vec + 20, 4);
    g_mem.write32(kReq + 0, ios::kIoctlv);
    g_mem.write32(kReq + 8, uint32_t(fd));
    g_mem.write32(kReq + 0xC, 1);
    g_mem.write32(kReq + 0x10, 2);
    g_mem.write32(kReq + 0x14, 1);
    g_mem.write32(kReq + 0x18, vec);
    send();
    CHECK(int32_t(g_mem.read32(kReq + 4)) == 1);
    CHECK(g_mem.read32(0x10005200) == 42);
    ack();

    // Close, then a request on the closed fd fails; an unknown path does not open.
    g_mem.write32(kReq + 0, ios::kClose);
    g_mem.write32(kReq + 8, uint32_t(fd));
    send();
    CHECK(int32_t(g_mem.read32(kReq + 4)) == 0);
    ack();
    g_mem.write32(kReq + 0, ios::kIoctl);
    g_mem.write32(kReq + 8, uint32_t(fd));
    send();
    CHECK(int32_t(g_mem.read32(kReq + 4)) == ios::kEInval);
    ack();
    const char* none = "/dev/nothing";
    for (size_t i = 0; i <= std::strlen(none); ++i) g_mem.write8(path + i, uint8_t(none[i]));
    g_mem.write32(kReq + 0, ios::kOpen);
    g_mem.write32(kReq + 0xC, path);
    send();
    CHECK(int32_t(g_mem.read32(kReq + 4)) == ios::kENoEnt);
    ack();

    // Two replies queued back to back come out one at a time: the second after the first is acknowledged.
    for (size_t i = 0; i <= std::strlen(name); ++i) g_mem.write8(path + i, uint8_t(name[i]));
    g_mem.write32(kReq + 0, ios::kOpen);
    g_mem.write32(kReq + 0xC, path);
    g_mem.write32(kReq + 0x10, 0);
    send();
    const int32_t fd2 = int32_t(g_mem.read32(kReq + 4));
    ios::Request pending;
    pending.addr = 0x10001100;
    pending.command = ios::kIoctl;
    ios::complete(pending, 9);  // a device answering a held request later
    CHECK(g_mem.read32(kIpc + 8) == kReq);
    ack();
    CHECK(g_mem.read32(kIpc + 8) == 0x10001100);
    CHECK(int32_t(g_mem.read32(0x10001100 + 4)) == 9);
    ack();
    (void)fd2;

    // /dev/di on a minimal extracted disc: boot.bin, bi2.bin, apploader.img, fst.bin, main.dol and one file.
    const fs::path dir = fs::temp_directory_path() / "ios_test_disc";
    fs::remove_all(dir);
    fs::create_directories(dir / "sys");
    fs::create_directories(dir / "files" / "Sub");
    auto put = [&](const fs::path& p, const std::vector<uint8_t>& d) {
        std::ofstream f(p, std::ios::binary);
        f.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
    };
    std::vector<uint8_t> boot(0x440, 0), bi2(0x2000, 0), app(0x100, 0xAA), dol(0x40, 0xDD);
    std::memcpy(boot.data(), "RT4EAF", 6);
    auto set32 = [](std::vector<uint8_t>& v, size_t o, uint32_t x) { v[o] = uint8_t(x >> 24); v[o + 1] = uint8_t(x >> 16); v[o + 2] = uint8_t(x >> 8); v[o + 3] = uint8_t(x); };
    set32(boot, 0x420, 0x10000 >> 2);   // DOL at 0x10000
    set32(boot, 0x424, 0x20000 >> 2);   // FST at 0x20000
    // FST: root (dir, 3 entries), Sub (dir, ends at 3), Sub/file.bin (file at 0x30000, 8 bytes). Names "Sub\0file.bin\0".
    std::vector<uint8_t> fst(12 * 3 + 13, 0);
    set32(fst, 0, 0x01000000); set32(fst, 4, 0); set32(fst, 8, 3);
    set32(fst, 12, 0x01000000 | 0); set32(fst, 16, 0); set32(fst, 20, 3);
    set32(fst, 24, 4); set32(fst, 28, 0x30000 >> 2); set32(fst, 32, 8);  // name offset 4: "file.bin"
    std::memcpy(&fst[36], "Sub\0file.bin\0", 13);
    put(dir / "sys/boot.bin", boot); put(dir / "sys/bi2.bin", bi2); put(dir / "sys/apploader.img", app);
    put(dir / "sys/fst.bin", fst); put(dir / "sys/main.dol", dol);
    put(dir / "files/Sub/file.bin", {1, 2, 3, 4, 5, 6, 7, 8});
    ios::register_default_devices(dir.string(), (dir / "nand").string());

    const char* di = "/dev/di";
    for (size_t i = 0; i <= std::strlen(di); ++i) g_mem.write8(path + i, uint8_t(di[i]));
    g_mem.write32(kReq + 0, ios::kOpen);
    g_mem.write32(kReq + 0xC, path);
    send();
    const int32_t dfd = int32_t(g_mem.read32(kReq + 4));
    CHECK(dfd >= 3);
    ack();
    auto di_read = [&](uint32_t size, uint32_t off_bytes, uint32_t out) {
        const uint32_t in = 0x10006000;
        g_mem.write32(in + 0, 0x71000000);
        g_mem.write32(in + 4, size);
        g_mem.write32(in + 8, off_bytes >> 2);
        g_mem.write32(kReq + 0, ios::kIoctl);
        g_mem.write32(kReq + 8, uint32_t(dfd));
        g_mem.write32(kReq + 0xC, 0x71);
        g_mem.write32(kReq + 0x10, in);
        g_mem.write32(kReq + 0x14, 0x20);
        g_mem.write32(kReq + 0x18, out);
        g_mem.write32(kReq + 0x1C, size);
        send();
        const int32_t r = int32_t(g_mem.read32(kReq + 4));
        ack();
        return r;
    };
    CHECK(di_read(8, 0x30000, 0x10007000) == 1);  // the file, found through the FST
    CHECK(g_mem.read8(0x10007000) == 1 && g_mem.read8(0x10007007) == 8);
    {   // the scripted input's wait-file sees the file once, not the next read of it
        std::vector<std::string> opened;
        take_opened_disc_files(opened);
        CHECK(opened.size() == 1 && opened[0] == "Sub/file.bin");
        CHECK(di_read(4, 0x30004, 0x10007050) == 1);
        take_opened_disc_files(opened);
        CHECK(opened.size() == 1);
    }
    CHECK(di_read(0x20, 0, 0x10007100) == 1);     // the disc header
    CHECK(g_mem.read8(0x10007100) == 'R' && g_mem.read8(0x10007105) == 'F');
    CHECK(di_read(4, 0x2440, 0x10007200) == 1);   // the apploader
    CHECK(g_mem.read8(0x10007200) == 0xAA);
    CHECK(di_read(4, 0x10000, 0x10007300) == 1);  // the DOL
    CHECK(g_mem.read8(0x10007300) == 0xDD);
    CHECK(di_read(4, 0x30004, 0x10007400) == 1);  // a read that straddles the end of the file: bytes after it are zero
    CHECK(g_mem.read8(0x10007400) == 5 && g_mem.read8(0x10007403) == 8);
    CHECK(di_read(8, 0x30004, 0x10007500) == 1);
    CHECK(g_mem.read8(0x10007503) == 8 && g_mem.read8(0x10007504) == 0);
    fs::remove_all(dir);

    runtime_shutdown();
    if (g_failures) return 1;
    std::printf("ios_test: ok\n");
    return 0;
}
