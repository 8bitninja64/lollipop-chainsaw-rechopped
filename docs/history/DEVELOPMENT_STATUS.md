# Stage 00 investigation and development status

> History, written while Stage 00 was being repaired. Current state: [README.md](README.md) and
> [KNOWN_ISSUES.md](../../KNOWN_ISSUES.md).

## 2026-10-30: black event flashes / black metallic pickups

Two renderer defects repaired on the audit branch; the exact reported bus/car
flash and rescue-reward coin scene still require visual confirmation.

- `TextureCache::view` rejected every cube fetch (dimension 3). A live gate-frame
  trace in `build/astra-audit/events01/trace.log` has 39 unsupported bindings,
  including BC1 reflection cubes at 02E7A000 (64x64) and 02E6E000 (128x128).
  Cube textures now upload six independently untiled/endian-converted faces,
  distinguish cube/2D cache entries, and include all faces in memory validation.
  `withMips` generates each face's chain through the existing format conversion
  path, preserving the signed-filtering fix, then assembles a cube SRV.
  Face stride uses tile padding and 4 KB alignment, checked against Xenia's
  texture layout documentation (BSD; no third-party implementation copied):
  https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/texture_util.cc
- `XenosBackend::Impl::shader` previously returned null while the worker compiled,
  silently dropping the draw. It now waits on the entry's completion atomic;
  the worker publishes completion and notifies waiters. This prevents compilation
  latency from omitting geometry or fullscreen passes. Cold first use may hitch;
  failed shader compilation remains an error, not a fabricated replacement.
- `tests/texture_cube.cpp` exercises the actual production texture cache and mip
  path using synthetic BC1 data: six face colors, every texel at all seven mips,
  and a 2D view of the same guest address to check cache-key separation. Tiled
  and linear tests passed on WARP and the NVIDIA hardware adapter.
- Visible local run `build/astra-audit/events02/` reached the gate and street combat
  normally. Its captured frames report zero unsupported textures / compile errors;
  441 first-use shader waits were observed by the first combat capture. Health
  refill was enabled during combat diagnostics, so this is not a campaign pass.
  `events02/current.png` is still the opening cutscene; `gate.png`, `street.png`
  and `combat*.png` are the subsequent actual gameplay observations.

Do not claim the exact rescue coins or car/bus flashes are verified fixed from
these tests. Missing reflections plausibly explain black metal, but identify the
coin draw if it persists. For event flashes, capture consecutive frames around
that event and inspect resolves/targets if they remain after shader readiness.
The older manual run has a separate FXC failure for PS FE51D02B4F505B7C (X8000,
negate modifier on opcode 112 operand 4). It has not appeared in this reproduction;
its microcode/HLSL still needs capture before choosing a compiler workaround.
Guest packed mip tails remain unimplemented; this change retains host-generated
mips and does not claim exact guest mip-chain reproduction.


Updated 2026-10-30. Baseline: `dc9aac8246e50172cd5817836d294a2f954333d3`.
Working branch: `codex/astra-transition-audit`. The GPU query byte-order defect is
fixed and Juliet's visibility is restored. Normal gate-to-street progression passed
in repeated runs using ordinary controller input. A second fix rejects stale
shader-cache entries after shared-page writes; the latest run renders correctly
before/after the gate, during combat, and after death/Continue. Full Stage 00 and
campaign completion remain unverified.

## Current user priorities

Latest follow-up: rename Trainer to **Cheats**, then optimize higher frame rates.
The menu label is renamed. A measured engine cap blocked all PC settings at ~58 FPS:
ASH_GameEngine GetMaxTickRate (`0x8253A7C0`, vtable +0x12C) returns reflected
MaxSmoothedFrameRate=58. The new host override leaves original 30 FPS mode intact
and lets native display pacing control PC modes without rewriting game delta time.
Both runtime and module bindings rebuilt. Local street combat improved from 57.98
to 106.20 FPS with the 120 target; a follow-up 60 target measured 60.00 FPS / p99
16.931 ms over 20 seconds. These are short-scene results, not full-campaign guarantees.
See DEBUGGING.md for artifacts, hardware, overhead and reproduction. Also fixed
trace category substring matching: requesting cpstats had accidentally enabled cp
and flooded the log, invalidating the initial profiling baseline.
Normal-audio follow-up with only frame-time tracing also measured 60.00 FPS, p99
17.099 ms and worst frame 18.609 ms over 20 seconds (`perf60-audio`). The local manual
configuration is set to 60 with the FPS counter visible. Further optimization toward
a locked 120 remains open; don't describe the measured 106 FPS average as locked 120.

Latest request: add trainer-style cheats. Implemented Esc / Back+Start → Trainer:
continuous health refill, full special charge, individual refills, disable-all, and
live resource readout. All switches default off and remain session-only. Native
PlayerTick applies changes to the currently possessed local Juliet; no Kismet,
streaming, unlock, death, or save-format patches. Visible combat test `trainer01`
verified damage/refill/off behavior and normal special consumption. Final build
restart `trainer02` verified defaults, one-shot application, checkbox and disable-all
UI. `tests/verify_trainer_log.py` passes the seven combat-log checks. See DEBUGGING.md
for offsets, source references and reproduction. Medal/ticket edits and two-hit kills
remain unimplemented; do not treat third-party console addresses as verified here.

Finish skin and gameplay FX correctness before performance/features. The user will
test campaign levels; local engineering tests should be visible and focused on
renderer and engine behavior. Target stable 60 FPS, investigate higher rates only
with timing checks, then validate higher resolutions and add optional cheats and
appropriate modern settings. Existing settings already expose resolution scale,
frame limit, remapping, HDR and post effects; availability is not certification.
Measure frame-time percentiles and spikes, not only average FPS. Keep cheats off
in correctness tests and avoid permanent save changes from temporary cheats.

Skin26 (`LOLLIPOP_TRACE=file,nomips`) received positive user confirmation of skin
appearance. `build/astra-audit/skin26/angle.png` also shows smooth skin in gameplay.
This is a diagnostic result, not a reason to disable mipmaps permanently. A direct
probe of the current `withMips` implementation produces correct signed texels and
averages on WARP and the default hardware adapter. This initially missed the
failure: the game explicitly selects the discrete RTX 3070. Skin27 with normal
mips reproduced corruption; skin28 with only signed mips disabled was smooth.

## Rendering follow-up: signed filtering and mip corruption

Two independent defects now have synthetic D3D11 WARP regressions:

- `translator.cpp::scalarExpression` incorrectly selected src3's Z swizzle slot
  for scalar operand B when paired with a three-operand vector instruction. B is
  the X slot. A paired MAD/ADD shader produces `(1,2,3,13)` with the old translator
  and `(1,2,3,11)` with the correction. Both the local Tenchu Z translator and
  [Xenia's operand decoder](https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/shader_translator.cc)
  use X. No third-party implementation was copied.
- Signed normal textures were uploaded as UNORM and reinterpreted after filtering.
  The real WARP sample across signed +1/-1 returns -1 via that old path, instead
  of zero. Uniform signed 8/16-bit formats now use native SNORM base views;
  their shader post-conversion flags are cleared. The
  texture key includes sign and endian mode. Mixed-sign formats remain a gap.

These fixes are **not certification of Juliet's skin or FX**. Visible, silent
local runs skin15 through skin23 still show the skin corruption. Uploaded CPU
texture captures show intact smooth diffuse and normal maps. Full-resolution
per-draw captures show speckles already in base shader `B6E3550A5EA9B8EA`, amplified
by lighting shader `E996C84F24F2EB20`. Texture log lines precede their draw;
count 19164 is the skin mesh in this intro capture, 25224 is clothing. Earlier
interpretations that associated following texture lines with a draw were wrong.

Skipping depth-prepass VS `BE798413D600BF1B`, marking vertex position precise,
and disabling depth separately for either skin pixel shader did not remove the
corruption. The precise-position experiment was removed. Those bypasses were
diagnostic environment settings only, never default fixes. Test commands are
in DEBUGGING.md; captures and game-derived shader dumps stay in ignored build/.
Skin29 captured the actual normal texture and every mip after generation. Its top
level is intact, but mip 1 already has a mean absolute error of 27.7 display-byte
units versus a box average, reaching 117.5 at mip 10. Captures:
`build/draw-captures/5319_1_t0.bmp` and `_m1.bmp` through `_m10.bmp`.
The isolated original `withMips` path, explicitly selecting the RTX 3070 using
DXGI high-performance adapter preference, reproduces the fault: alternating
signed bytes +1/-1 become -128 at mip 1, rather than zero. This is independent
of game code, assets, camera, depth and shader translation.

The fix in `texture_sign.h::signedMipFormat` and `texture_cache.cpp::mipFormat`
decodes signed base textures into floating-point mip chains before GenerateMips:
8-bit SNORM becomes 16-bit float; 16-bit SNORM becomes 32-bit float, retaining
channel count and enough precision for the source. Normal filtering stays on.
The new `tests/signed_texture_mips.cpp` passes on WARP and explicitly selected
RTX 3070: zero averages and negative channels survive every level. Skin30 is
the visible normal-filtering validation run: `skin30/intro.png` and `route3.png`
show smooth skin in close-up and gameplay. Attack trails and sparks are visible
in `skin30/fx/burst_00005.bmp`; complete FX correctness remains unverified.
The user requested manual playtesting now. End automated inputs and launch the
fixed executable without LOLLIPOP_CONTROL or diagnostic shader/mip overrides.
Wait for their FX observations before further visual changes. Performance and
optional modern features remain the next requested priorities.

### FX follow-up: vertex fetch addressing (user reports stretching in all FX)

The user confirmed skin improvement but reported attack FX, particles/fire and
screen effects still glitching/stretching. In fx31, particle vertex shaders
`4D021C4DFD979494`, `096365FC8FCD3E03` and `D4076F19B5328D58` all encode
vertex-fetch rounding bit 15 of word 1 as zero. The translator nevertheless
emitted `floor(index + 0.5)` unconditionally. Fractional indices selecting one
particle per four vertices therefore split the quad between different records.
`ucode.h::vertexIndexRounded` now decodes that bit and `emitVertexFetch` floors
without adding 0.5 unless rounding is requested.

The same shaders contain mini-fetches in word 1 bit 30. `isMiniFetch` previously
tested word 0 bit 19 (the required-one field), misclassifying them as full fetches.
The corrected decoder retains the last full fetch's index, constant and stride.
These semantics were independently checked against Xenia's vertex-fetch decoder
and DXBC implementation; no third-party implementation was copied:
https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/ucode.h
https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/dxbc_shader_translator_fetch.cc

`tests/shader_vertex_fetch.cpp` executes translated synthetic fetch instructions
through a compute harness on D3D11 WARP. It covers flooring and rounding with
quarter-step indices, and mini-fetch address reuse with an overwritten source,
different encoded constant and zero encoded stride. The fixed version passes;
restoring only unconditional rounding makes its numeric validation fail.
Native build and all three captured particle-shader compilation checks pass.
fx32 confirms c254.x=0.25 and c255.x=0.125 in the live particle draw, proving
the actual index sequence is vertexID/4+0.125 (not merely a synthetic scenario).
`fx32/game.png` restores the objective marker; `fx32/fxpaused.png` shows coherent
street smoke/fire. After death/Continue, `fx32/attack/burst_00010.bmp` shows
bounded chainsaw trails and sparks. Earlier combat2/3 bursts captured menus and
combat4 captured death; they are not evidence of successful combat validation.
Full-screen and remaining combat FX are not yet comprehensively verified.
The local Tenchu Z reference has the same incorrect mini bit and unconditional
rounding; do not restore either inherited implementation.
Also investigate shader `FE51D02B4F505B7C`, rejected by FXC in the
manual playtest log (X8000 invalid negate modifier, opcode 112). That shader has
not yet been captured in fx31, and its causal connection to stretching is unproven.

## Confirmed primitive visibility defect (2026-10-30 follow-up)

`runtime/gpu/null_gpu.cpp::executeType3`, EVENT_WRITE_ZPD (0x5B), compared
big-endian-decoded `load32` results with the little-endian host representation of
the D3D completion sentinel. This was an actual byte-order error, not a camera or
UnrealScript workaround.

The game writes `0xFFFFFEED` with PPC `stw` at `0x829EF180` and checks it with
ordinary `lwz` at `0x829EF300`/`0x829EF308`, followed by `cmpwi` at
`0x829EF378`/`0x829EF380`. Its alternate command-buffer path writes the same
sentinel using MEM_WRITE with 8in32 byte swapping. GPU count results themselves
are little-endian, and GetData at `sub_829EF248` converts those counts separately.
The old runtime incorrectly compared `load32` against `0xEDFEFFFF`, then zeroed
the query record. Thus completion appeared successful with zero passed samples.

Evidence:

- Before correction (`trace5`), Juliet reached `sub_827E0B08` with r8=0 and her
  LastRenderTime remained -1000. The final native write at `0x827E1B14` was skipped.
- With the correction (`trace6`), live ZPD records show `FFFFFEED/FFFFFEED` at
  offsets 16/20, alternating zero begin records with recognized end records.
- Juliet passes sphere culling, occlusion returns 0 (not occluded), and reaches
  the relevance function with r8=1. Her captured LastRenderTime=133.41856 closely
  tracks LastSubmitTime=133.44353. `trace6/shots/street_j16.bmp` visibly shows her
  full mesh and chainsaw and restored surrounding geometry.
- The byte-level regression in `tests/gpu_query_counts.cpp` passes with the fix
  and fails at line 28 when the old swapped sentinel is substituted. It checks
  begin/end records, little-endian returned counts, incomplete sentinel pairs,
  stale records and legacy ZFail sentinel locations.

The query protocol is isolated in `runtime/gpu/query_counts.h`. It preserves the
existing 1000-sample conservative fallback; it does not implement actual hardware
occlusion counts. No actor visibility, level streaming, Kismet or game-state field
was overridden. True rasterizer query feedback remains a renderer improvement.
Xenia's [EVENT_WRITE_ZPD implementation](https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/command_processor.cc)
corroborates the distinction: its swapped sentinel comparison uses raw host struct
loads, unlike this runtime's big-endian `load32`. No third-party code was copied.

The older investigation below records the evidence that led to this fix; its
"next investigation" recommendations are historical, not unresolved camera diagnoses.

### Normal progression validation

In `build/astra-audit/trace7`, primitive and ZPD diagnostics were disabled. Normal
movement reached the gate prompt. Y activated `ASH_SeqEvent_Used_4` and the cutting
action; holding the left stick down completed the cut; X activated `Used_5`.
Matinees 31, 20 and 21 completed, the bus sequence played, and the game opened
`St00_Sec01_Area_0_1_KIS.xxx` itself. The `progress/` capture confirms:

- Both gate events have TriggerCount=1 (ActivateCount is not the persistent counter).
- Street bShouldBeLoaded, bShouldBeVisible and bIsVisible are true; LoadedLevel
  names the street PersistentLevel and no load request remains pending.
- Juliet is visible alongside street enemies. Mesh submit/render times are
  202.76891/202.73599, respectively.

`tools/verify_street_progress.py` checks these predicates and passes this capture;
it fails the pre-fix `trace5/street` capture. The normal input continuation is
`tests/control/street_gate.txt`; append it with the audit runner's `-Continuation`.
Enemy attacks, damage, grabs and death were observed. The unattended combat input
did not clear this encounter, so this is not a combat-completion or campaign pass.

The recorded continuation then passed again in `trace8/street`, a third fresh
process with the visibility fix: Used trigger counts [1,1], street loaded/visible,
and mesh submit/render times 163.43631/163.40486. This run exposed severe stretched
geometry, so passing the state verifier alone does not certify visual correctness.

### Observed next blocker: death/retry rendering

Trace7's Continue action reloaded Stage 00 and entered its intro, then texture
creation began failing across multiple sizes/formats. The next screenshot crashed
at `D3D11Renderer::captureIfRequested` because CreateTexture2D's failure was ignored
and CopyResource received a null staging texture. That secondary error path now
checks both GetBuffer and CreateTexture2D results. Texture allocation and Present
failures now report HRESULT and GetDeviceRemovedReason instead of losing the cause
in repeated generic errors. These guards do not claim to recover a lost device.

The cause of the preceding rendering failure is not yet established. Trace7's final
process exit was an access violation despite its earlier successful street milestone.
Keep its evidence. Also retain the intermittent oversized bright effect seen near
the gate in that run; do not conflate it with the fixed CPU visibility rejection.

Trace8's death/Continue reload returned to gameplay without reproducing the allocation
failure, but the stretched geometry remained. A differential run using the existing
`nomirror` diagnostic was tested in trace9: street-state checks passed again, but
severe stretching persisted with per-draw vertex uploads. Disabling the mirror is
therefore not a demonstrated repair. The failing frame includes large skinned-mesh
draws using VS `5018D0507AEEB859`; shader input/output probing and a `wholevb`
comparison are the next controlled tests. No cache or shader correctness fix is
established yet. Native draw
tracing now prints the actual vertexCount; previously direct draws printed a stale
CPU index-vector length, which was misleading during this investigation.

Trace10 (`nomirror,wholevb`, VS probe `5018D0507AEEB859`) also passed the street
state checks (submit/render 163.47780/163.44516). The pre-gate bright stretching
persisted; the post-gate capture was clear. A death/Continue retry then produced
black stretched geometry without texture-allocation errors. Thus neither full
uploads nor the first six finite probed vertex outputs establish a rendering fix.
The large 25224/27156-vertex draws use both `5018D0507AEEB859` (24-byte packed
positions) and `A61EE8B47F51E808` (32-byte float positions) across captures.

### Confirmed shader-cache invalidation defect

`runtime/gpu/null_gpu.cpp::executeType3`, IM_LOAD (0x27), reused a cached shader
when its pages were watched. `Memory::watchPages` marks whole pages valid per
client, not per cached entry. Loading shader A after a write can re-arm a shared
page while shader B still holds pre-write bytes. Reusing B's old hash is invalid.
The correction compares the entry's complete bytes before reusing its hash;
unchanged shaders still avoid hashing and compilation. Rate-limited diagnostics
record cases where the old watched-page shortcut would have accepted stale bytes.

Trace11 has already confirmed this condition at `B1004040` (219 dwords),
`A0718880` (468), `A0726C40` and `A0727440` (144 each). More than 32 stale loads
were detected by the death/Continue reload. With normal GPU settings (no `nomirror`,
`wholevb`, or VS probe), pre-gate j11/j20 and the post-gate screenshot show intact
geometry; street verification passes with submit/render 163.93086/163.90907.
Sustained ordinary combat registered five enemy death events and score 2500, then
the player died. Continue returned to the gate with correct geometry in `retry.png`,
unlike trace10's black stretched retry. This supports the cache correction, but
does not certify every scene or full Stage 00 completion.
TextureCache has a similar per-page/per-entry validity risk;
investigate it separately rather than assuming the shader correction fixes textures.

The requested local reference `../TenchuZ_Recomp`, HEAD
`617eeda`, contains the same IM_LOAD watched-page shortcut in
`runtime/gpu/null_gpu.cpp` and the same shared validity-bit implementation in
`runtime/kernel/memory.cpp`. It therefore corroborates the inherited mechanism,
not its correctness. Its command processor has no EVENT_WRITE_ZPD (0x5B) handler,
so it is not a reference implementation for the Lollipop query sentinel fix.
No Tenchu files or game assets were copied or modified.

### Per-entry texture invalidation (follow-up)

Trace11's second combat/reload sequence exposed garbled pause-menu text while
geometry remained intact. `TextureCache::view` had the same shared-page validity
error and also skipped a changed watched texture if already checked that frame.
`Memory::unwatchForWrite` now advances a page write version; each texture captures
its own `PageStamp` before reading. Re-arming a page for another texture cannot
validate old contents, and changed watched textures can refresh within a frame.
The existing sampled-checksum policy for volatile textures remains an approximation.

`tests/page_stamp.cpp` passes the overlapping-entry, unrelated-page, range-change
and write-after-capture cases. Removing the version comparison makes it fail at
line 16. Runtime builds and both standalone regressions pass. Trace12 with normal
settings passes street verification (submit/render 163.37683/163.34404), shows intact
geometry, and has readable pause-menu text both before and after an ordinary
checkpoint Restart. No `stale shared-page texture` diagnostic was observed in that
run through Restart; the exact causal attribution of trace11's text corruption
therefore remains provisional despite fixing the demonstrated cache-design error.

## Independent findings

### Engine-focused follow-up (trace14; user takes over campaign testing)

The user requested visible local engine tests and will test the levels personally.
Do not spend subsequent runs trying to play the entire campaign. Keep automated
reproductions bounded to an engine hypothesis. The audit launcher now opens visibly
by default; `-Hidden` is an explicit opt-in. A process launched with LOLLIPOP_CONTROL
replaces controller-1 input even after its queue empties, so manual testing requires
a normal launch with that variable cleared.

Trace14 captured consecutive game frames and resolved D3D surfaces, exercised
death/Continue and sustained combat (score 6500), and dispatched normal Touch and
Matinee events in the parking-lot approach. No full-stage pass is claimed. Source
inspection found that screenshots use a staging CopyResource, blocking read Map,
and mapped RowPitch; no simple BMP row-stride defect was identified. Horizontal
slicing from trace13 was not reproduced in the inspected trace14 gameplay frames.

**Verified binary-data evidence:** the loaded UnrealScript for
ASH_JulietPawn.SetDamagePostProcessEffect references `MaterialEffect_v01` and
`Damage_Strength`; UpDateDamagePostProcessEffect references Health, HealthMax and
SetScalarParameterValue. The active MaterialEffect resolves through
FX_POS_Stage01.Materials.MI_FX_PP_Stage01_All_new to its matching parent material,
whose reflected parameters include Damage_Strength, USE_Scanline,
USE_Scanline_texture and a color-offset mask. These are original runtime objects,
not reconstructed names. Local extraction scripts and captures are in trace14.

**Tentative:** trace13's sliced low-health image could be an intended damage
effect. The evidence above does not establish that its shader translation is
correct. Compare a damaged frame's scene resolve against the final composite and
the original shader before changing that effect. Skin-surface noise and occasional
thin stretched effects also remain visually unresolved; do not label them fixed.

Both standalone query/page-stamp regressions and all 68 original-instruction
checks passed again. The automated process exited normally. The same executable
was then launched visibly with LOLLIPOP_CONTROL cleared and local file tracing
under `build/astra-audit/visible-session/`; the native window was observed on the
desktop. No new rendering correction was claimed or introduced in this follow-up.

### Fresh-process checkpoint load (trace13)

The normal menu opened `savedrive:\AshGame.sav`, offered "Start from last
checkpoint?", and restored visible Juliet at the gate. Normal Y/stick-down/X
interactions then reached street enemies. This is direct evidence of checkpoint
recognition and resumed progression, not full save compatibility certification.

The first two sequential captures contained unreadable object-table targets.
Live peeks subsequently showed a changed object pointer at slot 104127, so a
cross-region dump cannot be assumed atomic even around a pause menu. The later
`street_paused` capture has a readable object table. Selected-field verification
confirms both Used trigger counts are 1 and the street is requested, loaded,
visible, and not pending. Juliet is not hidden. However, submit/render times are
136.076/224.176: the recent-render predicate fails. Do not loosen that predicate
to turn a paused capture into a pass. A subsequent live capture was unreadable.

The verifier now reads only its required reflected properties instead of expanding
unrelated pawn arrays. It still rejects invalid object tables, missing required
fields and failed predicates. Trace12 remains a pass; pre-fix trace5 remains a
failure. Full snapshot reports retain their original strict behavior.

`loaded.png` shows surface noise in the intro and `live.png` shows horizontal
image discontinuities during an enemy grab. Their causes are unknown; distinguish
capture/resolve synchronization from actual rendering with consecutive frame
captures before changing GPU behavior. The game exited via the control-file quit
command. All logs, inputs, hashes, screenshots and dumps remain local under
`build/astra-audit/trace13/`. Full Stage 00 and campaign completion remain unverified.

### Original-binary toolchain verification, 2026-10-30

**Verified:** Ghidra 12.1.4 headless imported the locally decoded XEX, saved and
reopened its database. GhidraMCP 7.0.0 accepted real `create_function`,
`get_functions`, `force_decompile`, and `save_program` requests via its stdio bridge.
The reusable setup and tool inventory are in DEBUGGING.md. No game binary or
decompiler export is tracked.

**Verified:** The stock `PowerPC:BE:64:64-32addr` decoder failed the VMX128 helper
at `0x82BD64D8` and resumed at unaligned `0x82BD64DA`; the bridge nevertheless
reported success. The separately installed Xenon decoder correctly decodes the
instruction as `stvx128 vr64,r11,r12`. `tools/verify_ghidra.py` passes 68 exact
address/instruction checks on the Xenon export and rejects a deliberately corrupted
export. This validates those sites, not every VMX128 instruction or p-code semantic.

**Verified:** Original native visibility instructions at `0x827E1AF8` load the
predicate from stack+0x17C. `0x827E1B08` branches past the component timestamp write
when zero; `0x827E1B0C` loads the component from scene-info+8, and `0x827E1B14`
stores the time to component+0x1D0. This independently corroborates the runtime trace
and reflected LastRenderTime evidence rather than relying on generated C++ alone.

**Strongly supported:** Functions `0x829EEF98` and `0x829EF248` implement query
issue and query-result retrieval. Their database names are explicitly marked as
candidates. Decompiled calls to register-save helpers currently have misleading
return types; inspect assembly and model the Xbox ABI helpers before trusting
inferred parameter lists. Full campaign completion remains unverified; this toolchain
work does not change that milestone or introduce a new gameplay bypass.

The project should be continued, not restarted. The existing module/runtime boundary,
reproducible generator patches, disc verification, control-file driver and script tracer
provide a useful development foundation. GitHub integration read access and repository
push permission were verified. The original checkout was clean and matched the baseline.
All six handoff/architecture/build/debugging documents were read, together with runtime,
generator and generated-code paths and the development history.

Local Windows runs reached the visible missing-player/missing-street state. These runs
do **not** establish full courtyard combat completion or 60 FPS: the local executable's
INI was configured for 30 FPS, and the timed route has no milestone assertions. A screenshot
that looks like a close camera is insufficient to establish a short CPU camera distance.

### The inherited camera and audio diagnoses are not established

In `build/astra-audit/trace3` (instrumented runtime, original input route, end-only dumps):

- `CalcCameraDist` returned float 200 in all 5,538 captured calls.
- `UpdateAndGetParams` returned float 1 in all 5,533 captured calls.
- The active over-shoulder camera instance had `FollowCameraDistanceNow` approximately
  459.99976, target 200, zoom rate 1 and zoom disabled.
- At capture, camera cache location was approximately (-19410.33, 52.79, 224.61),
  while Juliet's actor location was (-18827.46, 52.79, 88.15). These are not coincident.
- Juliet had `bHidden=false`, `mIsCameraFade=false`, cinematic-mode flags false;
  her mesh had `HiddenGame=false`, `bOwnerNoSee=false`, `bOnlyOwnerSee=false`,
  `ScreenDoorFadeOpacityOverride=1`, unit scale, finite bounds and `bAttached=true`.
  The controller's `HiddenActors` array was empty.
- Mesh `LastSubmitTime` matched world time (132.42987), but `LastRenderTime=-1000`.
  Other skeletal components did have current render timestamps. This is a concrete
  reason to investigate native primitive visibility and view construction next.
- `AudioComponent.IsPlaying` returned false 45,960 times and true 1,412 times.
  Earlier caller traces identify zombie `AllSoundComponentCheck` and `ASH_BGMChange.Tick`.
  Aggregate call frequency is not evidence of a permanently playing blocking sound.

These observations supersede treating `TestCameraFade` as a proven cause for this
reproduction. Calling `PrimitiveComponent.SetHidden` does not reveal its argument.
Earlier captures may represent a different state; retain them rather than assuming equivalence.

### Street streaming and Kismet

The captured `LevelStreamingKismet` for `St00_Sec01_Area_0_1_KIS` has all of
`bShouldBeLoaded`, `bShouldBeVisible`, `bHasLoadRequestPending`, `bIsVisible` false,
and `LoadedLevel` null. `St00_Heli_Kis` is requested, loaded and visible.
Thus the captured missing street level is **not an outstanding loader request**.
This does not exclude a request having existed earlier and subsequently being cleared.

Recovered graph (object paths below omit `.TheWorld.PersistentLevel.Main_Sequence`):

1. `St00_Sec01_Area_0_KIS.ASH_SeqEvent_Used_4`, enabled but activation count zero,
   originates on `ASH_Trigger_4` near (-17392.21, -2.62, 40.10).
2. Its Used output starts `ASH_SeqAct_CuttingScene_0`. Finished reaches
   `SeqAct_Toggle_16`, whose EventLinks reference `ASH_SeqEvent_Used_5`.
3. Used_5 (disabled and unactivated in the snapshot) leads through
   `ASH_SeqAct_ToggleCinematicMode_10`, `SeqAct_Interp_31` (Blaow! output),
   `ASH_SeqAct_ToggleCinematicMode_6`, `SeqAct_ActivateRemoteEvent_13`,
   `SeqAct_Interp_20`, `SeqAct_Interp_21`, `SeqAct_Delay_3`, `SeqAct_Interp_3`,
   `SeqAct_Teleport_17`, `ASH_SeqAct_ToggleCinematicMode_1`, then
   `ASH_SeqAct_ToggleCinematicMode_34`.
4. CinematicMode_34 Finished activates `SeqAct_ActivateRemoteEvent_0`, which sends
   `St00_Sec01_Area_0_0_Ready`.
5. `STAGE00_PL.SeqEvent_RemoteEvent_58` receives that event and activates
   `SeqAct_MultiLevelStreaming_86` on input 0, requesting `St00_Sec01_Area_0_1_KIS`.

This is a concrete loading path, not proof that it is the only path or that the game
should already have reached it. These nodes were unactivated in the captured state.
`SeqAct_MultiLevelStreaming_37` also names the street and helicopter packages, but
its upstream event is console event `Suv1`; do not mistake that debug route for normal progression.

The active `SeqAct_WaitForLevelsVisible_0` in the courtyard package waits for
`St00_Crowd_Kis`, not the missing street package. Its relevance remains unproved.
Active background zombie Matinees in the inspected snapshot have `bLooping=true`.
`SeqAct_Interp_58` repeatedly deactivates and restarts through `SeqAct_Delay_21`;
it is not simply stuck forever without completion.

## Current hypotheses and next experiment

| Priority | Hypothesis | Evidence and confidence |
| --- | --- | --- |
| 1 | Native view/primitive visibility rejects the playable mesh, or the rendered view differs from the script camera | Medium. Script camera and mesh visibility flags are healthy while mesh render time never advances. Not yet a localized defect. |
| 2 | Normal progression prerequisites have not been satisfied, potentially downstream of unusable gameplay | Medium. Street request flags and relevant activation counts are zero; a concrete Used-event path precedes loading. Do not force that event. |
| 3 | A different latent action or visibility wait prevents a prerequisite | Low to medium. Need instance-specific activation/completion evidence and its outgoing link, not aggregate Matinee activity. |
| 4 | XMA completion protocol defect blocks a particular required sound | Low for this blocker; credible independent runtime correctness risk described below. No required sound has been tied to a stuck Kismet node. |
| 5 | Kernel synchronization or PPC numerical defect | Unlocalized. Raise priority only after a concrete failing predicate, callback or numerical value is identified. |

The camera/visibility problem and missing street request must remain separate tracks
until evidence connects them. The earliest missing prerequisite recovered so far is an
unactivated Used event; this is not yet a demonstrated divergence from a console run.

Next: capture the actual native scene-view origin/matrices and primitive visibility
decisions for Juliet's mesh. Generated `sub_827E0B08` contains a component render-time
write at guest instruction `0x827E1B14` (verified by disassembling `build/image.bin`),
using the component at `*(r25+8)`. Inspect the surrounding
visibility/relevance/occlusion branches and compare a visible skeletal component with
Juliet. This address/function is a code-search lead, not a recovered engine symbol.
Use a diagnostic mid-assembly hook, preserving all guest state, and gate logs by the
live component identity. Do not replace culling results or make every actor visible.

In parallel, drive toward the enabled normal interaction and record the player's actual
position, input-ignore counters and trigger conditions. Confirm whether a normal input
can activate it before diagnosing missing streaming as a loader failure.

## Architecture correctness review

- **CPU/memory:** BE scalar accesses are explicit byte swaps; VMX uses reversed lanes.
  The switch audit passed: 107 switches, zero mismatches, zero manual checks. Generated
  C++ contains no `__builtin_debugtrap`. These checks do not prove semantic equivalence.
  CR/CTR/XER/reservation locals and split-function transfers remain a correctness boundary.
  The emitter uses CAS for reservations without modeling the reservation granule; `lwsync`
  is a no-op. Volatile guest loads are not a general C++ concurrency model. No causal
  connection to this blocker was established, so no broad threading rewrite was made.
- **Floating point:** ordinary ordered NaN compares and `fsel` are explicitly implemented;
  some vector/scalar fused arithmetic and reciprocal estimates are approximated. Preserve
  strict FP compilation. Test any suspect instruction at its observed failing operands.
- **UE3:** game VM, Kismet, UObject/FName and asset logic remain translated game code,
  not a replacement engine. Reflection metadata provides target-specific offsets.
  The tracer hooks CallFunction/ProcessEvent, not every native SequenceOp update, so
  missing log entries alone cannot prove a native action failed to tick.
- **I/O and events:** `NtReadFile` completes an IOSB and signals/queues completion through
  `signalCompletion`; successful file opens alone do not rule out short reads, incorrect
  completion delivery or later package/visibility failures. No failed street read is shown
  because that street request is absent in the captured state.
- **Timers:** `NtSetTimerEx` treats nonnegative absolute due times as immediately due;
  this is a semantic gap visible in source, not a verified cause of this transition.
- **Audio:** `audio_driver.cpp` exposes one mixed six-channel output stream. Empty host
  XAudio2 OnStreamEnd/OnBufferEnd callbacks are not missing per-dialogue callbacks.
  `xma.cpp::work` leaves output-valid set when both inputs are exhausted and the ring
  is not full; Xenia clears it on no available input. The local decoder also tracks seeks
  and loops at packet granularity, unlike Xenia's frame/bit/subframe handling. Instrument
  context drain state and the guest consumer before changing this protocol; account for
  locally buffered PCM, temporary starvation, refill and finite/infinite loops.
- **GPU:** sample-count and screen-extent feedback are approximations; memexport handles
  one identified copy shader. Lack of a WAIT_REG_MEM stall does not prove visibility,
  query values or rendered camera correctness. Current mesh evidence warrants revisiting
  the native visibility path before assuming the GPU has been ruled out.

## Implemented and validated progress

- `runtime/kernel/script_trace.cpp`: opt-in scalar return logging, timestamps and
  object/function addresses; game return values and state are not modified.
- `tools/ue3_snapshot.py`: bounded reads and reflection-based property decoding, including
  inherited fields, component references, structs, Kismet output/event/variable links,
  streaming names and camera state. Tested on historical and newly captured dumps.
- `tools/run_street_audit.ps1`: preserves the original timed input route, captures only
  after it, refuses to overwrite an evidence directory, records binary hashes, restores
  environment variables and keeps all game-derived output under ignored `build/`.
- Runtime compiled and linked with the existing clang-cl/Ninja configuration. An initial
  link attempt correctly failed while the baseline executable was running; retry after
  its exit succeeded. Python compilation and `git diff --check` passed.

Local evidence: `build/astra-audit/baseline.err`, `trace2/`, `trace3/`, and `trace4/`.
Baseline and trace3 screenshots reproduce missing player/street; trace2's mid-route dumps
changed timing and its screenshots must not be treated as an equivalent gameplay state.
The reusable runner completed successfully in trace4. Its final screenshot reproduces the
missing player/street; 5,528 camera-distance returns were again all 200, with smoothed
distance 460 and camera-fade false. IsPlaying returned false 46,101 times and true 1,422
times. The full script trace confirms calls to SetHidden from TestCameraFade, illustrating
why call names alone had produced a misleading diagnosis.
No game data, dumps, generated C++, DLLs or screenshots belong in the commit.

## Research applicability

[Xenia XMA context implementation](https://github.com/xenia-project/xenia/blob/master/src/xenia/apu/xma_context.cc)
provides a concrete protocol comparison (BSD notice in source). It is not a drop-in codec:
the local runtime uses a modified FFmpeg raw-frame XMA2 path. No third-party code was copied.
[XenonRecomp](https://github.com/hedge-dev/XenonRecomp) is the MIT upstream generator;
the local patch chain includes GPLv3-derived Darkness patches and must remain reproducible.
[Tenchu Z](https://github.com/8bitninja64/TenchuZ-PC) and
[The Darkness Recomp](https://github.com/portingpete/The-Darkness-Recomp) establish runtime
lineage and useful service implementations, not proof that Lollipop's UE3 sequencing is
correct. No independently verified title-specific street fix was found in this review.
Keep the current architecture and validate borrowed behavior against this game's guest callers.

## Milestones and acceptance

1. Restore visible, controllable Juliet and identify the actual progression predicate.
   Verify camera/mesh state, enemy interaction, normal Used events and normal street
   loading across at least three fresh runs, with diagnostic tracing disabled for one.
2. Complete Stage 00 with uninterrupted normal Kismet progression; save, restart, load,
   and replay the transition. Preserve a checkpoint/route matrix without distributing saves.
3. Test the campaign stage by stage, tracking each transition, boss, death/retry and checkpoint.
4. Verify combat, AI, collision, animation, audio completion, movies and save reliability.
5. Validate Windows GPU/controller variants and frame pacing at 30/60 FPS.
6. Only then prioritize higher resolutions, ultrawide and optional effects.
7. Validate the inherited Linux path and SteamOS separately; it is not currently certified.

If the visibility hypothesis fails, move to the actual rendered POV and captured draw
submission rather than altering camera distance. If a sound becomes a proven sequence
dependency, trace its component to the guest voice and XMA context and add drain/refill
regression tests before a protocol fix. No forced streaming, scripted-event bypass,
arbitrary visibility override or master-branch push is authorized by these findings.


## 2026-10-30: cheats, decal bias, shader failure and hitch investigation

User confirmed gold coins are fixed. Blood decal edge flicker, pre-event black
flashes and bus/random hitches are separate open observations; do not mark all
three resolved based on a short combat run.

Confirmed renderer defect: rasterState ignored every polygon offset register.
Live decals10/cheats09 draws use mode 19802 and float depth with a positive
387BA882 constant offset, zero slope, GREATER_EQUAL, no depth writes. The host
now selects the enabled face offset, translates slope subpixels and constant
units, and keys the raster cache on effective bias. Synthetic D3D11 depth tests
pass for D24 and D32; actual gameplay with the new state renders successfully.
Temporal blood-edge stability still needs the user's reported scene reproduced.
Xenia's BSD-licensed register/offset research was consulted as a behavioral
reference; the local helper/test is independently implemented. D3D's float bias
is relative to primitive depth, so absolute float24 bias is approximated by
conservative 20e4-sized steps, as in Xenia's host rasterizer approach.

Confirmed compiler defect: captured PS FE51D02B4F505B7C fails FXC optimization
levels 0-3 with X8000. SKIP_OPTIMIZATION succeeds, including D3D11 shader creation.
The runtime retries only internal compiler errors, caches the recovered DXBC,
and now reports device shader-creation failures explicitly. This removes an
actual missing-draw cause, but is not proof of the pre-event flash root cause.
Both shader stages are queued before waiting so first-use compilation can
overlap. Required draws remain intact. Cold combat hitches in cheats04 correlated
with shader compilation (individual compiles up to roughly 946 ms). A warm
normal-audio combat window in decals10 covered 857 frames: 59.02 FPS average,
p99 22.744 ms, max 27.003 ms, no frames above 33.34 ms. This short window excludes
capture/traceframe overhead and does not certify locked 60 or bus performance.

F1 Cheats now provides currency, Nick tickets, one-hit player damage, purchased
stat upgrades, techniques, shop availability, existing outfit/music/art unlocks,
and normal-menu level selection with session-only all-stage availability.
Live checks verified funds 9999999/999, tickets 9, upgraded health 200/200,
invocation of game unlock helpers, and the full stage map. One-hit interception
required ProcessInternal (8227DA48) evaluated locals as well as ProcessEvent.
The first implementation rejected ASH_EnemyPawn because its short FName entry
sat near an arena boundary; requiring 72 readable bytes was wrong. Bounded
terminated-name reads fix the guard. cheats09 logs three player hits amplified
and its screenshot shows normal objective advancement from 0/8 to 3/8.
No forced death counters or Kismet/level-loading bypasses were added.

Tests use LOLLIPOP_USER_DIR and an isolated copy of the content save. The primary
save SHA256 remained CB33B70795BA5461CB118D05011DB844FA29484D6D3C8E4D36FB0CB873C44ACE.
Do not copy test saves back. All game memory/shader captures remain under ignored
build directories. A malformed manual pointer-chain diagnostic crashed cheats07;
this was a diagnostic read failure, not evidence of a gameplay crash.

Next investigation: capture the actual pre-event black frame and surrounding
resolve/present draws, and profile the bus entry/exit with a warm shader cache.
Do not disguise missing passes by repeating the preceding frame. Preserve the
user-verified skin, FX vertex-fetch and cubemap fixes while comparing decal edges.

## Cinematic black-screen shader correction (2026-10-30)

The user's New Game reproduction captured the rescue/bus-crash blackout in
`build/astra-audit/black-manual01`. The fullscreen PS 66997F52BD263637 reads the
resolved scene, but its translated loop start requested LoopConstant(47).
The instruction requests loop ID 31. `Emitter::emitStateMachine`'s LoopStart case in
`runtime/gpu/xenos/translator.cpp` incorrectly added 16 for pixel shaders.
Loop constants are a shared 32-entry bank, unlike stage-relative float constants.
The correction uses cf.loopId() directly. The existing constant-buffer layout
is retained to avoid unrelated ABI and shader-cache changes. Its old emitted
header comment describing separate loop banks is inaccurate; do not use that
comment as a hardware reference. Xenia's ShaderTranslator::ParseControlFlowLoopStart
and DxbcShaderTranslator::ProcessLoopStart likewise use the unadjusted loop ID.

Direct local replay of the captured HLSL on D3D11 with a constant colored input
produces (0,0,0,1) before correction, and (0.25,0.5,0.75,1) after correction.
Skipping the sampling loop therefore reproduces opaque black, independently
of game state. The black-frame guest snapshot has camera fading disabled and
FadeAmount zero; sequential snapshots are not atomic. Scene depth still contains
geometry, while the scene color resolve is black. Together these make the loop
bug a strong causal explanation for the cinematic blackout, not a Kismet bypass.

`tests/shader_loop_constants.cpp` executes synthetic translated microcode:
loop 31/count 3 fails before correction and passes afterward on WARP and RTX 3070.
Loop 0/count 5 and loop 31/count 0 pass on WARP. Rebuilt paired scalar/vector and
vertex-fetch regressions also pass. The runtime executable was rebuilt and
launched visibly with the isolated cheats03 profile; corrected captured loop
shaders were precompiled into that profile's cache. Live car-explosion and
bus-backflip replay with this executable remains pending; do not claim those
events are visually verified from the shader tests alone.

Follow-up: the user replayed both events and confirmed that they now play visibly.
The black-screen fix is therefore confirmed in these two live gameplay events.
The user subsequently reported rectangular lighting around bus fire and excessive
brightness during the backflip and other cinematics. These remain separate open
rendering issues; visible cinematic progression does not certify their shading.

The prior 10.8-second car-event freeze coincided with 33 shader compilations,
not a demonstrated engine deadlock. Missing primary-profile cache entries were
copied into the isolated profile without changing saves. This does not establish
stutter-free behavior for unseen shaders. The user confirmed the gold coins,
blood edges and bus-entry issue were fixed before this change.

## Opening-bike brightness investigation (2026-10-31)

Fresh-profile New Game captures in ignored build/astra-audit/bike04 and bike05
reproduce the first-person bike washout. Radial PS 66997F52BD263637 uses shared
loop31=5, c255.z=0.2 and c0.x=8: averaging is correct, but it expects the scene
resolve exponent -3. Color-grade PS B9BFC7F0CF690A8F also multiplies by c0.x=8.
The runtime bypassed resolve bias for floating-point destinations. Enabling it
alone caused severe darkness and is NOT a validated fix.

A second independently identified omission is RB_COLOR*_INFO signed exponent
bits20:25, applied to shader RGBA after alpha testing and before blending.
Blur targets use +5 while their resolves use -5; ignoring the output scaling
attenuates each blur copy by 32. Experimental implementation appends a float4
to SharedConstants and applies the exponent to all four pixel outputs.
GPU tests verify +5 and -3 scaling, including alpha-test-before-bias ordering,
on RTX hardware. Scalar-pair and vertex-fetch regressions pass. Live combined
validation is ongoing in bike06; do not declare visual correctness yet.

Reference semantics were checked in Xenia dxbc_shader_translator_om.cc,
d3d12_command_processor.cc and shaders/resolve.xesli; no third-party code copied.
A separate destination-format conversion for normalized texture formats 7/54
passes WARP/RTX tests but did not alone correct bike brightness.

Validation update: bike07 uses a fresh empty profile with the warmed shadercache
from bike06 (no save content copied). The New Game first-person bike sequence
is recorded in shots/burst_00480.bmp through approximately burst_01100.bmp.
Road, sky, hands and handlebars retain color, replacing the bike04 white washout.
gameplay-final.bmp verifies the following courtyard at normal visible brightness.
This validates the paired correction on this opening route, not every cinematic
or the bus-fire rectangle. The latter remains pending a separate replay.
Float resolve bias is now enabled by default together with render-target bias.
Additional WARP tests pass +5/-3 with unbiased alpha-test equality, plus zero
loop count. The shader cache is HLSL-keyed, so the new uniform/epilogue rebuild
invalidates affected shader entries; first-use compilation can stall the game.

## Checkpoint gamma and red-shadow correction (2026-10-31)

The 1080p red speckles were reproduced in perf09/perf11. Two independent defects:

- Scanout ignored the guest's packed display gamma table (register 0x1925).
  perf11 captures the game replacing identity with a nonlinear table: input
  16/255 maps to 120/1023, 128/255 to 541/1023. Implemented packed-table writes,
  masks and index advancement in null_gpu.cpp, and table interpolation during
  final presentation in renderer.cpp/display_gamma.h, before host UI. This
  restores the game's own shadow lift, not an arbitrary exposure multiplier.
  PWL/sequence write modes remain unimplemented; this game used packed mode.
- Resolution scaling incorrectly enlarged the UE3 512x16 color LUT atlas.
  Its frac(column - 1/32) operation wrapped the first sample below zero at 1.5x.
  Last-slice readback before the fix: 48x24, first pixel (233,0,255), followed by
  (255,0,3). Correct native table: 32x16, first pixel (255,0,0), followed by
  (255,0,9). xenos_backend.cpp now rasterizes and resolves this data atlas at
  native size, including volume assembly, while scene resolution remains 1.5x.
  lookup_atlas.h identifies the RGBA8, single-sample, depth-disabled 512x16
  viewport; this is a narrow UE3 atlas policy, not universal data-pass detection.

Live perf13 explicitly selected YES at 'Start from last checkpoint?' and loaded
street combat, 0/8 zombies, score 19000. checkpoint-loaded.bmp and bus-angle.bmp
show normal shadow colors without the prior red speckles; skin stays smooth.
Resolved table confirms the corrected texels. This is not a full campaign test.
The bus-fire rectangle remains unverified at this checkpoint camera position.

GPU tests display_gamma.cpp and lookup_atlas.cpp pass on WARP and NVIDIA hardware.
The LUT regression includes a negative control: old 1.5x rasterization produces
0.9947917 instead of 0 at the first column; native rasterization produces 0 at
1x/1.5x/2x. It also rejects ordinary scene, MSAA and depth-enabled passes.
Build tests with clang-cl /std:c++20 /EHsc and link d3d11.lib d3dcompiler.lib;
pass 'hardware' to select the physical adapter.

Last 600 perf13 frames during checkpoint camera testing: median 16.667 ms,
p95 16.760, max 16.925, none above 25 ms. This measures a warmed limited scene,
not a locked-60 claim for the campaign. Earlier perf11 first-use shader compile
waits include 403/418/723 ms; some other stalls have no matching compilation.
Reuse perf11/profile for current saves/cache; do not restart each run from an
old cache or mistake diagnostic GPU readback stalls for normal gameplay costs.

## 4K performance work (2026-10-31)

Local adapter: RTX 3070 Laptop GPU, 8 GiB. The runtime already selects the
high-performance DXGI adapter, confirmed by the live adapter log; no MUX/BIOS
change or reboot was made. Tests use the existing Stage 00 street checkpoint
(score 19000, eight zombies) and warmed shader cache, rather than New Game.

Completed stationary windows (game-frame intervals, not repeated presents):

| Internal resolution/settings | Average FPS | 1% low FPS | p99 ms | Worst ms |
| --- | ---: | ---: | ---: | ---: |
| 1080p, 2x MSAA, uncapped | 101.19 | 70.78 | 13.413 | 18.212 |
| 1440p, 2x MSAA, uncapped | 106.38 | 71.05 | 13.293 | 19.183 |
| 4K, 4x MSAA, uncapped | 99.31 | 44.27 | 19.809 | 28.634 |
| 4K, 2x MSAA, 60 cap, telemetry enabled | 60.00 | 46.56 | 19.282 | 27.545 |
| 4K, 2x MSAA, 60 cap, final build, no GPU polling | 60.00 | 54.26 | 17.770 | 21.844 |

First three windows are 30 seconds; capped windows are 60 seconds. The final
window contains 3599 intervals, only one above 20 ms and none above 25 ms.
Uncapped cases reached 86-87 C and roughly 4.4 GiB GPU usage at 4K. Thermal and
monitoring differences prevent attributing these differences entirely to code.
These are internal-resolution workloads presented in a smaller window, not a
physical 4K monitor certification. Check loaded.bmp in each ignored bench folder.
The initial bench4k run used different output dimensions and is not a strict
comparison with this matrix.

A measured CPU cost was buildIndices (5.4% of command-processor samples in the
initial profile). List and rectangle primitives now swap persistent scratch
vectors instead of duplicating the decoded index array. This preserves index
values, reset/conversion handling and uploads; no unsafe cache was added. It
removes a copy, but no isolated whole-game FPS improvement is claimed.

Final actual enemy-contact run: bench-final/contact, 37.55 seconds, 59.84 average,
38.78 FPS 1% low, p99 17.991 ms, maximum 42.206 ms, four intervals over 33.33 ms.
The approach capture shows contact and the final capture shows 1/8 killed,
score 19500, with Juliet in an enemy grab. Health refill was enabled only in the
isolated copied profile; one-hit kills were not enabled. No shader compilations
or device failures appear in this run. This is NOT a locked-60 combat pass.
The preceding bench-final/run attack-effects pass did not reach enemy contact
(0/8 remained); do not label it a combat validation.

The benchmark helper snapshots/restores the user's INI, supports resolution,
MSAA, AO and frame-cap overrides, validates bounded frame windows, records
optional GPU telemetry, captures outside measurement windows and closes its own
game process. An extra screenshot-to-quit delay prevents truncated final images.
The frame analyzer now refuses unfinished windows and reports >20/>25 ms counts.
Synthetic analyzer boundary/statistics checks and the LUT GPU regression through
4K pass. Separate display-gamma and LUT tests pass on WARP and the RTX adapter.
Remaining combat spikes are being profiled with hosttime/gputime; do not claim
all hitches are shader compilation or that this constitutes AAA release quality.

### Translation cache and final validation

Added a bounded, checksummed local translation cache for HLSL plus binding metadata.
The exact shader microcode/stage and a CMake-generated SHA256 fingerprint of every
Xenos decoder/translator source/header must match. The NO_FORWARD_CF diagnostic
participates in validation; pixel-output overrides still apply after loading.
DXBC lookup remains keyed by final HLSL and compiler flags. Corrupt/truncated/stale
entries fall back to translation. Metadata/invalidation/bounds tests pass.
Local generated translations are ignored cache data, not distributable assets.

Initial startup samples: roughly 0.94 ms median to regenerate/save a translation,
versus approximately 0.3 ms for observed cache hits. This avoids repeated work,
but is not an explanation for all 20-30 ms stalls. The old 'shader ready' timer
excluded translation and disk reads; it now covers the full build, and the renderer
reports complete shader wait time separately (also within hosttime totals).

Cached enemy-contact pass (cache-warm): 2249 frames over 37.482 seconds, average
60.00 FPS, 1% low 50.66 FPS, p99 17.863 ms, max 32.276 ms; six frames over 20 ms,
one over 25 ms, none over 33.33 ms. Screenshot cache-warm/combat.bmp shows 6/8
kills and score 22000 with attack particles visible. AI outcomes differ between
passes, so do not attribute the whole improvement solely to caching. The stationary
portion of cache-warm overlapped an object-file build and is excluded from final
performance claims; the earlier undisturbed 60-second window remains the reference.

The subsequent cache-profile diagnostic reached a newly encountered effect and
recorded a 1300.290 ms frame, including 1287.9 ms of shader waits. Vertex shader
78821BFD5A5EB58D required a 982.69 ms wait during first compilation. Other waits
included AA611E8A33AC2CFF at 206.84 ms. Explicit guest register/memory waits were
zero in the inspected frame samples. One additional slow frame spent 20.2 ms in
resolve submission with zero shader wait. Cold-effect compilation and occasional
resource/driver stalls remain release blockers; do not claim a universal lock.

Benchmark repeatability was tightened after observing that combat can advance an
isolated profile's autosave. The helper now clones the source save for EVERY run,
merges only new shader-cache files back, and restores the original INI bytes.
Historical run-specific screenshots and timings above describe their actual scene;
never infer identical AI outcomes or checkpoint state from control timing alone.

Saved local play settings: internal scale 3 (3840x2160), cap 60, 2x MSAA, vsync off,
16x filtering, optional AO/indirect lighting off (SDR). Prior INI backed up under
build/astra-audit/settings-before-4k-preset.ini. Added validated generated cache
files to the normal AppData profile without replacing saves. Discrete RTX selection
was already active. Testing remains local; no copyrighted assets were uploaded.
Bus-fire lighting and first-use cinematic/effect compilation still need work before
calling this release-ready. Tests close their game process automatically.

## Bus-fire draw isolation (2026-10-31, ongoing)

User clarification: the flickering area stays anchored to the front/engine of the
bus. Camera movement and moving Juliet through it change which visible surfaces
show it; this is not evidence that the emitter moves between surfaces.

Local fire-isolate captures isolate smoke DA324215F080E064, additive flame
6609D3BB5E33BA9F, procedural flame C8C2B6E7A16A2577, glass material
8CAD8AAF74111CB1 and distortion composite 908FE94828CE9879. Before/after
captures of procedural flame frame 34759 only change flame-shaped areas. Xenia's
DXBC scalar ALU implementation uses sincos directly, matching our radians input;
no sine-unit translation change is justified.

A separate confirmed scene-transfer defect was repaired locally: HDR 7e3 and
UNORM10 views of the same single-sample EDRAM base/pitch were independent textures.
The distortion scene input was black (frame 4409); with packed-bit synchronization
it contains the scene (4483). tests/color_alias.cpp checks all 1024 RGB encodings
and four alpha codes on D3D11 WARP and hardware. This did NOT establish that the
reported fire artifact is fixed. Native-size shadow-grid A/B did not establish a
fix either and remains off by default.

Latest lead: fire-isolate frame 47353 draw 22 (908FE94828CE9879) displaces large
chunks of the bus windshield. Captured t0 RGB is identically zero, while alpha
ranges 0..192/255 with a broad rectangular pattern; the shader subtracts this
alpha from its Y displacement source. Before/after and alpha visualization are
under build/astra-audit/fire-isolate/distortion-*. The buffer population/clear
needs tracing; do not infer a final root cause or disable the effect to hide it.
A new XDK clear trace logs depth, flags, stencil masks, target formats and pitch.
All images, constants and game-derived shaders remain ignored under build/.

The rectangle-clear investigation confirmed an independent backend bug: the XDK
4x-alias fast path used ClearDepthStencilView on the whole host surface, ignoring
the guest rectangle and stencil write mask. runtime/gpu/d3d11/depth_clear.h now
uses a scissored depth/stencil draw, preserving unrelated atlas cells and masked
stencil bits. The GPU regression tests/depth_clear.cpp passes with WARP and RTX
hardware for D24 and D32 formats, combined, depth-only and stencil-only clears.
A temporary legacy implementation using ClearDepthStencilView fails the test at
the depth-preservation assertion. Build passes (pre-existing u8path warnings).
This is a confirmed fix to clear semantics; attribution of the bus-fire flicker
remains pending visual validation. Do not interpret zero pixel-shader invocations
in depth/stencil-only traces as proof of missing rasterization or stencil writes.

Added diagnostic `manual` command: relinquishes scripted pad replacement while
keeping screenshots and tracing active, avoiding another restart to return the
controller after a checkpoint test. It clears any held synthetic buttons/sticks.

The fire-rectclear build resumed the normal checkpoint and executed `manual`.
User reports the fire artifact is still present: rectangle-clear correctness is
NOT the demonstrated fire fix. The 10-second timing window was background-capped
to exactly 20 FPS and is excluded from performance claims. Foreground activation
restored approximately 16-19 ms frame intervals; no lock claim follows from that.

Further confirmed defect: resolve() copied a partial source rectangle to (0,0)
in the destination texture. In fire-isolate frame 47353 the two distortion inputs
resolve [160,0,1280,704] but are stored at x=0; the shader uses full-screen UVs and
c7.x=0.125. Xenia GetResolveInfo (draw_util.cc, destination extent/address logic)
uses the rasterized x0/y0 in destination addressing. Added resolve_region.h to
preserve those coordinates in addition to any containing-texture base offset.
The regression tests/resolve_region.cpp verifies the observed x=160 case,
disjoint partial copies, untouched borders, full copies and clipped atlas copies.
It passes locally. This is the strongest current bus-distortion lead; live visual
validation of fire-resolve-origin is still pending, not a claimed fix.

An optional omitps diagnostic now suppresses a selected PS for just 180 frames,
then restores it automatically. It is never saved as a setting, is off by default,
and has not been used to hide the reported artifact or as a gameplay fix.

The first live resolve-origin run exposed a regression in the pre-existing volume
assembly: recordSlice stores native LUT atlas regions as compact 16x16 host slices.
Applying 2D destination origins to these slices clipped all but slice zero, making
the postprocessed scene black while the captured pre-composite scene remained
normal. The second revision preserves compact placement for this existing native
16x16 volume-slice representation; an explicit slice-15 test now covers it. This
is not a brightness adjustment or replacement LUT. Revalidate normal scene color
and the bus effect after the revised build before acceptance.

The second live run still failed color grading: the physical destination pitch
is 32, although the logical LUT slice is 16 wide. Revised compact-slice detection
to use the existing native color-lookup source classification, without assuming
a logical width equals its aligned pitch. Regression fixture now uses width 32.
Validation run is fire-resolve-lut32; earlier black runs are failed tests.

### GitHub working-build synchronization (2026-10-31)

The remote master was still at dc9aac8, before the subsequent 19 local commits.
Synchronize that history and the current renderer/control sources, including
color_alias.h, depth_clear.h and resolve_region.h and their regression tests.
These are the working development sources, not the isolated d5e4dae alpha build.
The original local v0.1.0-alpha ZIP is withdrawn. Its warm-cache stationary
benchmarks do not establish cold-start cinematic correctness or locked 4K60.

The existing development executable restored to the owner's installation has
SHA256 F5274CD806606DA3FC0F31A3B9F69E7E3A57367CD16A4FF5B4A1EEA61B723ED1.
Its dependency DLLs match the alpha kit. Settings and saves were preserved.
The current source passes the color-alias, masked-clear and partial-resolve
regression tests. Bus-fire flicker remains unresolved and deferred.

The later shader-stall timing experiment is excluded from this update. It is
saved locally for further investigation and has not been accepted as a fix.
No game module, generated game code, shader cache, disc content or saves are
part of this source update. CI produces development artifacts only.
