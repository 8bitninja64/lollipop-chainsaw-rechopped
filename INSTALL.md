# Installation

You need your own copy of the game: **Lollipop Chainsaw (USA, Europe) (En,Fr,De,Es,It,Pt,Ru)** for the
Xbox 360, as a disc image (`.iso`) or an extracted disc folder. The game code is built from it on your PC, once.
Other releases of the game do not work: the launcher checks and tells you.

## Windows

Windows 10 or 11 (64-bit) and a graphics card with Direct3D 11 and current drivers. Nothing else has to be
installed, and the setup needs no internet connection.

1. Download `LollipopChainsaw-windows-x64.zip` and extract all of it into a new folder you can write to (not
   `Program Files`). Do not start the game from inside the ZIP.
2. Run `LollipopChainsaw.exe`. The Lollipop Chainsaw Launcher opens.
3. Choose your disc image. The launcher builds the game code, which takes about 5 to 10 minutes on a
   recent processor.
4. Optional, recommended: let the launcher prepare the shaders. It takes 15 to 20 minutes and up to 600 MB, and
   removes most of the short hitches when something appears for the first time.
5. Press **Play**.

Windows may warn about an unknown publisher, because the program is not signed. To check your download,
compare `Get-FileHash .\LollipopChainsaw-windows-x64.zip` with the `.sha256` file of the release.

## Linux and Steam Deck

**Experimental:** tested only on Windows' Linux subsystem, not on a real Linux PC or Steam Deck.
It needs a 64-bit system with glibc 2.35 or newer (Ubuntu 22.04, Debian 12, SteamOS 3.5 or newer), Vulkan
drivers and `python3`, which SteamOS and most desktop systems already have. The compiler is included.

1. Download `LollipopChainsaw-linux-x64.tar.xz` and extract it:
   `tar xf LollipopChainsaw-linux-x64.tar.xz`
2. Run `./LollipopChainsaw` in the extracted folder, then follow the steps above from step 3.

On a Steam Deck do this in Desktop Mode. To play in Gaming Mode, add `LollipopChainsaw` to Steam as a
non-Steam game.

## Playing

- **F1** or **Esc**, or **Back + Start** on a controller: settings, cheats and updates. The game pauses.
- **Alt+Enter** or **F11**: full screen.
- The game's own **Options > Recomp Settings** has the same settings.
- Start with 1080p and 60 FPS, and raise them when the game runs well.
- `LollipopChainsaw --no-launcher` starts the game without the launcher.

## Your files

Settings are in `LollipopChainsaw.ini` beside the program. Saves, the built game code and shaders are in the
`user` folder beside it. If the game was used without the launcher before, they are in
`%APPDATA%\LollipopChainsawRecomp` (Linux: `~/.local/share/LollipopChainsawRecomp`) instead.

## Updating

The launcher and the F1 menu tell you about new releases and install them. Test versions marked
"pre-release" are not offered by default: download them by hand, into a new folder. To take saves along, copy the `user`
folder and `LollipopChainsaw.ini` over. After an update the game code may be built again.

## Cheats

Medals, unlocks and purchases made with cheats stay in your save when it is written, and switching the cheats off
does not take them back. Keep a copy of your `user` folder before you try them.

## Reporting a problem

Read [KNOWN_ISSUES.md](KNOWN_ISSUES.md) first, then open an issue with the version (F1 > About), your system,
graphics card and driver, the settings and cheats in use, the stage, and what you did. For flicker, a short video helps.
The log of the last start is `LollipopChainsaw.log` in the `user` folder. It can contain folder names from your
PC, so read it before you share it. Never upload disc images, game files, the built game code or saves.
