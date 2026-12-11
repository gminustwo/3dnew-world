# RecompLauncher

3DNewWorld supplies its own setup and settings profile for RecompLauncher: [`recomplauncher.json`](../recomplauncher.json)
at the root of the repository, a plain file to edit by hand (the same layout as PrimeRecomp's). With it, RecompLauncher
sets the game up from the player's own copy (Easy Setup), shows 3DNewWorld's settings on the game's page and backs up
its saves.

## Setup

Choose your own **Super Mario 3D World + Bowser's Fury, version 1.0.0 (the cartridge's) or 1.2.2 (updated)**: the
folder holding its extracted `exefs` and `romfs`, or a `.nup` file of them. 3DNewWorld takes only those, and no keys;
game packages (NSP, XCI) are refused.

The profile has no version check of its own: RecompLauncher's `nup_build_id` takes one build, and 3DNewWorld plays two.
The setup step checks the copy instead. When the copy can't be used (another version, files missing, no game files, a
package), its last line is `wrong-input game <reason>`, and Easy Setup asks for another copy with that reason.

The setup step copies the game files into 3DNewWorld's data folder and builds the game code from them (a few minutes,
once). The launcher sets no time limit on the step. Cancelling preserves saves, and retrying reuses the files already
checked.

Windows uses the installation folder for settings, saves and the prepared game files; Linux uses
`$XDG_DATA_HOME/3dnewworld` (normally `~/.local/share/3dnewworld`). The profile doesn't pass these paths: the game
picks the same folders itself (`runtime/paths.c`), and the profile lists both places, using the Windows one when
`3dnewworld.exe` is next to it. Preparation creates a full default `3dnewworld.ini` only when none exists. Existing
settings are kept, and RecompLauncher edits the same file that the F1 menu does.

Play goes directly into the game, once its shaders are built. Big Picture opens it fullscreen without saving that
over the player's own window setting.

Only the `save` folder is declared for backups and cloud saves. Game files, caches and the game code are left out.

## Command line

```text
3dnewworld --prepare --game=<folder or .nup> [--done=<file>]
3dnewworld --play [--done=<file>]
3dnewworld --preload-shaders
```

The Windows executable and the Linux AppImage take the same options. Both `--game=PATH` and `--game PATH` work.
`--data-root=PATH` picks a data folder for setup and play.

`--prepare` opens no window and returns 0 only when the game is ready. It prints flushed `progress <0..1> <message>`
lines on stdout, and on a failure the reason as its last line (`wrong-input game <reason>` for a copy that can't be
used). Details go to `3dnewworld-setup.log` in the data folder. Invalid arguments return 2; setup failures return 1.

`--done=<file>` is for the profile's `prepare.done`: `--prepare` writes the file once the game is ready, and `--play`
removes it when the game isn't set up any more, so the launcher sets it up again instead of starting it. The profile
names `{data}/3dnewworld.prepared`, in the launcher's own folder for the game, because 3DNewWorld's own files are next
to the exe on Windows and in `~/.local/share/3dnewworld` on Linux, and `prepare.done` is one list for both. With it,
players can delete their extracted copy once the game is set up (the launcher's Free Up Space).

## Packaging and validation

`recomplauncher.json` is the one profile for Windows and Linux. `make dist` copies it next to `3dnewworld.exe`, and
`tools/linux/package.sh` copies it to the AppImage's root (with SquashFS extended attributes off, for RecompLauncher's
reader). Each release also carries it as a file of its own: RecompLauncher's store reads it from there.

`python tools/test_recomplauncher.py` checks the profile: the programs, the data folders, that every setting is a key
`runtime/settings.c` writes to `3dnewworld.ini`, and no keys or packages. Pass `--schema` with the published schema
(https://recomplauncher.com/schema/recomplauncher.json) to validate it (needs `jsonschema`), `--exe` with the program
for headless setup tests on made-up folders (never game content), and `--parser` with `tools/test_launcher_cli.c`
built with `runtime/launcher_cli.c` (on Windows, with `build/rt/platform/windows_rc.o` for the UTF-8 code page).

These tests don't prove a real setup, a launch, controllers or save sync: those need a player's own game.

## What the profile gives players

- Easy Setup: pick the game, the launcher runs `--prepare`, then Play starts `--play`.
- The settings of the F1 menu on the game's page and in Big Picture, grouped (Video, Audio, Controls, Gameplay, Cheats,
  Mods, Updates). The HDR sliders, the GPU clocks and texture dumping are under Show Advanced Options.
- Save backups and cloud saves for the `save` folder.
- The log folder (`logs/`), so a crash report carries the newest log, and buttons to open the save and log folders
  and to clear the shader cache (`cache/`; it's built again on the next start). The game writes its log (one for
  each start, named by its date and time) even though the launcher gives it a file for its output, which gets the
  same lines.
- Looks (ReShade filters) are told the game draws with Vulkan.

To change something, edit `recomplauncher.json` and run `python tools/test_recomplauncher.py --schema <schema>`. A new
setting needs the same key the game writes to `3dnewworld.ini` (`runtime/settings.c`); the test checks that.
