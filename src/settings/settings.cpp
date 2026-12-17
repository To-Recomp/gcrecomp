// SPDX-License-Identifier: MIT
#include "gcrecomp/settings.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <type_traits>

#include "toml_edit.h"

namespace gcrecomp::settings {

namespace {

constexpr const char* kGlyphFamilies[] = {"GameCube", "Xbox", "Nintendo", "PlayStation"};

// Reads one key; a value of the wrong type is reported and ignored.
template <class T, class Get>
void read_key(const TomlDoc& doc, const char* file, const std::string& table, const char* key, Get get, T& out) {
    if (!doc.raw(table, key)) return;
    if (const auto v = get(doc, table, key)) {
        out = *v;
        return;
    }
    std::fprintf(stderr, "[settings] %s: %s%s%s has an unusable value: using the default\n", file, table.c_str(), table.empty() ? "" : "/", key);
}

}  // namespace

const char* aspect_name(Aspect a) {
    switch (a) {
        case Aspect::Fit: return "fit";
        case Aspect::Stretch: return "stretch";
        case Aspect::Wide16x9: return "wide16x9";
        case Aspect::Wide21x9: return "wide21x9";
        case Aspect::Widescreen16x9: return "widescreen16x9";
        case Aspect::Widescreen21x9: return "widescreen21x9";
    }
    return "fit";
}

bool parse_aspect(const std::string& s, Aspect& out) {
    for (const Aspect a : {Aspect::Fit, Aspect::Stretch, Aspect::Wide16x9, Aspect::Wide21x9, Aspect::Widescreen16x9, Aspect::Widescreen21x9}) {
        if (s == aspect_name(a)) {
            out = a;
            return true;
        }
    }
    return false;
}

const char* stats_name(Stats s) { return s == Stats::Fps ? "fps" : s == Stats::Detailed ? "detailed" : "off"; }

bool parse_stats(const std::string& s, Stats& out) {
    if (s == "off") out = Stats::Off;
    else if (s == "fps") out = Stats::Fps;
    else if (s == "detailed") out = Stats::Detailed;
    else return false;
    return true;
}

const char* texture_filter_name(TextureFilter f) { return f == TextureFilter::Linear ? "linear" : f == TextureFilter::Nearest ? "nearest" : "game"; }

bool parse_texture_filter(const std::string& s, TextureFilter& out) {
    if (s == "game") out = TextureFilter::Game;
    else if (s == "linear") out = TextureFilter::Linear;
    else if (s == "nearest") out = TextureFilter::Nearest;
    else return false;
    return true;
}

const char* scaling_name(Scaling s) {
    switch (s) {
        case Scaling::Sharp: return "sharp";
        case Scaling::SharpBilinear: return "sharp_bilinear";
        case Scaling::Bicubic: return "bicubic";
        case Scaling::Smooth: break;
    }
    return "smooth";
}

bool parse_scaling(const std::string& s, Scaling& out) {
    if (s == "smooth") out = Scaling::Smooth;
    else if (s == "sharp") out = Scaling::Sharp;
    else if (s == "sharp_bilinear") out = Scaling::SharpBilinear;
    else if (s == "bicubic") out = Scaling::Bicubic;
    else return false;
    return true;
}

const char* anti_aliasing_name(AntiAliasing a) { return a == AntiAliasing::Fxaa ? "fxaa" : "off"; }

bool parse_anti_aliasing(const std::string& s, AntiAliasing& out) {
    if (s == "off") out = AntiAliasing::Off;
    else if (s == "fxaa") out = AntiAliasing::Fxaa;
    else return false;
    return true;
}

bool is_glyph_family(const std::string& s) {
    return std::any_of(std::begin(kGlyphFamilies), std::end(kGlyphFamilies), [&](const char* f) { return s == f; });
}

const char* const* glyph_families(int& count) {
    count = int(std::size(kGlyphFamilies));
    return kGlyphFamilies;
}

Values sanitized(Values v) {
    if (!std::isfinite(v.audio.volume)) v.audio.volume = Values{}.audio.volume;
    v.audio.volume = std::clamp(v.audio.volume, 0.0f, 1.0f);
    if (!std::isfinite(v.input.stick_deadzone)) v.input.stick_deadzone = Values{}.input.stick_deadzone;
    v.input.stick_deadzone = std::clamp(v.input.stick_deadzone, 0.0f, 0.5f);
    const auto finite_or = [](float x, float fallback) { return std::isfinite(x) ? x : fallback; };
    if (v.graphics.anisotropy != 1 && v.graphics.anisotropy != 2 && v.graphics.anisotropy != 4 && v.graphics.anisotropy != 8 && v.graphics.anisotropy != 16) v.graphics.anisotropy = 1;
    if (v.graphics.internal_scale < 1 || v.graphics.internal_scale > 4) v.graphics.internal_scale = 1;
    if (v.graphics.target_hz < 0 || v.graphics.target_hz > 1000) v.graphics.target_hz = 0;
    v.graphics.sharpen = std::clamp(finite_or(v.graphics.sharpen, 0.0f), 0.0f, 1.0f);
    v.speed.fast = std::clamp(finite_or(v.speed.fast, Values{}.speed.fast), 1.0f, 16.0f);
    v.speed.slow = std::clamp(finite_or(v.speed.slow, Values{}.speed.slow), 0.05f, 1.0f);
    if (!std::isfinite(v.play.seconds) || v.play.seconds < 0) v.play.seconds = 0;
    v.capture.video_crf = std::clamp(v.capture.video_crf, 0, 51);
    v.memory_card.copies = std::clamp(v.memory_card.copies, 0, 100);
    if (v.capture.ffmpeg.empty()) v.capture.ffmpeg = Values{}.capture.ffmpeg;
    if (!is_glyph_family(v.input.glyphs)) v.input.glyphs = Values{}.input.glyphs;
    return v;
}

Store::Store(std::string data_dir) : dir_(std::move(data_dir)) {
    const char* mode = std::getenv("RECOMPLAUNCHER_MODE");
    force_fullscreen_ = mode && std::strcmp(mode, "bigpicture") == 0;
    load(values_);
}

std::string Store::settings_path() const { return dir_.empty() ? std::string() : dir_ + "/settings.toml"; }
std::string Store::input_path() const { return dir_.empty() ? std::string() : dir_ + "/input.toml"; }

bool Store::load(Values& out) const {
    Values v;
    if (dir_.empty()) {
        out = v;
        return true;
    }
    std::string text;
    if (read_text_file(settings_path(), text)) {
        const TomlDoc doc(text);
        read_key(doc, "settings.toml", "video", "fullscreen", [](auto& d, auto& t, auto k) { return d.get_bool(t, k); }, v.video.fullscreen);
        read_key(doc, "settings.toml", "video", "vsync", [](auto& d, auto& t, auto k) { return d.get_bool(t, k); }, v.video.vsync);
        if (doc.raw("video", "aspect")) {
            if (const auto a = doc.get_string("video", "aspect"); !a || !parse_aspect(*a, v.video.aspect))
                std::fprintf(stderr, "[settings] settings.toml: video/aspect is not fit, stretch, wide16x9, wide21x9, widescreen16x9 or widescreen21x9: using the default\n");
        }
        if (doc.raw("video", "stats")) {
            if (const auto a = doc.get_string("video", "stats"); !a || !parse_stats(*a, v.video.stats))
                std::fprintf(stderr, "[settings] settings.toml: video/stats is not off, fps or detailed: using the default\n");
        }
        if (doc.raw("graphics", "texture_filter")) {
            if (const auto a = doc.get_string("graphics", "texture_filter"); !a || !parse_texture_filter(*a, v.graphics.texture_filter))
                std::fprintf(stderr, "[settings] settings.toml: graphics/texture_filter is not game, linear or nearest: using the default\n");
        }
        if (doc.raw("graphics", "refresh_target")) {
            // "120 Hz" (what the overlay writes), "120": the number a refresh rate starts with; "" or anything else is off.
            const auto r = doc.get_string("graphics", "refresh_target");
            if (!r) std::fprintf(stderr, "[settings] settings.toml: graphics/refresh_target is not a text such as \"120 Hz\": using the default\n");
            else v.graphics.target_hz = int(std::strtol(r->c_str(), nullptr, 10));
        }
        if (doc.raw("graphics", "scaling")) {
            if (const auto a = doc.get_string("graphics", "scaling"); !a || !parse_scaling(*a, v.graphics.scaling))
                std::fprintf(stderr, "[settings] settings.toml: graphics/scaling is not smooth, sharp, sharp_bilinear or bicubic: using the default\n");
        }
        {
            double aniso = v.graphics.anisotropy;
            read_key(doc, "settings.toml", "graphics", "anisotropy", [](auto& d, auto& t, auto k) { return d.get_number(t, k); }, aniso);
            v.graphics.anisotropy = int(aniso);
        }
        if (doc.raw("graphics", "anti_aliasing")) {
            if (const auto a = doc.get_string("graphics", "anti_aliasing"); !a || !parse_anti_aliasing(*a, v.graphics.anti_aliasing))
                std::fprintf(stderr, "[settings] settings.toml: graphics/anti_aliasing is not off or fxaa: using the default\n");
        }
        {
            double scale = v.graphics.internal_scale, sharpen = v.graphics.sharpen;
            read_key(doc, "settings.toml", "graphics", "internal_scale", [](auto& d, auto& t, auto k) { return d.get_number(t, k); }, scale);
            read_key(doc, "settings.toml", "graphics", "sharpen", [](auto& d, auto& t, auto k) { return d.get_number(t, k); }, sharpen);
            v.graphics.internal_scale = int(scale);
            v.graphics.sharpen = float(sharpen);
        }
        read_key(doc, "settings.toml", "graphics", "movie_deinterlace", [](auto& d, auto& t, auto k) { return d.get_bool(t, k); }, v.graphics.movie_deinterlace);
        read_key(doc, "settings.toml", "graphics", "movie_upscale", [](auto& d, auto& t, auto k) { return d.get_bool(t, k); }, v.graphics.movie_upscale);
        read_key(doc, "settings.toml", "graphics", "remove_depth_blur", [](auto& d, auto& t, auto k) { return d.get_bool(t, k); }, v.graphics.remove_depth_blur);
        read_key(doc, "settings.toml", "graphics", "integer_scale", [](auto& d, auto& t, auto k) { return d.get_bool(t, k); }, v.graphics.integer_scale);
        double volume = v.audio.volume;
        read_key(doc, "settings.toml", "audio", "volume", [](auto& d, auto& t, auto k) { return d.get_number(t, k); }, volume);
        v.audio.volume = float(volume);
        read_key(doc, "settings.toml", "audio", "device", [](auto& d, auto& t, auto k) { return d.get_string(t, k); }, v.audio.device);
        const auto num = [](auto& d, auto& t, auto k) { return d.get_number(t, k); };
        const auto str = [](auto& d, auto& t, auto k) { return d.get_string(t, k); };
        const auto flag = [](auto& d, auto& t, auto k) { return d.get_bool(t, k); };
        const auto number_into = [&](const char* table, const char* key, auto& out) {
            double x = double(out);
            read_key(doc, "settings.toml", table, key, num, x);
            out = static_cast<std::remove_reference_t<decltype(out)>>(x);
        };
        number_into("speed", "fast", v.speed.fast);
        number_into("speed", "slow", v.speed.slow);
        read_key(doc, "settings.toml", "speed", "audio", flag, v.speed.audio);
        read_key(doc, "settings.toml", "speed", "fast_key", str, v.speed.fast_key);
        read_key(doc, "settings.toml", "speed", "slow_key", str, v.speed.slow_key);
        read_key(doc, "settings.toml", "overlay", "pad", str, v.overlay.pad);
        read_key(doc, "settings.toml", "speed", "fast_pad", str, v.speed.fast_pad);
        read_key(doc, "settings.toml", "speed", "slow_pad", str, v.speed.slow_pad);
        read_key(doc, "settings.toml", "capture", "screenshot_key", str, v.capture.screenshot_key);
        read_key(doc, "settings.toml", "capture", "video_key", str, v.capture.video_key);
        read_key(doc, "settings.toml", "capture", "screenshot_dir", str, v.capture.screenshot_dir);
        read_key(doc, "settings.toml", "capture", "video_dir", str, v.capture.video_dir);
        read_key(doc, "settings.toml", "capture", "ffmpeg", str, v.capture.ffmpeg);
        number_into("capture", "video_crf", v.capture.video_crf);
        number_into("memory_card", "copies", v.memory_card.copies);
        read_key(doc, "settings.toml", "memory_card", "import_dir", str, v.memory_card.import_dir);
        read_key(doc, "settings.toml", "memory_card", "export_dir", str, v.memory_card.export_dir);
        read_key(doc, "settings.toml", "cheats", "folder", str, v.cheats.folder);
        read_key(doc, "settings.toml", "cheats", "enabled", str, v.cheats.enabled);
        number_into("play", "seconds", v.play.seconds);
    }
    text.clear();
    if (read_text_file(input_path(), text)) {
        const TomlDoc doc(text);
        if (doc.raw("", "glyphs")) {
            if (const auto g = doc.get_string("", "glyphs"); g && is_glyph_family(*g)) v.input.glyphs = *g;
            else std::fprintf(stderr, "[settings] input.toml: glyphs is not GameCube, Xbox, Nintendo or PlayStation: using the default\n");
        }
        double dz = v.input.stick_deadzone;
        read_key(doc, "input.toml", "", "stick_deadzone", [](auto& d, auto& t, auto k) { return d.get_number(t, k); }, dz);
        v.input.stick_deadzone = float(dz);
    }
    out = sanitized(std::move(v));
    return true;
}

Values Store::stored() const {
    std::lock_guard<std::mutex> lock(m_);
    return values_;
}

Values Store::values() const {
    Values v = stored();
    if (force_fullscreen_) v.video.fullscreen = true;
    return v;
}

uint64_t Store::generation() const {
    std::lock_guard<std::mutex> lock(m_);
    return generation_;
}

bool Store::reload() {
    Values v;
    load(v);
    std::lock_guard<std::mutex> lock(m_);
    if (v == values_) return false;
    values_ = v;
    ++generation_;
    return true;
}

}  // namespace gcrecomp::settings
