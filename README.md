# Lollipop Chainsaw Rechopped

Experimental native PC recompilation of **Lollipop Chainsaw** (Xbox 360), featuring PowerPC
recompilation, Unreal Engine runtime development, and modern PC enhancements.

The game's PowerPC executable is translated ahead of time to C++ with
[XenonRecomp](https://github.com/hedge-dev/XenonRecomp) and linked against a native runtime that
reimplements the Xbox 360 kernel, XAM, the Xenos GPU (on Direct3D 11) and the audio hardware. Nothing
is emulated instruction by instruction at run time. The runtime started as a copy of the
[Tenchu Z port](https://github.com/8bitninja64/TenchuZ-PC), which follows the architecture of
[The Darkness Recomp](https://github.com/portingpete/The-Darkness-Recomp).

> **Bring your own game.** This repository contains no game code, assets, executables or code
> generated from them. Everything game-specific is produced locally from your own disc image.

## Status: experimental

All seven stages load, render and play in tests on Windows, but nobody has finished the whole
campaign on this port yet. The current test version is v0.1.1-alpha for Windows, with an
experimental Linux package:
[installation guide](WINDOWS_ALPHA.md), [known issues](KNOWN_ISSUES.md). What is left before a full
release is in [RELEASE_READINESS.md](RELEASE_READINESS.md).

| Area | State |
| --- | --- |
| Boot | Disc image read in place, XEX decrypted and decompressed, module compiled from the disc |
| Startup | Logo movies skipped by default (`skip_intro`); title screen ~10 s after launch |
| Menus | Title, Xbox LIVE prompts (answered offline), new save, main menu |
| Gameplay | The prologue and all seven stages load, render and play; saves and checkpoints work. Checked in parts, not as one full playthrough |
| **Remaining work** | A full playthrough, first-use shader hitches, and tests on more hardware |
| Graphics | Xenos command processor, own shader translator (DXBC and HLSL), EDRAM/resolve emulation on D3D11 |
| Audio | 5.1 or stereo: XAudio render driver to XAudio2, XMA decoding with FFmpeg |
| Movies | Bink, decoded by the game itself |
| Input | SDL3 controllers, keyboard and mouse |
| PC features | Launcher with setup, settings and updates (release packages, [docs/LAUNCHER.md](docs/LAUNCHER.md)); resolution scaling up to 4K, 30/60/120 fps or the display's rate, ultrawide, field of view, ambient occlusion, sharpening, MSAA, button remapping, cheats, F1/Esc settings menu and a Recomp Settings page in the game's own Options |
| Linux | Builds and runs (Direct3D 11 through DXVK): title, menus, gameplay, settings and the first-start code build were tested under WSL with a software renderer. **Not yet tried on a real Linux PC or Steam Deck** |

Known rendering gaps: fog and exposure have not been compared with real hardware; memexport is emulated only for the one copy shader the game uses.

## Supported game

| | |
| --- | --- |
| Title | Lollipop Chainsaw (USA, Europe) (En,Fr,De,Es,It,Pt,Ru), Xbox 360 disc (XGD3) |
| Title ID / media ID | 565707D0 / 31BE13D9, disc 1 of 1 |
| `default.xex` SHA-256 | `a687f47d537b011600146c665e59f5d2b4d4243284799d84fee7da45cdd2df26` |
| Imports | `xboxkrnl.exe`, `xam.xex` |
| Toolchain | XDK 2.0.20871 libraries, MSVC 16.0.11886 (C1/C2), LINK 10.0.11886 |
| Engine | Unreal Engine 3 (package file version 813, licensee version 8), Scaleform GFx UI, Bink video |
| Code | 0x82200000-0x82EA4BBC `.text` (12.6 MB), 51,612 functions |

Other regions and releases are not supported: the build refuses a `default.xex` with a different hash.

## Quick start (development build, Windows)

This is for building from source. Playing from a release package: [installation guide](WINDOWS_ALPHA.md).

Requirements: Windows 10/11 x64, Git, Python 3.11+, Visual Studio 2022 (Build Tools are enough) with
*Desktop development with C++* and *C++ Clang tools for Windows*, a Direct3D 11 GPU, and your own disc
image.

```bash
powershell -ExecutionPolicy Bypass -File tools/build.ps1 -Iso "path/to/Lollipop Chainsaw (USA, Europe) (En,Fr,De,Es,It,Pt,Ru).iso"
```

Then run `build/windows-clang/LollipopChainsaw.exe` and pick the disc image (or pass it as the first
argument). Details, release packaging and Linux notes are in [BUILD.md](BUILD.md).

## Documentation

| File | Contents |
| --- | --- |
| [docs/LAUNCHER.md](docs/LAUNCHER.md) | The launcher in release packages, and the game's command line for it |
| [BUILD.md](BUILD.md) | Building, the first-start module compile, packaging |
| [ARCHITECTURE.md](ARCHITECTURE.md) | How the recompiler, game module and runtime fit together |
| [DEBUGGING.md](DEBUGGING.md) | Test automation, tracing, GPU and UnrealScript debugging tools |
| [KNOWN_ISSUES.md](KNOWN_ISSUES.md) | What does not work, or has not been tested |
| [RELEASE_READINESS.md](RELEASE_READINESS.md) | What is left before a full release |
| [DEVELOPMENT_STATUS.md](DEVELOPMENT_STATUS.md), [docs/PROJECT_HANDOFF.md](docs/PROJECT_HANDOFF.md), [ASTRA_HANDOFF.md](ASTRA_HANDOFF.md), [ALPHA_VALIDATION.md](ALPHA_VALIDATION.md) | Dated records of earlier work, kept as history |
| [CLAUDE.md](CLAUDE.md) | Detailed working notes (addresses, fixes, lessons), kept up to date during development |

## Settings and controls

`LollipopChainsaw.ini` next to the executable is written with comments on first run: disc image,
`skip_intro`, fullscreen, window size, vsync, `resolution_scale` (1 = 720p, 1.5 = 1080p, 2 = 1440p,
3 = 4K), `frame_rate_limit`, audio, mouse and key bindings. **F1 / Esc** (or **Back + Start**) opens the
settings menu and pauses the game. The same settings, cheats and unlocks are also in the game's own
menu: pause, **Options → Recomp Settings** (left/right change a value, row 1 switches pages, Default
resets the page, B returns). **Alt+Enter** / **F11** toggles borderless fullscreen. Keyboard and
mouse act as controller 1. Saves and the compiled game module live in
`%APPDATA%\LollipopChainsawRecomp`, or in `user` beside the program when a `portable.txt` lies there (a first
setup in the launcher creates it).

PC frame-rate modes now replace the game's internal 58 FPS limiter with native display pacing.
The original 30 FPS mode keeps the original engine limiter. On an i7-10750H with an RTX 3070
Laptop GPU, 60 FPS holds at 1080p and the 120 FPS setting averages about 119 at 720p. See [DEBUGGING.md](DEBUGGING.md) for timings and test limits.

### Cheats

Open **F1 / Esc / Back + Start → Cheats** for unlimited health (continuous refill while alive),
an always-full special meter, medals, Nick tickets, one-hit kills, upgrades, technique/shop/cosmetic
unlocks, level-select controls, individual refills, and **Disable all cheats**.
Switches are off at first and are saved to the INI: they stay as you set them. Refills apply when gameplay
resumes. Scripted deaths are not bypassed; the special-meter option does not unlock abilities
early or extend the active Star Soul timer. Normal autosaves still record gameplay progress.
Money, purchases and unlocks can persist; disabling cheats does not undo them. Back up saves first.

## License and credits

GPLv3 (see `COPYING`). The runtime derives from the Tenchu Z port and The Darkness Recomp by
portingpete (GPLv3); the generator is hedge-dev's XenonRecomp (MIT) with the patch series in
`tools/patches`. The first-start module build follows the NFL Blitz 2003 port. FFmpeg (LGPL 2.1+),
SDL3 (zlib), Dear ImGui (MIT) and, on Linux, DXVK-native and vkd3d-shader are used as libraries.
The sharpening is AMD's FidelityFX CAS (MIT), the ambient occlusion is simplified from Intel's XeGTAO
(MIT), and controller layouts come from SDL_GameControllerDB (zlib). Everything is listed in
[third_party_licenses](third_party_licenses/README.md). The mug on the F1 menu's "Buy me a coffee"
button is Ko-fi's artwork and not under this project's license (`assets/ko-fi/README.md`). Release packages include Recomp Hub
(GPL-3.0-or-later) as the launcher. Lollipop Chainsaw is a trademark of its owners; this project is not affiliated
with or endorsed by them and distributes none of their content.
