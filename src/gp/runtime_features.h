// SPDX-License-Identifier: MIT
//
// What the runtime does on the player's behalf besides running the game, each one a setting of `<data>/settings.toml`
// (docs/FEATURES.md): fast-forward and slow motion, screenshots and video, Gecko cheats, play time, restarting. The
// overlay's pages (overlay_host.cpp) only describe and trigger these; nothing here depends on the overlay, and no
// behaviour is fixed in code: keys, factors, folders and the encoder all come from the settings.
//
// Threads: `tick` and `handle_event` run on the thread that pumps events (a guest thread at each retrace), `wants_frame` and
// `on_frame` on the thread that presents; the queries and requests may come from either, so the shared state is locked.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "gcrecomp/gp/gp.h"
#include "gcrecomp/settings.h"

union SDL_Event;

namespace gcrecomp::gp::features {

// Starts the worker thread (file writes, the video pipe) and installs the memory card hook. `store` outlives it.
void start(settings::Store& store);
// The disc's 6-character game id (`GQSFAF`), used when the game has not put it at the start of RAM. Null clears it.
void set_game_id(const char* id);
// The cheats that come with the game (gp::Config::builtin_cheats); the texts must outlive the program.
void set_builtin_cheats(const Config::BuiltinCheats* list, size_t count);
// Stops a recording, finishes the queued writes and joins the worker.
void stop();

struct Effects {
    double speed = 1.0;      // the factor in force: 1, the fast-forward or the slow-motion one
    bool muted = false;      // the game's sound is off (another speed and `speed/audio` false)
    bool free_running = false;  // faster than normal: V-Sync must not hold the game back
};
// Once per event pump: the speed keys and buttons, the cheats. `overlay_open`: the overlay has the keyboard and the pad.
Effects tick(const settings::Values& values, bool overlay_open);

// A key press that is a hotkey of ours (the screenshot and video keys). Call it for events the overlay did not take.
void handle_event(const SDL_Event& event);

// ---- Capture ----
// True when the next presented frame is wanted (a screenshot was asked for, a recording runs, or one is to start or stop).
bool wants_frame();
// The presented frame (`rgb` is `w * h * 3` bytes, top row first), after the picture is drawn and before the overlay is.
void on_frame(const uint8_t* rgb, int w, int h);

void request_screenshot();
void toggle_recording();
struct CaptureStatus {
    bool recording = false;
    std::string message;         // the last thing that happened, for the player ("Saved: ...", "ffmpeg was not found")
    std::string screenshot_dir;  // where they go, resolved
    std::string video_dir;
};
CaptureStatus capture_status();
// The video encoder the configured ffmpeg would use ("libx264"...), "-" when it has none we can use, "" when ffmpeg cannot be run.
// Starts the program once per ffmpeg name, so call it only when the player looks at it.
std::string video_encoder();

// ---- Cheats ----
struct Cheat {
    std::string name, author, note;
    bool supported = true;
    std::string why_not;
    std::string bad_type;  // see gecko::Code
    bool enabled = false;
    bool builtin = false;  // comes with the game: it cannot be deleted
};
// The codes of the INI file of the running game in the cheats folder (`GAMEID.ini`, the 6-character id or its first 4), with
// whether each is on. Re-reads the folder when it is stale.
std::vector<Cheat> cheats();
std::string cheats_folder();      // resolved
// Adds a code to the game's INI file (created in the cheats folder when there is none) from the name and the pasted hex words;
// removes one. False with `error`. The next `cheats()` shows the change.
bool add_cheat(const std::string& name, const std::string& code_text, std::string& error);
bool remove_cheat(const std::string& name, std::string& error);
std::string game_id();            // "" until the game has set it up

// ---- Folders and the rest ----
// `configured` when set, else `<data>/<fallback>`.
std::string resolve_dir(const std::string& configured, const std::string& data_dir, const char* fallback);
double play_seconds();  // the stored play time plus this run's
// Asks the program to end and start itself again (false where that cannot be done).
bool can_restart();
void request_restart();
bool restart_requested();

}  // namespace gcrecomp::gp::features
