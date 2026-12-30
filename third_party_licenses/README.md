# Third-party licenses

The project itself is GPLv3 (`COPYING`). License texts here cover code and data that is part of the
source tree, plus texts the packages need. In a release package this folder is `licenses`; the
subfolders there hold the texts of the bundled libraries.

| Component | Where | License | Text |
| --- | --- | --- | --- |
| The Darkness Recomp (portingpete) | parts of the runtime, `tools/build_xma_codec.py`, two generator patches | GPLv3 | `COPYING` |
| AMD FidelityFX CAS | sharpening in `runtime/gpu/d3d11/post_effects.cpp` | MIT | `FidelityFX-CAS.txt` |
| Intel XeGTAO | ambient occlusion in `runtime/gpu/d3d11/post_effects.cpp` (simplified) | MIT | `XeGTAO.txt` |
| Xenia | export tables `tools/xbox/*.inc` in packages (they come with XenonRecomp) | BSD-3-Clause | `Xenia.txt` |
| SDL_GameControllerDB | `gamecontrollerdb.txt` | zlib | `SDL_GameControllerDB.txt` |
| XenonRecomp and what it links | `tools/XenonRecomp` in packages (the patched binary is GPLv3) | MIT and others | `xenonrecomp/` in packages |
| SIMDe | `third_party/simde` in packages | MIT | `simde/` in packages |
| FFmpeg (modified XMA decoder) | `avcodec`, `avformat`, `avutil` | LGPL-2.1-or-later | `ffmpeg/` in packages, with the patch, source pin and build script |
| SDL3 | library | zlib | `sdl3/` in packages |
| Dear ImGui | compiled in | MIT | `imgui/` in packages |
| Ko-fi's "Rainbow mug" | the F1 menu's "Buy me a coffee" button | Ko-fi's artwork, **not** under this project's license | `assets/ko-fi/README.md` in the source |
| DXVK (Linux) | library | zlib | `dxvk/` in packages |
| dxbc-spirv, libdisplay-info (Linux) | inside DXVK | MIT | `dxbc-spirv.txt`, `libdisplay-info.txt` |
| vkd3d-shader (Linux, patched) | library | LGPL-2.1-or-later | `vkd3d/` in packages |
| Zig with libc++, glibc and Linux headers (Linux) | `tools/zig.tar.xz` | MIT, Apache-2.0 with LLVM exception, LGPL-2.1-or-later, GPL-2.0 with syscall note | `zig.txt`, `glibc-LICENSES.txt`, `LGPL-2.1.txt`, `GPL-2.0.txt`, `Linux-syscall-note.txt` |
| Zig with libc++, libc++abi, libunwind and MinGW-w64 (Windows) | `tools/zig.zip`, and `tools/winrt` built from it | MIT, Apache-2.0 with LLVM exception, MinGW-w64's terms | `zig.txt`; every other text is inside the archive |
| Python (Windows) | `tools/python` | PSF-2.0 and the licenses of what it includes | `tools/python/LICENSE.txt` |
| Microsoft Visual C++ runtime (Windows) | `msvcp140.dll`, `vcruntime140*.dll` | Microsoft's redistributable terms, unmodified | |
| Recomp Hub (the launcher) | `launcher` | GPL-3.0-or-later | `LICENSE-launcher.txt`, `THIRD_PARTY_NOTICES.txt` beside it |
