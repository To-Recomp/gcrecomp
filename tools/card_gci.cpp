// SPDX-License-Identifier: MIT
// card_gci: put .gci save files into a raw memory card image (the file GCRECOMP_CARD_IMAGE points at).
//
//   card_gci CARD.raw import FILE.gci [--game-code GQSF]
//   card_gci CARD.raw list
//
// A missing or blank card is created and formatted (16 Mbit, ANSI) first. `--game-code` replaces the four-byte
// game code of the file's directory entry: a game only sees saves of its own code, so a save of another region of
// the same game needs it (a test aid: whether the game accepts the data is up to the game).
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "card_image.h"

using namespace gcrecomp::card;

static bool read_file(const std::string& path, std::vector<uint8_t>* out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out->assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

static int usage() {
    std::fprintf(stderr, "usage: card_gci CARD.raw import FILE.gci [--game-code XXXX]\n       card_gci CARD.raw list\n");
    return 2;
}

int main(int argc, char** argv) {
    if (argc < 3) return usage();
    const std::string path = argv[1], cmd = argv[2];
    CardImage img;
    bool exists = false;
    {
        std::ifstream probe(path, std::ios::binary);
        exists = (bool)probe;
    }
    if (exists) {
        if (!img.load(path)) {
            std::fprintf(stderr, "card_gci: %s is not a memory card image\n", path.c_str());
            return 1;
        }
    } else if (!img.create_blank(path, 0x200000)) {
        return 1;
    }
    if (img.mount() != kReady) {
        if (cmd == "list") {
            std::printf("blank or damaged card\n");
            return 0;
        }
        FormatParams p;
        p.format_time = (uint64_t)(std::time(nullptr) - 946684800) * 40500000ull;
        p.serial_seed = (uint32_t)std::time(nullptr);
        if (img.format(p) != kReady || img.mount() != kReady) {
            std::fprintf(stderr, "card_gci: cannot format %s\n", path.c_str());
            return 1;
        }
    }
    if (cmd == "list") {
        for (int n = 0; n < (int)kDirEntries; ++n) {
            DirEntry e;
            if (img.get_entry(n, &e) != kReady || !e.in_use()) continue;
            std::printf("%.4s%.2s %-32.32s %u blocks\n", (const char*)e.game_code, (const char*)e.maker_code, e.name,
                        (unsigned)e.block_count);
        }
        return 0;
    }
    if (cmd != "import" || argc < 4) return usage();
    std::vector<uint8_t> gci;
    if (!read_file(argv[3], &gci)) {
        std::fprintf(stderr, "card_gci: cannot read %s\n", argv[3]);
        return 1;
    }
    for (int i = 4; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--game-code") && i + 1 < argc && std::strlen(argv[i + 1]) == 4 && gci.size() >= 4)
            std::memcpy(gci.data(), argv[++i], 4);
        else
            return usage();
    }
    const int r = img.import_gci(gci.data(), gci.size());
    if (r != kReady) {
        std::fprintf(stderr, "card_gci: import failed (%s)\n",
                     r == kExist ? "a file with this name and game code is already on the card"
                     : r == kInsSpace ? "not enough free blocks"
                     : r == kNoEnt ? "directory full" : "not a valid .gci file");
        return 1;
    }
    if (!img.flush()) {
        std::fprintf(stderr, "card_gci: cannot write %s\n", path.c_str());
        return 1;
    }
    std::printf("imported %s into %s\n", argv[3], path.c_str());
    return 0;
}
