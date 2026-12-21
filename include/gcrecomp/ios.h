#pragma once
// =============================================================================
// gcrecomp - the Wii IOS, as the PowerPC sees it
//
// The Revolution SDK talks to the IOS through IPC requests (gcrecomp/hw/hollywood.h): IOS_Open, IOS_Close, IOS_Read,
// IOS_Write, IOS_Seek, IOS_Ioctl, IOS_Ioctlv, each a 0x20-byte structure in MEM2 whose physical address the SDK writes
// to PPCMSG. The game's own SDK code builds and reads them, so nothing here knows the SDK's function names: a request
// is executed against a Device registered for a path (/dev/di, /dev/es, /dev/fs ...) and the reply written back.
//
// Request layout (all big endian): +0 command, +4 result, +8 fd, then per command
//   open  : +0xC path pointer, +0x10 mode
//   read  / write : +0xC buffer, +0x10 length
//   seek  : +0xC offset, +0x10 whence
//   ioctl : +0xC ioctl number, +0x10 input pointer, +0x14 input length, +0x18 output pointer, +0x1C output length
//   ioctlv: +0xC ioctl number, +0x10 input vector count, +0x14 output vector count, +0x18 vector pointer
//           (vectors: {address, size} pairs, the inputs first)
// The reply overwrites +0 with 8 (IPC_REPLY), +4 with the result (the new fd for an open) and +8 with the command.
// =============================================================================

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "gcrecomp/runtime.h"

namespace gcrecomp::ios {

enum Command : uint32_t { kOpen = 1, kClose = 2, kRead = 3, kWrite = 4, kSeek = 5, kIoctl = 6, kIoctlv = 7, kReply = 8 };

// IOS error codes (negative results).
constexpr int32_t kOk = 0;
constexpr int32_t kEAccess = -1, kEExists = -2, kEInval = -4, kEMax = -5, kENoEnt = -6, kEQueueFull = -8, kEIo = -12;
constexpr int32_t kFsEnoent = -106;  // /dev/fs: file not found
constexpr int32_t kEsEnoent = -1017;

struct IoVec {
    uint32_t addr;
    uint32_t size;
};

// One request already decoded; `addr` is the request's own physical address (what the reply refers to).
struct Request {
    uint32_t addr = 0;
    uint32_t command = 0;
    int32_t fd = 0;
    uint32_t ioctl = 0;
    uint32_t in_ptr = 0, in_len = 0, out_ptr = 0, out_len = 0;  // ioctl
    std::vector<IoVec> vec;                                      // ioctlv: inputs then outputs
    uint32_t in_count = 0, out_count = 0;
    uint32_t buffer = 0, length = 0;                             // read / write
    int32_t offset = 0, whence = 0;                              // seek
};

// A device behind a path. A handler returns the result for the request; returning kNoReply keeps the request pending
// (an ioctl that completes later, e.g. /dev/stm/eventhook): the device answers with complete() when it does.
constexpr int32_t kNoReply = INT32_MIN;

class Device {
public:
    virtual ~Device() = default;
    virtual int32_t open(const std::string& path, uint32_t mode) { return kOk; }
    virtual void close() {}
    virtual int32_t read(const Request&) { return kEInval; }
    virtual int32_t write(const Request&) { return kEInval; }
    virtual int32_t seek(const Request&) { return kEInval; }
    virtual int32_t ioctl(const Request&) { return kEInval; }
    virtual int32_t ioctlv(const Request&) { return kEInval; }
};

using DeviceFactory = std::function<std::unique_ptr<Device>()>;

// Registers the device a path opens (each open creates its own instance). A path nobody registered fails to open with
// kENoEnt, and every request on it is logged once (GCRECOMP_IOS_TRACE=1 logs all).
void register_device(const std::string& path, DeviceFactory factory);

// Registers the device that every path beginning with `prefix` opens (the NAND files below /title, /shared1 ...): a device
// registered for the exact path wins, then the longest prefix.
void register_prefix_device(const std::string& prefix, DeviceFactory factory);

// Runs the request at physical address `addr` and queues its reply; returns false when the structure is unreadable.
// Called by the IPC registers when the game sets X1.
bool execute(uint32_t addr);

// A reply the device answers later for a request it left pending (the request keeps its address).
void complete(const Request& request, int32_t result);

// The queue of replies waiting for the game (hollywood.cpp drains it into ARMMSG).
bool pop_reply(uint32_t& addr);
bool reply_pending();

// The devices a Wii game finds on its IOS: /dev/di (disc), /dev/es, /dev/fs, /dev/stm/*, ... Needs the game root
// (set_game_root) and `sys/` next to it; see ios_devices.cpp.
// `nand_dir` is the host folder standing for the console's NAND (/title, /shared1, /tmp ...), created on demand.
void register_default_devices(const std::string& game_dir, const std::string& nand_dir);

// What the apploader leaves in MEM1 for the game: bi2.bin at 0x817FE000, the file system table just below it (32-byte aligned),
// the pointers to both in low memory (0x800000F4 BI2, 0x80000038 FST, 0x8000003C FST size) and the MEM1 arena's high bound at
// the FST. Needs register_default_devices() first (it reads the disc's sys/ folder). The game's own DVD code then walks the FST in
// memory and reads the data through /dev/di, so no DVD function needs a replacement.
bool install_boot_data(Memory* mem);

// Test hook: forget every request, fd and queued reply (the devices registered stay).
void reset();

}  // namespace gcrecomp::ios
