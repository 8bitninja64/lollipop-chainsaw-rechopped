# Astra handoff: Lollipop Chainsaw Rechopped

**History.** Current state: [README.md](README.md), [KNOWN_ISSUES.md](../../KNOWN_ISSUES.md) and [CLAUDE.md](../../CLAUDE.md).

**Handoff of 2026-10-31:** start from GitHub `master`, updated through PR #2.
Read [docs/PROJECT_HANDOFF.md](PROJECT_HANDOFF.md) for the working build,
alpha withdrawal, recovery findings and deferred experiments. The branch and next
steps in the earlier investigation below are historical, not the current task.

**Follow-up investigation:** [DEVELOPMENT_STATUS.md](DEVELOPMENT_STATUS.md) records new
local runs and reflected state. In those reproductions the camera distance is nonzero,
Juliet's mesh is not script-hidden, and the missing street level has no pending load request.
The native visibility follow-up identified and fixed the GPU occlusion-query completion
sentinel byte order; Juliet and surrounding geometry render again. See the status file
for reproduction evidence and current progression validation. The earlier camera/audio
explanations below remain historical hypotheses, not established causes.

**Historical implementation handoff for Claude Code:** Continue from branch
`codex/astra-transition-audit` and PR #1. Keep the EVENT_WRITE_ZPD CPU sentinel
`0xFFFFFEED` fix in `runtime/gpu/query_counts.h`; GPU count bytes remain little-endian.
Keep IM_LOAD's byte comparison in `runtime/gpu/null_gpu.cpp`: a shared page watch
does not validate each cached shader. Keep per-texture `PageStamp` write versions
and same-frame invalidation in `runtime/gpu/d3d11/texture_cache.cpp` and
`runtime/kernel/memory.{h,cpp}`. Build with `tools/vsenv.ps1` and CMake, run the two
standalone tests documented in DEBUGGING.md, then run `tools/run_street_audit.ps1`
with `-Continuation tests/control/street_gate.txt` and verify its dump using
`tools/verify_street_progress.py`. Inspect screenshots as well as reflected state.
The gate milestone, combat kills, and death/Continue/checkpoint Restart have local
evidence; full Stage 00, save/exit/reload, and the remaining campaign are not certified.
Next complete the street encounter with normal controls and record each subsequent
Kismet/streaming milestone. Do not reinstate camera hiding/audio-wait assumptions,
force streaming or skip events. See DEVELOPMENT_STATUS.md for exact evidence and
the provisional attribution of the later text corruption. The local Tenchu Z
reference contains the same unsafe cache shortcut; do not copy it back.

Prepared 2026-10-30 for independent technical review. Read with [ARCHITECTURE.md](../../ARCHITECTURE.md),
[DEBUGGING.md](../../DEBUGGING.md) and the detailed working notes in [CLAUDE.md](../../CLAUDE.md).

## 1. What this is

A static recompilation of the Xbox 360 game Lollipop Chainsaw (Unreal Engine 3, title ID 565707D0,
`default.xex` SHA-256 `a687f47d...df26`) into a native Windows x64 program:

- **Translation:** XenonRecomp (hedge-dev) at a pinned commit plus a patch series (`tools/patches`);
  51,612 functions; jump tables from a custom finder; output compiled with clang-cl into
  `lollipop_game.dll`.
- **Runtime:** kernel/XAM reimplementation, Xenos GPU on Direct3D 11 (command processor, shader
  translator, EDRAM/resolve emulation), XAudio2 + FFmpeg XMA, SDL3 input, ImGui settings menu.
- **Lineage:** cloned from the Tenchu Z port (same author), which follows The Darkness Recomp. Some
  code paths (Linux, post effects, cheats menu remnants) are inherited and not verified for this game.
- **Distribution model:** releases contain only the runtime and a toolchain kit; the game module is
  compiled on the player's PC from their own disc. No game content is in this repository.

## 2. Current status (verified on Windows 11, RTX 3070 laptop)

| Works | Evidence |
| --- | --- |
| Boot from the ISO, title screen ~10 s after launch (logos skipped) | `skip_intro`, commit 6b05d0d |
| Title, LIVE prompts, new save, main menu | Automated control-file runs |
| Prologue cutscene and stage 00 courtyard fight | Screenshots; 3+ minutes of random combat without a crash |
| Audio (6-channel), Bink movies | WAV dumps; logos/cutscenes play |
| ~58-60 fps in gameplay | Frame counter |
| Release packaging and first-start module compile | Clean unzip test (path with spaces/brackets/non-ASCII), ~7 min compile |

## 3. Known problems (highest impact first)

### 3.1 BLOCKER: street section after the prologue courtyard
After the courtyard fight, Juliet's character card and the street cutscene (a grey comic panel with
subtitle "The mus..."), gameplay continues with:
- the camera at Juliet's head height and Juliet invisible;
- no enemies arriving;
- the area beyond the road empty; only `St00_Heli_Kis` streams in, while `St00_Sec01_Area_0_1_KIS`
  and other street sub-levels never load.

Reproduce: `tests/control/street_blocker.txt` (boot route, random combat until the courtyard fight
ends, then no input; about 4.5 minutes). It happens without any input during the transition.

Findings so far (UnrealScript tracer):
- The game thread runs normally; the camera system runs every frame: `ASH_CameraManager` →
  `ASH_CameraModeOverShoulder.CalcCamera` → `UpdateAndGetParams` → `CalcCameraDist`, then
  `PreventCameraPenetration`.
- Juliet is hidden on purpose by `ASH_JulietPawn.TestCameraFade` (calls `PrimitiveComponent.SetHidden`
  on her skeletal mesh components), i.e. the game believes the camera is too close to her.
- **Every line check inside `PreventCameraPenetration` misses** (logged via
  `LOLLIPOP_SCRIPT_LINECHECK`), so collision is not pulling the camera in. The short distance must come
  from the camera mode's own parameters (`CalcCameraDist`, `UpdateAndGetParams`, or data such as
  camera-volume/spline settings: `ASH_SplineCameraActor` and `ASH_ActorFollowCamera` tick in this state).
- A Matinee is still driving zombie animations (`Pawn.MAT_SetAnimPosition`,
  `MatineeActor.AddAIGroupActor`), and `AudioComponent.IsPlaying` is polled ~1000×/s. One hypothesis
  is a Kismet sequence still waiting on a sound or Matinee to finish, leaving the camera and spawning in
  an intermediate state. Not confirmed.
- Ruled out: file I/O (all opens succeed), XMA decoder failures, GPU command-processor stalls
  (no `WAIT_REG_MEM` stall), the first-person/behind-view hypothesis (the over-shoulder mode is active).

Suggested next steps:
1. Log `CalcCameraDist`'s result and the camera mode's distance properties (read UProperty offsets
   from the class via GObjObjects/GNames; the tracer's object model is in DEBUGGING.md).
2. Trace which Kismet/Matinee objects are active in this state (`scriptlog` with `SeqAct_`/`Matinee`
   filters; compare with the courtyard, where the camera works).
3. Check `AudioComponent.IsPlaying` callers: if a voice line never "finishes", find whether the
   XAudio2 voice state or XMA end-of-stream reporting is wrong.
4. Check float edge cases in the translated code used by camera math (`fsel`, `fctiwz`,
   `vrsqrtefp`, NaN compares) only if the above point at bad values.

### 3.2 Rendering accuracy
- Some distant objects render black at times; fog and exposure strength have not been compared with
  real hardware.
- Memexport is emulated only for UE3's texture-copy shader (`45DE25B687582BDC`); others are logged.
- Alpha-to-coverage is approximated by an alpha test; 7e3/EDRAM formats are approximations.

### 3.3 Inherited, unverified features
Linux build, HDR, post effects, the F1 cheats page (Tenchu Z cheats were removed; check the menu for
leftovers) and the updater against this repository (private repos are not reachable without a token,
so the update check finds nothing).

## 4. Where to look

| Topic | Files |
| --- | --- |
| Game addresses, engine layouts | `DEBUGGING.md`, `CLAUDE.md`, `config/lollipop.toml` |
| Kernel/XAM behavior | `runtime/kernel/imports_*.cpp`, `kernel.cpp` |
| GPU | `runtime/gpu/null_gpu.cpp`, `xenos/translator.cpp`, `d3d11/xenos_backend.cpp` |
| UE3 script tracing | `runtime/kernel/script_trace.cpp`, `config/overrides.txt` |
| Generator fixes | `tools/patches/xenonrecomp-lollipop*.patch` |
| History of fixes | `git log` (each commit explains one fix and its evidence) |

## 5. Constraints for reviewers and contributors

- Never commit game data, the executable, `build/` (generated code) or dumps.
- Generator changes go in a new patch file appended to `PATCHES` in `tools/setup_generator.py`.
- Translated-function replacements go through `LC_OVERRIDE` + `config/overrides.txt`.
- Do not make guest-visible files fail to skip content (the logo level hangs on a missing movie).
- Verify fixes with automated control-file runs and screenshots over several runs.
