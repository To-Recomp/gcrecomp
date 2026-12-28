// SPDX-License-Identifier: MIT
//
// Things a player does with the memory card image as a file, outside the game: look at what is on it, export a save as a
// .gci or the whole card as a .raw (Dolphin's format: this image is one), put .gci files on it, keep backups. The overlay's
// memory card page is made of these (docs/FEATURES.md). Nothing here is the game's CARD API (card_funcs.cpp).
//
// The reads take card::run_between_writes, so they never see a half-written image; the changes (import, restore) are only
// made before the game opens the card (the hook below, run by CARDMount's image load), never under it.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace gcrecomp::card_tools {

struct Save {
    int file_no = 0;
    std::string name;       // the directory entry's file name
    std::string game_code;  // 4 characters
    uint16_t blocks = 0;    // 8 KiB each
    uint32_t time = 0;      // seconds since 2000-01-01
};

struct Summary {
    bool ok = false;        // false: no file yet, or not a card image (`error` says which)
    std::string error;
    uint64_t bytes = 0;
    bool formatted = false;
    uint32_t free_blocks = 0;
    std::vector<Save> saves;
};

// Reads the card at `path`. A card that was never formatted is `ok` with `formatted` false and no save.
Summary summarize(const std::string& path);

// One save as `<dir>/<game code>-<name>.gci`; `made` is the path written. False with `error` otherwise.
bool export_save(const std::string& card_path, int file_no, const std::string& dir, std::string& made, std::string& error);
// The whole card as `<dir>/card-<stamp>.raw`.
bool export_card(const std::string& card_path, const std::string& dir, std::string& made, std::string& error);

// Puts every `*.gci` of `dir` on the card at `card_path` and moves each file that went on to `<dir>/imported/`; a file that
// cannot be put on (card full, same name) stays and is named in `log`. Returns how many were imported. Run it only while the
// game has no card open.
int import_pending(const std::string& card_path, const std::string& dir, std::string& log);

struct Backup {
    std::string path;
    std::string name;       // card-YYYYMMDD-HHMMSS.raw
    int64_t modified = 0;   // seconds since the Unix epoch
};
// `<dir>` holds `card-YYYYMMDD-HHMMSS.raw`; newest first.
std::vector<Backup> list_backups(const std::string& dir);
// Copies the card into `dir` and deletes the oldest copies beyond `keep` (0: makes none, and deletes none). `made` is the new
// file, empty when nothing was made (no card file, or keep == 0).
bool make_backup(const std::string& card_path, const std::string& dir, int keep, std::string& made, std::string& error);
// Asks for `backup` to replace the card at the next start: it is copied to `<card_path>.restore`, which apply_pending_restore
// puts in place before the game opens the card (the card as it was is kept as a backup first).
bool schedule_restore(const std::string& backup, const std::string& card_path, std::string& error);
bool restore_scheduled(const std::string& card_path);
bool apply_pending_restore(const std::string& card_path, const std::string& backup_dir, int keep, std::string& error);

}  // namespace gcrecomp::card_tools

namespace gcrecomp {
// The path of the card image behind slot A ("" when there is none), and a hook run once with it just before the game first
// opens the image (CARDMount): where a host program prepares the card (restores, imports, backs up).
std::string card_image_path();
void set_card_prepare_hook(std::function<void(const std::string& card_path)> hook);
}  // namespace gcrecomp
