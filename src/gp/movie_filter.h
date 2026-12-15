// SPDX-License-Identifier: MIT
// Filters for the pictures of a game's movies, on the RGBA8 texels the renderer is about to upload (docs/FEATURES.md, "Movies").
//
// A movie is decoded by the game's own code into one RGBA8 texture that is drawn as a single quad; the renderer never sees the video, only that texture, so
// the filters work on one picture at a time and keep nothing between pictures.
#pragma once

#include <cstdint>
#include <vector>

namespace gcrecomp::gp::movie {

// A texture the renderer treats as a movie picture: RGBA8, at least 640 x 200 texels (a full-screen picture; no other texture of the games is that big
// in that format), one mip level, not palettised.
bool is_movie_texture(uint32_t fmt, uint32_t width, uint32_t height, uint32_t levels, bool indexed);

// Removes the combing of an interlaced source, in place. The two fields of an interlaced frame are 1/60 s apart (or, in the opening of Tales of Symphonia,
// differ in brightness block by block), so a moving edge shows as a zigzag: every other line is shifted or darker. Each pixel is tested against the lines
// above and below it: where it sticks out of both on the same side by more than a threshold (a zigzag, which a real picture seldom makes, and its
// neighbours to the left and right), the line becomes the 1-2-1 blend of itself and those two, so both fields count; everywhere else, so on all the still
// parts, the pixels are left as they are.
void deinterlace(std::vector<uint8_t>& rgba, uint32_t width, uint32_t height);

// The picture at twice the size (Catmull-Rom, which keeps the edges sharper than the renderer's bilinear sampling would). `out` is 2 * width by 2 * height.
void upscale2x(const std::vector<uint8_t>& rgba, uint32_t width, uint32_t height, std::vector<uint8_t>& out);

}  // namespace gcrecomp::gp::movie
