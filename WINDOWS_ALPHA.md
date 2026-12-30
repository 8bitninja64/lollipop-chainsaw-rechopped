# Installation (Windows)

For the current test version, **v0.1.1-alpha** (Windows x64). The Linux package
of the same version is experimental and has not been tried on a real Linux PC; see [KNOWN_ISSUES.md](KNOWN_ISSUES.md).

## Requirements

- Windows 10/11 x64 and a Direct3D 11 GPU with current drivers.
- Your own supported Xbox 360 disc image or extracted disc directory. The supported
  `default.xex` SHA-256 is
  `a687f47d537b011600146c665e59f5d2b4d4243284799d84fee7da45cdd2df26`.
- Python 3.11 or newer, and Visual Studio 2022 Build Tools with **Desktop development
  with C++**, the Windows SDK, and **C++ Clang tools for Windows**. The first launch
  compiles the game module locally. The ZIP alone is not sufficient without these tools.
- Space for your disc, the unpacked kit, and temporary compilation output. A measured
  minimum disk/RAM requirement has not yet been established.

## Install and launch

1. Extract the entire Windows ZIP into a writable folder. Do not run inside the ZIP
   or merge it over an older installation. Keep all included subfolders.
2. Compare `Get-FileHash .\LollipopChainsaw-windows-x64.zip -Algorithm SHA256`
   with the accompanying `.sha256` file.
3. Run `LollipopChainsaw.exe`: the launcher opens. Select your own disc and start the
   preparation; compiling the game code takes several minutes, depending on your CPU.
   No game files are downloaded. `LollipopChainsaw.exe --no-launcher` starts without it.
4. Start with 720p or 1080p and a 60 FPS limit. Increase resolution after checking
   your machine's frame times. 4K60 and higher frame rates are not guaranteed.

On first use, shader compilation can delay scene loading and cause long hitches.
The local shader cache helps subsequent launches; it does not remove all frame-time
spikes. The launcher offers to prepare the shaders beforehand, which removes most of them.

Open settings with **F1 / Esc** or **Back + Start**. **Alt+Enter / F11** toggles
borderless fullscreen. Controllers use SDL3; keyboard/mouse bindings are in settings.

The INI beside the executable stores settings. Saves and the compiled game module
are stored in `user` beside the program after a first setup in the launcher (it creates
`portable.txt`), otherwise in `%APPDATA%\LollipopChainsawRecomp`. Back up that directory before
testing another build or cheats. Do not delete it to troubleshoot rendering.

## Cheats and updates

The Cheats menu includes health/special refills, unlimited medals and Nick tickets,
one-hit kills, upgrades, techniques, shop/cosmetic unlocks and level-select controls.
Switches are off at first and stay as you set them. Grants and unlocks can persist through autosave;
**Disable all cheats does not undo them**. Invulnerable enemies and scripted phases
still apply. Use an independent test save when testing progression.

Alpha updates are manual: the current updater queries GitHub's `releases/latest`
endpoint, not an alpha channel. Extract each alpha into a new folder and retain
your backed-up user directory. Do not rely on the Update menu to discover alphas.

## Reporting problems

Read [KNOWN_ISSUES.md](KNOWN_ISSUES.md) first. Include the build commit/version,
Windows version, GPU/driver, resolution, frame limit, stage/checkpoint, active cheats,
and steps to reproduce. For flicker, attach a short video rather than just a still.
The log of the last game start is
`LollipopChainsaw.log` in the user data folder. Review logs for personal paths before sharing. Do not upload disc images, game
packages, generated code, the compiled game DLL, saves or memory dumps to public issues.
