# Lollipop Chainsaw Rechopped

**Lollipop Chainsaw** (Xbox 360) as a native PC game for Windows, with an experimental Linux version. The game's
own code is translated ahead of time to run directly on your PC; it is not an emulator.

> **Bring your own game.** Nothing here contains the game: no code, no assets, nothing made from them. You need
> your own disc image, and everything game-specific is made from it on your PC.

## Play

1. Download the package for your system from [Releases](https://github.com/8bitninja64/lollipop-chainsaw-rechopped/releases)
   and extract it into a new folder.
2. Run `LollipopChainsaw` and choose your disc image in the launcher.
3. Wait about 5 to 10 minutes while it builds the game code (only the first time), then press **Play**.

On Windows nothing else has to be installed. Details, Linux and Steam Deck: [INSTALL.md](INSTALL.md).

Only **Lollipop Chainsaw (USA, Europe) (En,Fr,De,Es,It,Pt,Ru)** works.

## Features

- Resolutions up to 4K, 30, 60 or 120 FPS or your display's own rate, ultrawide and field of view
- Optional anti-aliasing, ambient occlusion and sharpening
- 5.1 or stereo sound
- Controllers, and keyboard and mouse, with changeable buttons
- A launcher with setup, settings, shader preparation and updates
- Settings and cheats while playing: **F1**, **Esc** or **Back + Start**, or **Options > Recomp Settings** in the
  game's own menu

## State

Every stage loads and plays, and saves and checkpoints work, but **nobody has finished the whole game on this
port in one go yet**, and it has been measured on one PC only. Keep more than one save. The Linux version has not been
tried on a real Linux PC or Steam Deck. More in [KNOWN_ISSUES.md](KNOWN_ISSUES.md).

## Cheats

Unlimited health, full special meter, medals, Nick tickets, one-hit kills, all stages, and unlocks for upgrades,
techniques and costumes are in **F1 > Cheats**, all off at first. One costume option there, **Thong Mode**, is on at first: it
changes what the cheerleader uniform has under the skirt. Switch it off for the original uniform. Unlocks and
purchases made with cheats stay in your save.

## Build it yourself

Windows, with Git, Python 3.11+ and Visual Studio 2022 (*Desktop development with C++* and *C++ Clang tools for
Windows*):

```bash
powershell -ExecutionPolicy Bypass -File tools/build.ps1 -Iso "path/to/Lollipop Chainsaw.iso"
```

Then run `build/windows-clang/LollipopChainsaw.exe`. More, and Linux: [BUILD.md](BUILD.md).

## How it works

The PowerPC executable is translated to C++ with [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) and
linked against a native runtime that stands in for the Xbox 360's system software, its graphics chip (on Direct3D 11;
through DXVK on Linux) and its sound hardware. The runtime started as a copy of the
[Tenchu Z port](https://github.com/8bitninja64/TenchuZ-PC), which follows the architecture of
[The Darkness Recomp](https://github.com/portingpete/The-Darkness-Recomp).

| File | Contents |
| --- | --- |
| [INSTALL.md](INSTALL.md) | Installing, updating, where your files are |
| [KNOWN_ISSUES.md](KNOWN_ISSUES.md) | What does not work, or has not been tested |
| [BUILD.md](BUILD.md) | Building and packaging |
| [ARCHITECTURE.md](ARCHITECTURE.md) | How the recompiler, game module and runtime fit together |
| [docs/LAUNCHER.md](docs/LAUNCHER.md) | The launcher, and the game's command line for it |
| [DEBUGGING.md](DEBUGGING.md) | Test automation, tracing, GPU and UnrealScript debugging tools |
| [RELEASE_READINESS.md](RELEASE_READINESS.md) | How releases are made |
| [CLAUDE.md](CLAUDE.md) | Detailed working notes: addresses, fixes, lessons |
| [docs/history](docs/history/README.md) | Dated records of earlier work |

## The supported disc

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
