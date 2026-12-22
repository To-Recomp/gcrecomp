// SPDX-License-Identifier: MIT
#include "runtime_features.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if defined(__linux__)
#include <pthread.h>
#endif
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <map>
#include <set>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <spawn.h>
#include <unistd.h>
extern char** environ;
#endif

#include "card_tools.h"
#include "gcrecomp/gp/bindings.h"
#include "gcrecomp/runtime.h"
#include "gcrecomp/vi.h"
#include "ffmpeg_cmd.h"
#include "gecko.h"
#include "png.h"

namespace gcrecomp::gp::features {
namespace fs = std::filesystem;
namespace {

using Clock = std::chrono::steady_clock;

// ---------------------------------------------------------------------------------------------------------------
// The worker: file writes and the video pipe, off the threads that run the game and present it.
// ---------------------------------------------------------------------------------------------------------------
class Worker {
public:
    void start() {
        std::lock_guard<std::mutex> lock(m_);
        if (thread_.joinable()) return;
        stopping_ = false;
        thread_ = std::thread([this] {
#if defined(__linux__)
            pthread_setname_np(pthread_self(), "gp-features");
#endif
            run();
        });
    }
    // `droppable` tasks (video frames) are refused when the queue is long: a slow encoder loses frames, it never holds the game up.
    bool post(std::function<void()> task, bool droppable = false) {
        {
            std::lock_guard<std::mutex> lock(m_);
            if (!thread_.joinable() || (droppable && queue_.size() >= 8)) return false;
            queue_.push_back(std::move(task));
        }
        cv_.notify_one();
        return true;
    }
    void stop() {
        {
            std::lock_guard<std::mutex> lock(m_);
            if (!thread_.joinable()) return;
            stopping_ = true;
        }
        cv_.notify_one();
        thread_.join();
    }

private:
    void run() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(m_);
                cv_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) return;  // stopping, and everything queued is done
                task = std::move(queue_.front());
                queue_.pop_front();
            }
            task();
        }
    }
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    std::thread thread_;
    bool stopping_ = false;
};

struct State {
    settings::Store* store = nullptr;
    Worker worker;

    std::mutex m;  // everything below
    settings::Values values;
    std::string message;
    Clock::time_point started = Clock::now();
    double play_base = 0;        // the stored play time when this run first saw the settings
    bool play_base_set = false;

    // The hotkeys, parsed from the settings strings only when those change.
    std::string parsed_for[6];
    bool parsed[6] = {};
    std::vector<int> fast_key, slow_key, fast_pad, slow_pad, shot_key, video_key;

    // Capture.
    std::atomic<bool> shot_requested{false};
    std::atomic<bool> record_toggle{false};
    std::atomic<bool> recording{false};
    struct Recording {
        FILE* pipe = nullptr;
        int w = 0, h = 0;
        std::string path;
        std::atomic<bool> failed{false};
    };
    std::shared_ptr<Recording> rec;  // owned by the presenting thread, shared with the tasks it posts

    // Cheats.
    struct CheatSet {
        std::vector<gecko::Code> codes;
        std::string folder, id;
        Clock::time_point scanned{};
    } cheat_set;
    // The anchors (gecko.h) the cheats of the running game need: where each was found (0: not yet), and when it was last looked for.
    std::map<std::string, uint32_t> anchor_at;
    std::map<std::string, Clock::time_point> anchor_tried;
    std::set<std::string> logged_anchors;  // the anchors whose finding or missing was said

    std::atomic<bool> restart{false};
    double logged_speed = 1.0;            // the speed last said on stderr
    std::set<std::string> logged_cheats;  // the codes whose first application was said
};

State& S() {
    static State s;
    return s;
}

void say(const std::string& text) {
    State& s = S();
    {
        std::lock_guard<std::mutex> lock(s.m);
        s.message = text;
    }
    std::fprintf(stderr, "[features] %s\n", text.c_str());
}

std::string timestamp() {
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

// `<dir>/<stem>-<stamp>[-n].<ext>` that does not exist yet.
std::string fresh_path(const std::string& dir, const char* stem, const char* ext) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::string stamp = timestamp();
    std::string path = (fs::path(dir) / (std::string(stem) + "-" + stamp + "." + ext)).string();
    for (int n = 2; fs::exists(path, ec); ++n) path = (fs::path(dir) / (std::string(stem) + "-" + stamp + "-" + std::to_string(n) + "." + ext)).string();
    return path;
}

// ---------------------------------------------------------------------------------------------------------------
// Cheats
// ---------------------------------------------------------------------------------------------------------------
class GuestBus final : public gecko::Bus {
public:
    uint8_t read8(uint32_t a) override { return g_mem.read8(a); }
    uint16_t read16(uint32_t a) override { return uint16_t(g_mem.read8(a) << 8 | g_mem.read8(a + 1)); }
    uint32_t read32(uint32_t a) override { return g_mem.read32(a); }
    void write8(uint32_t a, uint8_t v) override { g_mem.write8(a, v); }
    void write16(uint32_t a, uint16_t v) override { g_mem.write8(a, uint8_t(v >> 8)), g_mem.write8(a + 1, uint8_t(v)); }
    void write32(uint32_t a, uint32_t v) override { g_mem.write32(a, v); }
};

std::vector<Config::BuiltinCheats> g_builtin_cheats;  // Config::builtin_cheats
std::string g_disc_id;  // Config::game_id, for games that never copy the disc header to the start of RAM

std::string read_game_id() {
    char id[7] = {};
    for (int i = 0; i < 6; ++i) {
        const uint8_t c = g_mem.read8(0x80000000u + uint32_t(i));
        if (c < 0x20 || c > 0x7E) return g_disc_id;  // nothing in RAM: the id the host gave, if any
        id[i] = char(c);
    }
    return id;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

// Where the structure of an anchor is in the running game, 0 while it is not found. A found one is checked again every time (a header and a few
// values); a missing one is searched for at most once a second (the search reads the 24 MB). Call with s.m held.
uint32_t resolve_anchor(State& s, const gecko::Anchor& a, gecko::Bus& bus) {
    char key[96];
    std::snprintf(key, sizeof key, "%s@%08X:%X", a.name.c_str(), a.ref, a.cell);
    uint32_t& at = s.anchor_at[key];
    if (at && gecko::anchor_holds(a, at, bus)) return at;
    const auto now = Clock::now();
    auto tried = s.anchor_tried.find(key);
    if (tried != s.anchor_tried.end() && now - tried->second < std::chrono::seconds(1)) return at = 0;
    s.anchor_tried[key] = now;
    int matches = 0;
    at = gecko::find_anchor(a, bus, &matches);
    const std::string said = std::string(key) + (at ? "+" : matches ? "?" : "-");  // found, ambiguous or missing: each said once
    if (s.logged_anchors.insert(said).second) {
        if (at) std::fprintf(stderr, "[features] anchor \"%s\": the game's structure is at 0x%08X (the cheat file says 0x%08X)\n", a.name.c_str(), at, a.ref);
        else if (matches) std::fprintf(stderr, "[features] anchor \"%s\": %d heap cells look like it, none is chosen; its cheats do nothing\n", a.name.c_str(), matches);
        else std::fprintf(stderr, "[features] anchor \"%s\": no heap cell of 0x%X bytes with the expected values (yet); its cheats wait\n", a.name.c_str(), a.cell);
    }
    return at;
}

// Reads the folder again when it is not the one the codes came from, or the codes are older than two seconds. Call with s.m held.
void rescan_cheats_locked(State& s, const std::string& folder, const std::string& id, bool force = false) {
    const auto now = Clock::now();
    if (!force && s.cheat_set.folder == folder && s.cheat_set.id == id && now - s.cheat_set.scanned < std::chrono::seconds(2)) return;
    s.cheat_set.folder = folder;
    s.cheat_set.id = id;
    s.cheat_set.scanned = now;
    s.cheat_set.codes.clear();
    if (id.empty()) return;
    // The player's files of the game: `ID.ini` (6 characters) and `ID4.ini`.
    std::vector<fs::path> files;
    {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(folder, ec)) {
            const std::string stem = lower(entry.path().stem().string());
            if (lower(entry.path().extension().string()) == ".ini" && (stem == lower(id) || stem == lower(id.substr(0, 4)) || stem == lower(id.substr(0, 3)))) files.push_back(entry.path());
        }
        std::sort(files.begin(), files.end());
    }
    // The texts that come with the game for this id.
    std::vector<std::string> builtin_texts;
    for (const Config::BuiltinCheats& b : g_builtin_cheats) {
        const std::string key = lower(b.game_id ? b.game_id : "");
        if (!key.empty() && b.ini && (key == lower(id) || key == lower(id.substr(0, 4)) || key == lower(id.substr(0, 3)))) builtin_texts.emplace_back(b.ini);
    }
    static std::string said;  // the id and folder last reported: once per change, not once per scan
    const std::string where = id + "@" + folder;
    const bool report = said != where;
    said = where;
    if (report) std::fprintf(stderr, "[features] game id %s; cheats folder %s: %zu file(s) for it; built in: %zu text(s)\n", id.c_str(), folder.c_str(), files.size(), builtin_texts.size());
    std::set<std::string> names;  // a code of the player's with the name of a built-in one is ignored: the built-in one wins
    const auto add = [&](const std::string& text, bool builtin) {
        for (gecko::Code& c : gecko::parse_ini(text).codes) {
            if (!names.insert(c.name).second) continue;
            c.builtin = builtin;
            s.cheat_set.codes.push_back(std::move(c));
        }
    };
    for (const std::string& text : builtin_texts) add(text, true);
    for (const fs::path& f : files) {
        std::ifstream in(f, std::ios::binary);
        add(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()), false);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Capture
// ---------------------------------------------------------------------------------------------------------------
constexpr bool kWindows = kWindowsShell;

FILE* open_pipe(const std::string& command, const char* mode) {
#ifdef _WIN32
    return _popen(("\"" + command + "\"").c_str(), mode);  // cmd /c strips one pair of quotes
#else
    return popen(command.c_str(), mode);
#endif
}
int close_pipe(FILE* f) {
#ifdef _WIN32
    return _pclose(f);
#else
    return pclose(f);
#endif
}

// Runs `ffmpeg -encoders`: false when the program cannot be run, else the encoder to use ("" when it has none we can).
bool probe_encoder(const std::string& ffmpeg, std::string& encoder) {
    FILE* p = open_pipe(quote(ffmpeg) + " -hide_banner -encoders 2>" + (kWindows ? "NUL" : "/dev/null"), "r");
    if (!p) return false;
    std::string listing;
    char buf[512];
    while (std::fgets(buf, sizeof buf, p)) listing += buf;
    const bool ran = close_pipe(p) == 0;
    encoder = ran ? choose_encoder(listing) : "";
    return ran;
}

void start_recording(State& s, int w, int h) {
    settings::Values v;
    {
        std::lock_guard<std::mutex> lock(s.m);
        v = s.values;
    }
    const std::string dir = resolve_dir(v.capture.video_dir, s.store ? s.store->data_dir() : "", "videos");
    std::string encoder;
    if (!probe_encoder(v.capture.ffmpeg, encoder)) {
        say("ffmpeg was not found (" + v.capture.ffmpeg + "): set the ffmpeg program in the Capture page");
        return;
    }
    if (encoder.empty()) {
        say("ffmpeg has no H.264 or MPEG-4 encoder (" + v.capture.ffmpeg + ")");
        return;
    }
    const std::string path = fresh_path(dir, "video", "mp4");
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);  // an ffmpeg that died is a failed recording, not the end of the game
#endif
    FILE* pipe = open_pipe(ffmpeg_command(v.capture.ffmpeg, w, h, v.capture.video_crf, path, encoder), kWindows ? "wb" : "w");
    if (!pipe) {
        say("cannot start " + v.capture.ffmpeg);
        return;
    }
    auto rec = std::make_shared<State::Recording>();
    rec->pipe = pipe;
    rec->w = w;
    rec->h = h;
    rec->path = path;
    s.rec = rec;
    s.recording = true;
    say("Recording to " + path);
}

void stop_recording(State& s) {
    std::shared_ptr<State::Recording> rec = std::move(s.rec);
    s.rec.reset();
    s.recording = false;
    if (!rec) return;
    // Closing waits for the encoder to finish the file: not on the thread that presents.
    s.worker.post([rec] {
        const int code = close_pipe(rec->pipe);
        say(rec->failed || code != 0 ? "The recording failed (ffmpeg stopped): " + rec->path : "Saved: " + rec->path);
    });
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------------------------------------------
std::string resolve_dir(const std::string& configured, const std::string& data_dir, const char* fallback) {
    if (!configured.empty()) return configured;
    return (data_dir.empty() ? fs::path(".") / fallback : fs::path(data_dir) / fallback).string();
}

void start(settings::Store& store) {
    State& s = S();
    s.store = &store;
    s.started = Clock::now();
    s.worker.start();
    // Before the game opens the card: restore what was asked for, put the saves waiting in the import folder on it, keep a copy.
    set_card_prepare_hook([&store](const std::string& card_path) {
        if (card_path.empty()) return;
        const settings::Values v = store.values();
        const std::string data = store.data_dir();
        std::string error;
        const std::string backups = resolve_dir("", data, "backups");
        if (!card_tools::apply_pending_restore(card_path, backups, v.memory_card.copies, error)) say("Card restore: " + error);
        std::string log;
        const int imported = card_tools::import_pending(card_path, resolve_dir(v.memory_card.import_dir, data, "import"), log);
        if (imported) say("Imported " + std::to_string(imported) + " save(s) onto the memory card");
        if (!log.empty()) std::fprintf(stderr, "[features] card import:\n%s", log.c_str());
        std::string made;
        if (!card_tools::make_backup(card_path, backups, v.memory_card.copies, made, error)) say("Card backup: " + error);
    });
}

#if defined(_WIN32) || defined(__linux__)
namespace {
void spawn_self();
}
#endif

void stop() {
    State& s = S();
    stop_recording(s);
    s.worker.stop();
    set_card_prepare_hook(nullptr);
    s.store = nullptr;
#if defined(_WIN32) || defined(__linux__)
    if (s.restart.exchange(false)) spawn_self();
#endif
}

Effects tick(const settings::Values& v, bool overlay_open) {
    State& s = S();
    Effects fx;
    std::vector<int> fk, sk, fp, sp;
    {
        std::lock_guard<std::mutex> lock(s.m);
        s.values = v;
        if (!s.play_base_set) s.play_base = v.play.seconds, s.play_base_set = true;
        const std::string* want[6] = {&v.speed.fast_key, &v.speed.slow_key, &v.speed.fast_pad, &v.speed.slow_pad, &v.capture.screenshot_key, &v.capture.video_key};
        for (int i = 0; i < 6; ++i) {
            if (s.parsed[i] && s.parsed_for[i] == *want[i]) continue;
            s.parsed[i] = true;
            s.parsed_for[i] = *want[i];
            switch (i) {
                case 0: s.fast_key = input::parse_key_names(*want[i]); break;
                case 1: s.slow_key = input::parse_key_names(*want[i]); break;
                case 2: s.fast_pad = input::parse_pad_names(*want[i]); break;
                case 3: s.slow_pad = input::parse_pad_names(*want[i]); break;
                case 4: s.shot_key = input::parse_key_names(*want[i]); break;
                default: s.video_key = input::parse_key_names(*want[i]); break;
            }
        }
        fk = s.fast_key, sk = s.slow_key, fp = s.fast_pad, sp = s.slow_pad;
    }
    if (!overlay_open) {
        const bool fast = input::any_key_down(fk) || input::any_pad_input_down(fp);
        const bool slow = input::any_key_down(sk) || input::any_pad_input_down(sp);
        if (fast) fx.speed = v.speed.fast;
        else if (slow) fx.speed = v.speed.slow;
        else {  // GCRECOMP_SPEED=F: the factor of a run nobody watches (scripted playtests), 0.05 to 16
            static const double env_speed = [] {
                const char* e = std::getenv("GCRECOMP_SPEED");
                const double f = e ? std::atof(e) : 1.0;
                return f >= 0.05 && f <= 16.0 ? f : 1.0;
            }();
            const double scripted = input::script_speed();  // the script's `speed` command wins over the environment
            fx.speed = scripted > 0 ? scripted : env_speed;
        }
    }
    if (fx.speed != s.logged_speed) {
        s.logged_speed = fx.speed;
        std::fprintf(stderr, "[features] speed x%g\n", fx.speed);
    }
    vi::retrace_timer().set_speed(fx.speed);
    fx.muted = fx.speed != 1.0 && !v.speed.audio;
    fx.free_running = fx.speed > 1.0;

    // The cheats that are on, once per retrace.
    if (!v.cheats.enabled.empty()) {
        const std::string id = read_game_id();
        const std::set<std::string> on = [&] {
            const auto names = gecko::split_names(v.cheats.enabled);
            return std::set<std::string>(names.begin(), names.end());
        }();
        std::lock_guard<std::mutex> lock(s.m);
        rescan_cheats_locked(s, resolve_dir(v.cheats.folder, s.store ? s.store->data_dir() : "", "cheats"), id);
        GuestBus bus;
        for (const gecko::Code& code : s.cheat_set.codes)
            if (code.supported && on.count(code.name)) {
                // A code with anchors runs against the structures as they are in this version of the game, or not at all.
                gecko::ShiftedBus shifted(bus);
                bool ready = true;
                for (const gecko::Anchor& a : code.anchors) {
                    const uint32_t at = resolve_anchor(s, a, bus);
                    if (!at) {
                        ready = false;
                        break;
                    }
                    shifted.add(a.ref, a.length(), int64_t(at) - int64_t(a.ref));
                }
                if (!ready) continue;
                const int writes = gecko::run(code, shifted);
                if (s.logged_cheats.insert(code.name).second) std::fprintf(stderr, "[features] cheat \"%s\" applied (%d write(s) this frame)\n", code.name.c_str(), writes);
            }
    }
    return fx;
}

void handle_event(const SDL_Event& e) {
    if (e.type != SDL_EVENT_KEY_DOWN || e.key.repeat) return;
    State& s = S();
    std::lock_guard<std::mutex> lock(s.m);
    const int sc = int(e.key.scancode);
    if (std::find(s.shot_key.begin(), s.shot_key.end(), sc) != s.shot_key.end()) s.shot_requested = true;
    else if (std::find(s.video_key.begin(), s.video_key.end(), sc) != s.video_key.end()) s.record_toggle = true;
}

bool wants_frame() {
    State& s = S();
    return s.shot_requested.load() || s.record_toggle.load() || s.recording.load();
}

void on_frame(const uint8_t* rgb, int w, int h) {
    State& s = S();
    if (s.record_toggle.exchange(false)) {
        if (s.recording) stop_recording(s);
        else start_recording(s, w, h);
    }
    if (s.rec && s.recording) {
        if (s.rec->failed) {
            stop_recording(s);
        } else if (w == s.rec->w && h == s.rec->h) {  // a resized window skips frames: the video keeps its size
            std::shared_ptr<State::Recording> rec = s.rec;
            auto frame = std::make_shared<std::vector<uint8_t>>(rgb, rgb + size_t(w) * size_t(h) * 3);
            s.worker.post(
                [rec, frame] {
                    if (rec->failed) return;
                    if (std::fwrite(frame->data(), 1, frame->size(), rec->pipe) != frame->size()) rec->failed = true;
                },
                true);
        }
    }
    if (s.shot_requested.exchange(false)) {
        settings::Values v;
        {
            std::lock_guard<std::mutex> lock(s.m);
            v = s.values;
        }
        const std::string path = fresh_path(resolve_dir(v.capture.screenshot_dir, s.store ? s.store->data_dir() : "", "screenshots"), "screenshot", "png");
        auto frame = std::make_shared<std::vector<uint8_t>>(rgb, rgb + size_t(w) * size_t(h) * 3);
        s.worker.post([frame, w, h, path] {
            const std::vector<uint8_t> png = png::encode_rgb(frame->data(), w, h);
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(png.data()), std::streamsize(png.size()));
            say(out ? "Saved: " + path : "Cannot write " + path);
        });
    }
}

void request_screenshot() { S().shot_requested = true; }
void toggle_recording() { S().record_toggle = true; }

CaptureStatus capture_status() {
    State& s = S();
    CaptureStatus c;
    std::lock_guard<std::mutex> lock(s.m);
    c.recording = s.recording;
    c.message = s.message;
    const std::string data = s.store ? s.store->data_dir() : "";
    c.screenshot_dir = resolve_dir(s.values.capture.screenshot_dir, data, "screenshots");
    c.video_dir = resolve_dir(s.values.capture.video_dir, data, "videos");
    return c;
}

std::string cheats_folder() {
    State& s = S();
    std::lock_guard<std::mutex> lock(s.m);
    return resolve_dir(s.values.cheats.folder, s.store ? s.store->data_dir() : "", "cheats");
}

std::string game_id() { return read_game_id(); }

namespace {
// The INI files of the game in the cheats folder that exist: `ID.ini` (6 characters) first, then `ID4.ini`.
std::vector<fs::path> cheat_files(const std::string& folder, const std::string& id) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (const std::string& stem : {id, id.substr(0, 4)})
        for (const auto& entry : fs::directory_iterator(folder, ec))
            if (lower(entry.path().extension().string()) == ".ini" && lower(entry.path().stem().string()) == lower(stem) &&
                std::find(out.begin(), out.end(), entry.path()) == out.end())
                out.push_back(entry.path());
    return out;
}
bool read_file(const fs::path& p, std::string& text) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    text.assign(std::istreambuf_iterator<char>(in), {});
    return true;
}
bool write_file(const fs::path& p, const std::string& text, std::string& error) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!(out << text) || !out.flush()) {
        error = "Cannot write " + p.string();
        return false;
    }
    return true;
}
void forget_cheat_scan() {
    State& s = S();
    std::lock_guard<std::mutex> lock(s.m);
    s.cheat_set.folder.clear();  // the next cheats() reads the folder again
}
}  // namespace

bool add_cheat(const std::string& name, const std::string& code_text, std::string& error) {
    const std::string id = read_game_id();
    if (id.empty()) {
        error = "The game has not started yet";
        return false;
    }
    std::vector<gecko::Line> lines;
    if (!gecko::parse_code_text(code_text, lines, error)) return false;
    const fs::path folder = cheats_folder();
    const std::vector<fs::path> files = cheat_files(folder.string(), id);
    const fs::path file = files.empty() ? folder / (id + ".ini") : files.front();
    std::string ini;
    read_file(file, ini);
    for (const fs::path& f : files) {  // a name is unique across the game's files
        std::string other;
        if (f != file && read_file(f, other))
            for (const gecko::Code& c : gecko::parse_ini(other).codes)
                if (c.name == name) {
                    error = "A code has this name already";
                    return false;
                }
    }
    if (!gecko::add_code(ini, name, lines, error)) return false;
    std::error_code ec;
    fs::create_directories(folder, ec);
    if (!write_file(file, ini, error)) return false;
    forget_cheat_scan();
    return true;
}

bool remove_cheat(const std::string& name, std::string& error) {
    const std::string id = read_game_id();
    for (const fs::path& f : cheat_files(cheats_folder(), id)) {
        std::string ini;
        if (!read_file(f, ini) || !gecko::remove_code(ini, name)) continue;
        if (!write_file(f, ini, error)) return false;
        forget_cheat_scan();
        return true;
    }
    error = "The code is not in the cheats folder";
    return false;
}

std::string video_encoder() {
    State& s = S();
    std::string ffmpeg;
    {
        std::lock_guard<std::mutex> lock(s.m);
        ffmpeg = s.values.capture.ffmpeg;
    }
    static std::mutex m;
    static std::string probed_for, result;
    std::lock_guard<std::mutex> lock(m);
    if (probed_for != ffmpeg) {  // once per program name: it starts a process
        probed_for = ffmpeg;
        std::string encoder;
        result = !probe_encoder(ffmpeg, encoder) ? "" : encoder.empty() ? "-" : encoder;
    }
    return result;
}

void set_game_id(const char* id) { g_disc_id = id ? id : ""; }
void set_builtin_cheats(const Config::BuiltinCheats* list, size_t count) {
    g_builtin_cheats.assign(list, list ? list + count : list);
}

std::vector<Cheat> cheats() {
    State& s = S();
    const std::string id = read_game_id();
    std::lock_guard<std::mutex> lock(s.m);
    rescan_cheats_locked(s, resolve_dir(s.values.cheats.folder, s.store ? s.store->data_dir() : "", "cheats"), id);
    const auto names = gecko::split_names(s.values.cheats.enabled);
    const std::set<std::string> on(names.begin(), names.end());
    std::vector<Cheat> out;
    GuestBus bus;
    for (const gecko::Code& c : s.cheat_set.codes) {
        Cheat k;
        k.name = c.name, k.author = c.author, k.note = c.note, k.supported = c.supported, k.why_not = c.why_not, k.bad_type = c.bad_type;
        if (k.supported)
            for (const gecko::Anchor& a : c.anchors)
                if (!resolve_anchor(s, a, bus)) {
                    k.supported = false;
                    k.why_not = "The data this code changes was not found in this version of the game";
                    break;
                }
        k.enabled = on.count(c.name) != 0;
        k.builtin = c.builtin;
        out.push_back(std::move(k));
    }
    return out;
}

double play_seconds() {
    State& s = S();
    std::lock_guard<std::mutex> lock(s.m);
    return s.play_base + std::chrono::duration<double>(Clock::now() - s.started).count();
}

#if defined(_WIN32) || defined(__linux__)
bool can_restart() { return true; }

namespace {
// The new program is started as the old one ends (gp::shutdown, called just before the game leaves): its window, audio and
// card must be free by the time it opens them. On Linux a shell waits for the old process to be gone, then replaces itself with
// the game; on Windows the new process takes a few seconds to get that far, which is longer than the old one needs to leave.
void spawn_self() {
#ifdef _WIN32
    wchar_t exe[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, exe, DWORD(sizeof(exe) / sizeof(exe[0])));
    if (!n || n >= sizeof(exe) / sizeof(exe[0])) return;
    std::wstring cmd = GetCommandLineW();
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
#else
    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return;
    exe[n] = 0;
    {
        // A program rebuilt while it runs reads " (deleted)" after its path; the file now there is the new build, which is what a restart should start.
        static const char kDeleted[] = " (deleted)";
        const size_t len = size_t(n), suffix = sizeof kDeleted - 1;
        if (len > suffix && std::strcmp(exe + len - suffix, kDeleted) == 0) exe[len - suffix] = 0;
    }
    std::ifstream in("/proc/self/cmdline", std::ios::binary);
    const std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::string> args;
    for (size_t from = 0; from < raw.size();) {
        const size_t to = raw.find('\0', from);
        args.push_back(raw.substr(from, to == std::string::npos ? std::string::npos : to - from));
        if (to == std::string::npos) break;
        from = to + 1;
    }
    if (args.empty()) return;
    // sh -c 'script' exe-path argument... : $0 is the program, "$@" its arguments (argv[0] of the old process is dropped).
    const std::string script = "while kill -0 " + std::to_string(getpid()) + " 2>/dev/null; do sleep 0.1; done; exec \"$0\" \"$@\"";
    std::vector<std::string> sh = {"sh", "-c", script, exe};
    for (size_t i = 1; i < args.size(); ++i) sh.push_back(args[i]);
    std::vector<char*> argv;
    for (std::string& a : sh) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_t pid;
    posix_spawn(&pid, "/bin/sh", nullptr, nullptr, argv.data(), environ);
#endif
}
}  // namespace

void request_restart() { S().restart = true; }
#else
bool can_restart() { return false; }
void request_restart() {}
#endif

bool restart_requested() { return S().restart.load(); }

}  // namespace gcrecomp::gp::features
