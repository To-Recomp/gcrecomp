// SPDX-License-Identifier: MIT
//
// Gecko codes: the cheat format of Dolphin's game INI files (`[Gecko]` with `$Name [Author]` and lines of two hex
// words, `[Gecko_Enabled]`), run against guest memory once per frame. Pure C++ over an abstract bus, so it is
// unit-tested without a game (tests/gecko_test.cpp).
//
// Supported code types (first word, address = (word & 0x01FFFFFF) | 0x80000000):
//   00 8-bit write and fill      00XXXXXX NNNNNNVV   writes VV at XXXXXX, N+1 times
//   02 16-bit write and fill     02XXXXXX NNNNVVVV
//   04 32-bit write              04XXXXXX VVVVVVVV
//   06 string write              06XXXXXX LLLLLLLL   then the L bytes, padded to 8, on the following lines
//   08 serial write              08XXXXXX VVVVVVVV   then TAAAANNN IIIIIIII: T size (0 8, 1 16, 2 32 bits), AAAA address step,
//                                                     NNN+1 writes, IIIIIIII value step
//   20 22 24 26  32-bit if ==, !=, >, <              XXXXXXXX YYYYYYYY
//   28 2A 2C 2E  16-bit if ==, !=, >, <              XXXXXXXX MMMMYYYY (bits set in MMMM are ignored)
//   E0 endif: ends every open condition      E2 ends the innermost one      F0 end of the code
// Anchors: a structure the game allocates on its heap sits at an address that depends on the version of the game, while its size and layout do not.
// A file that declares it with a comment line (Dolphin reads it as a comment)
//     #@anchor NAME ref=0x805C0AC0 cell=0x1FA0 expect=0x0:4:0-9999999 expect=0x2CA:2:0-9999
// says: the codes of this file use `ref` as the address of the structure's first byte; the structure is the payload of the OS heap cell of
// `cell` bytes (header included: next, previous, size, then 20 bytes); `expect` lists values it must hold (offset:width in bytes:lo-hi). The runtime
// finds the cell in the running game (find_anchor) and runs the codes with the addresses inside [ref, ref + cell - 0x20) moved by the difference.
// Every address of a code in such a file must lie inside a declared structure, so no code can write at a fixed address of one version only.
//
// A false condition skips the lines up to its endif. The assembly insertions (C0, C2...), the pointer and register codes
// and Action Replay codes are not run: a code that has one is `supported = false`, with the reason, and is never applied.
// Bit 24 of the first word (an odd type byte) selects the 0x81000000 region instead of 0x80000000.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gcrecomp::gecko {

struct Line {
    uint32_t first = 0, second = 0;
};

struct Anchor {
    struct Expect {
        uint32_t offset = 0;
        int width = 4;  // 1, 2 or 4 bytes
        uint32_t lo = 0, hi = 0xFFFFFFFFu;
    };
    std::string name;
    uint32_t ref = 0;   // the address the file's codes use for the structure's first byte
    uint32_t cell = 0;  // the heap cell's size, header included
    std::vector<Expect> expect;
    uint32_t length() const { return cell - 0x20; }  // the structure's size
};

struct Code {
    std::string name, author, note;
    std::vector<Line> lines;
    std::vector<Anchor> anchors;  // the file's anchors; the code's addresses are relative to them (see above)
    bool supported = true;
    std::string why_not;   // when !supported: why, in English, for logs
    std::string bad_type;  // when !supported because of a line type that is not run: its two hex digits ("C2"); empty if the code is cut short
    bool builtin = false;  // read from the cheats that come with the game, not from the player's folder
};

struct File {
    std::vector<Anchor> anchors;            // the `#@anchor` lines
    std::vector<Code> codes;                // [Gecko], in file order
    std::vector<std::string> enabled_here;  // [Gecko_Enabled]: the names the file itself turns on
};

// Parses a Dolphin game INI (other sections are ignored). Lines it cannot read are skipped. `\r\n` files read the same.
File parse_ini(const std::string& text);

// Editing a game INI. `parse_code_text` reads what a player pastes: hex words in pairs, separated by anything that is not a hex
// digit ("04123456 0000270F; 20123456 00000001"); false with `error` when a word is not 8 digits or a word is left over.
bool parse_code_text(const std::string& text, std::vector<Line>& out, std::string& error);
// The INI text with the code added at the end of its [Gecko] section (the section is created when missing). False with `error`
// when the name is empty, has a newline or `|` (the settings join the names with it), or is already taken.
bool add_code(std::string& ini, const std::string& name, const std::vector<Line>& lines, std::string& error);
// The INI text without the code of that name (its `$` line, notes and lines). False when there is none.
bool remove_code(std::string& ini, const std::string& name);

// Guest memory as the codes see it (big-endian values).
class Bus {
public:
    virtual ~Bus() = default;
    virtual uint8_t read8(uint32_t addr) = 0;
    virtual uint16_t read16(uint32_t addr) = 0;
    virtual uint32_t read32(uint32_t addr) = 0;
    virtual void write8(uint32_t addr, uint8_t v) = 0;
    virtual void write16(uint32_t addr, uint16_t v) = 0;
    virtual void write32(uint32_t addr, uint32_t v) = 0;
};

// Runs one code once. Does nothing for an unsupported code. Returns the number of memory writes made.
int run(const Code& code, Bus& bus);

// Where the structure of `anchor` is in guest memory (the 24 MB at 0x80000000): the address of its first byte, or 0 when no heap cell has its
// size and values, or when more than one has (`matches` gets the number found, so a caller can tell the two apart).
uint32_t find_anchor(const Anchor& anchor, Bus& bus, int* matches = nullptr);
// Whether the heap cell that holds `at` is still the anchor's: its header and its values.
bool anchor_holds(const Anchor& anchor, uint32_t at, Bus& bus);

// A bus that moves the addresses inside given ranges (the anchors) before it hands them to another bus.
class ShiftedBus final : public Bus {
public:
    explicit ShiftedBus(Bus& inner) : inner_(inner) {}
    void add(uint32_t from, uint32_t length, int64_t delta) { shifts_.push_back({from, length, delta}); }
    uint8_t read8(uint32_t a) override { return inner_.read8(map(a)); }
    uint16_t read16(uint32_t a) override { return inner_.read16(map(a)); }
    uint32_t read32(uint32_t a) override { return inner_.read32(map(a)); }
    void write8(uint32_t a, uint8_t v) override { inner_.write8(map(a), v); }
    void write16(uint32_t a, uint16_t v) override { inner_.write16(map(a), v); }
    void write32(uint32_t a, uint32_t v) override { inner_.write32(map(a), v); }

private:
    struct Shift {
        uint32_t from, length;
        int64_t delta;
    };
    uint32_t map(uint32_t a) const {
        for (const Shift& s : shifts_)
            if (a >= s.from && a - s.from < s.length) return uint32_t(int64_t(a) + s.delta);
        return a;
    }
    Bus& inner_;
    std::vector<Shift> shifts_;
};

// The names in `joined` (`|`-separated), for the settings' `cheats/enabled`.
std::vector<std::string> split_names(const std::string& joined);
std::string join_names(const std::vector<std::string>& names);

}  // namespace gcrecomp::gecko
