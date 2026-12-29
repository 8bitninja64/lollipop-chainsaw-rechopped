# Debugging Lollipop Chainsaw Recomp XD

All tools below are built into the runtime. Logs go to the terminal (or the file it is redirected to);
started without one, to `LollipopChainsaw.log` in the user data folder.

## Automated test runs: the control file

`LOLLIPOP_CONTROL=<file>` makes controller 1 follow commands read from a file (lines appended while
the game runs are executed too). Commands (`runtime/kernel/control.h`):

| Command | Effect |
| --- | --- |
| `press <buttons> [ms]`, `hold`, `release`, `stick lx ly [rx ry]` | Input (`a`, `b`, `x`, `y`, `start`, `back`, `lb`, `rb`, `lt`, `rt`, d-pad...) |
| `wait <ms>` | Delay the following commands |
| `shot <file.bmp>`, `burst <n> <dir>` | Screenshots of presented frames (paths may contain spaces) |
| `traceframe`, `dumpframe` | Log every draw of the next frame; save its resolved textures to `build/resolved` |
| `capturefx` | Trace one frame and save blended draws, bound textures and shader constants to `build/draw-captures`; readbacks can stall rendering |
| `resolvebias` | Diagnostic only: toggle floating-point resolve exponent scaling until restart; the correct default is enabled |
| `peek`, `poke`, `list`, `findf` | Inspect guest memory |
| `watchw <addr>`, `protect <addr>` | Log the guest code writing an address (debug register / page protection) |
| `threads` | Every guest thread's recent functions and backtrace |
| `dump <addr> <size> <file>` | Raw guest memory to a file (offline analysis) |
| `scriptcount`, `scriptstop <file>`, `scriptlog <n>` | UnrealScript call tracing (below) |
| `clock`, `quit` | Timestamps, exit |

Example route from boot to gameplay (with the default `skip_intro`, the title appears after ~10 s):
`wait 45000, press start, wait 30000, press a, wait 45000, press start, wait 3000, press a, wait 25000`.
Automated runs use a 960x540 or 1280x720 window, never fullscreen. Ready-made scripts:
`tests/control/boot_to_gameplay.txt`, `tests/control/street_blocker.txt`.

## Environment variables

| Variable | Purpose |
| --- | --- |
| `LOLLIPOP_TRACE=<list>` | Trace categories: `file`, `io`, `thread`, `xam`, `mem`, `mmio`, `dbg`, `swap`, `cp`, `xma`, `texture`, `texdump`, `memexport`, `pred`, `zpd`, `hostprof`, ... (`all` for everything) |
| `LOLLIPOP_TRACE_FRAME` | Log every draw of a frame |
| `LOLLIPOP_SYNC_SHADERS=1` | Compile shaders inline (deterministic captures) |
| `LOLLIPOP_DUMP_SHADERS=<dir>` | Write every translated shader's HLSL |
| `LOLLIPOP_PS_OVERRIDE=<hash>=<hlsl>` | Replace a pixel shader's color output (e.g. `r[6]`) |
| `LOLLIPOP_SKIP_VS=<hash>` | Drop a vertex shader's draws |
| `LOLLIPOP_TRACE_PS=<hash>` | Trace one pixel shader |
| `LOLLIPOP_AUDIO_DUMP=<file.wav>` | Record the mixed output (`tools/wav_levels.py` prints levels) |
| `LOLLIPOP_SCRIPT_FILTER=a,b` | Log every UnrealScript call whose text contains a or b |
| `LOLLIPOP_SCRIPT_LINECHECK=<function>` | Log collision line checks made inside a script function |
| `LOLLIPOP_MODULE`, `LOLLIPOP_DISC`, `LOLLIPOP_AUTO_BUILD=1` | Module/disc selection, skip the first-start prompt |

## UnrealScript tracing (`runtime/kernel/script_trace.cpp`)

The tracer hooks the UE3 virtual machine and names objects through the engine's own tables:

| Item | Address / layout |
| --- | --- |
| GNames | TArray at 0x83367208; `FNameEntry` = {index×2, hash next, ASCII name at +8} |
| GObjObjects | TArray at 0x83367248 |
| GNatives | 4096 native bytecode handlers at 0x832E7168 (`EX_VirtualFunction` 0x1B → 8226A7E8, `EX_FinalFunction` 0x1C → 8226A858, `Actor.Trace` 277 → 8263EE38) |
| UObject | +0x00 vtable, +0x04 index, +0x08 flags, +0x28 Outer, +0x2C Name (index, number), +0x34 Class, +0x38 Archetype |
| FFrame | +0x10 Node (current function), +0x14 Object, +0x18 Code |
| UObject::CallFunction | 0x8227D538 (r3 object, r4 FFrame, r5 result, r6 UFunction) |
| UObject::ProcessEvent | 0x8227DC30, vtable +0xF8 (AActor's override 0x823EE728) |
| FindFunctionChecked | 0x822AB9D8 |
| UWorld::SingleLineCheck | 0x82572130 (r4 hit, r5 source, r6 end, r7 start, r8 flags, r9 extent; returns 0 on a hit) |

Typical use: `scriptcount` / `scriptstop a.txt` in a working situation and again in a broken one, then
diff the two lists; `scriptlog 3000` for an ordered call log with callers (`... from Class.Function`).

Offline analysis: `dump` the data section (0x82EC0000, 0x5B0000) and heaps (0x10000000, 0x40000000)
in one run, then walk GNames/GObjObjects with Python (pointers change between runs).

### Transition audit captures

`tools/run_street_audit.ps1 -OutputDir build/my-street-run -Results` runs the existing
route, then captures calls, threads and memory before quitting. Use a new output directory
for each run. It uses the normal save directory. Memory dumps occur at the end because
mid-route dumps change the timing of the automated input. Logs are in `trace.log` (stderr).
The runner records executable/module hashes; inspect screenshots to confirm the actual
scene reached. The timed route does not assert that combat or any Kismet milestone completed.

`LOLLIPOP_SCRIPT_RESULTS=1` logs post-call four-byte results for
`AudioComponent.IsPlaying`, `ASH_CameraModeOverShoulder.CalcCameraDist`, and
`ASH_CameraModeOverShoulder.UpdateAndGetParams`. Each entry includes monotonic milliseconds,
object/function/caller addresses, result address, raw bits and a float interpretation.
Interpret IsPlaying as UBOOL, not float. Normal script logs also include object/function
addresses and monotonic milliseconds. Logging can alter timing; compare a low-trace run.

`python tools/ue3_snapshot.py build/my-street-run/street > build/my-street-run/state.json`
reads `data.bin`, `heap1.bin`, and `heap4.bin`, resolves properties from the game's
reflection metadata, and reports camera, Kismet and streaming state and output links.
The layout is specific to this supported executable. Reads outside captured regions fail
explicitly. These are sequential live dumps, not atomic snapshots; confirm volatile state
with repeated captures. Keep dumps and JSON local: they contain game data.

## Disassembly

`build/image.bin` is the decrypted image (base 0x82000000); disassemble with capstone
(`CS_ARCH_PPC`, 32-bit big-endian). Generated C++ in `build/generated/ppc_recomp.*.cpp` carries the
original instruction as a comment before each translated line. Ghidra lives in `../_Tools`.

## GPU debugging

`LOLLIPOP_PRIMITIVE_TRACE=1` enables sampled skeletal-component diagnostics in
`sub_827E0B08`: entry flag, relevance bits and the conditional LastRenderTime write
path. These hooks observe registers without changing them. A `visible` log marks
arrival at the write decision, not proof that a rasterized pixel reached the screen.
`LOLLIPOP_TRACE=zpd` logs the first 32 sample-count events and periodic aggregate
counts, including the pre-write sentinel words. CPU sentinels are big-endian;
GPU result counts are little-endian. Do not byte-swap a sentinel twice.

Byte-order regression (no game assets required):

```powershell
. ./tools/vsenv.ps1
clang-cl /nologo /std:c++20 /EHsc tests/gpu_query_counts.cpp /Febuild/gpu_query_counts.exe /Fobuild/gpu_query_counts.obj
./build/gpu_query_counts.exe
```

The audit runner accepts `-Trace 'file,zpd'`, an alternate `-ControlRoute`, and
`-KeepRunning`. The last option omits quit so `tools/drive.py` can append normal
inputs after the route and end snapshot. Explicitly append `quit` when done.

Stage 00 progression regression:

```powershell
./tools/run_street_audit.ps1 -OutputDir build/street-regression -Continuation tests/control/street_gate.txt
python tools/verify_street_progress.py build/street-regression/street
```

The continuation uses only movement and the Y/stick/X gate prompts. The verifier
requires both Used events to have triggered, the expected street package to be
loaded and visible, and Juliet's mesh to have a recent render timestamp. It exits
nonzero on an unmet predicate. Inspect the final screenshot as well; this certifies
the gate milestone, not a full-stage clear. A changed save/menu state may require
adjusting the timed boot route; never change guest state to satisfy the assertions.

Portable cache/query regressions (from a VS developer environment):

```powershell
clang-cl /nologo /std:c++20 /EHsc tests/gpu_query_counts.cpp /Febuild/gpu_query_counts.exe /Fobuild/gpu_query_counts.obj
clang-cl /nologo /std:c++20 /EHsc tests/page_stamp.cpp /Febuild/page_stamp.exe /Fobuild/page_stamp.obj
./build/gpu_query_counts.exe
./build/page_stamp.exe
```

Both return zero on success and a failing source line otherwise. The page-stamp
test covers two cache entries sharing a written page: refreshing one must leave
the other stale. Runtime `stale shared-page shader/texture` messages report changed
contents that the old page-valid shortcut would incorrectly have reused.

- `traceframe` prints each draw: shaders, render targets, EDRAM bases, viewport, fetch constants,
  textures (format, size, swizzle, sign), and resolves.
- `dumpframe` writes resolved surfaces (FP16/R32 as extra images) to `build/resolved`.
- `LOLLIPOP_TRACE=texdump` writes uploaded texture blocks to `build/textures`.
- `LOLLIPOP_TRACE=nomips` disables generated mips for comparison;
  `nomipssigned` disables only signed-texture mips. Neither is a default fix.
- `LOLLIPOP_CAPTURE_DRAW_COUNT=<decimal index count>` saves the color target after
  matching draws on a `traceframe`, under `build/draw-captures/`. Filenames include
  frame, capture order and pixel-shader hash. Currently supports single-sample
  RGBA8/FP16 targets. Texture-binding log lines precede the draw they belong to.
- Shader-translator bugs: compare with Xenia's `shader_translator`/`ucode.h` rules; several fixes came
  from that (scalar operand slots, constant relative flags, maxas).

GPU arithmetic regressions (synthetic data only, actual D3D11 WARP execution):

```powershell
. ./tools/vsenv.ps1
clang-cl /nologo /std:c++20 /EHsc tests/shader_scalar_pair.cpp runtime/gpu/xenos/translator.cpp /Febuild/astra-audit/shader_scalar_pair.exe /Fobuild/astra-audit/ /link d3d11.lib d3dcompiler.lib
& build/astra-audit/shader_scalar_pair.exe
clang-cl /nologo /std:c++20 /EHsc tests/signed_texture_filter.cpp /Febuild/astra-audit/signed_texture_filter.exe /Fobuild/astra-audit/signed_texture_filter.obj /link d3d11.lib d3dcompiler.lib
& build/astra-audit/signed_texture_filter.exe
clang-cl /nologo /std:c++20 /EHsc tests/signed_texture_mips.cpp /Febuild/astra-audit/signed_texture_mips.exe /Fobuild/astra-audit/signed_texture_mips.obj /link d3d11.lib dxgi.lib
& build/astra-audit/signed_texture_mips.exe
& build/astra-audit/signed_texture_mips.exe --hardware
clang-cl /nologo /std:c++20 /EHsc tests/shader_vertex_fetch.cpp runtime/gpu/xenos/translator.cpp /Febuild/astra-audit/shader_vertex_fetch.exe /Fobuild/astra-audit/ /link d3d11.lib d3dcompiler.lib
& build/astra-audit/shader_vertex_fetch.exe
```

The paired MAD/ADD must produce `(1,2,3,11)`; the former Z-slot scalar operand
produces alpha 13. The signed texture midpoint must be zero; unsigned filtering
followed by signed reinterpretation produces -1. These are correctness tests,
not proof that every material or effect renders correctly.
- Shaders that use memexport are logged once (`uses memexport`); only `45DE25B687582BDC` (texture copy)
  is emulated.

## Verified reverse-engineering toolchain (2026-10-30)

Audit scope: current PATH, VS developer environment, installed-application registry,
Program Files and user Programs, `D:/Game_Projects/Tools`, and the shared Recomp tools
tree. Full application inventory is local `build/ghidra/installed-apps.json`.
"Not located" below is bounded to that search; it is not a claim about every disk.

| Capability | Actual verification/status |
| --- | --- |
| Ghidra 12.1.4 | Headless startup, import, disassembly/decompilation, save and reopen passed. GUI not launched. |
| GhidraMCP 7.0.0 | Installed extension and existing Python bridge; actual stdio MCP calls passed against LollipopXenon. Local server at 127.0.0.1:8089. Not exposed as a native Codex tool; invoked with the local MCP client below. |
| Xenon Ghidra decoder | Installed locally from freeqaz/ghidra-xenon-extension revision 3db42fe7db507f45d413b9536e259a08e427d23b; tested on original instructions. |
| Java | Temurin 25.0.4.1 executable and Ghidra startup passed. |
| Python / Capstone / NumPy | Python 3.12.10; Capstone 5.0.7 decoded PPC `blr` and original query instructions; NumPy import availability checked. |
| LLVM / clang-cl | LLVM 19.1.5 tools execute; existing native build verified. Load `tools/vsenv.ps1` first. |
| CMake / Ninja / MSVC SDK | CMake 3.31.6-msvc6 and Ninja 1.12.1 execute in the VS environment; project builds use them. |
| GCC | MSYS2 MinGW gcc 16.2.0 executable runs; not the port's selected compiler. |
| XenonRecomp | Patched build-lollipop executable starts; pinned upstream c5bfd90d87f2ed0db8cff5c19ea3aff0e161e527 plus project patch series. Existing strict regeneration/build verified. |
| Xenos shader analysis | Project XenosDisasm executable tested against local shader microcode; HLSL translation and GPU probes used in the preceding investigation. Shared XenosRecomp source is present, not separately verified as an executable. |
| Native diagnostics | Control-file input, screenshots, guest dumps, script tracer, native visibility hooks and fault logs exercised in gameplay. |
| Git / GitHub | Local git and connected repository/PR operations verified. |
| IDA, Binary Ninja, radare2/Rizin/Cutter, QEMU, Xenia, cdb/WinDbg | No executable located in audited paths; not claimed operational. |
| Keystone, Unicorn, angr, LIEF, pefile | Not importable in the default Python environment. No installation needed for the present query/visibility analysis. |
| Linux | WSL/application presence is not a Linux build/runtime validation. Linux remains unverified. |

Other advertised session integrations include Blender, browser/native UI automation,
Node REPL, web research, documents/artifacts, GitHub, Gmail, Pages, Sites and plugin
management. They were inventoried by tool metadata; unrelated services were not
accessed or claimed operational. There is no exposed Ghidra tool namespace.

Initial Ghidra startup failed because the sandbox could not write `java_home.save`
under the normal application profile; the authorized elevated launch resolved it.
The first real loopback health probe then returned connection refused: no server
was running. Starting the installed headless server resolved that condition.

### Binary identity and analysis limits

The authorized `game/default.xex` is XEX2 wrapping an already memory-layout decoded
PE image (PE machine 0x1F2). Its SHA-256 is
`a687f47d537b011600146c665e59f5d2b4d4243284799d84fee7da45cdd2df26`.
Decoded-image SHA-256:
`b9de615016946d677055212ce1457fc0e37eeb97a3f1a80001c88fc7f1eb61ae`.
Base 0x82000000, size 21,430,272 bytes, entry 0x82BF5F28; `.text` starts 0x82200000.
Dependencies `xboxkrnl.exe` and `xam.xex` are present in the original header.
CPU: big-endian Xenon PowerPC with 64-bit registers, 32-bit guest addresses, VMX128.
Guest virtual/large-page/stack/PCR and physical-alias layout is in `runtime/kernel/memory.h`.

The raw input is already mapped: do not relocate its bytes again using PE raw offsets.
`prepare_ghidra.py` exports the section table and hashes to `build/ghidra/binary.json`.
Raw-loader memory begins at 0x82000000; Ghidra's separate image-base metadata may
remain zero. Use actual memory addresses. Databases and all generated decompiler
output remain under ignored `build/ghidra/`.

Stock Ghidra's decoder is unsuitable for VMX128: the actual 0x100B61CB instruction
at 0x82BD64D8 was missed and an unaligned instruction was reported instead.
Use `PowerPC:BE:64:Xenon`, not generic PowerPC, for further game analysis.
The extension's source contains opaque p-code operations; successful disassembly
does not prove full vector semantics. Its repository has no top-level license file;
it is used only as a local analysis dependency and is not vendored/distributed here.
Reference: https://github.com/freeqaz/ghidra-xenon-extension

Only targeted functions have been analyzed so far. Do not report complete recovery
of 51,612 functions from this database. Xbox register-save/restore helpers can confuse
Ghidra's inferred return values and boundaries; cross-check assembly and caller state.

### Reproduce the analysis

```powershell
python tools/prepare_ghidra.py
& 'D:/Game_Projects/Recomps/_Tools/ghidra_12.1.4_PUBLIC/support/analyzeHeadless.bat' `
  build/ghidra LollipopXenon -import build/ghidra/lollipop_mapped.bin `
  -loader BinaryLoader -loader-baseAddr 0x82000000 -processor PowerPC:BE:64:Xenon `
  -cspec default -noanalysis -scriptPath tools/ghidra `
  -postScript AuditNativeFunctions.java build/ghidra/xenon-query-analysis.txt 829EF248 82BD64D4
python tools/verify_ghidra.py build/ghidra/xenon-query-analysis.txt
```

On an existing database, use `-process lollipop_mapped.bin` instead of `-import`.
Do not open it simultaneously in the headless analyzer and the server.
Start the server with `tools/run_ghidra_server.ps1 -GhidraHome <installation>
-PluginJar <installed GhidraMCP jar>`. It runs in the foreground, loopback only.
The launch command uses the regular Ghidra profile so the Xenon extension is found.

The installed bridge is
`D:/Game_Projects/Tools/ghidra-mcp/.venv/Scripts/bridge-mcp-ghidra.exe`.
Use its sibling `python.exe` to run `tools/ghidra_mcp.py --bridge <bridge.exe>
--requests <requests.json> --output build/ghidra/<capture>`.
Requests are an array of `{ "tool": "get_functions", "arguments": {
"function": "0x829EF248", "program": "lollipop_mapped.bin",
"fields": "entry_point,decompiled_code,callees", "variant": "PowerPC:BE:64:Xenon" } }`.
The client discovers schemas, rejects unadvertised tools, preserves responses as
UTF-8, and fails on MCP errors. Call `save_program` after analysis changes and
`exit_ghidra` to save and stop the task's server.

Next useful additions are validated Xbox ABI/helper models and a controlled Xenia
or original-hardware differential baseline. General symbolic execution or QEMU
does not replace Xenon/VMX128 and Xbox service modeling; install them only for a
specific supported experiment, not as a tool-count exercise.

## Lessons

### Frame pacing and higher-rate measurements (2026-10-30)

The Cheats label replaces Trainer in the F1 menu. The frame-rate fix is independent
of cheats: `runtime/host/frame_pacing.cpp` overrides `0x8253A7C0`, the engine's
GetMaxTickRate virtual at vtable +0x12C. Live `GEngine` at `0x8335340C` points to
ASH_GameEngine; its reflected Engine.MaxSmoothedFrameRate at +0x4B8 is **58.0**.
Its vtable entry points to `0x8253A7C0`, which returns that float when its existing
global gate is enabled. `0x829BB458` calls it, computes `1/rate - elapsed`, sleeps,
then measures real elapsed time for the game delta. Both 60 and 120 in the host
menu therefore previously measured about 58 FPS.

For PC modes (configured limit other than 30), the override calls the original
and replaces a positive result with its existing uncapped result, zero. VSync /
`limitFrameRate()` provide the host cap. No timebase, delta-time, physics step,
Kismet, or ability state is rewritten. The 30 FPS option retains the original
return. `config/overrides.txt` adds this binding: rebuild the **game DLL as well
as the executable**. Existing translations can regenerate `ppc_module.cpp` through
`tools/recompile.py::write_module_support`; no translated function body changed.
A regular full `tools/recompile.py` also generates the binding.

An independently confirmed profiling defect was fixed in `traceEnabled`: substring
matching enabled `cp` when only `cpstats` was requested. This emitted 50,838 packet
log lines in a 20-second window; the CP sampler attributed 80.5% to `logf`. The
46.41 FPS run in `perf60-valid` is **not** a normal-performance baseline. Whole-token
matching in `runtime/kernel/trace_filter.h` fixes the overlap while keeping the
per-thread category cache. `tests/trace_filter.cpp` checks cp/cpstats, pred/predstats,
separators and `all`; build with clang-cl C++20 and `/I runtime`.

`LOLLIPOP_TRACE=frametime` reports intervals between completed **new game frames**;
overlay re-presents are excluded. The first frame after a pause includes the pause,
so benchmark only marked gameplay windows. `tools/frame_times.py` discards just the
first interval crossing its start marker, keeps all slow frames, and reports the
reciprocal mean of the slowest 1% as the 1% low. Defaults select `[control] profile`
through the next `[control] trainer status`. Its marker/percentile calculation was
checked against a 100-frame, 10 ms synthetic fixture.

Reproduction: `tests/control/performance_street.txt` uses normal menu/gate input
from the existing Stage 00 Continue checkpoint. It enables health refill to keep
the idle player alive; this is a performance route, not a progression-completion
test. Verify the actual combat scene visually. Set `LOLLIPOP_FRAME_RATE` to 60 or
120. For diagnosis add `hostprof,hosttime,cpstats,framegap` to the trace and
`LOLLIPOP_PROF=0,15`; omit these extra categories for normal frame-time validation.

Local evidence (Windows, i7-10750H, RTX 3070 Laptop GPU, reported 240 Hz display,
VSync on, internal scale 1, 960x540 window; audio disabled for these initial runs):

| Run/window | Frames / seconds | Average FPS | 1% low | p99 ms | Maximum ms |
| --- | --- | --- | --- | --- | --- |
| `perf60-clean`, before pacing fix, 60 target | 1159 / 19.983 | 58.00 | 47.91 | 19.939 | 24.024 |
| same process, 120 target, `wait 20002` | 1159 / 19.990 | 57.98 | 43.99 | 21.862 | 24.267 |
| `perf120-pacing`, after fix, 120 target | 2124 / 20.000 | 106.20 | 58.03 | 15.258 | 30.725 |
| same process, 60 target, `wait 20003` | 1200 / 20.000 | 60.00 | 58.66 | 16.931 | 17.267 |

Artifacts live under ignored `build/astra-audit/`; `perf120-pacing/manifest.json`
records executable/module hashes and settings. Commands for the additional windows:
`python tools/frame_times.py <trace.log> --after "[control] wait 20002"` (or 20003).
The profile windows include sampling overhead; same-process follow-up windows do not
sample, but still include hosttime/frametime logging. This establishes removal of the
58 FPS limit and short-scene 60 FPS pacing, not a campaign-wide lock or certification
of physics, cutscene synchronization and all FX at 120 FPS. Higher-rate follow-up:
profile non-logging CPU work (index conversion and draw setup are visible costs),
and compare longer normal-audio scenes before raising the recommended cap.

Normal-audio confirmation: `build/astra-audit/perf60-audio/trace.log`, same route,
60 target, VSync on, only `frametime` tracing (no CPU sampler/hosttime). The 20-second
combat window measured 1199 intervals / 19.983 s, **60.00 FPS**, 1% low **56.83 FPS**,
p99 **17.099 ms**, maximum **18.609 ms**, no interval over 33.33 ms. Gameplay and the
visible FPS counter were inspected during the window. Local manual settings are now
60 FPS with the counter enabled; manual play is relaunched without automation or
diagnostic tracing. These measurements still do not establish a campaign-wide lock.

### Trainer validation (2026-10-30)

The native settings overlay (F1, Esc or Back+Start) has a Cheats page. Health and special
refills are independent implementations inspired by the feature list in
[t3fury's original Xbox 360 trainer post](https://www.xpgamesaves.com/threads/lollipop-chainsaw-5-trainer.122632/).
No third-party trainer code, executable, or memory patch was reused. Medals, tickets,
and two-hit kills from that list are not implemented: their ownership/semantics have
not been validated for this build.

`runtime/host/trainer.cpp` uses independently reflected properties: Pawn.Health +0x2EC,
ASH_JulietPawn.iJuliet_HealthMax +0x1184, HeartSoulPoint +0x1FF0 and
HeartSoulPointMax +0x1FF4. `script_trace.cpp` dispatches after native ProcessEvent
PlayerTick, checks ASH_PlayerController ancestry, a local Player, reciprocal possession,
and ASH_JulietPawn ancestry. It resolves the pawn afresh each tick. UI/control threads
only publish requests; they do not write guest memory. One-shot requests are bound to
the selected pawn address and FName instance number. Dead/uninitialized pawns are not
refilled. Switches are session-only and default off. Turning off stops replenishment;
it does not remove health already restored. The special option replenishes charge,
not the active Star Soul duration or ability-unlock flags.

Control-file commands for reproducible tests:

```
trainer status
trainer heal
trainer fill
trainer health 1
trainer special 1
trainer off
```

Enter the street fight normally using `tests/control/street_gate.txt`. With cheats
off, take damage and request `trainer status`; use `trainer heal`, wait a frame,
and read status again. Enable health refill, remain in combat, and verify full health.
Use `trainer fill`, activate Star Soul normally (RT, after escaping any grab with B),
then verify that special charge is consumed with replenishment off. Enable special
replenishment and verify full charge. Test the same controls through the overlay;
verify both switches are off after restarting. Capture statuses after waits, since
requests apply on the next game-thread PlayerTick. Screenshots are needed to establish
actual combat/activation; log values alone do not prove the route completed.

Local evidence: `build/astra-audit/trainer01/trace.log` and screenshots. Health fell
to 69/100 with the switch off, one-shot heal applied 100/100, subsequent damage produced
97/100, and enabling replenishment maintained 100/100. Special changed 0→35 on refill,
35→0 after normal activation (visible Star Soul glow), and back to 35 with replenishment.
Run `python tests/verify_trainer_log.py build/astra-audit/trainer01/trace.log` to check
these observations automatically. This is a short local engine/cheat test, not campaign
coverage or a guarantee against scripted deaths.

Final candidate restart/UI test: `build/astra-audit/trainer02/` (executable hash in
`manifest.json`). Both switches reset off, special refill applied 0→35 after restart,
the health checkbox and Disable all worked through the native menu, and a health
refill queued in the paused overlay applied only after resume. Screenshots inspected
at the local 960x540 window setting; the lower controls remain reachable by scrolling.

- Verify a fix over several runs; suspect emulation details (memory layout, sync, timing) first.
- When a test stalls, `threads` shows where every thread is, and the script tracer shows what the
  game logic is doing.
- Never let a guest-visible file "not exist" to skip content: the logo level hangs on a missing movie.


### Cube-map / event-flash regression (2026-10-30)

Build the actual-cache GPU regression from a VS tools environment:

```powershell
clang-cl /nologo /std:c++20 /EHsc /O2 /Gy /D_CRT_SECURE_NO_WARNINGS /Iruntime /I../_Tools/XenonRecomp/thirdparty/simde tests/texture_cube.cpp runtime/kernel/memory.cpp runtime/kernel/fault.cpp /Febuild/astra-audit/texture_cube.exe /Fobuild/astra-audit/ /link /OPT:REF d3d11.lib d3dcompiler.lib dxgi.lib
build/astra-audit/texture_cube.exe
build/astra-audit/texture_cube.exe --warp --linear
build/astra-audit/texture_cube.exe --hardware
build/astra-audit/texture_cube.exe --hardware --linear
```

`LOLLIPOP_TRACE=compile` now reports waits for required shaders. Asynchronous
compilation no longer drops first-use draws. `LOLLIPOP_SYNC_SHADERS=1` still
compiles inline as a diagnostic. Use `traceframe` to check for unsupported cube
bindings, and `burst` around an event to separate actual black frames from a
compilation pause. Local `events01` is the pre-fix gate trace; `events02` is the
post-fix visible gameplay run. Neither by itself certifies the bus/rescue scene.


### Expanded F1 cheats / isolated profiles

`LOLLIPOP_USER_DIR=<absolute directory>` redirects content saves, profile data,
and shader cache for a test launch. Copy `content/` into that directory to test
from the player's checkpoint without modifying the primary profile. Never copy
the modified test save back over the player's save automatically.

New control commands: `trainer money 1`, `tickets 1`, `onehit 1`, `stages 1`,
`funds`, `upgrades`, `techniques`, `shop`, `cosmetics`, `select`; `off` disables
all switches. One-shot requests still require an active local pawn and are scoped
to its identity. `select` retires the current stage through the normal game menu;
it may be refused while the game locks its pause menu. UI uses an explicit popup.

Gold is capped at 9,999,999, platinum at 999, matching the game's setters.
There is no fabricated upgrade-point balance. Max upgrades sets the four purchased
stat levels to 10/3/3/3 and calls Juliet.UpdateBaseParameter. Health refill now uses
Pawn.HealthMax (+2F0), not the base iJuliet_HealthMax (+1184): purchased vitality
raises the actual maximum to 200. Techniques use FullUnlockTechnique; shop
availability uses AllItemShopOpen. Cosmetic ownership changes only the costume,
music and artwork tables' release/owned flags; DLC availability remains game-owned.
Unlocks and money may persist at the next ordinary autosave. Disable all does not
undo those changes; switches themselves remain session-only.

The new ProcessInternal hook (8227DA48) requires regenerating module support and
rebuilding **both** LollipopChainsaw and lollipop_game; an EXE-only update is not
sufficient for script-only damage interception.

### FXC internal-error fallback

`tests/shader_compile.cpp` checks normal compilation and syntax-error rejection.
Pass a local failing HLSL capture to also reproduce X8000 and validate recovered
bytecode with D3D11 WARP. For example, the locally captured
`manual-reflections/shaders/FE51D02B4F505B7C.ps.hlsl` fails every optimized FXC level
but succeeds with SKIP_OPTIMIZATION. The runtime retries only X8000 internal
compiler failures; translation/syntax failures remain errors. No game shader data
is checked into the repository. Recovered bytecode uses the existing source/flags
cache key, so subsequent runs load it without repeating the failed compile.

Frame-time traces now omit the interval spanning an F1 pause, as well as repeated
menu presents; a 54-second pause is not a gameplay hitch.

### Decal depth offset and first-use stalls

The rasterizer now translates PA_SU_SC_MODE_CNTL offset-enable bits and
PA_SU_POLY_OFFSET_FRONT/BACK_SCALE/OFFSET. `traceframe` includes all four raw
values. The local `cheats09` capture contains mode 19802, front/back offset
387BA882, float depth, GREATER_EQUAL and no depth writes. These draws previously
received zero host bias. Cache identity now includes effective constant and slope
bias, preventing an unbiased cached state from leaking into a decal draw.

`tests/polygon_offset.cpp` runs synthetic coplanar geometry through D3D11 WARP.
It verifies depth rejection without bias and separation with bias for D24 and
D32 (both comparison directions for D32), plus face selection, enable masks and
resolution-scaled slope conversion. Build and run:

```powershell
. ./tools/vsenv.ps1
clang-cl /nologo /std:c++20 /EHsc tests/polygon_offset.cpp /Febuild/astra-audit/polygon_offset.exe /Fobuild/astra-audit/polygon_offset.obj /link d3d11.lib d3dcompiler.lib
& build/astra-audit/polygon_offset.exe
```

First-use vertex and pixel shaders are queued together before either is awaited.
Required draws still wait; shader compilation cannot silently discard an event
or fullscreen pass. Device shader-creation failures are explicitly logged.

For measurements, exclude `traceframe`, `dumpframe`, screenshot/burst capture,
loading/menu transitions and F1 pauses. They deliberately stall or alter pacing.
A warm 813-frame combat window in `cheats09` averaged 60.00 FPS (p99 21.806 ms,
max 27.799 ms, zero frames over 33.34 ms); this was audio-disabled and is not a
bus-transition or full-campaign performance guarantee.

One-hit validation: `cheats09` recorded three player hits amplified through the
normal TakeDamage path, and the visible objective advanced from 0/8 to 3/8.
The FName reader must bound the actual terminated name by its arena extent,
not require 72 bytes for every short entry; ASH_EnemyPawn was near an arena end.

### Cinematic black-frame capture and loop regression

With `LOLLIPOP_TRACE=blackwatch`, append `blackwatch` to the live control file
to arm a one-shot dark-scene detector. It examines captured BGRA frames only:
also request `burst N relative/path` or periodic screenshots. The central region
excludes HUD corners; over 97% near-black samples triggers previous/current draw
summaries and a full trace/resolve dump on the next frame (at most four per run).
An intentional fade can also trigger it. Arm near the actual event, not a menu.
Capturing and dumping affect frame timing. Archive `build/resolved` before the
next dump overwrites it. `LOLLIPOP_CONTROL_USER=4` leaves physical player 0 usable.

The pre-bus cinematic PS 66997F52BD263637 exposed incorrect pixel-loop constant
indexing: shared loop 31 became 47. Reproduce the synthetic regression locally:

```powershell
. ./tools/vsenv.ps1
clang-cl /nologo /std:c++20 /EHsc tests/shader_loop_constants.cpp runtime/gpu/xenos/translator.cpp /Febuild/astra-audit/shader_loop_constants.exe /Fobuild/astra-audit/ /link d3d11.lib d3dcompiler.lib
& build/astra-audit/shader_loop_constants.exe 31 3
& build/astra-audit/shader_loop_constants.exe 0 5
& build/astra-audit/shader_loop_constants.exe 31 0
& build/astra-audit/shader_loop_constants.exe 31 3 hardware
```

Expected output is count times (1,2,3,4). The original translator produces zero
for loop 31/count 3. For final gameplay acceptance start New Game and replay both
the early car explosion and the rescue followed by the bus crash: the rendered
action, including Juliet's backflip, must remain visible and normal gameplay
must resume. A later checkpoint skips these events and cannot validate this fix.

### Resolution / settings benchmark

Use `tools/benchmark_checkpoint.ps1 -Profile <existing-profile> -OutputDir <new-output-dir>`
with `-Scale 1.5|2|3`, `-Msaa 2|4|8`, `-FrameLimit 60` (0 means uncapped),
`-Ao`, and `-NoTelemetry`. The tool resumes the existing checkpoint through the
normal YES prompt, captures the loaded scene, warms for five seconds, records
30 seconds (override with `-Seconds`), and closes the game. Verify loaded.bmp:
the timing route alone does not prove the checkpoint loaded. A continuation can
be supplied with `-Continuation <control-file>`. Each run copies the source profile
into its output directory, and merges only new shader-cache files back afterwards;
combat autosaves cannot advance the next run's starting checkpoint.

The runtime accepts diagnostic `LOLLIPOP_VSYNC`, `LOLLIPOP_MSAA` and `LOLLIPOP_AO`
overrides in addition to resolution/frame-rate overrides. The benchmark restores
the original INI bytes after exit, because window/UI events can persist effective
overrides. It records effective overrides in settings.json, and optionally polls
GPU usage/temperature in gpu.csv. Repeat without telemetry for final pacing checks:
monitoring tools and profiling can disturb timings. Do not run builds/captures in
the measured interval. Images are captured outside that interval. The runtime logs
the selected internal dimensions, host MSAA, frame cap and vsync at initialization.

Analyze with `python tools/frame_times.py <trace.log> --after "[control] clock"
--before "[control] trainer status"`. The tool rejects an incomplete measurement
window and retains all slow frames. Internal 3840x2160 rendered into a smaller
window is a 4K rendering workload, not validation of a physical 4K display path.

The local `.translation` cache stores HLSL and binding metadata. CMake hashes all
Xenos decoder/translator sources and headers to invalidate it automatically.
Exact microcode, stage, schema, translation-time diagnostics and payload checksum
are checked on load; rejected entries are regenerated. The existing DXBC cache
still uses final HLSL and compile flags as its key. Local game-derived cache files
must not be distributed. `LOLLIPOP_TRACE=compile` reports translation hit/miss cost
and complete shader wait time. `-Trace 'frametime,compile,hosttime,gputime'` adds
CPU submission/synchronization diagnostics; use separate clean runs for final FPS.

### Packed-color alias / bus distortion diagnostics

`LOLLIPOP_CAPTURE_PS=<hex pixel shader hash>` restricts `capturefx` to that shader,
including opaque draws. For the Stage 00 distortion composite use
`908FE94828CE9879`. Prefer this bounded capture over all blended draws at 4K:
full-frame readbacks pause gameplay and can consume gigabytes. Packed UNORM10
targets are now supported by the BMP dumper. Trace resolves include all color
surface registers and source/destination DXGI formats.

`captureps <hex pixel shader hash>` selects and captures a shader live, without a
restart. Selected captures include `_before.bmp` and the normal after-draw BMP,
with FP16 RGB displayed at 1/8 exposure (alpha and range logging unchanged).
At most eight selected draws are saved per frame. This is for pass isolation;
it does not suppress the draw or change rendering. `shadowgrid` toggles the
experimental native D24S8 shadow lookup grid; it defaults **off** because the
bus-fire artifact was not resolved by the A/B test.

The debug-only `coloralias` control command toggles synchronization of the
single-sample UNORM10 / 7e3 views of the same EDRAM base and pitch. It defaults
on; toggling off is only for comparisons, not a graphics option. Allow several
frames after toggling before comparing. This does not implement arbitrary EDRAM
overlaps, different pitches, or multisampled format reinterpretation.

GPU regression (Visual Studio developer environment):
```
clang-cl /nologo /std:c++20 /EHsc tests/color_alias.cpp /Fe:build/astra-audit/color_alias.exe /Fo:build/astra-audit/color_alias.obj /link d3d11.lib d3dcompiler.lib
build/astra-audit/color_alias.exe
build/astra-audit/color_alias.exe hardware
```
The test checks every 7e3 code against an independent mathematical reference,
then checks an exact packed RGB/alpha round trip on WARP and the hardware device.

### Rectangle depth/stencil clear regression

The XDK clear fast path used ClearDepthStencilView, which ignores rectangles and
stencil write masks. tests/depth_clear.cpp exercises the replacement draw on D24
and D32 depth/stencil surfaces: disjoint partial clears, protected stencil bits,
depth-only and stencil-only writes. Run after tools/vsenv.ps1:

```powershell
clang-cl /std:c++20 /EHsc tests/depth_clear.cpp /Fe:build/astra-audit/depth_clear.exe /Fo:build/astra-audit/depth_clear.obj /link d3d11.lib d3dcompiler.lib
& build/astra-audit/depth_clear.exe
& build/astra-audit/depth_clear.exe hardware
```

XDK clear traceframe records include the depth, flags, stencil reference/masks,
formats and pitch. A zero pixel-shader invocation count on depth/stencil-only
passes does not establish that rasterization or stencil writes failed.

`manual` hands input back to the physical controller/keyboard while leaving the
control-file diagnostic commands active. Use it after a checkpoint boot route;
subsequent queued `press`/`stick` commands no longer replace player input.

`omitps <hex hash>` is a bounded diagnostic: suppress that pixel shader's color
draws for 180 presented frames, then automatically restore normal rendering.
`omitps 0` restores immediately. It is not persisted and must not be used as a
fix or in final visual/performance acceptance.

Partial-resolve placement regression (after tools/vsenv.ps1):
```powershell
clang-cl /std:c++20 /EHsc tests/resolve_region.cpp /Fe:build/astra-audit/resolve_region.exe /Fo:build/astra-audit/resolve_region.obj
& build/astra-audit/resolve_region.exe
```
Destination texture coordinates retain the rasterized rectangle origin; only
copying from the origin maps to destination (0,0). A containing atlas contributes
its own base offset as well. See Xenia's GetResolveInfo destination addressing:
https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/draw_util.cc
