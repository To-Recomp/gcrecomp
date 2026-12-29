# Scripted input (`TOS_SCRIPT`)

A script presses buttons on controller port 1 and waits for events, so a run can drive a game through
menus without knowing at which frame each screen shows up. The engine is `src/gp/input_script.*` (pure,
unit-tested in `tests/input_script_test.cpp` without a window, a device or a disc); `src/gp/input.cpp`
feeds it once per retrace.

```
TOS_SCRIPT='wait-file mov/op; wait 300; press S' ./your_boot ...
TOS_SCRIPT=@script.txt ./your_boot ...             # the script is read from the file
```

`TOS_SCRIPT_FOLLOW=path` names a file the script keeps growing while the game runs: every complete line appended to it is parsed and queued after the commands already there (the run is driven by hand, or by a program that reads the screenshots, without a restart; the file has to exist at the start; a line that does not parse is logged and dropped).

The host program has to call `gp::pump_events()` once per frame, as the boot harnesses do. Everything the
script does is logged on stderr as `[script] frame N: <command>`, and so is every disc file the game opens (`[script] frame N: game opened PATH`), which gives a timeline to write the script against; a wait that gives up logs `timed out`.

## Format

Commands are separated by `;`, `,` or a newline. `#` starts a comment that runs to the end of the line.
Words are separated by blanks. Commands run in order; a *wait* blocks the following commands until its
condition holds, `press` does not block (the button is held while later commands run).

| Command | Meaning |
| --- | --- |
| `press BTN[+BTN...] [hold=N]` | Holds the buttons for `N` frames (default 5) from this frame. |
| `at N` | Waits until retrace frame `N` (1-based, counted from the start of the run). |
| `stick X Y [hold=N]` / `stick DIR[+DIR...] [hold=N]` | Holds the main stick (`X`, `Y` in -128..127, y up; or `up`, `down`, `left`, `right` joined by `+`, which deflect to 100) for `N` frames (default 5): walking. `stick neutral` is a no-op that lasts `N` frames. |
| `cstick ...` | Same for the C-stick (camera). On a Wii game it moves the Wii Remote's pointer (`src/os/wpad_funcs.cpp`): a velocity, 1.6 of the screen's 2 units per second at full deflection and 60 Hz, so `cstick -80 80 hold=90` then a counted `hold` reaches a known point; `press trigger-r` is the Nunchuk Z. |
| `stick-until-file TEXT DIR[+DIR...]... [every=N] [hold=N]` | Like `press-until-file` for the main stick: every `N` frames (default 120) starts holding the next of the listed directions (held `hold` frames, default `N`: walking without a pause), in turn, until the game opens a matching file, then lets go of the stick. Walk in a square until a battle loads: `stick-until-file BTL/BTLlloyd.cab down left down right every=300 timeout=240`. |
| `wait N` | Waits `N` retrace frames. |
| `wait-seconds S` | Waits `S` seconds of wall time. |
| `wait-presented N` | Waits until `N` more frames have been presented to the window. |
| `wait-file TEXT` | Waits until the game opens (DVDOpen / DVDFastOpen) a disc file whose path contains `TEXT`, ignoring case. Only opens after the wait began count; `TEXT` has no blanks. A Wii game opens nothing the host sees (its SDK reads the FST itself): there a file counts as opened when a `/dev/di` read starts in a file other than the previous read's (the path as in the extracted `files/` folder). |
| `press-until-file TEXT BTN[+BTN...]... [every=N] [hold=N]` | Every `N` frames (default 120) presses the next of the listed buttons (held `hold` frames, default 10), in turn, until the game opens a matching file: for a menu that ignores a press made before it is ready, or a dialog that may or may not show (`D A` picks the second entry). |
| `wait-change [T]` | Waits until the picture differs from the one on screen when the wait began by more than `T` (default 0.05). |
| `wait-still N [T]` | Waits until `N` consecutive presented frames each differ from the previous one by at most `T` (default 0.05): the screen has settled. |
| `trace-frame [N]` | Traces the draws of the `N`th next presented frame (default 1, the frame in progress) as `GP_TRACE_FRAME` does (see DEBUGGING.md), so a frame reached by events can be inspected without knowing its number. |
| `speed F` | Sets the speed factor from now on (0.05 to 16; the video retrace comes `F` times as often, see FEATURES.md "Speed"; the held fast-forward key still wins). A long cutscene is waited out at `speed 8`, the part to hear or compare goes back to `speed 1`. `GCRECOMP_SPEED=F` sets the factor of a whole run. Waits in frames (`wait N`) follow the speed, waits in seconds do not. |
| `shot NAME` | Writes the next presented frame as `NAME.ppm` in the screenshot directory (`TOS_SCREENSHOT_DIR` of the harness). |
| `diag NAME` | Asks for a diagnostic bundle of the next presented frame, as F10 does in the window (docs/DEBUGGING.md, "The diagnostic bundle"): the directory `diag-<n>-<time>-NAME` with `diag.txt`, `summary.txt`, the window picture and the EFB at each copy. `NAME` is kept to `A-Z a-z 0-9 . _ -` (anything else becomes `_`). |

Every wait accepts `timeout=SECONDS` (wall time), after which it is considered done, so one missed event
does not hang a run. `wait-change` and `wait-still` also accept `threshold=T` instead of the positional value.

Buttons: `A B X Y Z`, `S` or `start`, `U`/`up`, `D`/`down`, `L`/`left`, `R`/`right` (the single letters
`L` and `R` are the D-pad, as in the first format), `trigger-l`, `trigger-r`. Unknown names are an error.

The first format `FRAME:BUTTON,FRAME:BUTTON` (button held 5 frames) still works; it is `at FRAME; press
BUTTON`.

### The picture comparison

A presented frame is reduced to a 32x18 grid of average luminances. The difference of two pictures is the
mean absolute difference of the cells over full scale (0 identical, 1 black against white). So 0.05 is "a
dialog popped up or a scene changed", not "a sprite moved". The window is read back only while a
`wait-change` / `wait-still` is running, so other scripts cost nothing. The picture is the window's (after
scaling), so a screen saver or a compositor overlay does not matter but the window must be mapped.

### Example: the intro of a game with a start menu

```
wait-file mov/op.h4m timeout=120    # the movie starts
wait 120
press S                             # skip it
wait-still 30                       # the title screen has settled
shot title
press A hold=8
wait-change timeout=20              # the next screen
shot next
```

## Memory card

`GCRECOMP_CARD_IMAGE=path[:size]` inserts a card image in slot A for a host program that did not call
`set_card_image()` itself (a missing file starts as a blank, unformatted card the game offers to format).

## Tools

* `tools/run-scripted.sh`: runs a harness with a script file, a fresh card image, screenshots and a log (`DIR/script-clock.log`: the `[script]` lines with their wall time, to place game events on a `GCRECOMP_DUMP_AUDIO` capture).
* `tools/dump-clock.py LOG FRAME...`: with `GCRECOMP_DUMP_AUDIO` a scripted run logs `[dump] frame N: S s` every 300 frames; this prints the second of the dump a frame (or, with `--opened REGEX`, each file the game opened) is at, to read a fight or a scene on the dump (the frame counter is the dump's clock only at speed 1 and while the run keeps pace).
* `tools/script-from-log.py LOG OUT`: writes the `[script]` log of a run driven by hand (`TOS_SCRIPT_FOLLOW`) as a script that does not count wall seconds: its commands are counted in frames from the file the game opened last (a map, a scene's voice line: `wait-file`), the `press-until-file` loops are written out as the presses they made. Only as good as the game between two events is repeatable: a fight or a scene ending a few frames earlier or later is absorbed at the next event, but a walk past an obstacle that depends on the frame the control came back at is not (a European run of Tales of Symphonia: Dawn of the New World replayed to the lakebed and then lost its way on the walk to the cave). `tests/script_from_log_test.py` checks the conversion.
* `tools/input-scripts/tos-title-music.txt`: the intro movie for 40 s, then the title screen's music (audio checks; needs a formatted card, `--card-in`).
* `tools/guest-stacks.sh PID [DEPTH]`: gdb backtraces of the guest threads of a running harness (guest call chain as `func_XXXXXXXX`).
* `tools/card-check.py CARD [--files]`: independent validator of a card image (checksums, directory, block map, chains); `docs/GAMEPLAY_FINDINGS.md` records what the game writes.
* `tools/save-to-gci.py FILE... [-o DIR]`: converts GameShark `.gcs` and MaxDrive `.sav` saves to `.gci` (`--info` describes them), the input of `card_gci`.
* `card_gci CARD import FILE.gci [--game-code XXXX]` / `card_gci CARD list` (built with the tests, `tools/card_gci.cpp`): puts a `.gci` save into a card image (created and formatted when missing). `--game-code` rewrites the game code of the entry, so a save of another region is visible to the game (a test aid; the game decides whether it accepts the data). The existing `tos-load-save.txt` then loads it from the title menu.
* `tools/run-scripted.sh --script A --script B`: segments run in order; `--card-in FILE` starts from a given card image.
* `tools/input-scripts/tos-load-save.txt` (load a save from the title menu; the save to load is chosen by uncommenting the `NEXT-SAVE` line once per save to skip) and `tos-village-to-field.txt` (from a save in the village of Isélia to the world map; chain them with two `--script` and `--card-in`).
* `tools/input-scripts/tos-classroom.txt`, `tos-first-walk.txt`, `tos-menu.txt`: the next segments (the classroom cutscene, walking, the field menu; the last one is exploratory).
* `tools/input-scripts/tos-diag-classroom.txt`: after `tos-new-game.txt`, asks for a diagnostic bundle of the classroom dialogue (`diag classroom`).
* `tools/input-scripts/tos-new-game.txt`: example, Tales of Symphonia from a blank card to the opening classroom scene (the first dialogue).
* `tools/input-scripts/tos-battle.txt`: Tales of Symphonia from a save (`--card-in`: the memorial circle in Iselia) to a battle on the field map and through it; see docs/BENCHMARK.md ("A battle").
* `tools/input-scripts/tos-vidarr.txt`: from the third save of the owner's card (world map, Temple de Martel) into the temple, the first fights and the boss fight (needs `--card-in`); see docs/BENCHMARK.md ("The first temple boss"). Its menu steps depend on timing: check the `load-confirm` and `w1` screenshots.
