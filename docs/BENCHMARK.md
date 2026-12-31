# Benchmarking and profiling a recompiled game

How fast does the game run, is it throttled by the retrace clock or flat out, and where does the host spend its time.
Nothing here is specific to a game; the segments and scripts shipped are those of Tales of Symphonia.

## The reporter: `GCRECOMP_BENCH`

`GCRECOMP_BENCH=1` (or the interval in seconds) makes `gp::init` start a thread that prints one line per interval on
stderr (`src/gp/bench.cpp`, `include/gcrecomp/bench.h`). It costs nothing when the variable is unset.

```
[bench] t=95.0 fps=12.40 retrace=59.91 vi_hz=59.94 presented=1180 retraces=5693 dispatch=0.01M/s memops=21.2M/s draws=128000 verts=...
        cpu=111% idle=12% threads=tos_boot:89%,tos_boot:gdrv0:6%,tos_boot:gl0:20%
```

| Field | Meaning |
| --- | --- |
| `fps` | frames presented per second of wall time: EFB copies to the XFB, the pictures the game finished. A game that renders at 30 shows 30. |
| `retrace` | VI retraces per second the clock took. It equals `vi_hz` while the clock is kept (the model is wall clock, see `gcrecomp/vi.h`): it does not drop when the game is slow, the game loses retraces instead. |
| `vi_hz` | the field rate of the video mode the game programmed (`VI_DISP_CONFIG` format): 59.94 for NTSC and EURGB60, 50 for PAL. |
| `dispatch`, `memops` | function-table dispatches (indirect calls, `FuncTable::call`) and guest memory accesses (`Memory::translate`, the unit of the 256K-op interrupt poll) per second: a rough measure of guest work. |
| `draws`, `verts` | draw calls and vertices submitted in the interval. |
| `texdec`, `texdec_indexed`, `textexels` | textures decoded and uploaded to the GPU in the interval, of which palette formats (C4, C8, C14X2), and the texels decoded. A texture is decoded again when its guest bytes change (the game rewrote it, an EFB copy landed in it) or, for a palette format, when its palette (TLUT) holds other contents. `GP_TRACE_TEX=1` says which texture and why (docs/DEBUGGING.md). |
| `texhash`, `texhash_bytes` | uses of a texture that read its guest bytes again to see whether they changed (the page write stamps skip this while nothing stored to the texture's pages), and the bytes read. |
| `efbmem`, `efbmem_px` | EFB-to-memory copies (read back from the GPU and encoded) and the pixels they read. |
| `parse_ms`, `draw_ms`, `readback_ms`, `swap_ms` | wall milliseconds per second spent in `Parser::draw` (vertex decode, transform, lighting, **including** the renderer call), in `renderer::draw` alone (state, vertex upload, GL calls), in the `glReadPixels` of EFB-to-memory copies (the wait for the GPU) and in the blit and buffer swap of a presented frame. Measured with two clock reads per call only while `GCRECOMP_BENCH` is set (about 5% overhead at 500 000 draws a second). `parse_ms - draw_ms` is the decode. |
| `efbgpu`, `efbgpu_hits`, `efbflush`, `efbguard` | EFB copies kept on the GPU, texture uses served by such a copy (no decode), copies whose bytes were written to guest memory, and CPU reads that caught a copy not yet written (see "EFB copies on the GPU"). |
| `gldraws`, `batches`, `batched`, `direct`, `replayed`, `earlyprog` | GL draw calls a second (a batch is one, two with the depth replay), batches drawn, draws collected into batches, draws made at once (lines, points, `GP_DRAW_MERGE=0`), draws drawn a second time depth-only (no early fragment tests), draws that got the early-Z depth write from the early-fragment-test program. At 60 fps in the boss fight: `batched` 535 000 for `batches` 5 300, `replayed` 0. A build without #58 prints none of these. |
| `flush_state`, `flush_tex`, `flush_prog`, `flush_size`, `flush_overlap`, `flush_direct`, `flush_other` | Why batches ended: the register state changed, a texture binding/contents/sampler changed, the program changed, the batch was full, pixels overlapped (replay fallback only), a direct draw came, other (an EFB copy). Many batches for few draws: look at the dominant reason. |
| `ez_late`, `ez_notest`, `ez_nowrite`, `ez_noreject` | Draws that need no early-Z depth write, by the first reason: Z compare after texturing (`ez_late`), no depth test, no depth write, an alpha test that rejects nothing. The others of `draws` need it (`earlyprog` or `replayed`). |
| `apply_ms`, `add_ms`, `flush_ms` | Wall milliseconds a second in `apply_state` (register translation and texture validation), in collecting draws into batches, and in drawing batches (upload, `glDrawElements`); parts of `draw_ms`. |
| `blended`, `tevstages`, `clock` | draws a second with alpha blending on (translucent effects, fades, full-screen layers: fill-rate cost on the GPU, not on the CPU), the TEV stages of all draws summed (divide by `draws`: the fragment shader's length), and the wall clock of the line in UTC `HH:MM:SS`, the same clock that names the F10 bundles (`diag-N-YYYYMMDD-HHMMSS`). |
| `cpu` | CPU time of the whole process over wall time (100% = one core). `threads` lists the threads above 1%: the guest/main thread, the GL driver threads (`gdrv`, `gl`), audio. |
| `idle` | share of wall time every guest thread was blocked waiting for the retrace or an alarm (`sched::idle_ns`). High: the VI clock throttles the game, the host has CPU to spare. About 0 with `fps` below 60: flat out, the host is the limit. |

## `tools/benchmark.py`

```
tools/benchmark.py --bin build/tos_boot --dol extracted/disc1/sys/main.dol --files extracted/disc1/files \
    --script tools/input-scripts/tos-new-game.txt --seconds 215 --out /var/tmp/bench \
    --perf field:30 --label before --json before.json
```

It runs the harness with the script at the lowest CPU and IO priority (`nice -n 19`, `ionice -c3`), the null audio sink
and a fresh card image, cuts the `[bench]` lines into segments at the disc files the game opens
(`--segment NAME=SUBSTRING`; the defaults suit `tos-new-game.txt`: `title`, `newgame`, `movie` = the 64 s movie before
the opening, `field` = the opening cutscene in the classroom; `tos-intro-movie.txt` with
`--segment movie=mov/op.h4m` measures the intro movie) and prints a row per segment: mean / minimum / median fps over the
segment (the first and last second dropped), retraces, idle, CPU, dispatches, memory ops and draws per second, and the
time at which each marker was reached (wall seconds from the start: "time to classroom" is the `field` marker, the
opening of `map/isa_t02`; the dialogue of the classroom follows). The end prints the harness's `[gp]` statistics line: frames,
commands, draws, vertices and 0 unknown commands must match between two builds that differ only in speed.

`--perf NAME[:SECONDS]` runs `perf record -F 249 -p PID` on the process for SECONDS (default 20) from 4 s into the
segment and reports the profile grouped into what the code is (recompiled guest code, memory accessors, function
dispatch, scheduler, GP parser, GL renderer, texture decode/cache, EFB copy, audio, GL driver, SDL, libc), then the top
symbols. `perf` needs `kernel.perf_event_paranoid <= 2` for your own process; the generated code has no frame
pointers, so the profile is flat (self time), which is what is needed here. Without `perf`, `tools/guest-stacks.sh PID`
takes gdb backtraces (poor man's sampling: run it N times and count the innermost frames).

The output directory holds a memory card image: it is deleted unless `--keep`.

## A battle

`tools/input-scripts/tos-battle.txt` loads a save (the memorial circle in Iselia, right after the two opening fights), walks out
of the village onto the field map, walks in a square until the game loads a battle (a random encounter or a touched enemy symbol)
and fights with A until the victory. It needs the memory card image with that save (`--card-in`; the harness works on a copy) and
about 150 s. Its `shot` commands double as markers for the segments, and as screenshots to check that the run really got where it
should (`battle-hud` shows the HP bars of Lloyd, Colette and Genis):

```
tools/benchmark.py --bin build/tos_boot --dol extracted/disc1/sys/main.dol --files extracted/disc1/files \
    --script tools/input-scripts/tos-battle.txt --card-in CARD.raw --seconds 175 --out /var/tmp/bench-battle --keep \
    --segment load=map/isa_i06 --segment village='cmd:shot village' --segment field='cmd:shot field-start' \
    --segment battle='cmd:shot battle-start' --segment after='cmd:shot battle-end' --perf battle:15
```

`--segment NAME=cmd:TEXT` starts a segment when the script runs a command containing TEXT (the `[script] frame N: COMMAND` lines of
the log), `--segment NAME=SUBSTRING` when the game opens a disc file (as before). `--keep` leaves the screenshots (PPM) in the output
directory; look at them (`battle-start` is the transition effect, `battle-hud` the fight). The battle is not the same every time:
which enemies and how many depends on where the party walks and on the game's random numbers, so the draws per second of the
battle segment differ from run to run (200 000 to 500 000 seen); compare the rates per draw or per frame, and repeat a
measurement. The world map (field) is locked to 30 fps by the game.

## Comparing two builds

Run the same script on both, same machine, nothing else running, and compare `fps`, `idle` and the `[gp]` line (the
statistics are counts of what the game submitted: they differ only by timing noise, a few frames at the end). For
pictures use `shot NAME` commands in the script and `tools/frame_compare.py` (docs/DEBUGGING.md). Build flags of the
generated code are chosen by the game project (`tos-recomp/CMakeLists.txt`).

## Build flags of the recompiled code (measured)

Intro movie (guest-code bound: 60 fps either way, the number is the CPU needed for it), 16-core desktop, `-j4`, no ccache:

| generated code | compile | movie CPU |
| --- | --- | --- |
| `-O0` | 19 s | 53% |
| `-O1` (tos-recomp's setting) | 39 s | 30% |
| `-O2` | 60 s | 31% |
| `-O3` | 62 s | 30% |
| `-O1`, inline memory fast path (plain `inline`) | 49 s | 28% |
| `-O2`, inline memory fast path | 75 s | 24% |
| `-O1`, `-DGCRECOMP_FORCE_INLINE_MEMORY` | 120 s | 21% |

`-O1` is the right default: `-O2`/`-O3` buy nothing while every memory access is a call, and `-O0` costs 1.8 times the CPU.
`-DGCRECOMP_FORCE_INLINE_MEMORY` (a compile definition for the generated code) inlines the accessors at the ~270 000 access
sites of the game; it pays only for guest-heavy scenes (the classroom is bound by the GP, not by guest code), at 2.4 times the
compile time and twice the binary. `-fno-plt` / `-fno-semantic-interposition` do nothing here: the recompiled functions call each
other directly inside one executable.

Wii, decoding the opening movie of Tales of Symphonia: Dawn of the New World (`gdb` samples of the stack): a read of MEM2 went through the
out-of-line range test whenever a read guard was set (the page bitmap stopped at 128 MB of the host span, MEM2 starts at 256 MB), and
every access of the locked cache (the SDK's picture decoder works in it) took the general slow path. Both are fixed (`Memory::guard_page`,
`Memory::in_locked_cache`): the guest thread's idle share over the movie went from 52-64 % to 66-72 % on Linux. Inlining every accessor
(`GCRECOMP_FORCE_INLINE_MEMORY`) gave nothing on that game (binary 87 MB against 25 MB).

## Results of the speed work (Tales of Symphonia, PAL French; 16-core desktop with an AMD GPU, nice 19)

`tools/benchmark.py ... tos-new-game.txt` (the opening is wall-clock driven: the game logic runs per retrace, so "fps" is the
rate at which the game finishes frames; 60 is full speed). The host was shared with a desktop session (load average 2 to 8),
so single seconds are noisy; means over the segment.

| change (PR) | title | new-game screens | 64 s movie | classroom (field) | classroom CPU |
| --- | --- | --- | --- | --- | --- |
| baseline (generated code -O1) | 34 | 58.7 (min 16) | 60 | **12.8** (min 8) | 111% |
| renderer: GL state/uniform/binding caches, texture validation by page write stamps (#41) | 59.9 | 59.3 | 59.9 | **30** (60 in quiet seconds) | 74% |
| vertex ring buffer, parser waits for the bytes it needs, faster EFB encode (#42) | 60 | 59.5 | 59.9 | **52.5** (min 31) | 74% |
| inline memory fast path (#43) | 60 | 59.7 | 59.9 | **59.7** (min 57) | 71% |
| lighting, no per-command getenv (#44) | 59.9 | 60 | 57.5 to 59.9 | 57.7 to 59.4 (min 44 to 48) | 74% |

Time to the opening classroom with player control (`tos-new-game.txt` + `tos-classroom.txt`, wall clock from the start of the
run): about 265 s (control at retrace frame 15 650). `GAMEPLAY_FINDINGS.md` recorded about 600 s for the cutscene alone after the
190 s of `tos-new-game.txt` (not re-measured here): the cutscene is paced by game frames, which now complete at 60 per second. The picture of the classroom with control looks as it
should and `[gp]` reports 0 unknown commands.

What was wrong: the classroom submits ~10 000 draws per frame. The renderer hashed the whole guest texture of every map on
every draw (55% of the time), looked uniforms up by name and re-sent unchanged state, allocated a GL buffer per draw, and the
parser decoded the vertex layout again after every 4-byte store of a vertex command. Recompiled guest code is 5% of the
classroom; the intro movie (guest-code bound) needs 21 to 28% of a core.

What remains (classroom profile, main thread at ~75% of a core): vertex decode, transform and lighting in `Parser::draw` and
`light_vertex` (~35%), `apply_state` and the GL driver's command thread (~10%), the EFB copy read-back and encode (~4%, plus
the GPU stall of `glReadPixels`), `Memory` accessors called from the recompiled code (~11% at -O1; in the movie 27% become 1.5% with
`GCRECOMP_FORCE_INLINE_MEMORY`), `memmove` of the parser's input buffer and of expanded quads (~4%). Not done: keeping EFB
copies on the GPU when the CPU never reads them back (needs the format quantisation emulated in a shader), a 144-byte vertex
with eight texture coordinate sets (a leaner vertex format would cut the upload), indexed quads instead of expanding them, the
recompiler polling at loop back-edges instead of counting every memory operation.

## Battles (Tales of Symphonia, the first fights after Iselia; `tools/input-scripts/tos-battle.txt`)

The owner's session showed 15 to 37 fps in battle seconds (200 000 to 340 000 draws a second) against 59.9 in the field of the village. The
battle benchmark (above) reproduces it: before this change the battle segment ran at 43 to 45 fps (minimum 29 to 30) with the main
thread at 65 to 68% of a core, while the seconds after the battle (results screens) already ran at 59.9.

What a battle submits and what was expensive (`GCRECOMP_BENCH` counters, `GP_TRACE_TEX=1`, `perf`):

* 4 000 to 6 000 draws a frame in the classroom style, but the profile of the battle seconds was not the draws: **46% of the main
  thread was palette texture decoding** (`tlut_entry_to_rgba` 31%, `gx::decode_texture` 9%, `decode_indexed` 6%). The counters said
  330 to 400 texture decodes and 85 to 100 million texels decoded a second, almost all C4 (`texdec_indexed`).
* The trace named two 512x512 C4 textures decoded 5 to 6 times a frame each, always `palette changed`: the battle samples the same
  texture with a different TLUT for each use (tinted effects), and a texture is decoded again whenever its palette holds other
  contents (the GL texture is keyed by the texture's address and size). Texture data that really changed (`data changed`) was a
  640x448 C4 image rewritten a few times a second (an EFB copy) and 24x24 C8 pieces.
* Page-stamp validation (#41) is not the problem here: `texhash` (guest bytes read again to validate) was 2 to 3 MB a second in
  battle against 30 MB in the village, and EFB-to-memory copies were 37 to 57 a second (about 10 million pixels read back a
  second), with 4% of the profile.

Fix: `decode_indexed` converts the palette once and walks the tiles once (a table read per texel instead of an integer-divide
conversion per texel after two intermediate passes; same bytes, unit test against the previous implementation on random data).
It does not avoid the repeated decodes (each use with another palette still decodes 262 144 texels), it makes each of them
about a dozen times cheaper.

Measured on the 16-core desktop (AMD GPU, nice 19, 140 s runs, the battle is random: two runs of each build, battle segment only,
mean / minimum fps over the seconds of the segment; `[gp]` reports 0 unknown commands on all of them):

| build | battle fps (run 1) | battle fps (run 2) | main thread | seconds after the battle (results screens) |
| --- | --- | --- | --- | --- |
| before | 43.2 (min 29) | 44.9 (min 30) | 67 to 68% | 59.9, 65% |
| palette table decode | **59.8 (min 58)** | **59.8 (min 58)** | 57 to 59% | 59.9, 44 to 46% |

(The draws a second differ between the builds because the faster one finishes more frames a second: 350 000 before, 500 000 after,
about 8 000 draws a frame in these battles.) Pictures: the screenshots of the village, the village exit and the field are
identical to those of the build before (`tools/frame_compare.py`, RMSE 0.00 to 0.25 for a field animation), the battle HUD
screenshots show the same scene.

Profile of a battle second after the change (main thread): `Parser::parse_one` with the inlined vertex decode 20%, `memmove`
10% (parser buffers, expanded quads), `light_vertex` and its helpers 13%, GL driver 8%, `apply_state` 4%, `decode_indexed` 4%,
`encode_efb_copy` 2%. The host has about 40% of a core to spare in a battle; the next costs, if a heavier battle needs them, are
the vertex decode and lighting, the quad expansion and the per-use palette decodes (an index texture with the palette applied on
the GPU would remove those, at the price of reproducing the console's filtering of palette textures in a shader).

## The first temple boss (Vidarr; `tools/input-scripts/tos-vidarr.txt`)

The owner's session showed two stretches at exactly 30.0 fps (about 10 s of arrival, three runs of 10 to 16 s in the fight). What they are:

* **"Arrival" (t=322 to 332 of his log) is the world map**: `FR_m_top2field.rel` is loaded and the game itself runs the map at 30 (the host is 54% idle
  there, 12 ms of main thread per frame). It is not a slowdown of ours.
* **The fight is.** `tos-vidarr.txt` loads the third save of his card (world map next to the Temple de Martel, play time 0:13), walks into the temple,
  through the Renegades cutscene and the soldier battle (`BTLenemy`, bgm_b000) to the boss battle (`BTLKratos.cab`, bgm_b006, ~100 s into the run;
  screenshots `e1`..`e3` cutscene, `b1`/`b2` soldiers, the boss is on screen in `frame_*` shots) and A-mashes to its end. The 30 fps stretches
  appear there at the spell effects ("Boule de feu", "Rayonnement") with the same numbers as in his log (267 000 draws and 2.33 M vertices a second
  at 30 fps, 8 900 draws a frame). The script is timing-fragile at the menus (the same input sometimes loads another save): check `load-confirm`
  ('3/4', 0:13) and `w1` ('Temple de Martel: Entrer') in the screenshots.

The game decides to run at 30 by itself when frames take too long: with `GP_SKIP_DRAW=1` (the draws are parsed and decoded but not given to GL) the
same fight stays at 59 fps from start to end, with 280 000 to 600 000 draws a second. So the host cost per frame decides, and the game's
drop lasts until the scene changes (the stretches end at effect boundaries; [INFERENCE] that the game keeps 30 while its frame time stays over the budget).

Per frame in the 30 fps stretches (16-core desktop, `tools/benchmark.py ... --segment boss=BTLKratos`; the GL device of a headless run is the
Ryzen's Radeon 610M, not the 7800 XT of the owner's window, `DRI_PRIME` does not select the other one under `SDL_VIDEO_DRIVER=offscreen`):

| | draws a frame | `Parser::draw` incl. renderer | of which `renderer::draw` | EFB read-back wait |
| --- | --- | --- | --- | --- |
| 30 fps stretches | 9 500 | 10.3 ms | 5.6 ms | 6 ms (iGPU: the GPU finishes the frame's draws here) |
| heavy 60 fps frames | 8 100 | 7.0 ms | 3.2 ms | 0.5 ms |

Profile of the boss fight (perf, main process): vertex decode with the parser 40%, GL driver and its thread ~15%, `memmove` 6 to 12%,
guest code 3 to 4%, memory accessors 8%. A frame costs ~10 ms of parse and GL calls before the guest and the read-back wait are counted, so the
16.7 ms budget is exceeded when the GPU is slow to finish the frame (the read-back is a full GPU sync once or twice a frame).

Changes of this branch (picture-identical: screenshots of the cutscene frames compare at RMSE 0.00, soldier battle frames at 0.15; `[gp]` 0 unknown;
ctest passes) and what they bought, boss segment of the script, mean fps / minimum, two runs are within 1 fps of each other:

| build | boss fps (mean / min) | 30 fps stretch: parse ms/frame | heavy 60 fps frames: parse ms/frame |
| --- | --- | --- | --- |
| before | 42.5 / 29 | 10.3 | 7.0 |
| quads written straight into the vertex buffer, no unlit-channel lighting or normal transform (the loop's `lit` array shadowed the flag, so the normal was always transformed), exact reciprocal-power-of-two scaling, layout cache, array bases resolved once per draw, texgen decode hoisted | 43.0 / 29 | 10.3 | 7.2 |

So these micro-optimisations are correct but **do not move the fps**: the boss frames light all their vertices and are dominated by what the
list above names. What the next change must do (measured leads, not done): (1) fewer GL calls per draw (a persistent mapped vertex ring instead of
map/unmap per draw, skipping `apply_state` when no BP/viewport register changed since the previous draw, merging consecutive triangle/quad draws whose
state is identical into one `glDrawArrays`: the vertices are transformed on the CPU, so a matrix load between two draws does not matter);
(2) a vertex with only the texture coordinate sets in use (the 144-byte vertex is memmove traffic); (3) the SIMD or table-driven lighting;
(4) moving the EFB read-back off the critical path where the CPU never reads the copy. A GP stream record/replay (headless, no CPU) would
allow profiling these offline; not built yet.

### Skipping the register translation of an unchanged state

`apply_state` rebuilt the 16 TEV stage words, blend, fog, viewport and scissor state for every draw. `State::gen` now counts the writes that can change that
state (a BP register whose value changes, a TLUT load, an XF load that touches the viewport words) and the renderer translates only when it moved since the last
draw (textures are still validated per draw; an EFB copy or the early-Z replay forces a new translation). `GP_APPLY_ALWAYS=1` restores the old behaviour for comparing.

`tos-vidarr.txt`, same machine (iGPU, see above), one run each: soldier battle main-thread CPU 67% -> 59 to 62% at 59.8 fps; boss fight 43.0 -> 44.3 fps (mean), per
frame in the 30 fps stretches `renderer::draw` 5.6 -> 6.0 ms (unchanged, noise) and in heavy 60 fps frames 3.2 -> 3.0 ms; so the 30 fps frames change state
at almost every draw and gain nothing, which also rules out merging identical-state draws as the cure for them. Pictures: `GP_APPLY_ALWAYS` against the default on the scripted
scene, RMSE 0.00 to 0.73 (only the idle sway of the characters differs between two runs, the difference image shows edges only).
What is left in the boss profile (perf): `Parser::draw` (vertex decode and transform) 20%, `light_vertex` + `light_factor` + `transform_normal` 9%, the Mesa glthread 12%, `memmove` 5%.

## EFB copies on the GPU

What the owner's RX 7800 XT showed in the boss fight: 12.6 ms of every 32 ms frame were `readback_ms`, the synchronous `glReadPixels` of the once-a-frame EFB copy
(a full pipeline drain: the GL driver thread and the GPU finish every draw queued before it). The copies of that scene are RGB565 and RGBA8, at full size
and half scaled (the zoom blur and the battle-start shards sample them).

A copy to memory in one of those formats (no Y scale, no vertical filter, destination rows packed as the texture decoder reads them) is now
1. drawn into a GL texture by a full-screen pass that applies the format's quantisation (5-6-5 bits expanded to 8 as `gx::decode_texture` does, or RGBA8; the 2x2 box filter of a half-scaled copy as `encode_efb_copy` does it, truncating `>> 2`);
2. read back into a pixel buffer object with a fence, without waiting;
3. written to guest memory (`encode_efb_copy`) later, when its fence has signalled at a sync point (draw-sync token, PE finish, `GXDrawDone`), or once it is two frames old.

Draws that sample the copy's address, size and format (`texture_for_map`) bind the texture instead of decoding guest memory. Exactness:
* a CPU **read** of the copy's bytes before they are written is caught by the read guard (`Memory::read_guard_hook`, one test of `guard_count` per read when nothing is guarded) and writes the copy first, waiting for the GPU if need be (`efbguard` counts these: 0 in the boss fight, the battle and the world map of ToS);
* a CPU **store** into the range after the copy wins on its pages (the write stamps say so; the GPU copy is dropped), as it did when the copy was written at once;
* a texture decode that overlaps the range, and a later copy that overlaps it, write the pending copy first; a thread other than the renderer's that reads a pending copy gets a warning (it cannot call GL);
* `GP_EFB_COPY_SYNC=1` reads every copy back at once as before. `GP_EFB_COPY_VERIFY=1` compares every GPU copy with what the texture decoder makes of the bytes written for it (0 of 6 000 differ in the boss fight, which uses all four kinds; it forces a sync read per copy, so it is slow); `GP_TRACE_COPY=1` lists the kinds of copy to memory.

Bytes read through a host pointer by the host itself (an HLE routine copying out of the range) are only caught at the first byte (`Memory::translate`).

Result on the iGPU test box (Radeon 610M, headless; `tos-vidarr.txt`, boss segment of 41 s, one run each; the owner's 7800 XT is the acceptance machine):

| build | boss fps (mean / min) | seconds under 35 fps | `readback_ms` a second (mean / max) | main thread CPU |
| --- | --- | --- | --- | --- |
| `GP_EFB_COPY_SYNC=1` (the old behaviour) | 42.4 / 29 | 20 of 41 | 144 / 317 | 59% |
| copies on the GPU, written at the sync point (waiting for the GPU there: no gain, the wait only moves) | 41.4 / 30 | 22 | 140 / 287 | 59% |
| copies on the GPU, written when ready or at two frames, read guard | **58.7 / 49** | **0** | **8 / 36** | 80% |

`tos-battle.txt` (the owner's other card): 9 039 of 9 476 copies stay on the GPU, `GP_EFB_COPY_VERIFY` finds 0 of 7 200 checked different, 0 guard hits, 0 unknown GP commands.
Pictures: the scripted cutscene frames of the two builds compare at RMSE 0.00 to 0.9 (idle sway of characters and the world map's camera), the battle-start shatter effect, which samples the copy, looks as expected.
With the stall gone the main thread is the limit (80% of a core at 59 fps): the next costs are the ones listed above (vertex decode, lighting, GL calls).

## Recording a scene and replaying it (`GP_RECORD`, `tools/gp_replay`)

A scene that takes minutes of play to reach (the boss fight needs 100 s of script) is a poor loop for optimising. `GP_RECORD=FILE[:FRAMES]` makes the GP module
write, at the first heavy frame it sees, a snapshot of guest RAM and of the GP register state, then every byte fed to the command parser for FRAMES presented
frames (default 30). The frame that triggers is one with at least `GP_RECORD_MIN_DRAWS` draws (default 8500) that took two retraces or more (`GP_RECORD_SLOW=0`
drops that condition), and only after `GP_RECORD_AFTER` seconds of the run:

```
GP_RECORD=/var/tmp/boss.gprec:40 GP_RECORD_AFTER=104 tools/benchmark.py ... --script tools/input-scripts/tos-vidarr.txt ...   # the boss fight is at 104 s
SDL_VIDEO_DRIVER=offscreen build/gp_replay /var/tmp/boss.gprec --loops 6
perf record -F 999 build/gp_replay /var/tmp/boss.gprec --loops 40        # a profile of the parser and renderer alone
TOS_SCREENSHOT_DIR=/var/tmp/s GP_SHOT_EVERY=4 build/gp_replay boss.gprec --loops 1   # PPM frames: cmp two builds, bit for bit
```

`gp_replay` replays without the CPU, flat out, and prints per loop the time per frame, the draws, the parse time (decode plus renderer) and the renderer's share,
the read-back wait, and how many draws had the state of the previous one and how many GL draw calls were made. A replay is deterministic: two loops agree within
a few percent, and the pictures of two runs are byte-identical when the renderer is. The guest memory is the one at the start of the recording, so vertex arrays and
textures the CPU rewrote during it are not replayed (values change, the cost does not). A recording is 25 MB of RAM plus the stream (15 MB for 40 boss frames) and holds
game data: keep it out of git.

## Draw batching and early fragment tests

In the replay of 40 boss frames (10 600 draws, 91 000 vertices a frame) 99% of the draws had the GL state of the previous one, yet each made
three GL calls for its vertices and, being alpha-tested with Z compare before texturing, a second draw with the colour mask and the alpha test changed (the depth
write of pixels the alpha test rejects). That second draw was 5.5 of the 7 ms the renderer spent per frame.

* Triangles, quads, strips and fans of one state (`State::gen` unchanged, same textures; anything that changes GL state calls `flush_batch()` first) are collected
  and drawn as one indexed triangle list: strips and fans become the triangles GL makes of them, a quad two triangles. `GP_DRAW_MERGE=0` draws every one at once.
* The fragment shader has a second program with `layout(early_fragment_tests) in;` (GL_ARB_shader_image_load_store): the depth test and the depth write happen before the
  shader, so a discarded fragment has written its depth, which is what the hardware does. It is used for the draws that needed the replay, so they need none
  (`GP_EARLY_TESTS=0` or a driver without the extension; the start of every run logs `[GL] draw batching on; early fragment tests active|disabled|not available`: the replay of the old code, the group of draws then limited to ones that share no pixel: boxes in clip space).

Replay of the boss recording on the iGPU box (parse = decode plus renderer, per frame): 13.1 ms, parse 11.8 (renderer 7.0) before; **8.9 ms, parse 5.4 (renderer 1.2)** after;
GL draw calls per frame 21 000 to 96. The 40 presented frames compare byte for byte with those of `GP_DRAW_MERGE=0 GP_EARLY_TESTS=0`. In the game (`tos-vidarr.txt`, boss segment, one run
each): fps 57.8 (min 45) to **59.8 (min 58)**, main thread CPU 77% to 56%, `parse_ms` 444 to 318 and `draw_ms` 234 to 104 a second.

## A late-game battle (the Tower of Salvation save of the owner's card; `tools/input-scripts/tos-battle-late.txt`)

The owner's game.log (USA build, prepared by rc.11) has no timing; the scene that is slow was found by playing his card with the
script above (`tools/benchmark.py --game ... --wrap 'gamescope --backend headless ... --prefer-vk-device 1002:747e --'`: the game
gets a window on the RX 7800 XT without showing it on the desktop; Ryzen 9800X3D, nice 19, the machine otherwise idle to lightly
loaded, load average 2 to 6). The save is Lv 99, 4 characters in the party; the Tower rooms run at 60 fps (240 000 draws a second,
30% of a core). A battle submits ~12 000 draws and 107 000 vertices a frame, and the results screen ~10 000 draws:

| prebuilt `tos_game` (rc.11) | fps (mean / min) | idle | main thread | texture decodes a second | texels decoded a second |
| --- | --- | --- | --- | --- | --- |
| battle | 33.5 / 30 (exactly 30 for 24 s) | 38% | 61% | 723 | 169 M |
| results screen | 51.8 / 12 | 17% | 79% | 642 | 168 M |

The 30 is the game's own frame skipping: a frame that costs more than 16.7 ms of the host's single main thread (parse, GL calls,
guest code) misses its retrace and the game then runs at half rate. What the frame spends (perf, battle): the vertex decode and
lighting of `Parser::draw` / `light_component` 27%, palette-texture decoding 5% (more with the upload), the software `fma` of
Zig's compiler-rt 4.8% (the generated code calls `std::fma` for every `fmadds`; the prebuilt target is baseline x86-64), `ldexp`
3.3% (`psq_scale`), the clock reads of `GCRECOMP_BENCH` itself 4.5% (not there in a normal run).

**Palette textures.** `GP_TRACE_TEX=1` over 800 frames of the battle: 17 878 decodes, 99.7% "palette changed", of only 58
different (texture, palette) pairs: the battle samples two 512x512 C4 effect textures with 12 and 15 palettes. The cache kept one
decode per texture, so every change of palette decoded and uploaded 262 144 texels again (22 a frame). Now a texture keeps up to 16
pictures, one per (guest bytes, palette).

Same machine, same script, native clang build of the same code (battle segment, 55 s): decodes 1 125 -> 4 a second, `draw_ms`
227 -> 140 a second, fps 57.2 (min 43, p10 50) -> 59.2 (min 49, p10 59). With the release's Zig toolchain (the owner's build; this
change plus `psq_scale` from bits): battle 33.5 -> 43.2 fps, results screen 51.8 -> 59.8 fps, decodes 723 -> 11 a second.

Not done (measured leads): `fmadds` through software `fma` (4.4% still), `ldexp` in the texgen/indirect matrix scale, the vertex
decode and lighting (21% + 13%), `memmove`/`memcpy` of the parser's buffers (10%). With the display at 144 Hz and vsync on (the
owner's setting) the swap may cost more than here: `GCRECOMP_BENCH_VSYNC=1` keeps vsync in a benchmark run; not measured on his
compositor.

## Vertex decode and lighting (late-game battle, recorded and live)

`GP_RECORD` of the late-game battle (`tos-battle-late.txt`, 40 frames, 11 467 draws and 108 000 vertices a frame, almost all of them
indexed 16-bit position, normal and texcoord, lit by one light) and `tools/gp_replay` (16-core Ryzen 9800X3D, RX 7800 XT, clang -O3, baseline
x86-64; medians of 21 loops; the timers of `GCRECOMP_BENCH` are on in a replay, about 1 ms a frame):

| | total ms/frame | parse (decode + renderer) | renderer | decode | read-back wait (GPU) | user cycles of 10 loops |
| --- | --- | --- | --- | --- | --- | --- |
| before | 12.10 | 8.03 | 2.31 | 5.72 | 2.68 | 23.3 G |
| after | 9.62 | 5.79 | 2.22 | 3.57 | 2.72 | 15.0 G |

`gp_replay --hash` prints a checksum of every vertex handed to the renderer (any NaN counts as one value): identical before and after
(`41d8f26734109443`), and the ten frames of `GP_SHOT_EVERY=4` are byte-identical PPMs. `tests/gp_vertex_golden_test.cpp` pins the same for random
vertex formats, XF state (also changed between draws) and primitives.

Live (the same battle, `tools/benchmark.py --game`, gamescope headless on the RX 7800 XT, battle segment, 600 000 to 660 000 draws a second;
this box holds 60 fps either way, so the cost is read from `parse_ms` per draw and the main thread's CPU): `parse_ms` per draw 0.72-0.73 us to
0.51 us, main thread CPU 80-85% to 61-66% (results screen 70-73% to 56-58%).

What the profile of the replay still shows: the decode loop itself (`Parser::draw`, about 40% of the decode) and `light_vertex`
(about 20%), the two divides of the depth (`cz / cw`, then `/ 16777215`: a dependent chain, not replaceable by a multiply without changing bits),
the upload of the vertices to GL (one memcpy per batch) and the `GCRECOMP_BENCH` clocks. What is not here is the generated code's `fmadds` (software `fma` in the baseline x86-64 build).


## Render threads (`GCRECOMP_GP_THREADS`, docs/GP_THREADING.md)

`GCRECOMP_GP_THREADS=0` is the old path (everything inside the guest's store), `1` one render thread, `2` (default) a parse thread
and a GL thread. Replay of two recordings of the late-game battle (`GP_RECORD`: the battle itself, 11 467 draws a frame, and the
results screen; 9800X3D, RX 7800 XT, clang -O3; median of 6 loops after two warm-up loops; `gp_replay` feeds the stream from
memory, so its wall time is what the render side needs per frame, the guest being out of the picture; the read-back wait of the EFB
copies, 2.5 ms, is in every number):

| ms per frame | threads=0 | threads=1 | threads=2 |
| --- | --- | --- | --- |
| battle: wall | 9.63 | 9.32 | **5.79** |
| battle: CPU of all threads | 7.14 | 7.03 | 7.74 |
| results screen: wall | 8.97 | 8.55 | **6.07** |
| results screen: CPU of all threads | 6.08 | 5.90 | 6.63 |

Live (the same battle, `tools/benchmark.py --game`, the battle segment, 630 000 draws a second; this box holds 60 fps in every mode, so
the figure to read is how much of a frame the guest thread is busy: `idle` is the share of time every guest thread waited for the
retrace):

| battle segment | threads=0 | threads=1 | threads=2 |
| --- | --- | --- | --- |
| fps (mean, min) | 59.9 (58.0-59.0) | 59.9 (59.0) | 59.9-59.95 (59.0) |
| guest idle | 36-38% | 54% | 62-63% |
| CPU of the whole process (cores) | 0.61-0.62 | 0.68 | 0.80-0.81 |
| gp-render thread | - | 0.42 | 0.28 |
| guest waiting at GXDrawDone (`pipe_sync_ms`, a second) | - | 206 | 94-124 |

Not measured here: the owner's cutscene (19 000 to 21 000 draws a frame, 28-30 fps with one thread): the machine holds 60 fps in
the scripted battle with any mode, so the threads' benefit shows as headroom (guest idle 37% to 63%, replay wall time 9.6 to 5.8 ms
for 11 467 draws, which scales to about 10 ms for 19 000) and not as fps. The threads cost CPU (+0.2 core: the second ring, the
snapshots, the waiting threads' spin of a few microseconds).

Checks that every mode draws the same picture: `tools/frames-compare.sh build/gp_replay scene.gprec` (PPM frames of the synchronous
and the threaded replay compared byte for byte, then `gp_replay --verify`: the vertex checksum of 10 threaded loops against a
synchronous one); `tests/gp_vertex_golden_test.cpp` (eight modes), `gp_pipeline_test`, `gp_threaded_order_test`; ThreadSanitizer:

```
cmake -B build-tsan -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_CXX_FLAGS="-fsanitize=thread -g" -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread
cmake --build build-tsan --target gp_replay gp_pipeline_test gp_vertex_golden_test gp_threaded_order_test
SDL_VIDEO_DRIVER=offscreen TSAN_OPTIONS=suppressions=tools/tsan.supp build-tsan/gp_replay scene.gprec --loops 6 --verify   # also GCRECOMP_GP_THREADS=1
```

## Less CPU in the threaded pipeline (hardware FMA, queue hold, sleeping consumers)

Scripted late-game battle (`tos-battle-late.txt`) and the results screen, Zig-built game, two-stage threads, 1280x960 under
gamescope, one run each, per-second `GCRECOMP_BENCH` lines (before = main at 7ae71bf, after = this branch). Both hold 59.9 fps.

| | battle before | battle after | results before | results after |
| --- | --- | --- | --- | --- |
| process CPU | 94% | 82% / 83% | 84% | 72% / 73% |
| `parse_ms` per second | 261 | 237 / 230 | 228 | 197 / 198 |
| `draw_ms` per second | 197 | 163 / 158 | 182 | 144 / 145 |

What the profile found and what changed:

- The guest's software fma (compiler_rt fma plus the ldexp it calls) was 29% of the guest thread's samples: the recompiler now
  emits `ppc_fma()` (FMA3 by inline assembly when CPUID reports it, `std::fma` for non-finite results; `GCRECOMP_HW_FMA=0`
  turns it off). `tests/ppc_fma_test.cpp` compares it with `std::fma` on random and special operands, bit for bit. This
  changes the generated code: game projects regenerate it (`tos-prepare`).
- The consumers polled with 50 us sleeps; they now wait on a condition variable, notified once per sleep.
- The GL thread copied each draw's vertices twice (queue to batch, batch to GL buffer); it now copies once, from the queue's records
  (`queue::retain_current()`), 20% less `draw_ms`.
- `Memory::guard_read_slow` took its lock before looking at the page bits; `advance_clock()` was a locked add with one writer.
- `tools/benchmark.py` prints the profile per thread (`BENCH_PERF_HZ` sets the sampling rate).
- The bench line has `q_full_ms` and `q_mb` for the parse-to-GL queue.

Replay of the recorded battle: 5.8 ms/frame wall and 7.7 ms/frame CPU with `GCRECOMP_GP_THREADS=2`, as before: a replay has no
guest and is limited by the parse thread, so these changes show in the live runs.

## A weak machine: batches, upload, lighting, and the frame timeline (GCRECOMP_BENCH fields)

A laptop with an Intel Core i3-1115G4 (2 cores / 4 threads, Mesa iris) measured, in the heavy cutscene frames (16 700 draws, 141 000
vertices, 34 fps): parse 12.8 ms, GL thread 10.3 ms of which 5.8 ms flushing 165 batches (35 us each: the driver), the guest waiting 6 ms,
and 150% process CPU on two cores. What was changed, with what a replay of the late-game battle (11 500 draws, 108 000 vertices a frame)
and of the results screen on the development machine (Ryzen 7 9800X3D, RX 7800 XT) shows; `tools/frames-compare.sh` with
`GCRECOMP_REF_BIN` (the commit before) found no frame and no vertex checksum different, with the threads 0, 1 and 2:

| per frame | before | after | switch to go back |
| --- | --- | --- | --- |
| GL draw calls, battle / results | 383 / 403 | 170 / 296 | `GCRECOMP_GL_EAGER_FLUSH=1` |
| user cycles, one thread (`GCRECOMP_GP_THREADS=0`), battle / results | 37.2 M / 31.2 M | 33.4 M / 27.7 M | |
| user cycles, two stages, battle / results | 39.6 M / 33.3 M | 38.2 M / 31.1 M | |
| instructions, battle / results | 143 M / 117 M | 124 M / 102 M | |
| parse thread, battle replay | 71% of a core | 65% | `GCRECOMP_GP_SIMD_LIGHT=0` |

* A batch is ended when GL state changes, not when a register changes: lighting and matrix registers (the parse thread's) and TEV writes
  that repeat a value used to end it. Every GL state change (state, uniforms, texture binds and uploads) draws the batch first.
* With GL_ARB_buffer_storage the vertices and indices are written into persistent coherent mappings (32 MB and 8 MB rings in segments,
  a fence behind the draws of a segment when the write position leaves it): no glBufferData, glMapBufferRange or glUnmapBuffer per
  batch. `GCRECOMP_GL_PERSISTENT=0` is the old path. Where a driver's calls are as cheap as the RX 7800 XT's (2.6 us a batch) this
  changes little; the laptop's 35 us a batch is where it should show.
* `light_vertex4()` lights four vertices at a time with SSE2, bit for bit (`tests/gp_lighting_golden_test.cpp`).
* The bench line has `gpu_ms` (GPU time of a frame's draws, GL timer queries), `ring_waits`/`ringwait_ms` and the frame timeline:
  `crit_guest_ms` (the guest's time between the end of one frame's commands and the next's), `crit_wait_ms` (of which it waited in
  GXDrawDone and the other syncs), `crit_parse_ms` and `crit_gl_ms` (how long after the guest wrote the last command of a frame the parse
  thread, then the GL thread, still worked on it), `overlap_ms` (parse and GL on the same frame at once), `ahead_ms` (the parse thread
  began the frame before the guest ended it), `crit_swap_ms`, `crit_lat_ms` (last command written to frame submitted). F10 bundles
  list the last 128 frames' timestamps as `[TIMELINE]` lines in diag.txt. A frame is guest-bound when crit_parse_ms + crit_gl_ms is
  small, and pipeline-bound when it is large (the guest then waits: crit_wait_ms).
* The `crit_*` fields above only count the frames whose end the guest's 4 KB write marks can place: a frame's last commands are followed by the
  guest's wait for the retrace, so the next mark (and its time) only comes with the next frame, and on a busy run `crit_frames` is 1 a second
  and `crit_guest_ms` is the capped 1000. Do not read them; use the `[pace]` line.
* **The `[pace]` line** (one per `[bench]` line, `src/gp/frame_pacing.h`, tested by `tests/frame_pacing_test.cpp`) says where the time of a frame goes. A game
  ends a frame with GXCopyDisp, GXDrawDone, VISetNextFrameBuffer, VIFlush and VIWaitForRetrace, so a frame that is not ready by the next retrace is shown
  at the one after: a frame that overruns its period by a little costs a whole period (25 images/s on a 50 Hz game). Per frame, in ms: `iv` the time from the
  end of the previous frame's commands to this one's, `work` from the retrace that released the guest (the first one after the previous frame ended) to the end
  of the commands, of which `wait` in GXDrawDone (the renderer was behind), `idle` with every guest thread blocked (the game waiting for a retrace or an
  alarm) and `busy` the rest (the guest running, or blocked inside the host: syncs, memory-card reads); `lag` from the end of the commands to the frame being
  presented, `over` the frames whose work exceeded one period, `late` the frames that took 1.5 periods or more, `wmax`/`ivmax` the longest of the second.
  Windows, i7-6700K and GTX 980, French (PAL, 50 Hz) disc, five minutes with a battle and the world map: in the seconds where half the frames overran, `work` was
  33.8 ms with `wait` 0.0, no thread above 45 % of a core and the GPU at 23 %: the renderer is not behind, and the host is not saturated.
* **The `[wait]`, `[idle]` and `[frame]` lines.** `[wait]`: for the second, where guest threads slept (`queue<caller:sleeps x ms`, the eight longest; for the VI retrace
  queue the caller is the place in the game that called VIWaitForRetrace). `[idle]`: where the threads were asleep *while every one was*, which is what the `idle`
  of `[pace]` is made of (`queue<lr<up:intervals x ms`). `[frame]`: the late frames (work over a period, at most six a second) and one ordinary frame a second:
  `work busy wait idle iv ops sync`, `ops` the guest memory operations between the release and the end of the commands (a measure of the guest's own work),
  `sync` the ms the guest waited for the render pipeline. A late frame whose busy time per operation is the ordinary one's is a frame that had more to do; a
  longer one lost time to something else. `tos-recomp` reads them with `scripts/pace-waits.py` and `scripts/late-frames.py`.
* **What the late frames of the i7 were** (Windows, i7-6700K and GTX 980, French disc at 60 Hz, `tests/input-scripts/gqsf-world-map-battle.txt` of tos-recomp): 81 % of
  them had a normal busy time (7.8 ms) and 13.5 ms of idle: the previous frame's `GXDrawDone` returned after the retrace, so the guest entered VIWaitForRetrace too
  late and waited for the next one. `GXDrawDone` waited for the GL thread to finish the frame's draws (2 to 3 ms a frame, more at the tail), which the game does not
  need: it only needs the parse thread to have read what it wrote. With `GXDrawDone` waiting for the parse thread only (`draw_done_sync`; `GCRECOMP_DRAWDONE=full`
  restores the old wait) the frames over a period went from 4.3 / 7.0 / 8.9 % (three runs) to 2.1 / 2.0 % (two runs), the pipeline sync from 150-188 ms to 1-66 ms a second,
  and the median from 53.7-58.8 to 59.0-59.1 images/s. The pictures of the village and the world map are identical to the pixel with both.
* The EFB is rendered at its native 640x480 and scaled to the window by the present blit: the window size does not change the fill cost
  of the draws. The TEV is one fragment shader that loops over the stages in uniforms (a blended layer costs the same on a weak GPU
  whatever the stages); `gpu_ms` says whether a slow second is the GPU.

## Per-draw cost (`tools/replay-phases.py`)

The laptop run of the build with persistent buffers and lazy flushing (i3-1115G4, iris) changed nothing: 17 900 draws and 150 000
vertices a frame, 8.4 vertices a draw, parse 0.72 us and GL thread 0.64 us per draw, the GPU idle for most of the frame. What a draw costs
is what counts, and `GCRECOMP_BENCH` itself was part of it (eight `clock_gettime` calls a draw). Replay of the late-game battle
(11 467 draws, 108 000 vertices a frame) on one thread, perf, per draw, before and after:

| phase | instructions before | after | cycles before | after |
| --- | --- | --- | --- | --- |
| parse: command stream, registers, state | 585 | 555 | 293 | 329 |
| parse: vertex decode | 2431 | 913 | 1056 | 454 |
| parse: position, projection, depth, texgens (four at a time) | (in the decode) | 692 | (in the decode) | 312 |
| parse: lighting | 659 | 589 | 301 | 354 |
| GL thread: state, textures, batching | 271 | 408 | 225 | 224 |
| memcpy | 83 | 145 | 300 | 215 |
| EFB copy encode (this scene's copies to memory) | 302 | 373 | 125 | 130 |
| GL driver and unresolved (the timers' `clock_gettime` before) | 812 | 255 | 723 | 172 |
| **all** | **5144** | **3931** | **3025** | **2194** |

Frames and vertex checksums are identical (`tools/frames-compare.sh` with `GCRECOMP_REF_BIN`, threads 0, 1, 2, with each switch below).
What changed, and its switch:

* **Compact vertices** (`GCRECOMP_GP_COMPACT=0` for the full ones). A vertex had 36 floats, 24 of them texcoord sets the draw does not
  use: 21 MB a frame written by the parse thread, copied into the mapped buffer (6 ms on the laptop, 3.5 GB/s, whatever the number of
  batches) and read by the GPU. A draw now carries the sets its generators write (12 + 3 sets floats: 60 bytes with one); the GL thread
  has a vertex array per layout and a batch is of one layout.
* **Timers**: `GCRECOMP_BENCH` reads the time stamp counter and times one draw in eight (counted eight times); the batch and frame
  timers stay exact.
* **Parser::draw**: the layout of a draw is worked out once with the layout (component sizes, present sets, arrays), each attribute has
  its decoder (format and component count fixed), the material colours are unpacked when they change, 1/255 comes from a table, the stream's last 256
  bytes are kept with two copies. The position matrix, projection, window depth, texgens, normal and lighting of four vertices are done
  together with SSE2, each operation in the scalar code's order (`GCRECOMP_GP_SIMD_LIGHT=0` for one vertex at a time).
* `GCRECOMP_GL_PERSISTENT=0` (the old buffer path) keeps its offsets a whole number of the layout's vertices (it did not, with two layouts).

Live, the same scripted battle and results screen, Zig build, microseconds per draw (bench lines), before / after: parse 0.35 / 0.26 and
GL thread 0.26 / 0.15 on all cores; with two cores and their SMT siblings (`taskset -c 0,1,8,9`) parse 0.41 / 0.36 and GL 0.28 / 0.19.
The frame timeline fields (`crit_*`) and `gpu_ms` are described in the section above.

## The GPU vertex modes: defaults and switches

The vertex work the CPU did per vertex, lighting and then the transform, is done by the vertex shader **by default** (rc.13 on): `GCRECOMP_GPU_XFORM` and
`GCRECOMP_GPU_LIGHT` both default to 1 (`gpu_mode.h`, tested by `gp_gpu_mode_test`).

| `GCRECOMP_GPU_XFORM` | `GCRECOMP_GPU_LIGHT` | what runs |
|---|---|---|
| unset / 1 | unset / 1 | the shader transforms and lights (the default) |
| 0 | unset / 1 | the shader lights, the CPU transforms |
| any | 0 | the CPU path for both: the reference the goldens and `gp_replay --hash` pin |

`GCRECOMP_GPU_XFORM=0 GCRECOMP_GPU_LIGHT=0` is the reference CPU path. The `[GL]` lines at start say which mode is active and how to switch it off. What the
renderer cannot do takes the CPU path by itself, with a `[GL]` line: no persistent mapped buffers, no early-fragment-test program, no `glTexBuffer` /
`glMemoryBarrier`, `GP_DRAW_MERGE=0` (the transform; lighting goes on), a shader compiler that rejects the shader (both off). Draws that stay on the CPU path:
lines and points, per-vertex texture-matrix indices, traced frames, `GCRECOMP_GP_COMPACT=0` (counted in the `gpuxform_*` / `gpulight_*` bench fields).
Without a renderer (no display, a headless run without graphics) the flags do nothing. **Without `GL_ARB_gpu_shader5`** (`precise`, `fma`: the depth division
then is the driver's, a step or two off the CPU's) the lighting stays on and the transform is left to the CPU, unless `GCRECOMP_GPU_XFORM=1` is given
explicitly. The result is not bit-identical on every GPU (divisions and a compiler that fuses multiply-adds can move a colour by a step); on radeonsi (Mesa)
pictures and depth are bit-identical to the CPU path. Tools that compare with the CPU path say their flags explicitly (`tools/gpu-compare.sh`, `tools/frames-compare.sh`).

## Lighting on the GPU (`GCRECOMP_GPU_LIGHT`)

The lighting of lit vertices (`light_vertex4`) was a fifth of the parse thread's cycles. With the flag the vertex shader does it: the parse thread
decodes the vertex colours, transforms position and normal to view space, and writes them (18 floats + 3 per texcoord set instead of the lit colours);
the lighting state (8 lights, channel controls, ambient and material registers: `pack_lighting`, `LightingUniforms`) goes to the GL thread as a record
when it changes and to the shader as uniforms; `kVertexShaderLit` repeats `light_vertex()` operation for operation (spot and specular attenuation,
signed or clamped diffuse, the two clamps, material and ambient sources). The vertex shader needs nothing beyond GLSL 3.30.

* Draws that stay on the CPU path: a traced draw, or with `GCRECOMP_GP_SIMD_LIGHT=0` / `GCRECOMP_GP_COMPACT=0` (counted in `gpulight_fallback_draws`;
  `gpulight_draws` counts the others). Unlit draws always use the CPU path (their colours are a copy). A batch is of one layout; a change of the
  lighting state, or of lit against unlit, ends it (gl draw calls a frame: battle 175 / 173 live, results 296 / 348).
* Where the GPU result can differ from the CPU one: the division and the square root of a light's distance and direction (a GPU may round them within
  1-2 ulp where the CPU rounds correctly), a shader compiler that fuses a multiply and an add into an FMA (`precise` needs GLSL 4.0; the CPU code is built
  without FMA contraction), `min`/`max` on NaN (the CPU selects reproduce `std::min`/`std::max`; a GPU `max` may return the other operand), and the
  vertex shader's linear interpolation of the colour is the same as before. There is no 8-bit quantisation of the lit colour on either path (the CPU
  path keeps the colours as floats up to the fragment shader). On the radeonsi test machine no difference was measured.
* Checking: `tools/gpu-compare.sh build/gp_replay scene.gprec [every] [outdir]` (`GPU_COMPARE_FLAGS="GCRECOMP_GPU_XFORM=0 GCRECOMP_GPU_LIGHT=1"`, the default; the reference is `GPU_COMPARE_REF`, default the CPU path) renders a recording
  with the CPU lighting (the reference) and with the flag (threads 0, 1, 2) and `tools/frames-diff.py` compares the frames: maximum channel difference, mean absolute difference, share of pixels that differ and
  that differ by more than 2 steps, the worst frames (difference pictures into outdir, never committed). Acceptance: no channel more than 4 steps off, at
  most 0.1% of the pixels more than 2 steps off, mean difference at most 0.02. `tests/gp_lighting_golden_test.cpp` compares the shader's arithmetic on the
  packed uniforms with `light_vertex` (bit for bit); `tests/gp_render_check.cpp` (needs GL, not in ctest) lights a triangle in the shader and on the CPU
  for 40 random setups and compares the pixels.
* Measured (Ryzen 7 9800X3D, RX 7800 XT, Zig build, scripted battle and results screen): the 40 recorded frames of both scenes are bit-identical to the
  CPU lighting (max difference 0, in threads 0, 1 and 2). Replay, one thread, per draw: lighting 520 instructions / 327 cycles -> 147 / 89; all
  3992 -> 3591 instructions, 2125 -> 1953 cycles; GL draw calls 60 000 -> 73 000 a second, GL thread +27% (uniform uploads, more batches); GPU time of a
  frame 1.29 -> 1.30 ms. Live, microseconds per draw, flag off / on: parse 0.268 / 0.234 (all cores), 0.356 / 0.311 (two cores with SMT siblings);
  GL thread 0.150 / 0.157 and 0.187 / 0.191; process CPU 71% / 68% and 91% / 84% in the battle; 60 fps both ways.

## Transform on the GPU (`GCRECOMP_GPU_XFORM`)

With the flag the parse thread only *decodes* a vertex (position, normal, the two colours, the texcoord sets the texgens read, the vertex's own matrix
index) and the vertex shader does the rest: model-view, projection, the depth mapping, the normal matrix, the lighting (the flag includes
`GCRECOMP_GPU_LIGHT=1`: lighting needs the transformed position, so lit and unlit draws are all lit by the shader) and the texgens. The default path is
unchanged (same vertex hash, same frames, same goldens).

* **The vertex** of a transformed draw is 6 floats (decoded position, the slot of the draw's constants in the position's w, the two colours as 8-bit integers:
  every colour format widens to 8 bits, the shader divides them by 255 exactly) + 3 for a normal + 2 per texcoord set read + 1 for a matrix index
  (`DrawCall::xform`, `layout()`: 54 vertex arrays in all). A one-texgen lit draw is 11 floats (44 bytes) against 18 (CPU) or 21 (GPU lighting only).
* **The constants** of a draw (`xform_constants()`): the position matrix and normal matrix of the draw's base index (zero when the vertices have matrix indices),
  the projection (p0..p5, perspective or orthographic), the far/range of the viewport depth mapping, the palette's place, and per texgen its row, projectivity and
  the three rows of its matrix; 9 + 4 per texgen vec4s, a *header*. The parser sends a header only when it differs from the last draw's (about 3-4% of the
  draws: `gpuxform_headers`), builds it only when the register state changed (s.gen), and names its serial: the header is written once by the GL thread
  into slot `serial % 16384` of a persistent mapped ring read as a buffer texture (`samplerBuffer`, unit 15, GLSL 3.30 `texelFetch`), and the vertices carry
  that slot (`xform_header_index()`), so nothing is copied per draw or patched into the vertices (an earlier version copied 208 bytes a draw twice and wrote a
  slot into every vertex: 2.4 ms of a laptop's GL thread). Fences per segment protect a slot from being overwritten while the GPU reads it (`SlotRing`).
* **The matrix palette**: 73-80% of the draws of the late-game scenes have a per-vertex matrix index (skinned characters). The parser tracks writes to the
  XF matrix memory (words 0..263 and the normal matrices 0x400..) and sends the 92 vec4s of palette with the first draw that needs it after a write
  (`DrawCall::new_palette`, `gpuxform_palettes`, about 150 a frame); it goes into slot `pserial % 2048` of its own ring (unit 14) and the header names it.
* **Draws that stay on the CPU path** (`gpuxform_fallback_draws`, with the reasons `gpuxform_fb_tex_matrix_index`, `_primitive`, `_other`; the replay prints
  them too): per-vertex texture matrix indices, lines and points (drawn at once, not batched), a traced draw, full vertices (`GCRECOMP_GP_COMPACT=0`). The
  flag is off when the GL context cannot do it (the `[GL]` line says why): no persistent mapped buffers, no early-fragment-test program (an early-Z group
  needs the clip-space boxes of its draws, which the CPU computes), no `glTexBuffer`, `GP_DRAW_MERGE=0`, a buffer texture under 2M texels. Nothing is
  clipped on either path (GL clips against w); a vertex with w <= 0 behaves as before.
* **Exactness**: the shader repeats the parser's operations in the same order. The compiler could change the result in three places, and two are handled:
  a multiply-add fused into an FMA (the CPU code has none) and the division. `precise` (GL_ARB_gpu_shader5; the shader is also built without it when the
  extension is missing, then fused operations may move a depth value by a step) stops the fusing; the division is the one that mattered: radeonsi divides by
  multiplying with a hardware reciprocal, which is off by an ulp, and the depth division by 16777215 was then one 24-bit step too high in 64-88% of the
  pixels (invisible in the picture, but a decal drawn by the shader over a surface drawn by the CPU path would z-fight where it lands behind). `xdiv()` corrects the driver's quotient with the exact residual (`fma`), which gives the CPU's correctly rounded result: after it depth and colour are
  bit-identical on radeonsi (below). The normalisation of the normal and the lights' divisions (`light_factor`) still use the GPU's division: not bit-exact
  on another GPU (an ulp in a colour; as for the GPU lighting). The texgen arithmetic has no division. A GPU that computes `a * b + c` differently from
  two roundings, or `fma` not exactly, can differ by a step in depth: use `tools/gpu-compare.sh` on it.
* **Checking**: `GPU_COMPARE_FLAGS="GCRECOMP_GPU_XFORM=1 GCRECOMP_GPU_LIGHT=1" tools/gpu-compare.sh build/gp_replay scene.gprec [every] [outdir]` renders a recording with the
  defaults (the reference) and with the flag in threads 0, 1 and 2 (`GPU_COMPARE_REF` / `GPU_COMPARE_THREADS` / `GPU_COMPARE_DIFF` change what is compared)
  with `GP_SHOT_DEPTH=1`, which writes the EFB's depth buffer (24 bits a pixel, before the copy clears it) next to every frame; `tools/frames-diff.py` compares
  the pictures (maximum channel difference, mean, pixels differing, pixels differing by more than 2, worst frames) and the depth buffers (maximum difference
  in 24-bit steps, mean over the drawn pixels, share of pixels differing by 1, 16, 256, 4096 steps). Acceptance, on the picture: no channel more than 4
  steps off, at most 0.1% of the pixels more than 2 steps off, mean at most 0.02 (a single EFB pixel on a triangle edge can flip to the neighbour polygon
  on another GPU; loosen `GPU_COMPARE_DIFF="--max-diff 255 --over2 0.005 --mean 0.002"` and look at the difference pictures). The depth is reported, not a
  criterion: bit-identical is what to expect with the correction above. `tests/gp_xform_check.cpp` (needs GL, not in ctest: `SDL_VIDEO_DRIVER=offscreen
  ./gp_xform_check`) draws random triangles under random matrices, projections (perspective with the game's lens and orthographic), depth mappings and
  per-vertex matrix indices (with a palette sent once and kept) with the parser's arithmetic and with the shader, and compares the depth buffers pixel by
  pixel (worst difference, share of pixels where the shader lands behind / at / in front, repeat draws equal); the texgen results are covered by the frames.
* **Measured** (Ryzen 7 9800X3D, RX 7800 XT, Mesa 26.2, Zig build, the scripted battle and the results screen): the 40 recorded frames of both scenes are
  bit-identical, pictures and depth buffers (max difference 0, in threads 0, 1 and 2); `gp_xform_check` worst depth difference 0 steps, 100% equal, in the three
  modes. All draws of both scenes are transformed (0 fallbacks). Replay, one thread, per draw (battle; results in brackets), flag off / GPU lighting only /
  transform: instructions 3991 / 3466 / 3283 (3723 / 3651 / 3223), cycles 2187 / 2019 / 1696 (2140 / 1978 / 1694); the parse-side phases (command stream, decode,
  transform, lighting) 1447 / 1232 / 839 cycles, the GL thread's flush 3 / 3 / 31, GL draw calls 159 / 162 / 164 a frame (results 295 / 298 / 300).
  Live, microseconds per draw in the heavy seconds (about 10 000 draws a frame), off / GPU lighting / transform: parse 0.268 / 0.244 / 0.179 on all cores,
  0.373 / 0.332 / 0.250 on two cores with their SMT siblings; GL thread 0.161 / 0.162 / 0.183 and 0.176 / 0.187 / 0.216; process CPU 69 / 66 / 60% and
  85 / 80 / 75%; GL draw calls a frame 305 / 316 / 272; 60 fps in all six runs. The GL thread's share grows (copying the constants, patching the vertices' index,
  a few more batches); the parse thread's share falls by a third.

### Balancing the threads (the GL thread after the transform)

On the owner's i3-1115G4 (iris) the transform moved the parse thread from 10.1 to 7.5 ms a frame and the GL thread from 7.05 to 8.9 ms (add to batch 1.07 ->
2.41, flush 3.17 -> 4.36): the copies of the constants per draw above, and vertices of 68 bytes written to the vertex ring. What changed (replay, battle; live,
heavy seconds of the scripted battle, flag on, before / after):

* constants by slot, nothing patched or copied per draw (above): GL flush 31 -> 3 cycles a draw, `memcpy` 269 -> 166 (with the colours below);
* 8-bit colours (24 bytes less per vertex written by the parse thread, copied by the GL thread, read by the GPU), written with SSE2 (`_mm_packus_epi16`);
* the triangle list of a draw is written into the index array in place (no `push_back` per index): generic, the default path has it too (the vertex hash and
  the frames are those of the commit before);
* replay, one thread, cycles a draw (battle / results): 1800 / 1790 -> 1657 / 1649, instructions 3551 / 3658 -> 3345 / 3386; with a parse and a GL thread
  (perf samples of the two threads, 20 loops): GL 3447 / 3206 -> 2749 / 2888, parse 2947 / 2521 -> 2553 / 2331;
* live, microseconds a draw, all cores: parse 0.192 -> 0.175, GL thread 0.209 -> 0.147 (add 0.049 -> 0.031, apply 0.114 -> 0.080, flush 0.067 -> 0.028), process
  CPU 67 -> 61%; two cores with SMT siblings: parse 0.240 -> 0.224, GL thread 0.216 -> 0.170, CPU 76 -> 73%; 60 fps in all runs.

What is left on the GL thread is the texture lookup per draw (`texture_for_map`: a hash lookup and the write stamps of the texture's pages) and the vertex copy
to the ring; the vertex's bytes dominate the latter (a vertex carrying 16-bit positions and texture coordinates, exact for the formats that are integers, would be
about 20-30 bytes, but needs a layout per source format: not done).

### A stale header, and the stress test

The owner's laptop showed black smears and wrong shading on static rooms (Tower of Salvation) with the balanced build, not with the one before. The cause: the
parser skipped building the constants header while `s.gen` was unchanged, but `s.gen` does not count XF matrix, projection or CP matrix-index writes, so an
object of the same material somewhere else was drawn with the previous object's matrices (skinned characters, which read a palette, were right). A recording of
the tower entrance reproduces it on any GPU: 1.3% of the pixels differ from the default path (max channel 57), 0 after the fix (`xhdr_stale_`, set by
`xf_written()` and `cp_write()`; `test_xform_header_follows_matrices` in `gp_parser_test`). Also changed after reading the code for Intel's caches: a header slot is a
whole number of 64-byte cache lines (a texture cache that read the line a slot shares with its neighbour does not see the CPU's later write), and a batch that
wrote constants is preceded by `glMemoryBarrier(TEXTURE_FETCH | VERTEX_ATTRIB_ARRAY | ELEMENT_ARRAY | CLIENT_MAPPED_BUFFER)`.

`tools/stress-replay.sh build/gp_replay scene.gprec [runs] [slots]` replays with `GCRECOMP_GPU_XFORM=1`, the render threads, `GCRECOMP_GP_XFORM_SLOTS=32` (the rings
wrap every few draws) and `GCRECOMP_GP_STRESS=seed` (random pauses and spins in the parse and the GL thread) and compares every frame with the synchronous result;
without the fence wait of `SlotRing` it fails (all frames differ), with it 12 runs of each scene are identical.

## Watching a game you are playing: `tools/perf-watch.py`

When the slow moment is somewhere a script cannot reach (a long route from a save, a cutscene), play it yourself and let
`tools/perf-watch.py` look at the running `tos_game` from the outside; it changes nothing in the game or its folders.
Start the game (from the launcher or by hand), then in a terminal:

```
tools/perf-watch.py            # the newest tos_game of yours; --pid N to choose; output in /var/tmp/perf-watch-<time>/
```

Every second, one line of `watch.csv`: CPU use of the process and of its four busiest threads by name (the main thread is
the guest CPU, parser and renderer; one thread at 100% while the game is under 60 fps means it is CPU-bound there), resident
memory, and busy percentage and VRAM of each AMD GPU. Press **Enter** while the slow moment is on screen: the line gets a
`MARK` and `perf record` samples the process for 8 s (`--perf-seconds`; user space only, flat profile, no root needed:
`perf_event_paranoid` 2 refuses call graphs); `perf-N-hot.txt` lists the hottest functions of that moment. Press Enter again
at a fast moment to compare. Ctrl-C prints a summary (seconds with a thread over 90% of a core, GPU peaks). Note the clock
times of what is on screen as you go, they line up with the CSV.

## Capturing a slow moment yourself (a cutscene, a battle)

A dip the player sees but a script cannot reach (a scene far into a save) is captured in the player's own session, from a
terminal, with the instance's own files; nothing is written outside the instance and the capture folder:

```
cd INSTANCE/data                                    # the launcher's data folder of the game
mkdir -p ~/capture
RECOMPLAUNCHER_DATA=$PWD GCRECOMP_BENCH=1 GCRECOMP_BENCH_VSYNC=1 GCRECOMP_DIAG_DIR=~/capture \
    ../../../release/tos-start 2> ~/capture/bench.log   # the launcher's games/tos/release folder
```

`GCRECOMP_BENCH_VSYNC=1` keeps the vsync setting, so the numbers are those of normal play. Play to the scene; at a moment when the
picture is slow press **F10** (a bundle `diag-N-YYYYMMDD-HHMMSS` lands in `~/capture`, its `summary.txt` counts draws, vertices, EFB
copies, alpha-blended draws and features of that frame) once in a slow moment and once in a fast one of the same scene. Keep
`bench.log`, the `diag-*` folders and a note of which was which. The reading, from `bench.log` (one line a second, `clock=` matches
the bundle names):

| In the slow seconds | It means |
| --- | --- |
| `fps` near 30, `idle` 30% or more, `retrace` 59.9 | the game halved its rate: a frame cost more than 16.7 ms of the main thread. Look at `parse_ms`, `draws`, `verts` (decode and lighting), `texdec`/`textexels` (textures decoded again), `efbmem`/`readback_ms` (EFB copies read back), `memops` and `dispatch` (guest code) |
| `fps` below 60, `idle` near 0, `cpu` near 100% | the main thread is the limit |
| `fps` below 60 and `cpu` low, `swap_ms` large | the wait is in the swap: the display/vsync, not the game |
| `blended` and `tevstages/draws` high with low `cpu` | fill-rate bound on the GPU (large translucent layers) |
| `texdec` high in every second of the scene | a texture is rewritten every frame (a movie, an EFB copy) or sampled with palettes beyond the 16 kept (`GP_TRACE_TEX=1` says which) |

(`blended=`, `tevstages=` and `clock=` and the extra bundle counts exist from the release after rc.12.)

## Store guard: keeping released textures (#80)

The store guard counts registrations per 32-byte block, so registering and releasing a texture walks all of its blocks. A game closes about
four batches per frame (one per `GXDrawDone`; Tales of Symphonia, late-game battle) and draws the same textures the next frame: released at
once, they were walked again every frame (866 million blocks in a 140 s run of that battle). The guard now keeps the textures of the last 8
released batches: 131 million blocks, no store waited for it. A store that meets one of them drops it at once and waits for nothing.

Replay of the battle (`GP_RECORD`, 40 frames, 10 572 draws a frame; 9800X3D pinned to 2 cores / 4 threads, Raphael iGPU), four alternated
runs each: parse 2.1-2.5 ms -> 1.7-1.8 ms a frame, wall 2.3-2.7 -> 2.0-2.1 ms, same vertex hash and pictures. The live game on that
machine holds 60 images/s before and after and its `parse_ms` does not show the difference.

Same battle live on Windows (i7-6700K, GeForce GTX 980, about 182 s of heavy seconds a run, two alternated runs each): 59.9 images/s
(median and 10th percentile) before and after, `parse_ms` 183-184 -> 170-171 per second, no store waited. A laptop CPU was not measured.
