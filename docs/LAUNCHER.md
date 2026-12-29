# The launcher

Release packages carry the game's own launcher, `launcher.exe` (Linux: `launcher`). It is an unmodified
[Recomp Hub](https://github.com/8bitninja64/recomp-hub) release (GPL-3.0-or-later; `LICENSE-launcher.txt` and
`THIRD_PARTY_NOTICES.txt` beside it), described by [recomp-hub.toml](../recomp-hub.toml). Players see it as
"Lollipop Chainsaw Launcher". No part of it is in this repository.

## What players get

- Starting `LollipopChainsaw` opens the launcher: choose the disc, build the game code once with a
  progress bar, optionally compile all shaders ahead of play, then Play.
- Settings, controller buttons, cheats and graphics presets, written to the same `LollipopChainsaw.ini`
  as the F1 menu and **Options > Recomp Settings**.
- Updates, Safe Mode (original picture, no cheats, for one start) and diagnostics.
- **F1 > Open Launcher** closes the game and goes back to it.

The game never needs it: `LollipopChainsaw --no-launcher`, or with a disc as argument, starts the game
itself, and so does a folder without `launcher.exe`. `LOLLIPOP_NO_LAUNCHER=1` does the same for scripts.
Both ways share saves, settings, compiled code and shaders.

Where the data is: a first setup in the launcher puts an empty `portable.txt` next to the program, which
keeps saves, compiled code and shaders in `user/` there. When the player already has data in the usual
folder (`%APPDATA%\LollipopChainsawRecomp`, Linux `~/.local/share/LollipopChainsawRecomp`), or without
`portable.txt`, the game uses that folder.

## The game's side

| Command | What it does |
| --- | --- |
| `--prepare --disc=<disc>` | Checks the disc, compiles the game code, writes `game_code.ready` |
| `--launcher-art --disc=<disc>` | Writes `launcher/` in the user data folder, then `launcher/ready` |
| `--compile-shaders --disc=<disc>` | Fills `shadercache/`, the same job as F1 > Graphics |
| `--version` | Prints the version |

The steps open no window and ask nothing. They print `progress <0-1> <text>`, and for a disc that is not
the game `wrong-input game <reason>` (exit code 2). Code: `app/boot.cpp`, `runtime/host/launcher_link.*`.

The launcher's logo, background and menu lettering (`runtime/host/launcher_art.cpp`) and those of the F1
menu (`menu_look.cpp`) are made on the player's PC from the player's own disc. They are never part of a
package; `verify_package.py` and `package_linux.sh` refuse them.

`RECOMPLAUNCHER=1`, set by the launcher, switches off the game's own updater: never two updaters on one
folder.

## Packaging

```powershell
powershell -ExecutionPolicy Bypass -File tools/package.ps1 -RecompHub (python -I tools/fetch_recomp_hub.py windows) -Zip
```

On Linux: `RECOMP_HUB_DIR=$(python3 -I tools/fetch_recomp_hub.py linux) sh tools/package_linux.sh <build dir>`.
The script downloads the pinned release and checks its SHA-256. Without it the package has no launcher
and is not for a release.

## Changing it

- `tests/test_launcher_manifest.py` compares every default and key in `recomp-hub.toml` with
  `runtime/host/settings.cpp`. Run it after changing a setting on either side.
- The launcher takes at most 64 option rows and refuses unknown keys: always open the packaged launcher
  before a release.
- The colors in `[theme]` and the palette in `runtime/host/menu_look.h` belong together.
- Never change Recomp Hub for this game, and never copy its source here.
