# Architecture

Lollipop Chainsaw Rechopped has three parts: an offline **translation pipeline** that turns the
game's PowerPC executable into C++, the resulting **game module** (`lollipop_game.dll`, built
locally from the player's disc and never distributed), and the native **runtime**
(`LollipopChainsaw.exe`), which implements the Xbox 360 the game expects.

```
disc image (.iso) ──> default.xex ──> tools/xex_image.py ──> PE image (decrypted, decompressed)
                                              │
config/lollipop.toml, switch tables ──> XenonRecomp (patched) ──> build/generated/*.cpp
config/overrides.txt ──> tools/recompile.py ──> ppc_module.cpp (forwarders, descriptor)
                                              │
                         clang-cl ──> lollipop_game.dll ──(module ABI)──> LollipopChainsaw.exe
                                                                           ├─ kernel / XAM
                                                                           ├─ Xenos GPU on D3D11
                                                                           ├─ XAudio / XMA
                                                                           └─ host (window, input, menu)
```

## 1. Translation pipeline

| Step | Code | Notes |
| --- | --- | --- |
| Disc access | `runtime/kernel/xdvdfs.cpp`, `tools/extract_iso.py` | XGD3 images are read in place |
| XEX decode | `tools/xex_image.py` | AES decryption + basic compression; base 0x82000000, entry 0x82BF5F28 |
| ABI helpers | `tools/find_abi_helpers.py` | savegpr/restgpr/savefpr/vmx helpers at 0x82BD5A80-0x82BD6800, setjmp 0x82BD89D0, longjmp 0x82BD8590 |
| Jump tables | `tools/find_switch_tables.py` | XenonAnalyse finds none in this compiler's output (lis/slwi/addi order); the capstone-based finder writes `config/lollipop_switch_tables.toml` (107 tables). `tools/audit_switch_tables.py` checks them |
| Generator | `../_Tools/XenonRecomp`, `tools/setup_generator.py` | Pinned upstream commit + patch series in `tools/patches` (Darkness fixes, corrections, Tenchu Z, Lollipop: bdzf/bdnzt, update-form loads/stores, addc/addme/subfze, lvehx, FLOAT16_2 pack/unpack) |
| Driver | `tools/recompile.py` | Runs the generator, emits `ppc_module.cpp`, checks `ppc_config.h` matches |
| Compile | `tools/compile_module.py`, `tools/make_module.ps1` | clang-cl; about 2-7 minutes depending on cores |

Generator settings (`config/lollipop.toml`): CR/CTR/XER/reservation are function locals; register
and non-volatile locals stay off (split functions read live registers from their callers).

## 2. Game module boundary

`runtime/guest/module_abi.h` defines a versioned ABI between the module and the executable
(modeled on the NFL Blitz 2003 port). The module contains only translated game code. It calls the
runtime by name:

- `LC_IMPORT(Name)`: xboxkrnl/XAM imports (`__imp__Name`).
- `LC_OVERRIDE(address)`: replaces a translated game function; the address must also be listed in
  `config/overrides.txt`; `__imp__sub_<address>` calls the original.
- `LC_MIDASM_HOOK1/2`: mid-function hooks declared in `config/lollipop.toml`.

`module_loader.cpp` binds the module and rejects ABI, layout or name mismatches. Bump
`kModuleAbiVersion` when `PPCContext`, `ppc_config.h` or ABI structs change.

**Release model:** a release ships the runtime plus the toolchain kit (patched generator, scripts,
config). On the first start `app/boot.cpp` locates the disc, verifies the `default.xex` SHA-256, and
runs `tools/make_module.ps1` to translate and compile the module into `%APPDATA%\LollipopChainsawRecomp`.

## 3. Runtime

### Memory (`runtime/kernel/memory.*`)
A 4 GiB host reservation mirrors the guest address space. Physical memory (512 MiB) is mapped at
0xA0000000/0xC0000000/0xE0000000 (E biased by 4 KiB). Virtual allocations start at 0x10000000;
64 KiB-page allocations (`MEM_LARGE_PAGES`) go at 0x40000000+ because UE3's allocator decides by
address whether a pointer belongs to its pools. Guest loads/stores are plain host accesses; MMIO ranges
stay unmapped and fault into `kernel/mmio_fault.cpp`. Pages can be write-watched (texture/vertex caches).

### Kernel and XAM (`runtime/kernel/`)
`kernel.cpp`: handles, the dispatcher (all waitable state in guest dispatcher headers), guest threads
(PCR, KTHREAD, TLS), APCs, `callGuest`. `imports_*.cpp`: Ke/Ex/Mm, Rtl, Nt file I/O (disc, save drive),
XAM (content, profile settings, user sign-in, message boxes answered offline, guide notifications),
network stubs. `control.cpp`: the live test-control file. `script_trace.cpp`: UnrealScript tracer.

### GPU (`runtime/gpu/`)
- `null_gpu.cpp`: Xenos register file and command processor thread (ring + indirect buffers, PM4
  packets, vblank, interrupts, fences, occlusion-query sample counts).
- `xenos/translator.cpp`: Xenos shader microcode to HLSL (ALU, fetches, control flow, exports, param gen).
- `d3d11/xenos_backend.cpp`: draws, render-target/EDRAM emulation (aliasing, MSAA surfaces, XDK clears),
  resolves (including volume slices and exponent bias), constant upload, the memexport texture copy
  (`memCopy`, UE3's texture-pool defragmentation shader).
- `d3d11/texture_cache.cpp`: untiling, format conversion, host mips, write-watch invalidation.
- `d3d11/post_effects.*`: optional PC enhancements.

### Audio (`runtime/audio/`)
`audio_driver.cpp` implements the XAudio render driver on XAudio2 (6 channels, 48 kHz);
`xma.cpp` emulates the XMA decoder contexts with FFmpeg's xma2 decoder.

### Host (`runtime/host/`, `app/`)
Window, SDL3 gamepads, keyboard/mouse mapping, the Dear ImGui settings menu (`overlay.cpp`), settings
file, updater (`update_check.cpp`), first-start flow (`app/boot.cpp`). `runtime/platform/` holds the
Linux compatibility layer inherited from Tenchu Z.

## 4. Game-specific knowledge

Addresses and engine structures (GNames, GObjObjects, GNatives, UObject/FFrame layouts, CallFunction,
ProcessEvent, SingleLineCheck) are documented in [DEBUGGING.md](DEBUGGING.md) and `CLAUDE.md`.
