// SPDX-License-Identifier: MIT
// Unit tests for what the runtime reads from the instance's configuration (src/settings, include/gcrecomp/settings.h):
// the TOML reader and the Store. No window, no device. Writing the files is the overlay's job (To-Recomp/overlay).
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "gcrecomp/settings.h"
#include "test_env.h"
#include "toml_edit.h"

using namespace gcrecomp::settings;

static int g_failures = 0;
#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

namespace fs = std::filesystem;

static void spit(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

// A fresh empty folder under the temp directory, removed at the end of the scope.
struct TempDir {
    fs::path path;
    TempDir() {
        static int n = 0;
        path = fs::temp_directory_path() / ("gcrecomp-settings-test-" + std::to_string(++n) + "-" +
                                            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

static void test_reading() {
    const TomlDoc d(
        "# header\n"
        "glyphs = \"Xbox\"   # trailing comment\n"
        "[video]\n"
        "fullscreen = true\n"
        "\"vsync\" = false\n"
        "ratio = 0.25\n"
        "weird = \"a # not a comment\"\n"
        "[keyboard]\r\n"
        "a = \"Return|Z\"\r\n");
    CHECK(d.get_string("", "glyphs") == "Xbox");
    CHECK(d.get_bool("video", "fullscreen") == true);
    CHECK(d.get_bool("video", "vsync") == false);  // a quoted key reads like a bare one
    CHECK(d.get_number("video", "ratio") == 0.25);
    CHECK(d.get_string("video", "weird") == "a # not a comment");
    CHECK(!d.get_bool("video", "missing") && !d.get_bool("keyboard", "fullscreen"));  // tables do not leak into each other
    CHECK(!d.get_number("", "glyphs"));                                                // wrong type: absent, not zero
    CHECK(d.get_string("keyboard", "a") == "Return|Z");                                // CRLF files read the same
}

static void test_store() {
    unset_env("RECOMPLAUNCHER_MODE");
    Store none("");  // a development run: no files at all
    CHECK(none.values() == Values{} && none.generation() == 0);

    TempDir dir;
    spit(dir.path / "settings.toml",
         "[video]\nfullscreen = true\nvsync = false\naspect = \"wide16x9\"\nstats = \"fps\"\n[audio]\nvolume = 0.4\ndevice = \"USB\"\n");
    spit(dir.path / "input.toml", "glyphs = \"Nintendo\"\nstick_deadzone = 0.2\n[keyboard]\na = \"J\"\n");
    Store s(dir.path.string());
    const Values got = s.values();
    CHECK(got.video.fullscreen && !got.video.vsync && got.video.aspect == Aspect::Wide16x9 && got.video.stats == Stats::Fps);
    CHECK(got.audio.volume == 0.4f && got.audio.device == "USB");
    CHECK(got.input.glyphs == "Nintendo" && got.input.stick_deadzone == 0.2f);

    // The overlay's statistics modes: off, fps and detailed read and write back by name; anything else is refused.
    Stats mode = Stats::Off;
    CHECK(parse_stats("detailed", mode) && mode == Stats::Detailed && std::string(stats_name(mode)) == "detailed");
    CHECK(parse_stats("fps", mode) && mode == Stats::Fps && std::string(stats_name(mode)) == "fps");
    CHECK(!parse_stats("full", mode) && mode == Stats::Fps);

    // The feature keys (speed, capture, memory card, cheats): the defaults without the file, the file's values with it, repaired when wrong.
    const Values none_v = none.values();
    CHECK(none_v.speed.fast == 2.0f && none_v.speed.slow == 0.5f && none_v.speed.audio && none_v.speed.fast_key == "Tab" && none_v.speed.slow_pad == "L3");
    CHECK(none_v.capture.screenshot_key == "F12" && none_v.capture.video_key == "F11" && none_v.capture.ffmpeg == "ffmpeg" && none_v.capture.video_crf == 23);
    CHECK(none_v.memory_card.copies == 5 && none_v.cheats.enabled.empty());
    // The graphics options: defaults, the file's values, and a bad value falls back to the default of that key only.
    CHECK(none_v.graphics.texture_filter == TextureFilter::Game && none_v.graphics.anisotropy == 1 && none_v.graphics.scaling == Scaling::Smooth && !none_v.graphics.integer_scale &&
          none_v.graphics.internal_scale == 1 && none_v.graphics.anti_aliasing == AntiAliasing::Off && none_v.graphics.sharpen == 0.0f && !none_v.graphics.remove_depth_blur && none_v.graphics.movie_deinterlace && !none_v.graphics.movie_upscale && none_v.graphics.target_hz == 0);
    TempDir gfx;
    spit(gfx.path / "settings.toml", "[graphics]\ntexture_filter = \"nearest\"\nanisotropy = 8\nscaling = \"sharp\"\ninteger_scale = true\ninternal_scale = 3\nanti_aliasing = \"fxaa\"\nsharpen = 0.5\nremove_depth_blur = true\nmovie_deinterlace = false\nmovie_upscale = true\nrefresh_target = \"144 Hz\"\n");
    const Values gv = Store(gfx.path.string()).values();
    CHECK(gv.graphics.texture_filter == TextureFilter::Nearest && gv.graphics.anisotropy == 8 && gv.graphics.scaling == Scaling::Sharp && gv.graphics.integer_scale);
    CHECK(gv.graphics.internal_scale == 3 && gv.graphics.anti_aliasing == AntiAliasing::Fxaa && gv.graphics.sharpen == 0.5f && gv.graphics.remove_depth_blur && !gv.graphics.movie_deinterlace && gv.graphics.movie_upscale && gv.graphics.target_hz == 144);
    TempDir gfx_bad;
    spit(gfx_bad.path / "settings.toml", "[graphics]\ntexture_filter = \"blurry\"\nanisotropy = 3\nscaling = \"sharp\"\ninternal_scale = 9\nrefresh_target = \"fast\"\nsharpen = 4\nanti_aliasing = \"smaa\"\n");
    const Values gb = Store(gfx_bad.path.string()).values();
    CHECK(gb.graphics.texture_filter == TextureFilter::Game && gb.graphics.anisotropy == 1 && gb.graphics.scaling == Scaling::Sharp);
    CHECK(gb.graphics.internal_scale == 1 && gb.graphics.sharpen == 1.0f && gb.graphics.anti_aliasing == AntiAliasing::Off && gb.graphics.target_hz == 0);  // out of range: the default scale, the clamped sharpening, the default AA
    TempDir gfx_scal;
    spit(gfx_scal.path / "settings.toml", "[graphics]\nscaling = \"bicubic\"\n");
    CHECK(Store(gfx_scal.path.string()).values().graphics.scaling == Scaling::Bicubic);
    TempDir feat;
    spit(feat.path / "settings.toml",
         "[speed]\nfast = 4\nslow = 0.25\naudio = false\nfast_key = \"Left Shift|X\"\n[capture]\nscreenshot_key = \"P\"\nvideo_dir = \"/v\"\nffmpeg = \"/opt/ffmpeg\"\nvideo_crf = 18\n"
         "[memory_card]\ncopies = 10\nexport_dir = \"/e\"\n[cheats]\nfolder = \"/c\"\nenabled = \"Infinite HP|Max EXP\"\n");
    const Values fv = Store(feat.path.string()).values();
    CHECK(fv.speed.fast == 4.0f && fv.speed.slow == 0.25f && !fv.speed.audio && fv.speed.fast_key == "Left Shift|X" && fv.speed.slow_key == "CapsLock");
    CHECK(fv.capture.screenshot_key == "P" && fv.capture.video_key == "F11" && fv.capture.video_dir == "/v" && fv.capture.ffmpeg == "/opt/ffmpeg" && fv.capture.video_crf == 18);
    CHECK(fv.memory_card.copies == 10 && fv.memory_card.export_dir == "/e" && fv.cheats.folder == "/c" && fv.cheats.enabled == "Infinite HP|Max EXP");
    TempDir wild;
    spit(wild.path / "settings.toml", "[speed]\nfast = 500\nslow = 0\n[capture]\nvideo_crf = 99\nffmpeg = \"\"\n[memory_card]\ncopies = -3\n");
    const Values wv = Store(wild.path.string()).values();
    CHECK(wv.speed.fast == 16.0f && wv.speed.slow == 0.05f && wv.capture.video_crf == 51 && wv.capture.ffmpeg == "ffmpeg" && wv.memory_card.copies == 0);

    // Values nobody should write are repaired key by key, the rest is kept.
    TempDir bad;
    spit(bad.path / "settings.toml", "[video]\naspect = \"cinema\"\nvsync = false\n[audio]\nvolume = 7\n");
    spit(bad.path / "input.toml", "glyphs = \"Sega\"\nstick_deadzone = 0.9\n");
    Store b(bad.path.string());
    CHECK(b.values().video.aspect == Aspect::Fit && !b.values().video.vsync);
    // The widescreen shapes read back by name, and widen the 3D scenes; the stretched ones do not.
    spit(bad.path / "settings.toml", "[video]\naspect = \"widescreen21x9\"\n");
    Store wide(bad.path.string());
    CHECK(wide.values().video.aspect == Aspect::Widescreen21x9 && aspect_widens(Aspect::Widescreen21x9) && !aspect_widens(Aspect::Wide21x9));
    CHECK(aspect_shape(Aspect::Widescreen16x9) == aspect_shape(Aspect::Wide16x9) && std::string(aspect_name(Aspect::Widescreen16x9)) == "widescreen16x9");
    CHECK(b.values().audio.volume == 1.0f);          // out of range: clamped
    CHECK(b.values().input.glyphs == "GameCube");    // unknown family: default
    CHECK(b.values().input.stick_deadzone == 0.5f);  // clamped

    // The launcher asks for full screen for one run: the stored value is unchanged.
    set_env("RECOMPLAUNCHER_MODE", "bigpicture");
    TempDir big;
    Store p(big.path.string());
    CHECK(p.values().video.fullscreen && !p.stored().video.fullscreen && p.fullscreen_forced());
    unset_env("RECOMPLAUNCHER_MODE");
}

static void test_reload() {
    unset_env("RECOMPLAUNCHER_MODE");
    TempDir dir;
    spit(dir.path / "settings.toml", "[video]\nvsync = true\n[audio]\nvolume = 1.0\n");
    Store s(dir.path.string());
    CHECK(s.values().video.vsync && s.generation() == 0);
    CHECK(!s.reload() && s.generation() == 0);  // nothing changed

    // The overlay or the launcher edits the file while the game runs: reload() notices and counts it.
    spit(dir.path / "settings.toml", "[video]\nvsync = false\n[audio]\nvolume = 0.5\ndevice = \"HDMI\"\n");
    CHECK(s.reload() && s.generation() == 1);
    CHECK(!s.values().video.vsync && s.values().audio.volume == 0.5f && s.values().audio.device == "HDMI");
    CHECK(!s.reload() && s.generation() == 1);

    // A malformed value in the middle of a run keeps the default of that key, not the previous value.
    spit(dir.path / "settings.toml", "[video]\nvsync = \"maybe\"\n");
    CHECK(s.reload() && s.values().video.vsync);
}

int main() {
    test_reading();
    test_store();
    test_reload();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("all settings tests passed");
    return 0;
}
