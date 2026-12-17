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

struct Code {
    std::string name, author, note;
    std::vector<Line> lines;
    bool supported = true;
    std::string why_not;   // when !supported: why, in English, for logs
    std::string bad_type;  // when !supported because of a line type that is not run: its two hex digits ("C2"); empty if the code is cut short
    bool builtin = false;  // read from the cheats that come with the game, not from the player's folder
};

struct File {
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

// The names in `joined` (`|`-separated), for the settings' `cheats/enabled`.
std::vector<std::string> split_names(const std::string& joined);
std::string join_names(const std::vector<std::string>& names);

}  // namespace gcrecomp::gecko
