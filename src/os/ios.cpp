// SPDX-License-Identifier: MIT
// The IOS request engine (gcrecomp/ios.h): decodes IPC requests from guest memory, runs them against registered
// devices and queues the replies.
#include "gcrecomp/ios.h"
#include "gcrecomp/hw/hollywood.h"

#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>

namespace gcrecomp::ios {

namespace {

struct Open {
    std::unique_ptr<Device> dev;
    std::string path;
};

struct Engine {
    std::mutex mu;
    std::map<std::string, DeviceFactory> factories;
    std::map<std::string, DeviceFactory> prefixes;
    std::map<int32_t, Open> fds;
    int32_t next_fd = 3;
    std::deque<uint32_t> replies;
};

Engine& eng() {
    static Engine e;
    return e;
}

bool trace() {
    static const bool on = std::getenv("GCRECOMP_IOS_TRACE") != nullptr;
    return on;
}

uint32_t rd(uint32_t a) { return g_mem.read32(a); }

std::string read_cstr(uint32_t addr) {
    std::string s;
    for (int i = 0; i < 256; ++i) {
        const char c = char(g_mem.read8(addr + i));
        if (!c) break;
        s.push_back(c);
    }
    return s;
}

const char* cmd_name(uint32_t c) {
    static const char* names[] = {"?", "open", "close", "read", "write", "seek", "ioctl", "ioctlv", "reply"};
    return c < 9 ? names[c] : "?";
}

Request decode(uint32_t addr) {
    Request r;
    r.addr = addr;
    r.command = rd(addr);
    r.fd = int32_t(rd(addr + 8));
    switch (r.command) {
        case kRead:
        case kWrite:
            r.buffer = rd(addr + 0xC);
            r.length = rd(addr + 0x10);
            break;
        case kSeek:
            r.offset = int32_t(rd(addr + 0xC));
            r.whence = int32_t(rd(addr + 0x10));
            break;
        case kIoctl:
            r.ioctl = rd(addr + 0xC);
            r.in_ptr = rd(addr + 0x10);
            r.in_len = rd(addr + 0x14);
            r.out_ptr = rd(addr + 0x18);
            r.out_len = rd(addr + 0x1C);
            break;
        case kIoctlv: {
            r.ioctl = rd(addr + 0xC);
            r.in_count = rd(addr + 0x10);
            r.out_count = rd(addr + 0x14);
            const uint32_t vec = rd(addr + 0x18);
            for (uint32_t i = 0; i < r.in_count + r.out_count && i < 32; ++i)
                r.vec.push_back({rd(vec + 8 * i), rd(vec + 8 * i + 4)});
            break;
        }
        default:
            break;
    }
    return r;
}

void post_reply(const Request& r, int32_t result) {
    g_mem.write32(r.addr, kReply);
    g_mem.write32(r.addr + 4, uint32_t(result));
    g_mem.write32(r.addr + 8, r.command);  // the IOS writes back the command it answers in the fd field
    Engine& e = eng();
    {
        std::lock_guard<std::mutex> lk(e.mu);
        e.replies.push_back(r.addr);
    }
    hollywood::notify();  // outside the lock: the scheduler takes its own
}

}  // namespace

void register_device(const std::string& path, DeviceFactory factory) {
    Engine& e = eng();
    std::lock_guard<std::mutex> lk(e.mu);
    e.factories[path] = std::move(factory);
}

void register_prefix_device(const std::string& prefix, DeviceFactory factory) {
    Engine& e = eng();
    std::lock_guard<std::mutex> lk(e.mu);
    e.prefixes[prefix] = std::move(factory);
}

void reset() {
    Engine& e = eng();
    std::lock_guard<std::mutex> lk(e.mu);
    e.fds.clear();
    e.next_fd = 3;
    e.replies.clear();
}

bool pop_reply(uint32_t& addr) {
    Engine& e = eng();
    std::lock_guard<std::mutex> lk(e.mu);
    if (e.replies.empty()) return false;
    addr = e.replies.front();
    e.replies.pop_front();
    return true;
}

bool reply_pending() {
    Engine& e = eng();
    std::lock_guard<std::mutex> lk(e.mu);
    return !e.replies.empty();
}

void complete(const Request& request, int32_t result) { post_reply(request, result); }

bool execute(uint32_t addr) {
    Engine& e = eng();
    Request r = decode(addr);
    int32_t result = kEInval;
    std::string path;
    if (r.command == kOpen) {
        path = read_cstr(rd(addr + 0xC));
        const uint32_t mode = rd(addr + 0x10);
        DeviceFactory f;
        {
            std::lock_guard<std::mutex> lk(e.mu);
            auto it = e.factories.find(path);
            if (it != e.factories.end()) f = it->second;
            size_t best = 0;
            if (!f)
                for (auto& [prefix, fac] : e.prefixes)
                    if (prefix.size() > best && path.compare(0, prefix.size(), prefix) == 0) best = prefix.size(), f = fac;
        }
        if (!f) {
            std::fprintf(stderr, "[ios] open \"%s\": no such device\n", path.c_str());
            result = kENoEnt;
        } else {
            auto dev = f();
            result = dev->open(path, mode);
            if (result >= 0) {
                std::lock_guard<std::mutex> lk(e.mu);
                result = e.next_fd++;
                e.fds[result] = {std::move(dev), path};
            }
        }
        if (trace()) std::fprintf(stderr, "[ios] open \"%s\" mode %u -> %d\n", path.c_str(), mode, result);
    } else {
        Device* dev = nullptr;
        {
            std::lock_guard<std::mutex> lk(e.mu);
            auto it = e.fds.find(r.fd);
            if (it != e.fds.end()) {
                dev = it->second.dev.get();
                path = it->second.path;
            }
        }
        if (!dev) {
            result = kEInval;
        } else {
            switch (r.command) {
                case kClose: {
                    dev->close();
                    std::lock_guard<std::mutex> lk(e.mu);
                    e.fds.erase(r.fd);
                    result = kOk;
                    break;
                }
                case kRead: result = dev->read(r); break;
                case kWrite: result = dev->write(r); break;
                case kSeek: result = dev->seek(r); break;
                case kIoctl: result = dev->ioctl(r); break;
                case kIoctlv: result = dev->ioctlv(r); break;
                default: break;
            }
        }
        if (trace() || (result < 0 && result != kNoReply))
            std::fprintf(stderr, "[ios] %s fd %d (%s) ioctl 0x%X -> %d\n", cmd_name(r.command), r.fd, path.c_str(), r.ioctl, result);
    }
    if (result != kNoReply) post_reply(r, result);
    return true;
}

}  // namespace gcrecomp::ios
