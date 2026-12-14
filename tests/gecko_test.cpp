// SPDX-License-Identifier: MIT
// Gecko codes: the INI reader and every supported code type, on a small fake memory.
#include <cstdint>
#include <cstdio>
#include <map>

#include "gecko.h"

namespace {
int g_failures = 0;
#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                              \
        }                                                                              \
    } while (0)

using namespace gcrecomp::gecko;

struct Ram : Bus {
    std::map<uint32_t, uint8_t> b;
    uint8_t read8(uint32_t a) override { return b.count(a) ? b[a] : 0; }
    uint16_t read16(uint32_t a) override { return uint16_t(read8(a) << 8 | read8(a + 1)); }
    uint32_t read32(uint32_t a) override { return uint32_t(read16(a)) << 16 | read16(a + 2); }
    void write8(uint32_t a, uint8_t v) override { b[a] = v; }
    void write16(uint32_t a, uint16_t v) override { write8(a, uint8_t(v >> 8)), write8(a + 1, uint8_t(v)); }
    void write32(uint32_t a, uint32_t v) override { write16(a, uint16_t(v >> 16)), write16(a + 2, uint16_t(v)); }
};

Code code_of(const char* lines) {
    const File f = parse_ini(std::string("[Gecko]\n$T [me]\n") + lines);
    return f.codes.at(0);
}
}  // namespace

int main() {
    {  // The INI reader.
        const File f = parse_ini(
            "[Core]\nCPUCore = 1\r\n[Gecko]\r\n$Infinite HP [Someone]\r\n*Keeps the health full.\r\n04123456 0000270F\r\n"
            "$Max EXP\n0412345A 000F423F\n$Broken\nC2123456 00000001\n12345678 00000000\n[Gecko_Enabled]\n$Max EXP\n[ActionReplay]\n$Ignored\n");
        CHECK(f.codes.size() == 3);
        CHECK(f.codes[0].name == "Infinite HP" && f.codes[0].author == "Someone" && f.codes[0].note == "Keeps the health full." && f.codes[0].supported);
        CHECK(f.codes[0].lines.size() == 1 && f.codes[0].lines[0].first == 0x04123456 && f.codes[0].lines[0].second == 0x270F);
        CHECK(f.codes[1].name == "Max EXP" && f.codes[1].author.empty());
        CHECK(!f.codes[2].supported && f.codes[2].why_not.find("C2") != std::string::npos && f.codes[2].bad_type == "C2");  // an assembly insertion is never run
        CHECK(f.enabled_here.size() == 1 && f.enabled_here[0] == "Max EXP");
    }
    {  // Writes.
        Ram m;
        CHECK(run(code_of("04123456 DEADBEEF\n"), m) == 1 && m.read32(0x80123456) == 0xDEADBEEF);
        CHECK(run(code_of("02200000 00020007\n"), m) == 3 && m.read16(0x80200000) == 7 && m.read16(0x80200004) == 7 && m.read16(0x80200006) == 0);
        CHECK(run(code_of("00300000 00000342\n"), m) == 4 && m.read8(0x80300003) == 0x42 && m.read8(0x80300004) == 0);
        CHECK(run(code_of("05400000 11223344\n"), m) == 1 && m.read32(0x81400000) == 0x11223344);  // an odd type byte: the 0x81000000 region
    }
    {  // A string, and a serial write (3 words, 4 apart, the value up by 1).
        Ram m;
        CHECK(run(code_of("06500000 0000000B\n48656C6C 6F20776F\n726C6400 00000000\n"), m) == 11);
        CHECK(m.read8(0x80500000) == 'H' && m.read8(0x8050000A) == 'd' && m.read8(0x8050000B) == 0);
        CHECK(run(code_of("08600000 00000010\n20004002 00000005\n"), m) == 3);
        CHECK(m.read32(0x80600000) == 0x10 && m.read32(0x80600004) == 0x15 && m.read32(0x80600008) == 0x1A);
    }
    {  // Conditions skip up to the endif; they nest; 16-bit compares have a mask.
        Ram m;
        m.write32(0x80000100, 5);
        run(code_of("20000100 00000005\n04000200 00000001\nE0000000 80008000\n04000204 00000002\n"), m);
        CHECK(m.read32(0x80000200) == 1 && m.read32(0x80000204) == 2);
        run(code_of("22000100 00000005\n04000300 00000001\nE0000000 80008000\n04000304 00000002\n"), m);  // != is false
        CHECK(m.read32(0x80000300) == 0 && m.read32(0x80000304) == 2);
        run(code_of("24000100 00000004\n26000100 00000009\n04000400 00000001\nE2000000 00000000\n04000404 00000002\nE0000000 80008000\n"), m);
        CHECK(m.read32(0x80000400) == 1 && m.read32(0x80000404) == 2);  // > 4 and < 9 are both true
        run(code_of("24000100 00000004\n22000100 00000005\n04000500 00000001\nE2000000 00000000\n04000504 00000002\nE0000000 80008000\n"), m);
        CHECK(m.read32(0x80000500) == 0 && m.read32(0x80000504) == 2);  // the inner one is false; after its endif the outer one runs on
        m.write16(0x80000600, 0x1234);
        run(code_of("28000600 0F0F1A3B\n04000700 00000001\nE0000000 80008000\n"), m);  // mask 0F0F ignores the nibbles 2 and 4: 1234 matches 1A3B
        CHECK(m.read32(0x80000700) == 1);
        run(code_of("28000600 00001235\n04000704 00000001\nE0000000 80008000\n"), m);
        CHECK(m.read32(0x80000704) == 0);
    }
    {  // F0 ends the code; an unsupported code does nothing.
        Ram m;
        run(code_of("04000800 00000001\nF0000000 00000000\n04000804 00000002\n"), m);
        CHECK(m.read32(0x80000800) == 1 && m.read32(0x80000804) == 0);
        CHECK(run(code_of("C0000000 00000001\n04000900 00000001\n"), m) == 0 && m.read32(0x80000900) == 0);
        CHECK(!code_of("06000000 00000010\n00000000 00000000\n").supported && code_of("06000000 00000010\n00000000 00000000\n").bad_type.empty());  // a string that is cut short
    }
    {
        CHECK((split_names("a|b c||d ") == std::vector<std::string>{"a", "b c", "d"}));
        CHECK(join_names({"x", "y"}) == "x|y");
    }
    {  // Editing the INI: what a player pastes, adding at the end of [Gecko], removing one code.
        std::vector<Line> l;
        std::string err;
        CHECK(parse_code_text("04123456 0000270F; 20123456 00000001\n", l, err) && l.size() == 2 && l[1].first == 0x20123456u);
        CHECK(!parse_code_text("04123456", l, err) && !err.empty());
        CHECK(!parse_code_text("0412345 0000270F", l, err));
        CHECK(!parse_code_text("", l, err));
        std::string ini = "[Core]\nCPUCore = 1\n[Gecko]\n$A [me]\n04000000 00000001\n\n[Gecko_Enabled]\n$A\n";
        CHECK(parse_code_text("04000004 00000002", l, err) && add_code(ini, "B code", l, err));
        const File f = parse_ini(ini);
        CHECK(f.codes.size() == 2 && f.codes[1].name == "B code" && f.codes[1].lines.size() == 1 && f.enabled_here.size() == 1);
        CHECK(!add_code(ini, "B code", l, err) && !add_code(ini, "x|y", l, err) && !add_code(ini, " ", l, err));
        CHECK(remove_code(ini, "A") && parse_ini(ini).codes.size() == 1 && parse_ini(ini).codes[0].name == "B code" && !remove_code(ini, "A"));
        std::string fresh;  // no file yet: [Gecko] is created
        CHECK(add_code(fresh, "New", l, err) && parse_ini(fresh).codes.size() == 1 && fresh.rfind("[Gecko]", 0) == 0);
    }
    if (g_failures) return 1;
    std::printf("gecko_test: all passed\n");
    return 0;
}
