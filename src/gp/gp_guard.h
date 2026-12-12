// SPDX-License-Identifier: MIT
//
// The store guard of the GP pipeline (docs/GP_THREADING.md, "GXDrawDone"): which pages of guest RAM the GL thread still has to read
// (the textures of the draws it has not made yet) or to write (the destination of an EFB copy it has not written yet).
//
// On the console GXDrawDone means the GPU has read everything it was given and written every copy; the game rewrites its textures
// (the font's glyph atlas) and its copy targets right after it. The guest does not wait for the GL thread at GXDrawDone any more
// (that wait was a large part of every frame): it only waits when it is about to store into such a page. Registration is made by the
// parse thread when it meets a draw's textures or an EFB copy to a texture, released by the GL thread when it is done with them
// (a record queued behind the draws at GXDrawDone for the textures, the copy's write for the destinations), and mirrored in
// Memory::sguard_pages so that a store tests one bit.
#pragma once

#include <cstdint>

namespace gcrecomp::gp::sguard {

// Starts (a two-stage pipeline in the default GXDrawDone mode) or stops the guard.
void enable(bool on);
bool enabled();

// Parse thread: the textures the draws from now on sample (a physical address and a size in bytes). Once per batch for the same one.
void add_texture(uint32_t addr, uint32_t bytes);
// Parse thread: an EFB copy to a texture that will write [addr, addr+bytes).
void add_copy(uint32_t addr, uint32_t bytes);
// Parse thread, at GXDrawDone: closes the batch of textures registered so far; returns its number. The next draw registers its textures again.
uint64_t seal_batch();

// GL thread: the draws up to the sealed batch `id` have been made (their textures read).
void release_batch(uint64_t id);
// GL thread: the copy's bytes are in guest memory.
void release_copy(uint32_t addr, uint32_t bytes);

// Guest thread, from Memory::store_guard_hook: [off, off+len) is about to be stored to. Lets the GL thread finish everything it was
// given, writes the copies that overlap, and drops the registrations that can no longer matter.
void store_hook(uint32_t off, uint32_t len);

// How many times a store waited for the GL thread (the bench line's sguard=).
uint64_t hits();

}  // namespace gcrecomp::gp::sguard
