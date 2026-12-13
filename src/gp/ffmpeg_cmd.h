// SPDX-License-Identifier: MIT
//
// The command line that records the game: raw RGB frames on ffmpeg's standard input, H.264 in an MP4 out. Pure strings,
// so the quoting is tested (tests/ffmpeg_cmd_test.cpp); the player's ffmpeg is a setting, and its path may hold anything.
#pragma once

#include <string>

namespace gcrecomp::gp::features {

#ifdef _WIN32
constexpr bool kWindowsShell = true;
#else
constexpr bool kWindowsShell = false;
#endif

// `s` as one argument for the system's shell (`popen` / `_popen`): single quotes on POSIX, double quotes on Windows.
std::string quote(const std::string& s, bool windows = kWindowsShell);

// The video encoder to use out of `ffmpeg -encoders`: libx264, else libopenh264 (distributions that cannot ship x264 have it),
// else mpeg4 (always there); "" when the listing has none of them.
std::string choose_encoder(const std::string& encoders_listing);

// `ffmpeg` is a program name or a path, `encoder` one of choose_encoder's, `crf` the quality setting (0 best .. 51), which each
// encoder takes in its own terms (x264's crf, a bitrate for OpenH264, a quantizer for mpeg4). The frames are timed by the clock
// they arrive on and written at a constant 60 per second; the picture is made even-sized and yuv420p, which every player reads.
std::string ffmpeg_command(const std::string& ffmpeg, int width, int height, int crf, const std::string& output, const std::string& encoder = "libx264",
                           bool windows = kWindowsShell);

}  // namespace gcrecomp::gp::features
