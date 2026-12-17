# Settings and the overlay in the GameCube runtime

What is shown and edited in the game, and by the launcher, is described by the **game's `recomplauncher.json`** (the `config` and `settings` parts), not by this runtime. The in-game menu is the separate [To-Recomp/overlay](https://github.com/To-Recomp/overlay) project, the same for every console of every game: it reads the manifest, edits the configuration files in place, and tells the program (here, `gp::overlay_glue`) when a file changed. See that project's `docs/MANIFEST.md` and `docs/UI.md`.

This page covers what the GameCube runtime does with it.

## Wiring

- `gp::Config::data_dir` (or `RECOMPLAUNCHER_DATA`): the instance's data folder, where `settings.toml` and `input.toml` live.
- `gp::Config::manifest` (or `TOREC_MANIFEST`): the game's `recomplauncher.json`. Without one there is no overlay and the runtime reads the files (or the defaults) as usual. The release's start script exports `TOREC_MANIFEST`.
- Build: `GCRECOMP_OVERLAY_DIR` (default `../overlay`) is the overlay checkout; without it the runtime builds with `GCRECOMP_NO_OVERLAY`. `GCRECOMP_OVERLAY=OFF` does the same.
- `src/gp/overlay_host.cpp` is the runtime's side of the overlay's `Host`: it lists gamepads and audio devices, captures a key or a button for a rebinding (`gp/bindings.h`), suspends the pad while the menu is open, and re-reads the configuration when the overlay writes a file.

## What the runtime reads

The runtime applies these keys live (the settings overlay and the launcher write them; the runtime never does). A missing key gives the default; a wrong value is reported on stderr and falls back to the default of that key. They are the keys of the shared settings fragment of the overlay (`packaging/settings-manifest.json` there), so a game that merges it shows them.

`settings.toml`:

| Table | Key | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `[video]` | `fullscreen` | bool | `false` | full screen or a window (`RECOMPLAUNCHER_MODE=bigpicture` forces full screen for one run, not saved) |
| `[video]` | `vsync` | bool | `true` | wait for the screen's refresh (never during a `GCRECOMP_BENCH` run) |
| `[video]` | `aspect` | `"fit"` \| `"stretch"` \| `"wide16x9"` \| `"wide21x9"` \| `"widescreen16x9"` \| `"widescreen21x9"` | `"fit"` | `fit`: 4:3 with bars; `stretch`: fills the window; `wide16x9` / `wide21x9` stretch the 4:3 picture into the largest box of that shape; `widescreen16x9` / `widescreen21x9` (experimental) use that box too, but every projection is narrowed by the 4:3-to-box ratio: the 3D scenes show more at the sides, the 2D layers (HUD, menus) are drawn as a 4:3 picture in the middle instead of stretched, their full-width backdrops (fades, the save menu's background) still fill the window |
| `[video]` | `stats` | `"off"` \| `"fps"` \| `"detailed"` | `"off"` | frame rate, or frame rate with frame time and 1 % low (drawn by the overlay) |
| `[graphics]` | `texture_filter` | `"game"` \| `"linear"` \| `"nearest"` | `"game"` | `game`: each texture as the game asks; `linear` / `nearest`: one filter for all of them |
| `[graphics]` | `anisotropy` | `1`, `2`, `4`, `8`, `16` | `1` | anisotropic filtering; used when the driver offers it (`[GL] anisotropic filtering` in the log); another value reads as `1` |
| `[graphics]` | `scaling` | `"smooth"` \| `"sharp"` \| `"sharp_bilinear"` \| `"bicubic"` | `"smooth"` | how the finished picture is scaled to the window: bilinear; nearest-neighbour (hard pixel edges, not the same as sharpening); bilinear that keeps the texels whole except for a one-pixel ramp; Catmull-Rom bicubic |
| `[graphics]` | `integer_scale` | bool | `false` | the picture is drawn at the largest whole multiple of its size that fits its box, centred (a smaller window keeps the box) |
| `[graphics]` | `internal_scale` | `1`..`4` | `1` | the game is drawn at this many times its own 640x528 (a frame boundary applies it). What the game reads back (EFB copies to memory) stays native: the central sample of each native pixel |
| `[graphics]` | `anti_aliasing` | `"off"` \| `"fxaa"` | `"off"` | FXAA over the finished picture |
| `[graphics]` | `sharpen` | float 0..1 | `0` | contrast-adaptive sharpening (AMD CAS' formula) of the finished picture; 0 = off |
| `[graphics]` | `refresh_target` | text | `""` | the refresh rate of the display, as the overlay writes it (`"144 Hz"`; a bare number works; empty or below 90 = off): pictures made from two frames fill it up (docs/FEATURES.md, "Frame interpolation"); with V-Sync on it is held to the display's current rate |
| `[graphics]` | `movie_deinterlace` | bool | `true` | the combed moving edges of the movies (an interlaced source) are rebuilt (docs/FEATURES.md, "Movies") |
| `[graphics]` | `movie_upscale` | bool | `false` | each movie picture is enlarged to twice its size with Catmull-Rom before it is drawn |
| `[graphics]` | `remove_depth_blur` | bool | `false` | field maps (not the world map): the game's depth-of-field pass, which blurs the scene behind the characters, is not drawn (docs/FEATURES.md) |
| `[audio]` | `volume` | float 0..1 | `1.0` | the perceived volume: the gain is its square |
| `[audio]` | `device` | string | `""` | playback device name; empty = the system's default |

The speed, capture, memory card, cheats and play-time keys (`[speed]`, `[capture]`, `[memory_card]`, `[cheats]`, `[play]`) are in [FEATURES.md](FEATURES.md). The overlay's own keys (`[overlay] language` and `scale`) are in its `docs/MANIFEST.md`.

`input.toml`:

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `glyphs` | `"GameCube"` \| `"Xbox"` \| `"Nintendo"` \| `"PlayStation"` | `"GameCube"` | which controller's button names the overlay shows |
| `stick_deadzone` | float 0..0.5 | `0.125` | fraction of a stick's travel read as centred |
| `[keyboard]`, `[gamepad]` | one key per GameCube control | see below | what drives each control |

A binding value is names joined by `|` (`a = "Return|Z"`), or a TOML array of strings; an empty string means "not bound". An unknown key or button name makes the runtime ignore both tables of that read (the previous bindings stay, or the defaults at start) and say so on stderr.

### The 20 GameCube controls

| Key | Control | Keyboard default | Gamepad default |
| --- | --- | --- | --- |
| `a` | A | `Return\|Z` | `A` |
| `b` | B | `X\|Backspace` | `X` |
| `x` | X | `C` | `B` |
| `y` | Y | `V` | `Y` |
| `start` | Start | `Space` | `Start` |
| `z` | Z | `W` | `RB` |
| `l` | L | `Q` | `LT\|LB` |
| `r` | R | `E` | `RT` |
| `dpad_up` `dpad_down` `dpad_left` `dpad_right` | D-pad | `Up` `Down` `Left` `Right` | `D-pad Up` ... |
| `stick_up` `stick_down` `stick_left` `stick_right` | Control stick | `Up` `Down` `Left` `Right` | `Left Stick Up` ... |
| `cstick_up` `cstick_down` `cstick_left` `cstick_right` | C-stick | none | `Right Stick Up` ... |

The pad defaults put the GameCube's buttons where they sit on the pad. The file names the pad's positions Xbox-style (A south, B east, X west, Y north), so GameCube A is `"A"`, GameCube B (the small one to the lower left) is `"X"`, GameCube X is `"B"` and GameCube Y is `"Y"`.

Names: keyboard = SDL key names (`Return`, `Space`, `Left Shift`, `Keypad 4`...); `F1` (the overlay) and `F10` (the diagnostic bundle) are refused. Gamepad = the launcher's vocabulary: `A` `B` `X` `Y` (`Cross` `Circle` `Square` `Triangle` are read as A B X Y), `LB` `RB`, `LT` `RT`, `Start`, `Back`, `Guide` (reserved: opens the overlay), `L3` `R3`, `D-pad Up/Down/Left/Right`, and `Left Stick Up/Down/Left/Right`, `Right Stick Up/Down/Left/Right`, and the back paddles `Right Paddle 1`, `Left Paddle 1`, `Right Paddle 2`, `Left Paddle 2` (an 8BitDo Ultimate 2's `R4`, `L4`, `PR`, `PL` are read as these four). That controller only sends its paddles in DInput mode (hold B while switching it on; in XInput mode, its default, no program can see them). `Misc 1` to `Misc 6` and `Touchpad` are the other buttons SDL knows (a share or capture button, a DualSense's touchpad click), and `Joystick Button 0` to `Joystick Button 31` the raw buttons of a controller that SDL's mapping gives no gamepad button to. The overlay's capture finds all of them: it tests every input a pad has, not a fixed list of buttons.

The manifest block that lists these 20 controls for the launcher and the overlay is the overlay's `packaging/bindings-gamecube.json`.

A controller with unusual buttons: `GCRECOMP_INPUT_TRACE=1` prints one `[input-trace]` line per key, mouse button, joystick button or hat, and gamepad button the window receives (`gamepad button paddle1`, `joystick button 12`...), which shows what a button sends before any binding is written.
