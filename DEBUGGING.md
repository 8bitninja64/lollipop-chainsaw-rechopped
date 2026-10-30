# Debugging Lollipop Chainsaw Recomp XD

All tools below are built into the runtime. Logs go to the console (redirect stdout to a file).

## Automated test runs: the control file

`LOLLIPOP_CONTROL=<file>` makes controller 1 follow commands read from a file (lines appended while
the game runs are executed too). Commands (`runtime/kernel/control.h`):

| Command | Effect |
| --- | --- |
| `press <buttons> [ms]`, `hold`, `release`, `stick lx ly [rx ry]` | Input (`a`, `b`, `x`, `y`, `start`, `back`, `lb`, `rb`, `lt`, `rt`, d-pad...) |
| `wait <ms>` | Delay the following commands |
| `shot <file.bmp>`, `burst <n> <dir>` | Screenshots of presented frames (paths may contain spaces) |
| `traceframe`, `dumpframe` | Log every draw of the next frame; save its resolved textures to `build/resolved` |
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
- Shader-translator bugs: compare with Xenia's `shader_translator`/`ucode.h` rules; several fixes came
  from that (scalar operand slots, constant relative flags, maxas).
- Shaders that use memexport are logged once (`uses memexport`); only `45DE25B687582BDC` (texture copy)
  is emulated.

## Lessons

- Verify a fix over several runs; suspect emulation details (memory layout, sync, timing) first.
- When a test stalls, `threads` shows where every thread is, and the script tracer shows what the
  game logic is doing.
- Never let a guest-visible file "not exist" to skip content: the logo level hangs on a missing movie.
