// SPDX-License-Identifier: MIT
//
// What the GameCube runtime reads from the instance's configuration: the values of `<data>/settings.toml` and
// `<data>/input.toml` that it applies live (window mode, V-Sync, picture shape, volume and device, stick dead zone).
// The runtime only reads. What is shown and edited, and the writing, belong to the settings overlay (To-Recomp/overlay)
// and the launcher, which both work from the game's recomplauncher.json; docs/SETTINGS.md lists the keys this module
// understands.
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace gcrecomp::settings {

// How the 4:3 picture is placed in the window.
enum class Aspect : uint8_t {
    Fit,       // letterboxed at 4:3
    Stretch,   // fills the window
    Wide16x9,  // the 4:3 picture stretched into the largest 16:9 box that fits
    Wide21x9,  // the same for 21:9
    Widescreen16x9,  // a 16:9 window: the 3D scenes show more at the sides, the 2D layers (HUD, menus) keep their 4:3 shape in the middle (experimental)
    Widescreen21x9,  // the same for 21:9
};
// Whether the 3D scenes are widened rather than the picture stretched, and the shape of the box (width / height; 0 = the whole window; the 4:3 picture's own for Fit).
inline bool aspect_widens(Aspect a) { return a == Aspect::Widescreen16x9 || a == Aspect::Widescreen21x9; }
inline double aspect_shape(Aspect a) {
    switch (a) {
        case Aspect::Fit: return 4.0 / 3.0;
        case Aspect::Wide16x9:
        case Aspect::Widescreen16x9: return 16.0 / 9.0;
        case Aspect::Wide21x9:
        case Aspect::Widescreen21x9: return 21.0 / 9.0;
        case Aspect::Stretch: return 0.0;
    }
    return 0.0;
}

enum class Stats : uint8_t { Off, Fps, Detailed };

// What the game's textures are filtered with: its own choice per texture, or one filter for all of them.
enum class TextureFilter : uint8_t { Game, Linear, Nearest };
// How the finished picture is scaled to the window: smoothed (bilinear) or pixel-sharp (nearest neighbour).
enum class Scaling : uint8_t { Smooth, Sharp, SharpBilinear, Bicubic };
enum class AntiAliasing : uint8_t { Off, Fxaa };

struct Values {
    struct Video {
        bool fullscreen = false;
        bool vsync = true;
        Aspect aspect = Aspect::Fit;
        Stats stats = Stats::Off;
        bool operator==(const Video&) const = default;
    } video;
    // Graphics (docs/FEATURES.md): the options of the picture the runtime can change without touching the game's own drawing.
    struct Graphics {
        TextureFilter texture_filter = TextureFilter::Game;
        int anisotropy = 1;        // 1, 2, 4, 8 or 16 samples; 1 = off
        Scaling scaling = Scaling::Smooth;
        bool integer_scale = false;  // the picture is drawn at a whole multiple of its own size (black borders around it)
        int internal_scale = 1;      // the game is drawn at 1..4 times its own 640x528 (the copies the game reads back stay native)
        AntiAliasing anti_aliasing = AntiAliasing::Off;  // a pass over the finished picture
        float sharpen = 0.0f;        // 0..1: contrast-adaptive sharpening of the finished picture; 0 = off
        int target_hz = 0;               // 0 = off; else the refresh rate (Hz) of the display the game is shown at: pictures made from two frames fill it up (settings.toml: refresh_target = "120 Hz")
        bool movie_deinterlace = true;  // the movies' combed moving edges are rebuilt (movie_filter.h)
        bool movie_upscale = false;     // the movies are enlarged to twice their size with a sharper filter than bilinear
        bool remove_depth_blur = false;  // field maps: the game's depth-of-field pass (the scene blurred behind the characters) is not drawn
        bool operator==(const Graphics&) const = default;
    } graphics;
    struct Audio {
        float volume = 1.0f;  // 0..1, a linear gain
        std::string device;   // name of a playback device; empty = the system's default
        bool operator==(const Audio&) const = default;
    } audio;
    // Speed (docs/FEATURES.md): the factors of the fast-forward and slow-motion holds, and the keys and pad buttons that hold
    // them (names joined by `|`, in the file's spelling: SDL key names, the launcher's pad names).
    struct Speed {
        float fast = 2.0f;  // 1..16
        float slow = 0.5f;  // 0.05..1
        bool audio = true;  // false: the game is muted while it runs at another speed
        std::string fast_key = "Tab", slow_key = "CapsLock", fast_pad = "R3", slow_pad = "L3";
        bool operator==(const Speed&) const = default;
    } speed;
    // Screenshots and video. Empty folders mean `<data>/screenshots` and `<data>/videos`.
    struct Capture {
        std::string screenshot_key = "F12", video_key = "F11";
        std::string screenshot_dir, video_dir;
        std::string ffmpeg = "ffmpeg";  // a name looked up in the PATH, or a full path
        int video_crf = 23;             // x264 quality, 0 (best) .. 51
        bool operator==(const Capture&) const = default;
    } capture;
    struct MemoryCard {
        int copies = 5;  // backups of the card image kept (one is made at every start); 0 = none
        std::string import_dir, export_dir;  // empty: `<data>/import` and `<data>/export`
        bool operator==(const MemoryCard&) const = default;
    } memory_card;
    struct Cheats {
        std::string folder;   // the INI files; empty: `<data>/cheats`
        std::string enabled;  // names of the codes that are on, joined by `|`
        bool operator==(const Cheats&) const = default;
    } cheats;
    struct Play {
        double seconds = 0;  // the play time so far (the overlay's Help page writes it once a minute)
        bool operator==(const Play&) const = default;
    } play;
    struct Overlay {
        std::string pad = "Guide";  // the gamepad inputs (names joined by `|`) that open the settings overlay; Back + Start always does
        bool operator==(const Overlay&) const = default;
    } overlay;
    struct Input {
        std::string glyphs = "GameCube";  // controller family drawn by the overlay: GameCube, Xbox, Nintendo, PlayStation
        float stick_deadzone = 0.125f;    // fraction of the stick's travel that reads as centred, 0..0.5
        bool operator==(const Input&) const = default;
    } input;
    bool operator==(const Values&) const = default;
};

// Names used in the files.
const char* aspect_name(Aspect a);                // "fit", "stretch", "wide16x9", "wide21x9", "widescreen16x9", "widescreen21x9"
bool parse_aspect(const std::string& s, Aspect& out);
const char* stats_name(Stats s);                  // "off", "fps", "detailed"
bool parse_stats(const std::string& s, Stats& out);
const char* texture_filter_name(TextureFilter f);  // "game", "linear", "nearest"
bool parse_texture_filter(const std::string& s, TextureFilter& out);
const char* scaling_name(Scaling s);               // "smooth", "sharp", "sharp_bilinear", "bicubic"
bool parse_scaling(const std::string& s, Scaling& out);
const char* anti_aliasing_name(AntiAliasing a);    // "off", "fxaa"
bool parse_anti_aliasing(const std::string& s, AntiAliasing& out);
bool is_glyph_family(const std::string& s);       // GameCube, Xbox, Nintendo, PlayStation
const char* const* glyph_families(int& count);    // the four names, in menu order

// Clamps what a file or a caller may have got wrong (volume to 0..1, dead zone to 0..0.5, unknown glyph family to
// the default). Never fails: a bad value in a file falls back to the default for that key.
Values sanitized(Values v);

// The values of the files plus the settings that apply for one run (never saved).
class Store {
public:
    // `data_dir` is the instance's data folder; empty = nothing is read or written (a development run). Missing
    // files give the defaults; a malformed value is reported on stderr and keeps the default of that key.
    explicit Store(std::string data_dir);

    // `RECOMPLAUNCHER_MODE=bigpicture` starts full screen for that run only; the stored value is unchanged.
    Values values() const;
    // The stored values, without the run's overrides.
    Values stored() const;
    bool fullscreen_forced() const { return force_fullscreen_; }

    // Re-reads the files (the launcher may have changed them while the game runs). Returns true when a value changed.
    bool reload();

    // Incremented by every change; readers keep the last value they saw and compare.
    uint64_t generation() const;

    const std::string& data_dir() const { return dir_; }
    std::string settings_path() const;  // empty without a data folder
    std::string input_path() const;

private:
    bool load(Values& out) const;

    std::string dir_;
    bool force_fullscreen_ = false;
    mutable std::mutex m_;
    Values values_;
    uint64_t generation_ = 0;
};

}  // namespace gcrecomp::settings
