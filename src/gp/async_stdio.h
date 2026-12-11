// SPDX-License-Identifier: MIT
//
// stdout and stderr through a pipe drained by a thread of their own (Windows).
//
// A write of the guest's thread to stderr, redirected to a file or a pipe by the launcher, could take 150-290 ms there (a play session's sampler
// found the guest's main thread in WriteFile, or waiting for the CRT's lock behind another thread's write, in 166 of 195 samples of the
// slow frames): every log line printed while the game runs was a possible hitch. After install() the CRT's descriptors 1 and 2 are pipe
// ends whose buffer holds 4 MiB; the thread copies them to the original handles. GCRECOMP_SYNC_STDIO=1 keeps the direct writes.
#pragma once

namespace gcrecomp::gp::async_stdio {

// Once, before the game logs much. Does nothing when a stream is a console, is closed, or off Windows.
void install();
// Waits (up to two seconds) for what was written to reach the original handles; before leaving the process with _Exit.
void drain();

}  // namespace gcrecomp::gp::async_stdio
