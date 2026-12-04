# The GP render thread

The guest's stores to the write-gather pipe (0xCC008000) used to be parsed, decoded, lit, batched and drawn by the thread that
made them, inside the store. In a heavy scene that is most of a frame (a battle: 12 000 draws, 108 000 vertices; a cutscene
20 000 draws) on top of the game's own code, all on one core. Now the stores only go into a ring buffer, and a second thread,
**gp-render**, takes the bytes out in order and does everything else: the command parser, the register state, vertex decode and
lighting, texture decoding and upload, batching, every GL call, the EFB copies, the presentation of the frame and the overlay.
`GCRECOMP_GP_THREADS=0` runs the old path (all of it inside the store, on the guest thread) for A/B comparisons and bisecting;
`GCRECOMP_GP_RING_MB=N` sizes the ring (default 8 MB, about three heavy frames of commands).

```
guest thread(s) --wgp_write--> ring buffer (SPSC, bytes) --> gp-render: parser -> decode -> batch -> GL -> swap
        ^                                                          |
        +---- run_sync()/guard hook: wait for the render thread ---+
```

This is the model of Dolphin's dual-core mode, and of the console itself: the command processor reads the FIFO asynchronously
behind the CPU, and a program that is correct on the console synchronises with the GPU wherever it needs the result.

## What stays ordered, and how

The render thread executes the stream strictly in the order the guest wrote it, so everything that is *a function of the stream*
needs nothing else: BP/XF/CP register state (each draw runs with the state of its place in the stream), display lists called from
the stream, TLUT loads, the token written by BP 0x47/0x48, EFB copies, the XFB copy that presents a frame. The state lives in
`g_state` and is touched only by the render thread (and by `gp::reset()` after `sync_pipeline()`).

What the guest can observe of the GP, and what it does there:

| Observed by the guest | How |
| --- | --- |
| `GXDrawDone` (HLE: "the GPU has finished") | `run_sync()`: runs `flush_copies()` on the render thread after every byte written so far, and waits. EFB copies kept on the GPU are in guest memory when it returns, as before. |
| The draw-sync token (PE register 0xCC00100E, `GXReadDrawSync`) | written by the render thread when it reaches BP 0x47/0x48, as one 16-bit store; a guest that polls it simply sees it later. Reads of bytes of an EFB copy that is still on the GPU: the read guard (below). |
| Bytes of an EFB-to-memory copy | The guard (`Memory::read_guard_hook`) is hit by the guest thread: the hook runs `flush_overlapping()` on the render thread through `run_sync()` and waits, so the copy is written first. A read *before the render thread has even reached the copy command* is not caught: on the console that read is a race with the GPU too, and a correct game waits for a token or draw-done first. |
| FIFO pointers, status registers | Not modelled before, not now: the stream is consumed as it is written; the write pointer is only kept while the game records a display list (the guest-side path of `wgp_write`, which does not go through the render thread). |
| Presentation / retrace | The VI retrace clock is wall time and does not depend on the GP. The swap (with the player's vsync) now blocks the render thread, not the guest; the ring is the back-pressure. |

### Guest memory the render thread reads later than the guest wrote it

The parser reads indexed vertex arrays, display lists, textures, palettes, TLUT sources and indexed XF/matrix arrays from guest
RAM **when it reaches the command, not when the guest wrote it**. The guest may have changed those bytes in between. This is
not snapshotted: it would mean copying whatever a draw may reference (unknown extent) at every store. It is ordered by the same
rule the console has: the GPU runs behind the CPU by up to a FIFO (here: the ring, 8 MB, about 3 frames of commands, and the guest
is held when it is full), and a game that rewrites data the GPU may still read must synchronise first (`GXDrawDone`, a token, a
double buffer). The commands that carry matrices, colours and lights *inside* the stream are exact. The risk is a game that
relies on the old synchronous HLE (data rewritten right after the draw that used it, no sync) for streamed vertex arrays or
textures: that would draw the new bytes. `GCRECOMP_GP_THREADS=0` is the check for that kind of picture difference. Page write
stamps (which tell the texture cache a texture changed) and the write clock are relaxed atomics; a texture the guest wrote
exactly while the render thread was decoding it is re-validated by the cache's own 120-frame hash check at the latest.

The render thread reads guest memory with `Memory::gp_ptr()`: the same translation as `read_ptr()`, but not counted as a guest
memory operation (that counter drives the guest thread's interrupt poll, which must run on a guest thread) and still honouring
the read guard.

## The GL context, the window, the overlay

* The context is created by `gp::init` on the caller's thread (so is the window, `SDL_PumpEvents` stays there), released, and made
  current on gp-render for its whole life. `stop_pipeline()` drains, joins and makes it current on the caller again for
  `renderer::shutdown()`. Only gp-render calls GL.
* Window events, the input state and the settings are handled by `pump_events()` on the guest thread at every retrace, as before.
  The overlay (Dear ImGui) is fed events there and drawn on the render thread: both under one mutex. Settings that need the GL
  context (the swap interval) are stored as an atomic and applied by gp-render before the next swap or when it is idle
  (`idle_tick`); fullscreen, aspect, stick dead zone and the audio sink are applied on the guest thread. The input module has its
  own mutex (events and frame update were already two threads' business).
* Screenshots and signatures a script asks for are taken by gp-render at presentation (`write_screenshot`), as the next frame it
  presents; the diagnostic bundle (F10) is armed by an atomic and recorded on gp-render. `GCRECOMP_BENCH` counters are written
  by whoever owns them; the bench thread reads them as before, plus `pipe_full_ms` (the guest waited for room in the ring),
  `pipe_sync_ms` and `pipe_syncs` (waits in `run_sync`) and `pipe_mb` (stream MB/s).
* `GP_RECORD`: the snapshot of guest RAM is taken when gp-render reaches the frame, by which time the guest has run on. Record
  with `GCRECOMP_GP_THREADS=0` when the snapshot must be exact (the replay shows the same costs either way).

## Back-pressure, shutdown, determinism

* The ring is a single-producer single-consumer byte queue (guest threads run one at a time: the scheduler's hand-over orders
  their writes). The producer is held back by a full ring (20 us sleeps), so memory is bounded and the guest cannot run more
  than the ring ahead. A write larger than half the ring is split.
* The consumer waits a few microseconds for more than a handful of bytes (so it parses in batches, not store by store), then
  sleeps in 50 us steps when idle (and calls `idle_tick` every 4 ms).
* `shutdown()` runs a final `run_sync`, joins, and only then destroys the context.
* Same stream in, same pictures out: the parser has no clock and no thread-dependent branch; the replay checks it (vertex hash
  and every frame, threaded against synchronous), see below.

## Tests

* `gp_pipeline_test`: ordering of bytes and requests across ring sizes (64 KB, 1 MB), writes larger than the ring, a slow
  consumer, producers on different threads taking turns, start/stop.
* `gp_vertex_golden_test`: the same random scenes in five modes (synchronous, chunked into 1-11 byte stores, render thread with a
  1 MB ring, chunked, 64 KB ring) must give one checksum.
* `gp_replay --hash` and `GP_SHOT_EVERY`: vertex hash and PPM frames of recorded scenes, `GCRECOMP_GP_THREADS=0` against the
  default, byte for byte (`tools/frames-compare.sh`).
* ThreadSanitizer (`-fsanitize=thread`) on the unit tests and on the replay; see docs/BENCHMARK.md for the commands.
