# Building Lollipop Chainsaw Rechopped

You need your own copy of **Lollipop Chainsaw (USA, Europe) (En,Fr,De,Es,It,Pt,Ru)** for the Xbox 360
as a disc image (`.iso`). Its `default.xex` must have SHA-256
`a687f47d537b011600146c665e59f5d2b4d4243284799d84fee7da45cdd2df26`.

## Windows (primary platform)

### Requirements
- Windows 10/11 x64
- Git, Python 3.11+ (with `capstone` for the jump-table tools: `pip install capstone`)
- Visual Studio 2022 or its Build Tools with *Desktop development with C++* and
  *C++ Clang tools for Windows* (clang-cl, CMake and Ninja come with it)
- A Direct3D 11 GPU

### One-command build

```bash
powershell -ExecutionPolicy Bypass -File tools/build.ps1 -Iso "path/to/Lollipop Chainsaw (USA, Europe) (En,Fr,De,Es,It,Pt,Ru).iso"
```

This:
1. Clones XenonRecomp into `../_Tools/XenonRecomp` at the pinned commit and applies the patch series
   (`tools/setup_generator.py`), then builds the generator with MSVC into
   `../_Tools/XenonRecomp/build-lollipop` (rebuilt when a patch changes).
2. Reads `default.xex` from the disc image, decrypts it and translates it (`tools/recompile.py`) into
   `build/generated/` (generated code: never commit it).
3. Fetches dependencies: prebuilt hash-pinned FFmpeg (`tools/fetch_ffmpeg.py`), SDL3, Dear ImGui.
4. Builds `lollipop_game.dll` and `LollipopChainsaw.exe` with Ninja + clang-cl in `build/windows-clang/`.

Options: `-Configure` (reconfigure CMake), `-SkipRecomp` (runtime only, no disc needed),
`-BuildFfmpeg` (build FFmpeg from source with MSYS2), `-BuildDir <dir>`.

Incremental rebuilds after a runtime change take about 20-40 seconds. Changing
`config/overrides.txt`, `config/lollipop.toml` or a generator patch re-translates the module.

### Running

```bash
build/windows-clang/LollipopChainsaw.exe "path/to/Lollipop Chainsaw.iso"
```

or start it without arguments and pick the image. A `game/` folder holding an extracted disc also
works for development (it is ignored by Git).

### Release packaging

```bash
powershell -ExecutionPolicy Bypass -File tools/package.ps1 -RecompHub (python -I tools/fetch_recomp_hub.py windows) -Zip
```

produces `dist/LollipopChainsaw-windows-x64.zip`: the runtime, its DLLs and the kit the first start
uses to compile the game module. It never contains game code or data. On a player's first start the
runtime asks for the disc, verifies the executable hash and runs `tools/make_module.ps1` with the Python and
Zig compiler in the package (`tools/bundle_windows_tools.py`: official releases, pinned by SHA-256), so players
install nothing. `tools/test_standalone_windows.ps1` checks that. Releases: [RELEASE_READINESS.md](RELEASE_READINESS.md).

### Generator patches

Patches in `tools/patches/` are applied in the order listed in `tools/setup_generator.py`. To add a
generator change: edit `../_Tools/XenonRecomp`, write the diff of only that change as a new `.patch`
(LF line endings; `.gitattributes` keeps patches byte-exact), append it to `PATCHES`, and rebuild.
After regenerating, check that `build/generated` contains no `__builtin_debugtrap` (unimplemented
instruction forms).

## Linux

The renderer is the same, through DXVK-native and vkd3d-shader, with SDL3 for the window. Tested under
WSL (Ubuntu, software renderer) from the first-start build to gameplay; **not yet on a real Linux PC
or Steam Deck**:

```bash
sudo tools/install_linux_deps.sh
tools/build_linux.sh "path/to/Lollipop Chainsaw.iso"
```

See `CLAUDE.md` (section "Linux") for the platform layer and packaging scripts.

## Continuous integration

`.github/workflows/build.yml` builds and packages the runtime (no disc, no game code) when
started by hand. It uploads development artifacts;
tag-triggered publication is disabled. Linux builds are optional manual runs.
