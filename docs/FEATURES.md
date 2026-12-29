# Player features of the GameCube runtime

What the runtime does for the player besides running the game: speed, captures, cheats, the memory card as a file, play time,
restart. **Every option is a setting of `<data>/settings.toml`**; none is fixed in the code. The overlay's pages
([To-Recomp/overlay](https://github.com/To-Recomp/overlay), its `packaging/features-manifest.json` fragment, merged into the game's
`recomplauncher.json`) and the launcher show and write those settings; the runtime reads them (`settings.h`) and applies them while
the game runs. The runtime's own pages (`src/gp/overlay_host.cpp`) only describe state and start actions; they own no option.

The code is in `src/gp/runtime_features.cpp` (nothing in it depends on the overlay), with the pure parts apart and tested:
`png.cpp`, `gecko.cpp`, `ffmpeg_cmd.cpp`, `src/os/card_tools.cpp`.

## Speed

Hold a key or a pad button: the game runs faster or slower while it is held.

| Key (`[speed]`) | Default | Meaning |
| --- | --- | --- |
| `fast` | `2` | factor while the fast-forward input is held, 1 to 16 |
| `slow` | `0.5` | factor while the slow-motion input is held, 0.05 to 1 |
| `audio` | `true` | `false` mutes the game while it runs at another speed |
| `fast_key`, `slow_key` | `"Tab"`, `"CapsLock"` | SDL key names joined by `\|` |
| `fast_pad`, `slow_pad` | `"R3"`, `"L3"` | pad inputs, as the bindings in `input.toml` name them |

The factor shortens or stretches the video retrace (`vi::RetraceTimer::set_speed`), which paces nearly every game: its frames, its
logic, what waits for a retrace. Time read from the clock (`OSGetTime`, alarms) and the audio are not scaled: the sound keeps
playing at its own rate, which is why `audio = false` exists. V-Sync is released while the game runs faster than normal, or it would
hold it to the refresh rate. Nothing happens while the overlay is open. For runs nobody watches, `GCRECOMP_SPEED=F` (0.05 to 16) sets the factor of the whole run and the input script's `speed F` command changes it during the run (docs/INPUT_SCRIPT.md); the sound is not at the right pitch or length at another speed.

## Capture

| Key (`[capture]`) | Default | Meaning |
| --- | --- | --- |
| `screenshot_key`, `video_key` | `"F12"`, `"F11"` | SDL key names (`F1`, `F8`, `F9`, `F10` are the runtime's) |
| `screenshot_dir`, `video_dir` | `""` | empty: `<data>/screenshots`, `<data>/videos` |
| `ffmpeg` | `"ffmpeg"` | a name found in the PATH, or a full path |
| `video_crf` | `23` | quality, 0 (best) to 51 |

A screenshot is the window as presented, without the overlay, written as a PNG (`png.cpp`: no dependency, fixed Huffman codes) by a
worker thread. A recording starts and stops with its key (or the overlay's button): the frames go to ffmpeg's standard input and come
out as an MP4 at 60 images a second, timed by the clock they arrive on. The encoder is picked from `ffmpeg -encoders`: libx264, else
libopenh264, else mpeg4 (`crf` is read as x264's crf, a bitrate for OpenH264, a quantizer for mpeg4). The sound is not recorded. A
slow encoder loses frames, never holds the game up; a window resized during a recording skips frames. `ffmpeg` missing or without an
encoder is said on the Capture page.

`tests/features_check.cpp` (`SDL_VIDEO_DRIVER=offscreen ./features_check`, not run by ctest) presses both keys on a real offscreen
window and checks the PNG and the MP4 with `ffprobe`.

## Cheats

Dolphin-style game INI files in `cheats/` (or `[cheats] folder`): the runtime reads `GAMEID.ini` for the id the game wrote at
0x80000000 (the 6 characters, the first 4, or the first 3: `GQSFAF.ini`, `GQSF.ini` or `GQS.ini`, the family of a game's releases). The `[Gecko]` codes are listed on the Cheats page; the ones that are on
(`[cheats] enabled`, names joined by `|`, written by the page) are applied to guest memory once per retrace.

**Built-in cheats.** A program can ship its own: `gp::Config::builtin_cheats` is a list of INI texts by game id (3, 4 or 6 characters, matched like the
file name). Their codes come first on the page, marked "Built in", are turned on and off like the others (`[cheats] enabled`) and cannot be deleted; a code of
the player's with the name of a built-in one is ignored. tos-recomp compiles `cheats/GAMEID.ini` of its repository into the program (CMake) for this. Only
codes checked against the running game belong there: nothing is taken from other cheat collections.

**Anchors: one file for every release.** A game that keeps its state in a structure it allocates on its heap has it at a different address in each release,
while its size and layout stay the same. A cheat file says how to find it with a comment line (Dolphin reads it as a comment):

```
#@anchor save ref=0x805C0AC0 cell=0x1FA0 expect=0x0:4:0-9999999 expect=0x2CA:2:0-9999
```

`ref` is the address of the structure's first byte as the file's codes write it (one release's); `cell` is the size of the OS heap cell that holds it, header
included (next, previous, size, then padding to 32 bytes); each `expect=OFFSET:WIDTH:LO-HI` is a value (1, 2 or 4 bytes, big-endian) that the structure must hold,
so another cell of the same size is not taken for it. The runtime looks for that cell in the 24 MB of RAM (once, then it only checks the header and the values
each frame; a missing one is looked for again once a second) and runs the codes of the file with the addresses inside `[ref, ref + cell - 32)` moved by the
difference. Three rules keep it safe: **every address of a code in a file with an anchor must lie inside a declared structure** (the code is refused otherwise,
so nothing can be written at a fixed address of one release); an anchor line the runtime cannot read refuses every code of its file; and when no cell fits, or
more than one does, the codes do nothing and the log says which (`[features] anchor "save": ...`), the Cheats page showing them as unavailable. How to find the
cell and its fields in a release you can run: record a scene (F9, `docs/BENCHMARK.md`), then `tools/gprec-ram.py FILE find 2 290,36` (the values you see on screen) and
`tools/gprec-ram.py FILE dump ADDR LEN`; the heap cell is the 32 bytes before the structure.

The Cheats page also edits the file: **Add a code** takes a name and the Gecko lines pasted on one line (pairs of 8 hex digits, any
separator) and appends `$Name` and the lines to the `[Gecko]` section of `GAMEID.ini` (created when missing; a name is unique,
cannot have `|` or a line break); **Delete a code** (asks twice) removes it from the file and turns it off. The folder is shown with
Open / Default buttons; another folder is `[cheats] folder`. The same Open / Default rows exist for the screenshot, video,
import and export folders, and the Capture page shows the ffmpeg program (editable, default `ffmpeg`) and the encoder it would use.

Supported types (`gecko.h`): 8, 16 and 32-bit writes and fills (`00`, `02`, `04`), string writes (`06`), serial writes (`08`),
the 32 and 16-bit conditions (`20`..`2E`, nested, closed by `E0` or `E2`) and `F0`. A code with anything else (the assembly
insertions `C0`/`C2`, pointers, registers, Action Replay) is listed as not supported and never applied. A false condition skips up
to its endif.

## Memory card

The card image is the file the game's CARD calls work on. The page (`card_tools.cpp`) reads it as a file:

- what is on it (the saves, the free blocks) and a **.gci export** of each save, or the whole card as a Dolphin **.raw**, into
  `[memory_card] export_dir` (default `<data>/export`);
- **import**: every `.gci` in `[memory_card] import_dir` (default `<data>/import`) is put on the card at the next start, and moved to
  `imported/`; one that cannot go on (card full, same save already there) stays and is logged;
- **backups**: a copy of the card is made at every start in `<data>/backups`, `[memory_card] copies` of them kept (0 = none); a copy
  can be scheduled for **restore**, applied at the next start (the card as it was is copied first).

The imports, the restore and the backup run once, just before the game first opens the card (`set_card_prepare_hook`), never under it.

## Graphics

`[graphics]` in `settings.toml` (docs/SETTINGS.md); the overlay's Video page has them all, and a change applies at once.

- **Textures**: `texture_filter` replaces every texture's filter (nearest, linear), `anisotropy` asks the driver for x2..x16. The game draws most of its
  2D at the picture's own size and has few mipmaps, so both change little on their own: the blur of a small picture comes from the last step, `scaling`.
- **Scaling** of the finished picture: `smooth` (bilinear), `sharp` (nearest: pixels), `sharp_bilinear`, `bicubic`. `integer_scale` keeps whole multiples.
- **Internal resolution** (`internal_scale` 1..4): the EFB texture and depth buffer are that many times larger; viewport and scissor follow. The game
  only reads the EFB back through copies (to texture memory, to the diagnostics): they take the central sample of each native pixel (`read_efb_region`,
  the copy shader's `u_scale`), so they are what the game would get at 1x. Effects the game builds from such a copy (blur, reflections) stay native-size.
  The size changes at a frame boundary, the EFB being cleared. The copy filter (`GP_COPY_FILTER`, a debugging option) is for 1x only.
- **Anti-aliasing** (`anti_aliasing = "fxaa"`) and **sharpening** (`sharpen`): one last pass over the finished picture, through a texture of its size.
- **Widescreen picture shapes** (`aspect = "widescreen16x9"` or `"widescreen21x9"`, experimental; they replaced the `widen_view` key): the x scale of every projection is multiplied by 4:3 over the aspect's shape
  (`g_projection_x_scale`, read where the parser transforms vertices), so the 4:3 picture stretched to the window shows the scene's sides instead of
  distorting it. The 2D layers (HUD, menus, movies) get the same narrowing: they are drawn as a 4:3 picture in the middle, not stretched. The
  exceptions are the backdrops (`keeps_full_width`), which are not narrowed and fill the window: every draw textured with a copy of the scene the game made
  a moment before (the background of the save menu, the shards and ripples of the battle transitions, the results screen) and every untextured draw that
  reaches the picture's left or right edge (a fade, a tint, the lines of a gradient veil). Movies and other pictures stay 4:3. The game's own culling is unchanged, so objects at the
  new edges of a 3D scene can appear suddenly.

- **Depth blur** (`remove_depth_blur`): on the field maps the game blurs the scenery behind the characters (a depth of field). After the scene is copied to a
  texture, it draws that copy back as two full-screen quads, a little larger than the picture and half transparent, each tested against the scene's depth
  (compare on, no write): what lies behind that depth is drawn again, offset and blended. The option drops those draws (`is_depth_blur_pass`: an orthographic
  quad of map 0 = the last copy, depth test on and not writing), so the picture stays sharp. The world map draws its copy back with the depth test off and is not touched.

- **Movies** (`movie_deinterlace`, `movie_upscale`): the game decodes a movie by its own code into one RGBA8 texture of at least 640 x 200 texels (640 x 336
  for the opening of Tales of Symphonia) and draws it as a single quad, so the renderer only ever sees that picture (`movie_filter.h`; `is_movie_texture`).
  *Deinterlace*: the source is interlaced, so a moving edge combs (and in the opening one field is darker than the other, block by block). A pixel that
  sticks out of the lines above and below it by more than 10 of 255, with its neighbours to the left and right, becomes the 1-2-1 blend of itself and them;
  everything else is left alone, so still parts keep their detail. It uses one picture only, not the neighbouring frames, so a moving edge is softer than a
  temporal deinterlacer would leave it. *Upscale*: the picture is enlarged to twice its size
  (Catmull-Rom) before it is uploaded, so the window's scaling starts from a sharper picture; it costs about 10 ms of one core per picture.

- **Frame interpolation** (`refresh_target = "144 Hz"`, empty = off): the game draws about 60 pictures a second; on a faster display the renderer fills the display's
  refresh rate. The overlay's list is the usual refresh rates from 90 to 360 Hz (90, 100, 120, 144, 165, 180, 200, 240, 280, 300, 360; fixed, since SDL under Wayland reports only the desktop's current rate); a pictures-per-frame multiplier is not
  chosen, it follows: rate / the game's measured rate (144 / 60 = 2.4: two or three pictures per frame of the game, in turn; a game that drops to 45 fps gets 3.2).
  The finished window picture (after the scaling and post passes, before the overlay) of the frame and of the one before are reduced to a quarter of their size; for
  each texel a motion vector is searched by block matching (3 x 3 texels, within 3 texels, so about 12 pixels, with a small bias to stay still); each picture is drawn
  from both frames at its time between them, each moved by its share of the vector (bilinear on the vectors). Where the two moved pictures disagree (something appears,
  a cut, a sprite's own animation) the nearer frame is shown as it is, so there are no ghosts but those parts keep the game's own rate. The real picture is never shown
  alone: the pictures of a frame are made when the game's copy to the XFB is met, and shown by the GL thread between the records of the next frames (`interp_poll`, a
  hook of the queue's consumer loop, called before each record and while it waits), one every 1/rate seconds, so the thread is never held for a whole frame and the game
  is not slowed (a first version showed them from the copy itself with the thread blocked in the swaps, and the game, which waits for what the thread has drawn, dropped to
  30 frames a second). The option adds one frame (16.7 ms) of delay. At most one picture waits when a frame arrives (more would be a lag that never goes away), and if
  this thread is more than three frames behind what is waiting is dropped. With V-Sync on each swap waits for the refresh, so the rate is held to the display's current one
  (a swap is started 0.7 ms before the refresh it is for); with V-Sync off the pictures keep a steady grid. It is off while the speed is changed (fast-forward, slow motion)
  and without the two-stage queue. Screenshots and recordings contain the real pictures only. The frame rate of the overlay's statistics counts the pictures put on the screen, the interpolated ones included (about 144 with a 144 Hz target), not the game's own frames.
  Limits: the search covers motions up to about 12 pixels of the window per frame, a larger one (a quick camera turn) shows the nearer frame; thin moving lines can break up;
  the reduced pictures use the window's size, so a large window costs more; the option does not change the display's mode (it cannot make a 60 Hz screen show more).
  The offered rates are what SDL reports for the display at its current size: on Wayland that is only the rate the desktop runs at now (to change it, change the desktop's mode). `GCRECOMP_INTERP_TRACE=1` prints once a second the game's frames, the lag, the period, the rate and the pictures waiting, and at the start the display's modes. `GCRECOMP_INTERP_DUMP=dir` (with `GCRECOMP_INTERP_DUMP_AFTER=frame`) writes the pictures shown as PPM (`interp_NNN_tTTT.ppm`, T = the time between the frames in percent; 90 files) to check it.

## Play time, restart, bug report

- `[play] seconds`: the time played; the Help page shows it and the overlay writes it once a minute (so up to a minute can be lost).
- **Restart** ends the game and starts it again with the same command line. On Linux a shell waits for the old process to be gone;
  on Windows the new one simply takes longer to start than the old one needs to leave. It works where the game ends through
  `gp::shutdown()` (the shipped `game_main`), not in a binary that `_Exit`s from its retrace hook before calling it.
- **Diagnostic bundle**: the Help page's button does what F10 does (docs/DEBUGGING.md).

## What is not here

Quick saves and rewind (the runtime has no way to save its whole state: guest threads, host handles), mods, and the game's own
language and native cheats (those belong to the game project). The overlay's design has pages for them; they appear when a runtime
supplies them through `Host::sections`.

- **Detailed statistics** (`[video] stats = "detailed"`): next to the overlay's frame rate, frame time, graph of the last frames and lowest frame rates, a card of the
  runtime's figures: the size of the picture drawn and the part of the window it fills; the graphics card's time (a timer query around the game's frames, only while
  the card is shown) and its share of the time; the processor use of the process and of the machine, and the busiest thread (Linux: `/proc`; Windows: no thread);
  the memory of the process; the video memory (NVIDIA: used and total; AMD: free; other drivers: not shown); the draw calls and the textures kept; the interpolation
  factor. A figure that cannot be measured is left out.
