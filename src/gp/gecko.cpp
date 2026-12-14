// SPDX-License-Identifier: MIT
#include "gecko.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace gcrecomp::gecko {
namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool hex_word(const std::string& s, size_t at, uint32_t& out) {
    if (at + 8 > s.size()) return false;
    uint32_t v = 0;
    for (size_t i = at; i < at + 8; ++i) {
        const char c = s[i];
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
        v = (v << 4) | uint32_t(std::isdigit(static_cast<unsigned char>(c)) ? c - '0' : std::tolower(c) - 'a' + 10);
    }
    out = v;
    return true;
}

uint32_t address_of(uint32_t first) { return (first & 0x01FFFFFFu) | 0x80000000u; }

// How many following lines a type takes as data (0 for the ones that stand alone), or -1 when the type is not run.
int data_lines(const Line& l, std::string& why, std::string* bad_type = nullptr) {
    const uint32_t type = l.first >> 24 & 0xFE;
    switch (type) {
        case 0x00: case 0x02: case 0x04: case 0x20: case 0x22: case 0x24: case 0x26: case 0x28: case 0x2A: case 0x2C: case 0x2E:
        case 0xE0: case 0xE2: case 0xF0:
            return 0;
        case 0x06: return int((l.second + 7) / 8);
        case 0x08: return 1;
        default: {
            char buf[64];
            std::snprintf(buf, sizeof buf, "the code type %02X is not run", unsigned(l.first >> 24));
            why = buf;
            if (bad_type) std::snprintf(buf, sizeof buf, "%02X", unsigned(l.first >> 24)), *bad_type = buf;
            return -1;
        }
    }
}

}  // namespace

File parse_ini(const std::string& text) {
    File file;
    enum class Section { Other, Gecko, Enabled } section = Section::Other;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        const std::string line = trim(text.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty()) continue;
        if (line.front() == '[') {
            section = line == "[Gecko]" ? Section::Gecko : line == "[Gecko_Enabled]" ? Section::Enabled : Section::Other;
            continue;
        }
        if (section == Section::Enabled) {
            if (line.front() == '$') file.enabled_here.push_back(trim(line.substr(1)));
            continue;
        }
        if (section != Section::Gecko) continue;
        if (line.front() == '$') {
            Code c;
            std::string name = trim(line.substr(1));
            if (!name.empty() && name.back() == ']') {  // "Name [Author]"
                const size_t open = name.rfind('[');
                if (open != std::string::npos && open > 0) {
                    c.author = trim(name.substr(open + 1, name.size() - open - 2));
                    name = trim(name.substr(0, open));
                }
            }
            c.name = name;
            file.codes.push_back(std::move(c));
        } else if (line.front() == '*') {
            if (!file.codes.empty()) file.codes.back().note += (file.codes.back().note.empty() ? "" : " ") + trim(line.substr(1));
        } else if (!file.codes.empty()) {
            Line l;
            if (hex_word(line, 0, l.first) && line.size() >= 9 && hex_word(line, line.find_first_not_of(" \t", 8), l.second))
                file.codes.back().lines.push_back(l);
        }
    }
    for (Code& c : file.codes) {
        for (size_t i = 0; i < c.lines.size() && c.supported;) {
            std::string why, type;
            const int extra = data_lines(c.lines[i], why, &type);
            if (extra < 0 || i + 1 + size_t(extra) > c.lines.size()) {
                c.supported = false;
                c.why_not = extra < 0 ? why : "a line is missing at the end of the code";
                c.bad_type = extra < 0 ? type : "";
            } else {
                i += 1 + size_t(extra);
            }
        }
        if (c.lines.empty()) {
            c.supported = false;
            c.why_not = "the code has no line";
        }
    }
    return file;
}

bool parse_code_text(const std::string& text, std::vector<Line>& out, std::string& error) {
    std::vector<uint32_t> words;
    for (size_t i = 0; i < text.size();) {
        if (!std::isxdigit(static_cast<unsigned char>(text[i]))) {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < text.size() && std::isxdigit(static_cast<unsigned char>(text[j]))) ++j;
        uint32_t w = 0;
        if (j - i != 8 || !hex_word(text, i, w)) {
            error = "Each word has 8 hex digits: " + text.substr(i, j - i);
            return false;
        }
        words.push_back(w);
        i = j;
    }
    if (words.empty() || words.size() % 2) {
        error = words.empty() ? "No code: type pairs of 8 hex digits" : "A word is missing: the lines are pairs of 8 hex digits";
        return false;
    }
    out.clear();
    for (size_t i = 0; i < words.size(); i += 2) out.push_back({words[i], words[i + 1]});
    return true;
}

namespace {
// The [Gecko] section's line range [begin, end) in `lines` (end: the next section header or the end); begin == end == npos when missing.
bool gecko_range(const std::vector<std::string>& lines, size_t& begin, size_t& end) {
    begin = end = std::string::npos;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string t = trim(lines[i]);
        if (!t.empty() && t.front() == '[') {
            if (begin != std::string::npos) {
                end = i;
                return true;
            }
            if (t == "[Gecko]") begin = i + 1;
        }
    }
    if (begin == std::string::npos) return false;
    end = lines.size();
    return true;
}
std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find('\n', pos);
        if (e == std::string::npos) e = text.size();
        std::string l = text.substr(pos, e - pos);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        out.push_back(std::move(l));
        pos = e + 1;
    }
    return out;
}
std::string join_lines(const std::vector<std::string>& lines) {
    std::string out;
    for (const std::string& l : lines) out += l + "\n";
    return out;
}
// The name a `$` line carries, without the author.
std::string name_of_header(const std::string& line) {
    std::string name = trim(line.substr(1));
    if (!name.empty() && name.back() == ']') {
        const size_t open = name.rfind('[');
        if (open != std::string::npos && open > 0) name = trim(name.substr(0, open));
    }
    return name;
}
}  // namespace

bool add_code(std::string& ini, const std::string& name_in, const std::vector<Line>& code, std::string& error) {
    const std::string name = trim(name_in);
    if (name.empty() || name.find_first_of("\r\n|") != std::string::npos) {
        error = name.empty() ? "Give the code a name" : "The name cannot have a line break or |";
        return false;
    }
    if (code.empty()) {
        error = "No code";
        return false;
    }
    if (name.back() == ']') {
        error = "The name cannot end with ]";
        return false;
    }
    std::vector<std::string> lines = split_lines(ini);
    size_t begin, end;
    if (!gecko_range(lines, begin, end)) {
        if (!lines.empty() && !trim(lines.back()).empty()) lines.push_back("");
        lines.push_back("[Gecko]");
        begin = end = lines.size();
    }
    for (size_t i = begin; i < end; ++i)
        if (!lines[i].empty() && lines[i].front() == '$' && name_of_header(lines[i]) == name) {
            error = "A code has this name already";
            return false;
        }
    while (end > begin && trim(lines[end - 1]).empty()) --end;  // after the last line of the section, before its blank lines
    std::vector<std::string> block{"$" + name};
    for (const Line& l : code) {
        char buf[24];
        std::snprintf(buf, sizeof buf, "%08X %08X", unsigned(l.first), unsigned(l.second));
        block.push_back(buf);
    }
    lines.insert(lines.begin() + std::ptrdiff_t(end), block.begin(), block.end());
    ini = join_lines(lines);
    return true;
}

bool remove_code(std::string& ini, const std::string& name) {
    std::vector<std::string> lines = split_lines(ini);
    size_t begin, end;
    if (!gecko_range(lines, begin, end)) return false;
    for (size_t i = begin; i < end; ++i) {
        if (lines[i].empty() || lines[i].front() != '$' || name_of_header(lines[i]) != trim(name)) continue;
        size_t to = i + 1;
        while (to < end && (lines[to].empty() || lines[to].front() != '$')) ++to;
        lines.erase(lines.begin() + std::ptrdiff_t(i), lines.begin() + std::ptrdiff_t(to));
        ini = join_lines(lines);
        return true;
    }
    return false;
}

int run(const Code& code, Bus& bus) {
    if (!code.supported) return 0;
    int writes = 0;
    int skipping = 0;  // conditions that are false and not closed yet (the nesting of those inside them too)
    int open = 0;      // conditions opened since the last endif, true or false
    for (size_t i = 0; i < code.lines.size();) {
        const Line& l = code.lines[i];
        std::string ignored;
        const int extra = data_lines(l, ignored);
        const uint32_t type = l.first >> 24 & 0xFE;
        const uint32_t addr = address_of(l.first);
        const size_t next = i + 1 + size_t(std::max(extra, 0));
        if (type == 0xF0) break;
        if (type == 0xE0 || type == 0xE2) {
            const int pop = type == 0xE0 ? open : std::min(open, 1);
            open -= pop;
            skipping = std::max(0, skipping - pop);
            i = next;
            continue;
        }
        if (type >= 0x20 && type <= 0x2E) {
            ++open;
            if (skipping) {
                ++skipping;
            } else {
                const bool wide = type < 0x28;
                const uint32_t actual = wide ? bus.read32(addr) : bus.read16(addr);
                uint32_t want = l.second;
                uint32_t have = actual;
                if (!wide) {
                    const uint32_t mask = l.second >> 16 & 0xFFFF;
                    want = (l.second & 0xFFFF) | mask;
                    have = actual | mask;
                }
                bool ok = false;
                switch (type & 0x6) {
                    case 0x0: ok = have == want; break;
                    case 0x2: ok = have != want; break;
                    case 0x4: ok = have > want; break;
                    case 0x6: ok = have < want; break;
                }
                if (!ok) skipping = 1;
            }
            i = next;
            continue;
        }
        if (skipping) {
            i = next;
            continue;
        }
        switch (type) {
            case 0x00: {
                const uint32_t count = (l.second >> 8) + 1;
                for (uint32_t k = 0; k < count; ++k) bus.write8(addr + k, uint8_t(l.second)), ++writes;
                break;
            }
            case 0x02: {
                const uint32_t count = (l.second >> 16) + 1;
                for (uint32_t k = 0; k < count; ++k) bus.write16(addr + 2 * k, uint16_t(l.second)), ++writes;
                break;
            }
            case 0x04:
                bus.write32(addr, l.second);
                ++writes;
                break;
            case 0x06:
                for (uint32_t k = 0; k < l.second; ++k) {
                    const Line& d = code.lines[i + 1 + k / 8];
                    const uint32_t word = (k % 8) < 4 ? d.first : d.second;
                    bus.write8(addr + k, uint8_t(word >> (8 * (3 - (k % 4)))));
                    ++writes;
                }
                break;
            case 0x08: {
                const Line& d = code.lines[i + 1];
                const uint32_t size = d.first >> 28, step = d.first >> 12 & 0xFFFF, count = (d.first & 0xFFF) + 1;
                uint32_t value = l.second;
                for (uint32_t k = 0; k < count; ++k) {
                    const uint32_t a = addr + k * step;
                    if (size == 0) bus.write8(a, uint8_t(value));
                    else if (size == 1) bus.write16(a, uint16_t(value));
                    else bus.write32(a, value);
                    ++writes;
                    value += d.second;
                }
                break;
            }
            default: break;
        }
        i = next;
    }
    return writes;
}

std::vector<std::string> split_names(const std::string& joined) {
    std::vector<std::string> out;
    size_t from = 0;
    while (from <= joined.size()) {
        size_t to = joined.find('|', from);
        if (to == std::string::npos) to = joined.size();
        const std::string name = trim(joined.substr(from, to - from));
        if (!name.empty()) out.push_back(name);
        from = to + 1;
    }
    return out;
}

std::string join_names(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& n : names) out += (out.empty() ? "" : "|") + n;
    return out;
}

}  // namespace gcrecomp::gecko
