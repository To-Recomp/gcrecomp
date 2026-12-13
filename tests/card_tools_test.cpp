// SPDX-License-Identifier: MIT
// What the player does with the card as a file: summary, .gci export and import, the whole card as .raw, backups and their
// rotation, a restore scheduled for the next start.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

#include "card_image.h"
#include "card_tools.h"

namespace fs = std::filesystem;
using namespace gcrecomp;

static int g_failures = 0;
#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                              \
        }                                                                              \
    } while (0)

static const uint8_t kId[6] = {'G', 'Q', 'S', 'F', '8', 'P'};

// A formatted 4 Mbit card with two saves, written to `path`.
static void make_card(const fs::path& path, const char* a, const char* b) {
    card::CardImage c;
    CHECK(c.create_blank(path.string(), 0x80000));
    card::FormatParams p;
    p.format_time = 1;
    CHECK(c.format(p) == card::kReady);
    for (const char* name : {a, b}) {
        if (!*name) continue;
        int f = -1;
        CHECK(c.create(name, std::strlen(name), kId, 2 * card::kBlockSize, 1000, &f) == card::kReady);
        std::vector<uint8_t> data(2 * card::kBlockSize, uint8_t(name[0]));
        CHECK(c.write(f, data.data(), uint32_t(data.size()), 0, 1000) == card::kReady);
    }
    CHECK(c.flush());
}

static std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

int main() {
    const fs::path dir = fs::temp_directory_path() / ("card-tools-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const std::string card_path = (dir / "memcard_a").string();

    {  // No file, then a card with two saves.
        CHECK(!card_tools::summarize(card_path).ok);
        make_card(card_path, "TOS_SAVE_1", "TOS_SAVE_2");
        const card_tools::Summary s = card_tools::summarize(card_path);
        CHECK(s.ok && s.formatted && s.bytes == 0x80000 && s.saves.size() == 2 && s.free_blocks == 59 - 4);
        CHECK(s.saves[0].name == "TOS_SAVE_1" && s.saves[0].game_code == "GQSF" && s.saves[0].blocks == 2 && s.saves[1].name == "TOS_SAVE_2");
        std::ofstream(dir / "junk", std::ios::binary) << "not a card";
        const card_tools::Summary bad = card_tools::summarize((dir / "junk").string());
        CHECK(!bad.ok && bad.error.find("not a memory card") != std::string::npos);
        std::ofstream(dir / "blank", std::ios::binary).write(std::string(0x80000, '\xFF').c_str(), 0x80000);
        const card_tools::Summary blank = card_tools::summarize((dir / "blank").string());
        CHECK(blank.ok && !blank.formatted && blank.saves.empty());
    }
    {  // Export a save as .gci and the whole card as .raw; import the .gci on another card.
        std::string made, error;
        CHECK(card_tools::export_save(card_path, 1, (dir / "export").string(), made, error));
        CHECK(fs::path(made).filename() == "GQSF-TOS_SAVE_2.gci" && fs::file_size(made) == card::kDirEntrySize + 2 * card::kBlockSize);
        CHECK(!card_tools::export_save(card_path, 99, (dir / "export").string(), made, error) && made.empty() == false);  // `made` is not touched by a failure
        std::string raw, e2;
        CHECK(card_tools::export_card(card_path, (dir / "export").string(), raw, e2) && fs::file_size(raw) == 0x80000 && fs::path(raw).extension() == ".raw");

        const std::string other = (dir / "other").string();
        make_card(other, "", "");
        fs::create_directories(dir / "import");
        fs::copy_file(made, dir / "import" / "one.GCI");  // the extension's case does not matter
        std::ofstream(dir / "import" / "readme.txt") << "ignored";
        std::ofstream(dir / "import" / "broken.gci") << "xx";
        std::string log;
        CHECK(card_tools::import_pending(other, (dir / "import").string(), log) == 1);
        CHECK(fs::exists(dir / "import" / "imported" / "one.GCI") && !fs::exists(dir / "import" / "one.GCI") && fs::exists(dir / "import" / "broken.gci"));
        CHECK(log.find("broken.gci") != std::string::npos);
        const card_tools::Summary s = card_tools::summarize(other);
        CHECK(s.saves.size() == 1 && s.saves[0].name == "TOS_SAVE_2");
        // The same save again is refused (it exists) and stays where it is.
        fs::copy_file(made, dir / "import" / "again.gci");
        log.clear();
        CHECK(card_tools::import_pending(other, (dir / "import").string(), log) == 0 && fs::exists(dir / "import" / "again.gci"));
    }
    {  // Backups: newest first, rotation keeps `keep`, keep 0 makes none.
        const std::string bdir = (dir / "backups").string();
        std::string made, error;
        CHECK(card_tools::make_backup(card_path, bdir, 0, made, error) && made.empty() && card_tools::list_backups(bdir).empty());
        for (int i = 0; i < 4; ++i) CHECK(card_tools::make_backup(card_path, bdir, 3, made, error) && !made.empty());
        const auto all = card_tools::list_backups(bdir);
        CHECK(all.size() == 3);
        CHECK(all[0].name > all[1].name && all[1].name > all[2].name);
        CHECK(card_tools::make_backup((dir / "nothing").string(), bdir, 3, made, error) && made.empty());  // no card: no copy, no error
    }
    {  // A restore waits for the next start, keeps the card as it was, and refuses what is not a card.
        const std::string bdir = (dir / "restore-backups").string();
        std::string made, error;
        const std::string old_card = slurp(card_path);
        const std::string other_card = (dir / "elsewhere").string();
        make_card(other_card, "ONLY_ONE", "");
        CHECK(card_tools::schedule_restore(other_card, card_path, error) && card_tools::restore_scheduled(card_path));
        CHECK(slurp(card_path) == old_card);  // not yet
        CHECK(card_tools::apply_pending_restore(card_path, bdir, 5, error));
        CHECK(!card_tools::restore_scheduled(card_path) && card_tools::summarize(card_path).saves.size() == 1);
        const auto kept = card_tools::list_backups(bdir);
        CHECK(kept.size() == 1 && slurp(kept[0].path) == old_card);
        std::ofstream(card_path + ".restore", std::ios::binary) << "garbage";
        CHECK(!card_tools::apply_pending_restore(card_path, bdir, 5, error) && !card_tools::restore_scheduled(card_path));
        CHECK(card_tools::summarize(card_path).saves.size() == 1);
        CHECK(card_tools::apply_pending_restore(card_path, bdir, 5, error));  // nothing scheduled: nothing to do
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (g_failures) return 1;
    std::printf("card_tools_test: all passed\n");
    return 0;
}
