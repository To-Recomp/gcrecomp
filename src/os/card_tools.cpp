// SPDX-License-Identifier: MIT
#include "card_tools.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "card_image.h"

namespace gcrecomp::card_tools {
namespace fs = std::filesystem;
namespace {

std::string stamp_now() {
    const std::time_t t = std::time(nullptr);
    char buf[32];
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::strftime(buf, sizeof buf, "%Y%m%d-%H%M%S", &tm);
    return buf;
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

bool write_file(const std::string& path, const uint8_t* data, size_t size) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(data), std::streamsize(size));
    return bool(f);
}

// File names that are safe on every system: the card's names are the game's, and may hold anything.
std::string safe_name(const std::string& s) {
    std::string out;
    for (const char c : s) out += (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.') ? c : '_';
    return out.empty() ? "save" : out;
}

}  // namespace

Summary summarize(const std::string& path) {
    Summary s;
    std::vector<uint8_t> bytes;
    bool read = false;
    card::run_between_writes([&] { read = read_file(path, bytes); });
    if (!read) {
        s.error = "no card file yet";
        return s;
    }
    card::CardImage img;
    if (!card::valid_image_size(bytes.size()) || !img.adopt(std::move(bytes))) {
        s.error = "not a memory card image";
        return s;
    }
    s.ok = true;
    s.bytes = img.size_bytes();
    if (img.mount() != card::kReady) return s;  // blank or damaged: nothing to list
    s.formatted = true;
    s.free_blocks = img.free_blocks();
    for (uint32_t n = 0; n < card::kDirEntries; ++n) {
        card::DirEntry e;
        if (img.get_entry(int(n), &e) != card::kReady || !e.in_use()) continue;
        Save v;
        v.file_no = int(n);
        v.name.assign(e.name, strnlen(e.name, card::kFileNameLen));
        v.game_code.assign(reinterpret_cast<const char*>(e.game_code), 4);
        v.blocks = e.block_count;
        v.time = e.time;
        s.saves.push_back(std::move(v));
    }
    return s;
}

bool export_save(const std::string& card_path, int file_no, const std::string& dir, std::string& made, std::string& error) {
    std::vector<uint8_t> bytes;
    bool read = false;
    card::run_between_writes([&] { read = read_file(card_path, bytes); });
    card::CardImage img;
    if (!read || !img.adopt(std::move(bytes)) || img.mount() != card::kReady) {
        error = "the card cannot be read";
        return false;
    }
    std::vector<uint8_t> gci;
    card::DirEntry e;
    if (img.get_entry(file_no, &e) != card::kReady || !e.in_use() || img.export_gci(file_no, &gci) != card::kReady) {
        error = "that save is not on the card any more";
        return false;
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::string base = safe_name(std::string(reinterpret_cast<const char*>(e.game_code), 4) + "-" + std::string(e.name, strnlen(e.name, card::kFileNameLen)));
    made = (fs::path(dir) / (base + ".gci")).string();
    if (!write_file(made, gci.data(), gci.size())) {
        error = "cannot write " + made;
        made.clear();
        return false;
    }
    return true;
}

bool export_card(const std::string& card_path, const std::string& dir, std::string& made, std::string& error) {
    std::vector<uint8_t> bytes;
    bool read = false;
    card::run_between_writes([&] { read = read_file(card_path, bytes); });
    if (!read) {
        error = "no card file yet";
        return false;
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    made = (fs::path(dir) / ("card-" + stamp_now() + ".raw")).string();
    if (!write_file(made, bytes.data(), bytes.size())) {
        error = "cannot write " + made;
        made.clear();
        return false;
    }
    return true;
}

int import_pending(const std::string& card_path, const std::string& dir, std::string& log) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return 0;
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        std::string ext = entry.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        if (entry.is_regular_file(ec) && ext == ".gci") files.push_back(entry.path());
    }
    if (files.empty()) return 0;
    std::sort(files.begin(), files.end());
    card::CardImage img;
    if (!img.load(card_path) || img.mount() != card::kReady) {
        log += "the card is missing or not formatted: nothing imported\n";
        return 0;
    }
    int imported = 0;
    for (const fs::path& f : files) {
        std::vector<uint8_t> gci;
        if (!read_file(f.string(), gci)) {
            log += f.filename().string() + ": cannot be read\n";
            continue;
        }
        const int r = img.import_gci(gci.data(), gci.size());
        if (r != card::kReady) {
            log += f.filename().string() + ": not imported (card result " + std::to_string(r) + ")\n";
            continue;
        }
        ++imported;
        fs::create_directories(fs::path(dir) / "imported", ec);
        fs::rename(f, fs::path(dir) / "imported" / f.filename(), ec);
        if (ec) log += f.filename().string() + ": imported, but it could not be moved to imported/\n";
    }
    if (imported && !img.flush()) log += "the card could not be written\n";
    return imported;
}

std::vector<Backup> list_backups(const std::string& dir) {
    std::vector<Backup> out;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("card-", 0) != 0 || entry.path().extension() != ".raw" || !entry.is_regular_file(ec)) continue;
        Backup b;
        b.path = entry.path().string();
        b.name = name;
        b.modified = std::chrono::duration_cast<std::chrono::seconds>(fs::last_write_time(entry.path(), ec).time_since_epoch()).count();
        out.push_back(std::move(b));
    }
    std::sort(out.begin(), out.end(), [](const Backup& a, const Backup& b) { return a.name > b.name; });  // the names sort by time
    return out;
}

bool make_backup(const std::string& card_path, const std::string& dir, int keep, std::string& made, std::string& error) {
    made.clear();
    if (keep <= 0) return true;
    std::vector<uint8_t> bytes;
    bool read = false;
    card::run_between_writes([&] { read = read_file(card_path, bytes); });
    if (!read) return true;  // no card yet: nothing to keep
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::string name = "card-" + stamp_now() + ".raw";
    for (int n = 2; fs::exists(fs::path(dir) / name, ec); ++n) name = "card-" + stamp_now() + "-" + std::to_string(n) + ".raw";  // two in a second
    const std::string path = (fs::path(dir) / name).string();
    if (!write_file(path, bytes.data(), bytes.size())) {
        error = "cannot write " + path;
        return false;
    }
    made = path;
    const std::vector<Backup> all = list_backups(dir);
    for (size_t i = size_t(keep); i < all.size(); ++i) fs::remove(all[i].path, ec);
    return true;
}

bool schedule_restore(const std::string& backup, const std::string& card_path, std::string& error) {
    std::error_code ec;
    fs::copy_file(backup, card_path + ".restore", fs::copy_options::overwrite_existing, ec);
    if (ec) {
        error = "cannot copy " + backup + ": " + ec.message();
        return false;
    }
    return true;
}

bool restore_scheduled(const std::string& card_path) {
    std::error_code ec;
    return fs::exists(card_path + ".restore", ec);
}

bool apply_pending_restore(const std::string& card_path, const std::string& backup_dir, int keep, std::string& error) {
    const std::string pending = card_path + ".restore";
    std::error_code ec;
    if (!fs::exists(pending, ec)) return true;
    std::vector<uint8_t> bytes;
    if (!read_file(pending, bytes) || !card::valid_image_size(bytes.size())) {
        error = "the card to restore is not a memory card image";
        fs::remove(pending, ec);
        return false;
    }
    std::string made;
    if (!make_backup(card_path, backup_dir, std::max(keep, 1), made, error)) return false;  // the card as it was, in case the restore is a mistake
    fs::rename(pending, card_path, ec);
    if (ec) {
        error = "cannot replace the card: " + ec.message();
        return false;
    }
    return true;
}

}  // namespace gcrecomp::card_tools
