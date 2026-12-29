# Project handoff — 2026-10-31 (updated 2026-12-15)

> History. Current state: [README.md](../README.md), [KNOWN_ISSUES.md](../KNOWN_ISSUES.md) and
> [CLAUDE.md](../CLAUDE.md).

## 2026-12-15 (evening): non-volatile register locals, from ReXGlue's analysis (branch `register-locals`)

ReXGlue SDK 0.15.0 (`rexglue codegen`, BSD-3 source, the tool reports GPL-2.0-or-later) analyzes
default.xex without errors or hand-written switch tables. Its function list is a subset of
ours: 227 of our functions are pieces XenonRecomp split off 68 functions whose .pdata length
is too short. With `non_volatile_as_local` it marks 103 functions as register sharing
(funclets reading their caller's registers, e.g. 0x82BF9A18 reads r21/r12) and reports no
other function that reads a non-volatile register before writing it.

Ported to our pipeline (no ReXGlue code or runtime): the 68 sizes and 103 addresses are in
config/lollipop.toml; tools/patches/xenonrecomp-lollipop-share-registers.patch adds
`share_registers` (those functions keep registers in ctx; a call to one stores the caller's
locals, reloads them and restores ctx to the caller's entry values; locals start from ctx;
setjmp stores and reloads them). recompile.py now writes inline tables as TOML (it wrote
JSON, which crashed the generator for any `functions` entry), and its Python 3.10 reader
takes multi-line arrays and inline tables. kModuleAbiVersion 2.

| 1x, 60 s, warm | Before | Register locals |
|---|---|---|
| Uncapped | 142.6 fps, p50 6.84 ms, 1% low 78.7 | 163.7-168.1 fps, p50 5.82-5.97 ms, 1% low 91-96 |
| Cap 120 | 119.3 fps, 1% low 85, max 20.9 ms | 119.7 fps, 1% low 94, max 14.5 ms, none > 20 ms |

Checked: the route (save load, cutscene, Stage 00 gate) and 40 s of fighting; gate and
checkpoint shots match the old build. Not checked: later levels, Linux. Two bugs found on
the way were mine (zero-initialised locals written into ctx; ctx not restored after a call
to a sharing function) and showed up as crashes in the C runtime startup.

## 2026-12-15 (later): frame pacing toward locked 60 / 120 (branch `frame-pacing-120`)

Warm cache, Stage 00 checkpoint route, i7-10750H + RTX 3070 Laptop, VSync off,
60 s windows (`tools/benchmark_checkpoint.ps1 -FrameLimit N`):

| Setting | Before | After |
|---|---|---|
| 1x, cap 60 | max 27.3 ms, 2 frames > 20 ms | max 17.8 ms, none > 20 ms (locked) |
| 1x, cap 120 | 119.2 fps, 1% low 79, max 30.1 ms | 119.3 fps, 1% low 85, max 20.9 ms |
| 3x, cap 60 | not measured | max 23.4 ms, 1 frame > 20 ms |
| 3x, cap 120 | not measured | 109 fps: the GPU is at 100% (GPU limit) |

- Shader cache preload (xenos_backend.cpp startPreload): every cached translation
  of this translator version loads at start (382 in 1.3 s). Warm first-use waits
  went from 100 (1.2 s, up to 54 ms each; CreateShader alone is 10-50 ms) to 3.
  `LOLLIPOP_PRELOAD_SHADERS=0` disables it.
- Texture uploads shared by content (texture_cache.cpp content_): 89% of uploads
  re-created data already decoded (streaming / pool moves). Matching bytes (two
  64-bit hashes + every fetch field the result depends on) reuse the texture and
  its mip chain; LRU past ~512 MB; volatile (movie) textures excluded.
  `LOLLIPOP_TRACE=nosharetex` disables, `texslow` logs upload costs per frame.
  Untiling reads guest memory directly (tests/texture_untile.cpp, texture_share.cpp).
- What limits 120 at 1x: the engine's main thread (game logic + frame submission,
  98% busy; the CP idles ~4 of 6.6 ms). Its time is spread over translated game code
  (top function 2%). Tried: PGO of the game module +2-3% (not adopted;
  `LOLLIPOP_MODULE_FLAGS` reproduces it); generator register locals crash at start
  (analyzer-split functions read registers live from the code that jumps into them,
  as in Tenchu Z); threaded rendering is already on (0x832B5B30 = 1, ONETHREAD off).
  A faster CPU or merging the split functions so register locals become safe are the
  remaining routes. Remaining 1x spikes: texture bursts of new (unshared) content.
- Profiling: `-Sample` with `-Trace frametime,hostprof` samples the CP, the main
  thread and (`LOLLIPOP_PROF_GUEST=<id>`) any guest thread.

## 2026-12-15: cold-cache shader stalls reduced (branch `shader-stall-lookahead`)

Cause found: compiles were queued only by the draw that needed them, so a cold
cache compiled one vertex/pixel pair at a time while the worker pool idled.

- On a shader miss the command processor now walks the commands still queued
  (rest of each active buffer, nested IBs) and queues every unknown IM_LOAD; a
  waiting draw steals its own job; pool = 3/4 of the cores (2-12).
  `LOLLIPOP_SHADER_LOOKAHEAD=0` / `LOLLIPOP_SHADER_THREADS=N` for comparisons.
- Translator: statically indexed temporaries are separate variables, param gen
  no longer indexes r dynamically, swizzle select is a ternary chain. Offline:
  indexable-temp shaders 42/60 -> 7/60 at O1; FXC time -25%.
- Cold checkpoint route (`tools/benchmark_checkpoint.ps1`, 1x, empty shader cache,
  same save): blocking shader waits **98.3 s -> 42.6 s (lookahead) -> 34.4 s (both)**
  (later same-session baseline of this build: 26.5 s; cold runs vary).
  Screenshots render correctly. Warm 3x runs (2 per build, alternating): no
  measurable frame-time change either way (104-113 avg fps both).
- Two-tier first use (same day): a shader missing from the disk cache is compiled
  with `D3DCOMPILE_SKIP_OPTIMIZATION` first (about half the FXC time), then
  recompiled optimized by at most 2 workers at lowest thread priority (newest
  first, only when no first-use job waits); the command processor swaps the
  optimized object in at the shader's next use (`readyShader`). Only optimized
  code goes to the disk cache, so warm runs never see quick code. Same route,
  same session: **26.5 s (off) -> 18.5 / 14.1 / 13.7 s (on, 3 runs)**, cold p99
  frame time 60 -> 19-35 ms, average fps unchanged; warm 3x afterwards 111 fps.
  `LOLLIPOP_QUICK_SHADERS=0` / `LOLLIPOP_UPGRADE_THREADS=N` for comparisons.
  (Quick-only as a permanent tier stays rejected: 3.4x instructions.)
- Waits left (~14 s): split evenly between vertex and pixel shaders, mostly
  compiles a worker had already started from the lookahead when the draw came.
- Disc prefetch tried and archived ([experiments/disc-shader-prefetch.patch](experiments/disc-shader-prefetch.patch)):
  each package's SeekFreeShaderCache holds XMemCompress (LZX) groups of shader
  containers; extraction is exact (211 of the route's 212 pixel shaders are in the
  opened packages), but only ~4% of a package's 1-2k pixel shaders are used, so
  prefetching them all made waits worse (41 s with 7 workers) or no better (28 s
  with 2 lowest-priority workers). Vertex shaders cannot come from the disc: the
  game's D3D rewrites their vfetch instructions when binding. Revisit with a list
  of used shader hashes (no game data) if first-run stalls still matter.
- Benchmark note: `benchmark_checkpoint.ps1` merges the run's cache back into the
  source profile unless `-NoCacheMerge` is passed; repeated cold runs need it.

## Authoritative working version

GitHub `master` was synchronized through PR #2, merge commit
`7f8d8a41b393c2bd9c27b2fa76b256a99622b49a`. This brought across 20 commits
since the original `dc9aac8` handoff, including the latest renderer helpers and
tests. Its source tree matches local `1faea97`. The PR Windows workflow
[run 41195960278](https://github.com/8bitninja64/lollipop-chainsaw-rechopped/actions/runs/41195960278)
completed successfully. This is development-build evidence, not release acceptance.

The current working source includes primitive visibility/query completion,
shader and texture cache invalidation, signed texture filtering, particle fetch,
cube reflections, cinematic loop constants, HDR/resolve scaling, color grading,
masked depth/stencil clears, partial resolves, F1 Cheats and frame-pacing work.
See DEVELOPMENT_STATUS.md for individual evidence and limitations, DEBUGGING.md
for diagnostics, and tests/ for regression fixtures.

## Alpha recovery

The local `v0.1.0-alpha` ZIP used the older `d5e4dae` runtime and omitted later
uncommitted renderer changes. Its acceptance report is withdrawn. The owner
reported a black first-person bicycle cinematic and poor frame pacing.
Omitted fixes alone have NOT been proven to explain every reported symptom:
both old and restored renderer builds displayed the bicycle scene with warm caches.

The existing later development executable was restored to the owner's named
installation with settings and saves preserved. Its SHA-256 is
`F5274CD806606DA3FC0F31A3B9F69E7E3A57367CD16A4FF5B4A1EEA61B723ED1`.
Five runtime dependency DLLs matched the earlier kit byte-for-byte. The old
executable and metadata were backed up; local-recovery.json records the change.
The original package manifest does not describe this replacement executable.
Normal launch loaded 51,612 functions, initialized XAudio2 and used the RTX 3070
Laptop GPU at the owner's 720p, 2x MSAA, VSync-on settings. This launch check does
not certify a new ZIP or complete gameplay performance.

A subsequent rebuild of the synchronized source passed locally, producing
SHA-256 `410DB1E4AABCC2E54D5F6896B2522A6EB4C86BD0594372C75895D3FA336D7116`.
Executable hashes identify these local artifacts, not reproducible binary hashes
across toolchains. The restored installation retained the earlier tested binary.

## Measured cold-cache problem and deferred experiment

Required shader compilation blocks the renderer. In the uncompensated diagnostic
run, an engine time sample was 32,219.004 ms, including 31,924.785 ms of shader waits.
This establishes that host compilation delay enters the engine time calculation;
its complete causal contribution to each black-screen symptom is still under test.

An opt-in experiment excluded those waits at the existing GetMaxTickRate hook
and paused host audio during required-shader waits. Its comparison sample was
32,167.809 ms before compensation, including 31,881.604 ms of shader waits.
The cold-level run rendered the bicycle sequence and later bus explosion/flip.
This does not prove correct audio synchronization, all engine clocks, or acceptable
first-run performance. Long compilation stalls remain even when time is excluded.

The exact handwritten experiment is archived in
[experiments/shader-stall-timing.patch](experiments/shader-stall-timing.patch).
It is not applied, built, packaged or enabled by normal builds. The foreground
activation experiment is included in the patch; Windows can reject that request,
so it is not an established cure for background frame-rate caps.

Private evidence remains locally under build/alpha-recovery: old-warm,
restored-warm, live-cold, stall-control, stall-fixed, restored-install, and build
logs. Screenshots and game-derived shader sources/caches are not repository inputs.
The restored-cold timed route missed Game Start and is not a valid bicycle test.
Repeated screenshots also introduce stalls and are not FPS benchmark samples.

## Validation and unresolved work

- Local runtime rebuild passed. Color-alias round trip, masked depth/stencil
  clears and partial-resolve tests passed. All four package guard tests passed.
- All 201 freshly regenerated translated C++ units matched the existing generated
  units byte-for-byte. No missing manual edits to those units were found.
- Foreground state matters: background runs showed a 20 FPS cap. Do not interpret
  those results as the foreground engine's performance.
- Bus-front fire flicker (diagnosed 2026-12-17, see CLAUDE.md "Fire sharp-mask rectangle"): the
  game's own translucency sharp mask; no emulation fault found. Fixed by the shaped effect
  mask (always on; LOLLIPOP_TRACE=origmask for the original).
- Cold-cache stalls, cinematic/audio synchronization, occasional frame-time spikes,
  and complete release-installation validation remain open. Locked 4K60 is not certified.
- The owner will test levels. Developer testing should focus on engine correctness,
  installation, representative transitions, controls, saves and measured frame pacing.

## Next work and publication boundary

Start from current master. Preserve the existing rendering fixes and diagnostic
tools. Do not replace it with the withdrawn alpha baseline or enable the archived
timing experiment without a controlled comparison and regression checks.

For a new distributable, build the exact selected revision, record its provenance,
package it using tools/package.ps1, verify the extracted manifest, and test the
actual ZIP with both cold and warm caches. Keep ALPHA_VALIDATION.md historical;
write a separate acceptance record for the next candidate.

No release/tag or visibility change was made. Repository synchronization is not
approval to publish a public alpha. Game data, generated game code/modules, saves,
captures, shader caches, credentials and local dependencies remain excluded.
