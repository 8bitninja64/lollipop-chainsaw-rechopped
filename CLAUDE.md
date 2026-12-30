# Lollipop Chainsaw Rechopped: working notes

Current state: [README.md](README.md) and [KNOWN_ISSUES.md](KNOWN_ISSUES.md); releases:
[RELEASE_READINESS.md](RELEASE_READINESS.md); older work logs: [docs/history](docs/history/README.md).

Xbox 360 static recomp (XenonRecomp) to a native Windows port, following The
Darkness Recomp (reference clone: `../_Tools/DarknessRecomp_ref`, GPLv3, so this
project is GPLv3 too and may reuse its code with credit).

## Rules
- Never commit game data or generated code (`game/`, `build/`).
- Shared tools live in `../_Tools` (XenonRecomp checkout, Ghidra), not in this repo.
- Generator changes go in a new patch appended to `PATCHES` in
  `tools/setup_generator.py`; keep `../_Tools/XenonRecomp` reproducible from it.
  Its local commit `c5f3f16` holds the Darkness patches; the Tenchu patch is the
  working-tree diff on top (`git diff > tools/patches/xenonrecomp-tenchuz.patch`).
- Files written from Python on Windows: use `newline="\n"` or `write_bytes`;
  CRLF breaks the patches.

## Executable facts (disc default.xex, Unreal Engine 3)
- SHA-256 a687f47d...; encrypted + basic compression, load 0x82000000, entry 0x82BF5F28,
  image 0x1470000. `.text` 0x82200000-0x82EA4BBC (12.6 MB), Bink `BINK`/`RADCODE` code
  sections after it, `.data` 0x82EC5E00, `.pdata` 0x821A7E00. 51,612 functions.
- Register helpers 0x82BD5A80-0x82BD6800 (tools/find_abi_helpers.py); setjmp 0x82BD89D0,
  longjmp 0x82BD8590. CRT memcpy 0x82BD5B30 (assembly, no .pdata).
- XenonAnalyse finds no switch tables (its patterns expect lis/addi/rlwinm order; this compiler
  emits lis/slwi/addi): tools/find_switch_tables.py writes config/lollipop_switch_tables.toml
  (107 tables, bounded by cmplwi, or inline tables read up to the first case). An indirect
  call failing with a target inside a function means a missed table: extend the finder.
- The newer compiler emits instructions the Tenchu generator lacked: bdzf/bdnzt (bdzf chains
  are a switch idiom), update-form loads/stores (lhzu, stfsu, lfsux, ...), addme, subfze, addc,
  lvehx: tools/patches/xenonrecomp-lollipop.patch. Generator build: ../_Tools/XenonRecomp/
  build-lollipop (Tenchu Z keeps build-tenchu).
- Disc: XGD3, AshGame/ (CookedXbox360 packages *.xxx, Textures.tfc, Movies/*.bik with
  subtitle text per language, Xbox360TOC*.txt file tables), Binaries/, nxeart.
- UE3 facts: GObjObjects TArray at 0x83367248; ~UObject 0x822AA330 clears its slot only while
  *0x83340FA0 == 0 (set by the allocator's out-of-memory path 0x82977C40: after any failed
  allocation the GC crashes on stale objects). Allocator: FMallocXenon-like, pool pages and
  tracked large blocks in the 64 KiB-page range (pointer & 0xC0000000 == 0x40000000),
  untracked large blocks with 4 KiB pages (must be below 0x40000000).

## Runtime layout (runtime/)
Copied from Tenchu Z (original code following Darkness's architecture).
- `kernel/memory.*`: 4 GiB placeholder reservation; 0xA0/0xC0/0xE0000000 are views
  of one 512 MiB backing (E biased by 4 KiB). Virtual 0x40-0x70M, stacks
  0x70-0x7F0M, PCR pages 0x7FF00000+, kernel bump heap 0x80000000-0x81000000.
- `kernel/kernel.cpp`: handles, dispatcher (all waitable state in guest dispatcher
  headers; one global mutex + condvar, 20 ms recheck slices), guest threads (PCR +0
  TLS ptr, +0x100 KTHREAD, +0x10C cpu; KTHREAD +0x5C/+0x60 stack, +0x68 TLS,
  +0x14C id), APCs on alertable waits, `callGuest`, bring-up.
- `kernel/imports_*.cpp`: Ke/Ex/Mm, Rtl + printf, Nt file I/O (device mounts in
  imports_io.cpp), XAM (profile settings persist under %APPDATA%\LollipopChainsawRecomp),
  offline NetDll.
- `gpu/null_gpu.cpp`: Xenos register file behind PPCMmioRead32/Write32 (template
  hook), command processor thread for ring + indirect buffers, vblank (60 Hz in 30 fps
  mode, 1 kHz otherwise).
- `audio/audio_driver.cpp`: XAudio render client -> XAudio2 (6 planar BE float channels, 256
  samples, 48 kHz). `audio/xma.cpp`: XMA decoder contexts (APU registers 0x7FEA0000).
- `kernel/control.cpp`: LOLLIPOP_CONTROL live command file for automated testing.
- `host/gamepad.cpp`: SDL3 gamepads (tools/fetch_sdl.py, assets/gamecontrollerdb.txt). With
  LOLLIPOP_CONTROL active, controller 1 comes from the control file and SDL is not polled.
- `host/overlay.cpp`: F1 menu (Dear ImGui 1.91.9b, tools/fetch_imgui.py; Win32 + DX11
  backends), modeled on Blitz2003's overlay.cpp. Drawn by the renderer before Present; the
  game pauses in VdSwap while open and the CP re-presents the last frame (presentAgain).
  Back+Start is filtered in XamInputGetState (filterGamePad) so the game never sees it.
  F1 or Esc opens and closes it. While it is open the audio driver stops
  ticking the title's mixer and stops the XAudio2 voice, and the next frame delta counts
  as one ordinary frame (overlay::takePause in the sub_8228E5C8 override).
  resolution_scale is a float (1, 1.5 = 1080p, 2, 3, 4): guest coordinates map to host
  pixels through scaled() with rounding everywhere. The hideout's lighting follows the
  PC clock (day in the morning, night at 4 AM): compare shots taken at the same time.
  Settings it changes are written back into LollipopChainsaw.ini in place (saveSettings).
  host::g_mutex is recursive: handleMessage re-enters through ReleaseCapture (combo clicks
  crashed with "resource deadlock would occur"). Panes are NavFlattened (the pad reaches
  Resume/Quit); focusFirstOption() goes right before a page's first focusable widget.
  Controller remapping ([controller] in LollipopChainsaw.ini, gamepad.cpp remap()): the menu reads
  the physical buttons (gamepadRawState), the game the mapped ones.
  F1 > Controls draws the pad itself (host/pad_picture.*): the lists beside it, a line to the chosen
  control's button; a narrow window shows the lists only.
  Bottom right: "Join 8bitninja64 on Discord" and "Buy me a coffee" (drawLink, from Tenchu Z; the mug is
  assets/ko-fi, built in by CMakeLists.txt). Each shows its address and QR code first; the QR codes are
  constants: make them again if an address changes.
  Addresses use g_fontPlain (the disc's lettering is capitals only, the invite is case-sensitive);
  Down from Quit game goes to the links.
- Launcher (docs/LAUNCHER.md; recomp-hub.toml; packages carry Recomp Hub unmodified as launcher.exe):
  `host/launcher_link.*` opens it instead of the game on a start without arguments and from F1 (it waits
  on RECOMP_HUB_RETURN or is started with --show-hub). Boot steps --prepare, --launcher-art,
  --compile-shaders are in app/boot.cpp. `host/launcher_art.*` makes background.jpg (nxeart, STFS),
  logo.png (TITLE_PL.xxx TX_UI_StartLogo_v01, DXT5) and menu.ttf (UI_Fontlib_INT_SF.xxx, DefineFont3
  CCJoeKubert) from the disc; `host/menu_look.*` uses them and the launcher's palette for F1.
  Automated runs pass the disc or LOLLIPOP_CONTROL, so the launcher stays out of the way.
  Started without a terminal the game logs to LollipopChainsaw.log in the user folder and has no console
  window (logToFile in main.cpp, consoleAllocationPolicy in app/LollipopChainsaw.manifest).
  Cheat switches are saved in [cheats] since then. portable.txt beside the exe: data in user/.
- `host/update_check.cpp`: F1 > Update, ported from Blitz2003's updater (GitHub latest
  release, SHA-256 digest check, tar.exe unpack, *.old-update backups removed at the next
  start, restart). Version = LOLLIPOP_VERSION (CMake cache, from the env; the release
  workflow sets the tag). Test against a fake API: LOLLIPOP_UPDATE_API=http://127.0.0.1:PORT
  plus LOLLIPOP_UPDATE_AUTOINSTALL=1 (installs and restarts without clicks). Runs with
  LOLLIPOP_CONTROL skip the startup check unless LOLLIPOP_UPDATE_API is set.
- Game module boundary (runtime/guest/module_abi.h): the translated code is lollipop_game.dll,
  LollipopChainsaw.exe has none. Runtime functions the module calls register by name: LC_IMPORT(Name)
  for imports, LC_OVERRIDE(addr) for replaced game functions (also list the address in
  config/overrides.txt; __imp__sub_X calls the original), LC_MIDASM_HOOK1/2 after mid-asm
  hooks. recompile.py emits build/generated/ppc_module.cpp (forwarders, originals, data
  imports, descriptor); module_loader.cpp binds it and rejects ABI/layout/name mismatches.
  Bump kModuleAbiVersion when PPCContext, ppc_config.h or the ABI structs change;
  runtime/guest/ppc_config.h must equal the generator's copy (recompile.py checks).
- app/boot.cpp: disc choice (argv[1] file or folder, LOLLIPOP_DISC, [game] disc, a game/
  folder up the tree, file picker), default.xex SHA-256, module search (LOLLIPOP_MODULE,
  exe dir, %APPDATA% built + kit stamp) and the first-start build (make_module.ps1).
  Disc images are mounted read-only in place (kernel/xdvdfs.cpp, imports_io.cpp).

## Running
One-command build: `powershell -ExecutionPolicy Bypass -File tools/build.ps1 [-Iso <iso>]`
(generator in ../_Tools/XenonRecomp/build-lollipop with MSVC + Ninja, recompile, deps,
Ninja + clang-cl into build/windows-clang). The older VS build in build/native also works
(`cmake -S . -B build/native -G "Visual Studio 17 2022" -A x64 -T ClangCL`; lollipop_game
builds when build/generated has sources). Run `<build>/LollipopChainsaw.exe game` (folder) or
`LollipopChainsaw.exe <iso>`. Env: `LOLLIPOP_TRACE=thread,file,io,xam,mem,mmio,dbg,swap` (or `all`),
`LOLLIPOP_EXIT_AFTER_FRAMES=N`, `LOLLIPOP_MODULE=<dll>`, `LOLLIPOP_DISC=<iso>`, `LOLLIPOP_AUTO_BUILD=1`
(skip the first-start prompt). Release: tools/package.ps1 -Zip; the first start of a release
runs tools/make_module.ps1 (recompile.py --strict + compile_module.py) with the package's own Python and
Zig (tools/bundle_windows_tools.py, from Tenchu Z): 468 s here under load against 965 s before -g0 (Zig emits
debug information by default) and the prebuilt runtime libraries in tools/winrt (Zig otherwise builds libc++ and
MinGW-w64 on the player's PC at link time, ~5 min; the link now runs zig lld-link directly). Compiling takes
1.4x clang-cl's time; the game runs equally fast (92.5 against 89.6 fps, 2x2 runs, 2026-12-30). Tests that
strip the environment must keep PATHEXT, or PowerShell silently runs no program.
Patches are byte-exact (.gitattributes): Git for Windows' autocrlf broke them in clones.
GitHub: github.com/8bitninja64/lollipop-chainsaw-rechopped (branch master). The build
workflow (inherited from Tenchu Z) runs on pushes to `main` and on `v*` tags, so it does not run for
master pushes. FFmpeg for builds is Tenchu Z's `deps-ffmpeg-n8.1.2-1` pre-release asset (public
TenchuZ-PC repo), pinned by SHA-256 in tools/fetch_ffmpeg.py.

Driving the game (preferred over timed scripts): `LOLLIPOP_CONTROL=<file>` executes lines
appended at runtime (press/hold/release/stick/wait/shot/traceframe/dumpframe/quit, see
runtime/kernel/control.h). `python tools/drive.py <file> "press a" "wait 2000" --shot out`
appends commands and waits for the PNG. Path to the hideout from boot (with
`LOLLIPOP_SKIP_MOVIES=1`, otherwise the logo and opening movies play first):
wait 14000, start, wait 3000, a (load save), wait 3000, down, a (Continue), wait 4000,
a (Solo Mission), ~16 s load. Forward-slash paths for `shot`.
Debug aids: `LOLLIPOP_PS_OVERRIDE=<hash>=<hlsl>` replaces a pixel shader's color (e.g. r[6],
input.t[5]); `LOLLIPOP_TRACE_FRAME`/traceframe logs every draw; dumpframe writes resolved
textures to build/resolved; `LOLLIPOP_PROF=start,seconds` with trace `prof`;
`LOLLIPOP_AUDIO_DUMP=x.wav` + tools/wav_levels.py.

## Shader compilation (2026-12-15)
- First-use compiles: a shader miss triggers a command lookahead (null_gpu.cpp
  lookaheadShaders) that queues every unknown IM_LOAD still ahead; readyShader steals
  its own job. Measure cold stalls with benchmark_checkpoint.ps1 on a profile without
  shadercache/ and sum the `compile` trace's "shader wait" lines.
- Two tiers: uncached shaders compile unoptimized first, an optimized recompile follows
  on <= 2 lowest-priority workers and is swapped in at next use (readyShader); only
  optimized code is disk-cached. LOLLIPOP_QUICK_SHADERS=0 disables. Disc prefetch of
  package shaders was measured useless without usage data: docs/experiments.
- `LollipopChainsaw.exe --prepare-shaders` (app/prepare_shaders.cpp) compiles every pixel
  shader in the disc's packages (gpu/disc_shaders.cpp extracts them: 1,253 packages, 19,108
  unique) into the cache as .dxbc only (no .translation, so startPreload ignores them; a
  first use translates in ~1 ms and loads the bytecode). Opt-in. Vertex shaders cannot be
  prepared (the game's D3D patches their vfetch at bind time). LOLLIPOP_PREPARE_LIMIT=N.
  F1 > Graphics > Shader preparation runs the same job (gpu/shader_prepare.cpp) in the
  background at lowest priority on all cores but two, with progress, an estimate and Cancel;
  cached shaders are skipped, so starting again resumes. Testing the menu: control-file
  shots skip frames while it is open, so capture the window and post F1/mouse messages to it.
  Here: 13 min on 12 threads, 419 MB. Cold Stage 5 at 4K, 40 s of play: pixel shader waits
  1,837 -> 136 ms, vertex 921 -> 767 ms (now most of what is left); frames over 20 ms 22 -> 13.
  Vertex shaders (LOLLIPOP_DUMP_DISC_VS=<file> with --prepare-shaders dumps the disc's 1,468)
  are templates: their vfetches have no stride/offset/format. The game's D3D fills those in from
  the vertex declaration, sorts each clause's fetches by offset, renumbers interpolator exports
  to the pixel shader's inputs and blanks unread exports (ALU C8000000 00000000 02000000). 186
  of 195 runtime shaders are a template plus exactly those edits (gpu/xenos/vertex_templates.cpp:
  templateKey, deriveTemplateConstants). Preparation compiles every template translated with
  TranslateOptions::vertexTemplate (fetch layout and destination swizzle from cbuffer b3
  g_fetch[k], outputs through g_outputMap) and writes shadercache/vertex_templates.bin. A
  first-use vertex shader with a prepared template runs the template code at once
  (buildFromTemplate) while its own code compiles as an upgrade. LOLLIPOP_VS_TEMPLATES=0 off,
  =only keeps templates for the whole session (compare screenshots against =0).
  The template decoder is branch-free (the CPU describes each component's dword, shift,
  width and kind in g_fetchLayout): a branchy per-format decoder took FXC up to 60 s per
  template. Templates compile in ~1.3 s each (~9 min of the preparation here); up to 32
  fetches. Preparation also creates each template on a device of the game's GPU: the
  driver's first CreateVertexShader of a template costs 100-300 ms, later ones 6-9 ms from
  its disk cache. Cold Stage 5 at 4K with prepared shaders: play-window vertex waits
  767 -> 123-318 ms, 1% low 19 -> 31-37 fps, average 59.6-59.8. What is left: frames
  where several new shaders arrive at once (10-15 ms each: file read + driver create).
- Shaders on first use skip FXC: gpu/xenos/dxbc_emitter.cpp writes SM 5.0 bytecode
  straight from the microcode (~0.1-0.3 ms; containers hold only ISGN/OSGN/SHEX, with our own
  checksum), mirroring translator.cpp's HLSL statement by statement, and FXC's optimized
  compile replaces it later as before. LOLLIPOP_DXBC_EMIT=0 off (FXC skip-opt as before),
  =only keeps emitted code all session (compare screenshots against =0; creates are slow in
  that mode, ~46 ms: the driver compiles the bulky emitted code at draw time). Vertex shaders
  with a prepared template use it first; memexport and vertex templates are not emitted.
  Cold Stage 5 at 4K, no cache: pixel waits over the run 12.0 s -> 0.15 s, vertex 13.2 s ->
  0.27 s; play window 1% low 12.8 -> 46.6 fps, max frame 264 -> 41 ms.
  Forward jumps whose skipped ranges nest are emitted as nested ifs ("structured"), others keep
  the pc-guarded chain (LOLLIPOP_DXBC_STRUCTURED=0 forces it).
  Test: tools/run_dxbc_diff.ps1 <dir of .translation files> [--vertex|--all] renders every
  shader on WARP against FXC's compile of the HLSL (pixel: 15 passes: alpha tests, swizzles,
  param gen, ...; vertex: stream output); 224/225 pixel and 157/157 vertex of the cache pass. F8112DA0A31358BC differs on 83 values: its Samples sit in
  divergent `if (p)` blocks (undefined derivatives). Opcode/operand encodings: Microsoft's
  d3d11TokenizedProgramFormat.hpp (resource dimensions 1D 2, 2D 3, 3D 5, cube 6).
- Cold-cache stutter (2026-12-21): with an empty shader cache what is left is the display driver's
  own first compile of each new shader (it keeps a disk cache per machine: once warm, an empty game
  cache plays smoothly). Measured on NVIDIA: ~36 ms of driver CPU per new shader, done on the
  driver's threads, the same for emitted code and FXC's optimized code (580 shaders: 21.2 vs 21.7 s),
  so leaner emitted code cannot fix it; a hitch happens when a draw needs a shader whose compile is
  not done (bursts of ~10 new shaders when a new enemy or effect appears). Most waiting draws in
  play are additive light pre-pass draws (blend 01000101 into the FP16 target, no depth write) and
  translucent effects. Tools: LOLLIPOP_DRIVER_NONCE=N adds N nops to every created shader (new bytes
  for the driver cache: repeatable cold-driver runs; pick an N not used before), LOLLIPOP_TRACE=compile
  logs "slow create" (over 10 ms, with creates in flight), each emitted shader's control-flow shape
  and "draw waited" lines (depth control, blend, target of the waiting draw), trace creates logs
  every create. tests/dxbc_emit_diff.cpp --create-bench N [--create-bench-fxc[-only]] measures the
  driver's create + background compile CPU without the game (process CPU until the driver is idle),
  --dump-all DIR writes HLSL, containers and disassembly of every shader.
  Fixes: blended draws that write no depth or stencil (lateDrawAllowed) are skipped while their shader
  is not ready instead of waiting (effects and lights appear a few frames late, only the first time a
  machine sees them; LOLLIPOP_WAIT_EFFECTS=1 waits as before), and shader preparation creates every
  prepared pixel shader and vertex template, then every other .dxbc in the cache (the game's own
  compiles, warmCachedShaders: after a driver update these are cold too), on a device of the game's
  GPU (DriverWarmer: in the background one create at a time, 24 ms apart: a cold vertex template's
  create blocks 300-400 ms, and parallel ones made the game's creates wait; all at once plus a wait for the driver
  to go idle from --prepare-shaders; LOLLIPOP_PREPARE_WARM=0 skips). Re-running preparation after a
  driver update re-warms everything without recompiling. Test runs: copy a cache per arm, since play
  adds .translation files and the startup preload then creates those shaders during the load.
  Measured 2026-12-21 (cold driver via nonce, 3x, 52 s bench route; frames over 33 ms / worst): no game
  cache, waiting vs skipping effects: Farm 18/370 -> 7/85 ms, Killabilly 4/179 -> 2/91 ms. Prepared cache,
  not warmed vs warmed: Farm 9/349 -> 1/35 ms, Killabilly 1/104 -> 0/29 ms. Foreground preparation with
  everything already compiled: ~390 s (driver: ~115 s templates, ~235 s pixel). Preparation started in
  play (control command prepareshaders): no hitches while warming. Its disc reads (first ~30 s) used to
  give 3-4 frames of 35-110 ms: they now go through DiscImage::readFileBackground (own handle, 1 MB
  pieces, low I/O priority on Windows), measured 2026-12-22: max 32 ms with the ISO in the file cache. Releasing a shader does not cancel the driver's compile (create-bench:
  1,528 pixel shaders, 53 s of driver CPU over 9 s on ~6 threads; a rerun is a cache hit).
- The disk cache is preloaded at start (startPreload, half the workers below normal
  priority); a draw that asks first takes the job over. LOLLIPOP_PRELOAD_SHADERS=0.
- Translator emits r0..r63 variables unless aL-relative addressing occurs. Never index
  r, v or other arrays with draw constants: FXC then spills the whole array to an
  indexable temp (check with D3DDisassemble for dcl_indexableTemp).

## Runtime lessons carried over from Tenchu Z
(Addresses in these notes are Tenchu Z's unless stated; the mechanisms apply here.)
- Fixed along the way (see git log): XAPI heap needs MEM_LARGE_PAGES 64 KiB commit
  rounding; eieio stores are ordinary memory unless in MMIO ranges; scratch
  registers are 0x1DC/0x1DD; INTERRUPT dispatches per CPU in its mask with the PCR
  processor number set; predicated type-3 packets (header bit 0) depend on bin
  mask/select; EVENT_WRITE_EXT (0x5A) must report screen extents or predicated tiling
  drops draws; rectangle lists do not always start at the right-angle corner;
  scalar ops with write mask 0 still update ps; threads keep their ExCreateThread
  affinity (flags bits 24-29) as PCR processor number (audio workers barrier on it).
- Audio: XAudio2 render driver works; 99% of waves are XMA (runtime/audio/xma.cpp
  emulates the decoder contexts with FFmpeg's xma2 in raw-frame mode, loops at packet
  granularity).
- Modern features: LollipopChainsaw.ini (runtime/host/settings.cpp), borderless fullscreen
  (Alt+Enter/F11), keyboard+mouse merged into controller 1, resolution_scale 1-4,
  anisotropic filtering, the title's own mips (host-generated for cubes etc.), discrete GPU preferred.
- Frame rate: the title presents with interval 2 (device+13248) and times its logic with
  QueryPerformanceCounter (sub_824104E8), so unlocking is safe. frame_rate_limit != 30
  forces interval 1, runs the emulated vblank at 1 kHz, and paces with Present's sync
  interval (when refresh % limit == 0) or a timer in the CP (limitFrameRate).
- Performance: two threads bound the frame rate, the command processor and the title's
  frame thread (the one calling VdSwap). LOLLIPOP_TRACE=hostprof + the control file's
  `profile` command samples both (the runtime has /Z7 symbols); gputime's "cp idle" and
  "mem waits" show which one waits on the other. Sweep scripts: build/live/sweep.sh
  (LOLLIPOP_FRAME_RATE=240 measures headroom).
- Guest memory mirror: physical memory has a 512 MB GPU copy (xenos_backend mirrorRange),
  uploaded per 4 KiB page. Memory::watchPages write-protects uploaded pages in all three
  views; the first guest write faults, a vectored handler unprotects the page and clears
  it for every watch client (mirror, textures). OS writes into guest memory do not fault:
  call Memory::prepareHostWrite first (NtReadFile does). Vertex streams and list-primitive
  indices are read from the mirror in place (direct draws); pages rewritten every frame
  turn hot and use the per-draw ring copy. Textures are revalidated only after a write.
- Vertex data must never be reused from an earlier copy without that check: the title
  rewrites dynamic buffers (same base/size) between draws (one-frame black tiles and
  stretched polygons). Ring copies take only the draw's index range (vertexStreams).
- Generator: CR/CTR/XER/reservation and the non-volatile registers (r14-r31, f14-f31,
  v14-v31, v64-v127) are function locals (config/lollipop.toml), +14% FPS (2026-12-15).
  That needs ReXGlue SDK 0.15.0's analysis, copied into the config: `functions` sizes for 68
  functions whose .pdata length is short (XenonRecomp split 227 pieces off them), and
  `share_registers`, 103 C++/SEH funclets that read their caller's registers (they keep
  registers in ctx; callers store locals before, reload and restore ctx after:
  xenonrecomp-lollipop-share-registers.patch). Locals start from ctx (PPC_CONFIG_SHARE_
  REGISTERS keeps the ctx fields). r0/r2/r11/r12/f0 as locals (loaded from ctx on entry,
  stored back before every call) gave no measurable gain over 10 runs (2026-12-16):
  docs/experiments/xenonrecomp-scratch-locals.patch, not adopted.
  A crash after a generator or config change: bisect with every function shared except a
  range (a sharing function needs no locals to be right). /fp:precise: no gain, keep strict.
- Guest loads/stores (runtime/guest/ppc_context.template.h) are plain host accesses with
  no checks. MMIO (0x7FC00000-0x7FCFFFFF, 0x7FE00000-0x7FEFFFFF) stays unmapped: plain
  accesses fault into kernel/mmio_fault.cpp, which decodes the x86 mov/movzx and calls
  PPCMmioRead32/Write32 (~5 per frame). Never commit memory in those ranges. Null
  (first 64 KiB) is committed zero memory. eieio-marked PPC_MM_* keep explicit routing.
- Emulated vblank is 1 kHz for unlocked rates (60 Hz in 30 fps mode): Present parks the
  GPU until the next vblank, so a coarse tick quantizes frame times.
- Command processor hot paths: type-0 register runs without side-effect registers are
  bulk-copied (writeRegisterRun); shader constants upload straight from the register
  file when constantsWritten is set; the backend's BoundState skips unchanged D3D calls
  (anything else that binds state must call forgetBoundState, e.g. resolve, swap, the
  texture cache's mip generation via pipelineChanges). LOLLIPOP_TRACE=cpstats counts packets.
- Never block the title's threads on host devices: gamepad.cpp publishes snapshots; SDL
  calls (enumeration, rumble) ran under the title's lock and caused 30-250 ms hitches.
- No stalls in D3D11 writes (2026-12-16): constant blocks go into one 128 MB ring bound by
  offset (VS/PSSetConstantBuffers1, NO_OVERWRITE, fenced quarters; ~1,500 DISCARD maps a
  frame ran out of driver renames), and mirror pages go through a 32 MB dynamic staging ring
  plus CopySubresourceRegion (UpdateSubresource into the in-use mirror blocked 12-15 ms).
  Uncapped 4K Stage 5: 109 -> 115 fps, frames over 20 ms 300 -> 220 (GPU bound); capped 60:
  0 frames over 20 ms warm. LOLLIPOP_TRACE=nocbring / nomirrorstage; hosttime's "gpu waits"
  is time spent on the rings' fences.
- The upload ring must not wrap inside a draw: wrapping maps with DISCARD (renames the
  buffer), so streams copied before the wrap are gone for that draw. Draws reserve their
  total upload first (reserveUploads). This was the remaining one-tile glitch source.
- Shaders compile on worker threads (draws skip until ready) and are cached on disk in
  %APPDATA%\LollipopChainsawRecomp\shadercache keyed by translated HLSL + flags; skinned vertex
  shaders take ~5 s each in FXC, which used to freeze scene loads for up to a minute.
  LOLLIPOP_SYNC_SHADERS=1 compiles inline (deterministic captures).
- Only player 1 is signed in: all controllers merge into user 0 (a pad seen as player 2
  made the game refuse to load/save). Test the real input path with build/live/keys.py
  (posted keys, no control file); LOLLIPOP_CONTROL_USER picks the control file's player.
- Jump tables: tools/audit_switch_tables.py checks every generated switch register against
  the disassembly; run it after regenerating with new switch tables.
- Flicker hunting: control-file `burst <n> <dir>` saves consecutive frames;
  `python tools/flicker.py <dir>` reports one-frame glitches (region ratio > 1.5 is real;
  the per-block "spike" list also catches ordinary motion). Navigation by timing alone is
  fragile: keep waits generous (build/live/nav_hideout.txt uses 17/6/6/6/18 s).
- Hybrid laptop (Intel iGPU + RTX 3070, 240 Hz): verify rendering on NVIDIA. GPU
  differences found so far: interpolated alpha just below 1.0 (alpha test now
  quantized), 0*inf in normalizations (XMul helpers).
- XMA (runtime/audio/xma.cpp): streams start at the title's input read offset (not packet
  0), a failed packet moves on (retrying it reset the position: endless failures, lag, a
  freeze through the context mutex), packet header byte 3 skips other streams' packets
  (Xenia's rule), passes are bounded and silent loops end. FFmpeg's log is quiet unless
  LOLLIPOP_TRACE=ffmpeg. The rustling bushes in Mission 1 exercise all of this.
- User clip planes: PA_CL_CLIP_CNTL bits 0-5 + PA_CL_UCP_n (0x2388) become SV_ClipDistance
  in translated vertex shaders (cbuffer b2). The water reflection pass clips at the water
  plane with plane 0; without it submerged legs showed upside down. LOLLIPOP_TRACE=noucp.
- Shader debugging: LOLLIPOP_DUMP_SHADERS=<dir> writes every translated shader's HLSL;
  traceframe also logs resolves in order ([draw] resolve ... -> dest).
- Shader exports: with export_data set, the scalar op also writes the vector destination;
  a component in both write masks is 1.0, in neither (scalar_dest_rel set) 0.0 (Xenia's
  rule). Writing the scalar to scalar_dest left water's projected w unset: no reflection.
- Texture uploads are shared by content (texture_cache.cpp content_, two hashes + fetch
  fields incl. mip setting): the title re-creates identical textures constantly.
  LOLLIPOP_TRACE=nosharetex / texslow. Note entries_ keys ignore the mip setting.
- Level-start freeze (fixed 2026-12-22): the first gameplay frame binds ~750 new textures.
  Each mipped one used to cost two textures, a draw and GenerateMips on the command
  processor: 157-186 ms frames at Killabilly's start (texslow: untile 23, create 25, mips 77 ms).
  Now (texture_cache.cpp): 2D power-of-two textures read the title's own mip levels
  (describeGuestMips, Xenia's GetGuestTextureLayout/GetPackedMipOffset: level n is
  next_pow2(base) >> n, rows padded to 32 blocks, linear rows to 256 bytes, levels 4 KB
  aligned, packed tail from the level whose short side is <= 16 texels); the mip bytes must
  follow the base within 64 KB, and guestSize then covers them (hashed and watched with the
  base). One immutable texture per upload, still BC-compressed. No mip address = no mips
  (hardware and Xenia sample none). Cubes and converted formats keep host mips. Plus a
  texture lookahead (null_gpu.cpp lookaheadTextures): on an unprepared upload the commands
  ahead are walked with a shadow of the fetch constants and every fetch set before a draw is
  built by 2 worker threads (TextureCache::prepare/worker, deferred contexts for host mips);
  view() takes a result only when both content hashes of the live bytes match. More than 2
  workers is slower: the driver serializes texture creation. Result: ~64 ms. Untiling copies
  16-byte runs of a tile row at once (they stay adjacent in the Xenos layout): the title-to-menu
  frame (44 uncompressed menu textures) went 72 -> under 50 ms. Still left (2026-12-22): the
  level-start frame ~66-74 ms (driver texture creation) and 30 fps loading cards (by design).
  The Parking stage bus explosion has no frames over 33 ms at scale 3, also with a cold driver
  cache (LOLLIPOP_DRIVER_NONCE). Route: level select Parking (down, a, 2.5 s, a, 40 s load), start +
  a (skip the cutscene), stick forward 3.5 s to the gate, y, then rotate the left stick (down, left,
  up, right, 60 ms each, ~11 s: one slow pull fails the event), x six times 0.8 s apart. Checks:
  LOLLIPOP_TRACE=mipcheck (each guest level vs the level above box-filtered: median 2-3/255
  over 1288 Killabilly textures; ~10% have a level over 20, authored content such as BC1
  cut-outs), mipwhy (why a texture keeps host mips). A/B: LOLLIPOP_GUEST_MIPS=0,
  LOLLIPOP_TEXTURE_LOOKAHEAD=0, LOLLIPOP_TEXTURE_THREADS=n.
- 120 fps at 1x (2026-12-17): the command processor thread is the limit, not the main thread
  (gputime: cp idle ~1 ms of a ~9.7 ms frame; the swap thread waits ~1/3 of the time). Uploading
  only the constants a shader reads (ShaderInfo::constantsRead), one constant-ring Map per draw,
  faster buildIndices and a larger texture lookup cache took Killabilly uncapped 101 -> 124 fps.
  A 120 cap still averages ~109 (the CP limiter's sleep costs headroom); pacing in VdSwap on the
  game thread instead was worse (97). Runs vary +-10% here: alternate A/B builds. Remaining CP
  cost: PM4 execute, D3D11 call overhead, texture lookups/watchPages.
  Register locals gave +14%, PGO +2-3% (not adopted): docs/history/PROJECT_HANDOFF.md.
- Resolved textures keep up to 4 earlier layouts per address (ResolvedTexture::variants): the title
  resolves several textures to one address every frame (0BB20000: 352x182 FP16 bloom, 128x128 R32F,
  1280x720 RGBA8; 0B3F0000: 10:10:10:2 and FP16), and recreating them cost 3-30 ms per resolve at
  resolution_scale 3 (the user's session: ~4 resolves over 10 ms a second). LOLLIPOP_TRACE=slowresolve
  logs resolves over 2 ms with their texture creations, and every new layout.
- Resolved textures are allocated padded (resolve widths round up): fetches scale UVs by
  fetch size / host size (g_textureScale), or blur chains drift (lantern bloom offset).
- Graphics extras ([graphics], F1 > Graphics, gpu/d3d11/post_effects.*): the scene composite
  ps 7582CB38B8D839B4 (DOF + bloom before the HUD; scene on fetch 2, depth resolve on fetch 3
  as 20e4-as-unorm, reversed Z) reads a processed copy: GTAO, CAS, experimental indirect
  light. The camera is voted from depth-writing draws' vertex constants (c0-c3 rows, c3-c6
  columns; validated 16:9 perspective). LOLLIPOP_TRACE=postfx logs it and skipped composites
  (and other composite-like shaders), aoview shows the occlusion. Stable bloom: at scale > 1
  the bloom shrink ps 723D9B291D342106 reads a guest-size FP16 box average of the scene.
  MSAA override: host sample count of the 2x targets (keys and guest sizes stay 2x). The
  present scales with Catmull-Rom (up) or a box filter (down). Offline tests of the passes
  are easy: post_effects.cpp only needs host::settings, logf and traceEnabled.
- Field of view ([graphics] field_of_view, percent, F1 > Graphics; LOLLIPOP_FIELD_OF_VIEW for
  tests): script_trace.cpp's CallFunction override widens Camera.GetFOVAngle's float result
  (tan(fov/2) scaled) while an ASH_CameraMode*.CalcCamera ran in the last 250 ms, so
  cutscene cameras keep theirs. Functions are matched by GNames index first (cheap).
  The stages composite in HDR instead (2026-12-16): vs E17F21F3F7C73B54 (two triangles, not a
  rect list) with ps B8E03C77A398F0AA (Cathedral, Killabilly, Stadium) or 01E04C3A77762510
  (Highschool, O'Bannon Farm, Fulci Fun Center, the Parking stage 00 street): DOF lerp, bloom,
  tone map, grain and volume LUT (fetch 3) over the FP16 linear scene (fetch 0) into the RGBA8
  1280-pitch target, right before the HUD; no depth input. isHdrComposite matches the vs plus
  a 3D texture on fetch 3. processAfterHdrComposite copies the target after the draw, runs
  processScene (gamma path, as for the original composite) with the frame's full-size float
  depth resolve (resolve() records sceneDepthAddress, >= 98% of 1280x720 only; no depth:
  sharpening only) and copies the result back before the HUD. Processing the FP16 scene
  instead put dark AO blotches on Farm's translucent glows; a faint leafy pattern stays on
  glows over foliage (sprites write no depth, so they take the occlusion behind them). Masking
  translucents needs the base pass's end: the frame is light pre-pass (the depth resolve
  0B058000 comes first, then lighting into an FP16 target, then materials), so the color at
  the depth resolve is not the opaque scene. UE3's infinite far plane
  (a = 0.999, b = -near*a): the camera vote keeps a exact (a >= 0.998). The candidate log
  (LOLLIPOP_TRACE=postfx) names full-size RGBA8/FP16/10:10:10:2-input quads or rect lists
  into a full target (guest sizes); left unhooked: B9BFC7F0CF690A8F (draw 9, a 10:10:10:2
  copy) and 908FE94828CE9879 (mid-frame). LOLLIPOP_PROBE_VS=<vs> + traceframe dumps a vertex
  shader's constants. Level-select routes from the Cathedral cursor: Killabilly right,
  Stadium right x2, Highschool right x2 down, Farm right x2 up, Fulci right x2 up left,
  Parking down; then a, 2.5 s, a, ~40 s load, start, a.
- Options > Recomp Settings (2026-12-17, runtime/kernel/option_menu.cpp): the recomp's settings as
  a page of the game's own Options screen (pause menu > Options; Scaleform movie
  UIScane_Option/ASH_UI_OptionMenu, GFX v8, 67,628 bytes). sub_82B0CF50 (Scaleform open-by-URL)
  returns a GMemoryFile (+8 data, +12 size, +16 position); for that movie it is pointed at a copy
  (kernel heap) with one DoAction inserted before sprite 88's third ShowFrame: rcsData = the items
  (host/settings_page.cpp encode(): page~label~kind~default~choices, "|" between items) and the
  page script, tools/option_menu.as compiled by tools/as2c.py (a small JS-like -> AS2 bytecode
  compiler) through tools/option_menu_as.py into option_menu_script.inc. The script adds a
  "Recomp Settings" row (duplicates of but_sub / hit_sub*); A on it relabels the game's 7 rows
  plus that one (row 0 picks the page, rows 1-7 its items; value text in sub_vol copies rv0-rv7;
  unused rows hidden and their hit buttons disabled, which CLIK focus skips) until OK, Back or B
  restores them. It wraps MovFocus_*/MovUnFocus_*, the BGM/SE side-button handlers,
  SelectButton_Push and CancelAction (CLIK dispatches listeners by name at call time); left/right
  are extra focusIn listeners on hit_*_1 (right) / hit_*_2 (left). Calls to the host are
  PlayMenuSoundCue numbers (option_menu.h: 0x40000000 + item*256 + choice changes, 0x41000000 +
  item actions, 0x42000000 + item queries); ProcessEvent (script_trace.cpp) hands them to
  option_menu.cpp, which swaps in the game's move/select/cancel cue or, for a query, skips the
  call and answers through the next ASHUS_GetGameBGMVolume (its float result at params+0).
  Changes are queued and applied on the CP thread (settings_page::applyPending in overlay::render)
  with saveSettings, as the F1 menu does; the page re-queries its values every 30 frames.
  LOLLIPOP_RECOMP_OPTIONS=0 leaves the movie alone; LOLLIPOP_OPTMENU_AS=<file> (option_menu_as.py
  --bin) loads the script from a file and re-patches on every open (no rebuild). Reading the
  movie: package unpack with disc_shaders.cpp's decompressPackage, OptionMenu_kis_common.xxx.
  The F1 menu reads the physical pad, not the control file: test it with keys posted to the
  LollipopChainsawRecomp window class (the console window also belongs to the process).
  Font: every text field of the movie draws embedded outlines (DefineEditText useOutlines) of
  $AshUIFont01, imported from the disc's UI_Fontlib/gfxfontlib.swf (UI_Fontlib_<LANG>_SF.xxx:
  Arial Narrow 7,648 glyphs, FTT-NewCinemaA/FTT-Cezanne/Comic Sans 918-1,125, CCJoeKubert ~115).
  Scaleform is guest code and the runtime has no host font provider, so the page looks the same on
  Windows and Linux. Checked 2026-12-17: INT, DEU and RUS libraries cover every character of the
  page's labels and values; a character outside them would draw nothing on every system, so keep
  new labels to plain ASCII (or check them against the fontlib's code tables).
- Fire sharp-mask rectangle (bus front, Parking stage after the first checkpoint; diagnosed
  2026-12-17): a clear, sharp-edged rectangle around the fire that flickers with it, while the rest of
  the scene has the soft bloom "haze". The bloom/DOF pass ps D1411FAC8BA2C6E6 (640x360) mixes the
  scene with the bloom at weight max(0.5, mask.r); the mask is a k_8 resolve (0C2A0000) of a color
  target at EDRAM base 0, the same base as the D24FS8 depth buffer: the game keeps it in the stencil
  byte (Xenia's EDRAM model: depth << 8 | stencil, 8888 red = bits 0-7), cleared to 0. Translucent
  sprites (ps 6609D3BB5E33BA9F, C8C2B6E7A16A2577, DA324215F080E064, mask 1F) write a per-particle
  constant into RT1.r with blend1 01000161 (MAX): the fire's large sprite (vs 88DC5C2903B19F02) writes
  0.941 at all four corners (LOLLIPOP_PROBE_VS + LOLLIPOP_PROBE_TEXCOORD=4), so the whole quad is
  kept sharp. Everything checked matches the bit-level model of the hardware, so the original likely
  shows it too (not verified on hardware or Xenia). Traces now log mrt color1-3 / blend1-3.
  Fix (always on, no setting by the owner's choice; LOLLIPOP_TRACE=origmask shows the original
  for comparisons): draws with a pixel shader that
  writes RT1, color mask bits there and blend1 MAX use a variant (xenos_backend maskVariant, built
  on a worker at normal optimization; the original until ready) that scales oC[1] by the sprite's
  own coverage: saturate(alpha * 2) under SRC_ALPHA blend0, else saturate(max(rgb) * 4). At the bus
  the mask went from a 73,720-pixel box to a 25,611-pixel soft glow; scene colors are untouched.
  Reaching it: copy a save past that checkpoint, Game Start, Yes (last checkpoint), walk forward
  ~1.2 s, turn the camera left ~0.9 s (stick 0 0 -1 0).
- Scene haze ([graphics] scene_haze, percent, 100 = original; F1 > Graphics, Recomp Settings >
  Graphics): the stages' HDR composites (01E04C3A77762510, B8E03C77A398F0AA) lerp from the half-size
  blurred scene (fetch 2, from D1411FAC8BA2C6E6 on Parking; its alpha is the sharp weight, ~0.5 in
  most of the picture) to the full scene. A variant (maskVariant kind 1000 + percent, 10% steps)
  sets that alpha to 1 - (1 - a) * percent. The prologue's composite 7582CB38B8D839B4 is not covered.
- More options (2026-12-17): pause_in_background / mute_in_background ([game]; host::gamePaused() =
  the F1 menu or an unfocused window, used by VdSwap, the CP's re-present, the audio driver and
  rumble; never with LOLLIPOP_CONTROL set), F12 screenshots (PNG via SDL_SavePNG into the Pictures
  known folder\Lollipop Chainsaw, from captureIfRequested before the menu is drawn), brightness
  ([display], 50-150: a gamma curve applied to the title's display table at upload), stick_deadzone
  ([input], radial, physical pads only). The game's own Options already has camera inversion and
  vibration. Recomp Settings pages hold at most 7 items (the movie's rows): settings_page logs a page
  that has more.
- 5.1 audio (checked 2026-12-17): the game always mixes 5.1 (FL FR C LFE BL BR; menu music on all
  but centre, voice on centre) and XAudio2 passes the six channels to the device (this laptop's
  endpoint reports 8 channels, so the driver does any fold-down). XAudioGetSpeakerConfig answers
  0x00010001; 0x00000001 / 0 only move speech from centre into L/R (LOLLIPOP_SPEAKER_CONFIG tests
  it). [audio] speakers = stereo (F1 > Audio, Recomp Settings > Sound & Controls) folds down in
  convertFrame: L = FL + 0.707 C + 0.707 BL + 0.5 LFE (clamped), for drivers that drop rears/LFE.
- Frame rate limit -1 = "Match display": activeFrameRateLimit() uses the refresh rate the renderer
  reads every 120 presents (host::setDisplayRefresh; 60 until known).
- Aspect ratio ([graphics] aspect_ratio, F1 > Graphics, LOLLIPOP_ASPECT_RATIO=21:9 etc.;
  host/aspect.*): Hor+ widening. FPerspectiveMatrix sub_82623FB0 (f1 half FOV X, f3 mult X; M00
  at +0) and the locked-FOV variant sub_826240B8 are overridden in frame_pacing.cpp; only the main
  view's calls from sub_8261FEE0 (CalcSceneView, return addresses 0x82620454 / 0x82620378) get M00
  divided by host::wideFactor() (other callers such as sub_82633A00 keep theirs). The renderer
  letterboxes to the picture aspect, the HUD stays 16:9 in the middle, post effects use the
  wider box (boxWidth). 16:9 is untouched (factor <= 1 does nothing).
- A cube texture fetched by a 2D sample (Stadium ps EEA30CD4D67CC2B7, DXT 256x256) reads face 0,
  as Xenos does: xenos_backend binds the fetch as dimension 2D (was the black fallback).
  Fallback views are typed per dimension (1D/3D/cube black views), never a 2D view for a cube.
- MSAA resolves read the multisampled target directly over the copied region (Texture2DMS copy
  shader, MULTISAMPLED) instead of ResolveSubresource of the whole target; no measured gain.
- 4K numbers on this laptop are thermally limited (RTX 3070 Laptop at 86-88 C runs 1.2-1.4 GHz;
  identical 4K runs varied 24-52 fps). bench.sh logs nvidia-smi: compare only runs at similar clocks.
- HDR: ResizeBuffers needs the back buffer unbound (the F1 menu re-presents). The HUD mask
  is a copy of the composite's target taken right after the composite (the HUD follows in
  the same target); the present's blit writes "still matches" into alpha
  (LOLLIPOP_TRACE=hudmask screenshots show it). Nits 0 = the display's peak / Windows' SDR
  white (polled on its own thread).

- Unlock cheats (host/trainer.cpp, fixed 2026-12-19): the shop's lists (ASH_ShopItemDataList
  mItemTable_Cloth/Music/Arts at +0x54/+0x60/+0x6C, 12-byte entries, flags at +8: release 0x80000000,
  new 0x40000000, used 0x20000000) have a copy in the save object (GEngine 0x83307BA8 ->
  ASH_GameEngine +0x740 mSaveData -> +0x3C mAshGameSaveData +0x43C0 mShopItemData: cloth +0x400,
  music +0x600, arts +0x900; 16-byte {release, new, used, reserve} ints, same order). The game refills
  the lists from it (quit to stage select > Juliet's House > Costumes), so the cheat writes both.
  Leaving the Costumes menu saves (SaveGame_Costume). 25 costumes, all on the disc. tools/ue3_snapshot.py
  reads reflected classes from control-file dumps (data.bin 82EC0000+5B0000, heap1 10000000+10000000,
  heap4 40000000+5000000). Requests are dropped unless PlayerTick ran in the last 2 s.
- Thong Mode ([game] thong_mode, default on; F1 > Cheats, Recomp Settings > Game; host/thong_mode.cpp,
  2026-12-19): the default uniform (AshGame/CookedXbox360/costume00.xxx) with the shorts under the skirt
  replaced by the Sexy Seashell Bikini's bottoms (costume22.xxx). Built from the disc at startup (~120 ms,
  cached in <user dir>/cache/thong_mode, keyed by version + both file sizes) for the gameplay mesh
  SK_CH_Main_Juliet and the cutscene mesh SK_CH_Main_Juliet_Cine (packed 11/11/10 positions): the shorts
  are the cloth island between waist and thighs; the uniform has no skin there, so the bikini body's
  uncovered hip triangles are added, their open edge snapped onto the uniform skin's edges (IDW field also
  moves the bottoms); both new sections use the bikini's material instances, copied with their textures
  (texture data stays in Textures.tfc). The package is written uncompressed with every original export at
  its original offset (inline bulk data stores absolute file offsets); new data, names, exports and the
  depends map go after it. The game trusts Xbox360TOC*.txt sizes (a bigger file with the old size is a
  "disc read error"), so the TOCs are served patched (kernel setFileOverride) and Thong Mode off serves the
  original uncompressed and padded to the same size (switching needs no restart; it applies the next time
  the outfit loads). LOLLIPOP_OVERRIDE_DIR=<folder> serves any files in place of disc files (debugging).
  Copying an object can add more (a MIC's texture refs): the copy list grows while it is written.

- Frame-time spikes (checked 2026-12-21, warm shader cache, 1.5x, 2x MSAA, 60 cap, i7-10750H + RTX 3070
  Laptop): all 7 stages (bench route, 52 s of play each) and the Stage 00 checkpoint route (48 s, vsync on
  and off) have no frames over 20 ms in gameplay. What showed up instead:
  - control-file `shot` writes the BMP on the CP thread (~10-13 ms): one 25-29 ms frame per screenshot.
    Keep shots out of measurement windows.
  - loading cards (comic panel + tip, e.g. Fulci's start, the end of a checkpoint section) run at ~30 fps by
    design: a tickable object (Tick sub_8293BBA8, in the FTickableObject loop sub_823ABBB8) sleeps the game
    thread until its next frame is due (7/15/23/31 ms). Static picture, original behaviour: left alone.
  - one first-use pixel shader (Fulci, D67E1BEA5B06ABF1, prepared .dxbc on disk) took 47 ms to become ready.
    Not reproducible once used. (Create times say little: the driver compiles after the create returns,
    see the cold-cache bullet.)
  - background optimized compiles of new shaders do not slow the game thread (LOLLIPOP_DXBC_EMIT=only A/B).
  Tools: LOLLIPOP_TRACE=spikes (each present over LOLLIPOP_SPIKE_MS, default 25: CP idle = waiting for the
  title, CP work, limiter, swap), spikeprof (profiled threads sampled continuously; per spike, their hottest
  functions in exactly that interval; the target is suspended only to copy registers + 16 KB of stack, the
  unwind runs afterwards under SEH: unwinding while suspended deadlocked on the loader lock at startup),
  gamewait (frame-thread waits over 5 ms with objects and backtrace, and which thread set the event late),
  sleeps (every KeDelayExecutionThread: asked/slept/caller). The frame thread (VdSwap) is also the engine
  thread that calls GetMaxTickRate; it waits each frame on events 8000B430/8000B440 set by guest-822C5CB8
  (id 17, LOLLIPOP_PROF_GUEST=17 profiles it). Routes: the level-select routes above plus a scripted
  fight loop, and tools/benchmark_checkpoint.ps1; tools/frame_times.py summarizes.

## Linux (2026-10-25)
- Same renderer: D3D11 through DXVK-native 3.1.1 (SDL3 WSI, DXVK_WSI_DRIVER=SDL3 set in main),
  HLSL through vkd3d-shader 1.19 (runtime/platform/d3dcompile_vkd3d.cpp: own D3DCompile, since
  vkd3d-utils' COM uses ms_abi; prelude defines isnan/isfinite; failures are logged
  [d3dcompile]). tools/patches/vkd3d-clipdistance.patch: SV_ClipDistance in VS/GS/PS signatures
  and GS input arrays (rectangle lists drew half quads without it). 2x MSAA is optional in
  Vulkan: validatedMsaa falls back to 4x, else 1x (lavapipe).
- Platform layer: runtime/platform/win32_compat.h (force-included on Linux: small Win32 calls,
  VK_/WM_ constants, waitable timers), win32_files.h (CreateFileW/ReadFile/... on fds, FILETIME),
  window_sdl.cpp (SDL events -> the Win32 messages input.cpp and the F1 menu already handle;
  PostMessageW = SDL user event; platform::currentEvent() for ImGui's SDL3 backend and relative
  mouse motion). kernel/fault.cpp: one access-fault dispatcher (vectored handler / SIGSEGV with
  REG_ERR bit 1 = write) for the watched pages and MMIO. Memory: mmap PROT_NONE 4 GiB + memfd
  mapped at A0/C0/E0 (E at offset 4 KiB). Guest threads: pthreads with 16 MB stacks; Suspend is
  cooperative (new threads start suspended; waits are suspension points). Crypto (XEX AES,
  SHA-256) is portable (runtime/platform/crypto.cpp) on both platforms. watchw and hostprof are
  Windows-only. User dir $XDG_DATA_HOME/LollipopChainsawRecomp (userDataDirectory()).
- Module: tools/make_module.sh (bundled Zig from tools/zig.tar.xz, else clang++; g++ cannot
  build the generated code), compile_module.py's Linux mode, first start window
  app/first_start_linux.cpp (from Blitz). The Linux generator is built with
  -DCMAKE_CXX_FLAGS=-UXENON_RECOMP_USE_ALIAS: its output is then byte-identical to the MSVC
  generator's (with aliases it emits weak aliases instead of wrappers). recompile.py runs on
  Python 3.10 (TOML subset reader, no file_digest); xex_image.py decrypts with libcrypto via
  ctypes or pure Python.
- Build: tools/build_linux.sh (dev, build/linux-clang), tools/build_linux_release.sh (Ubuntu
  22.04 container, CI), tools/package_linux.sh (LOLLIPOP_MAX_GLIBC=2.35). Dependencies:
  tools/install_linux_deps.sh (apt), tools/setup_linux_deps.sh (pinned sources into
  build/deps-linux or LOLLIPOP_DEPS_DIR; work tree LOLLIPOP_DEPS_WORK, default ~/tenchu-deps).
- 2026-12-16: the runtime builds again on WSL (clang 21, TenchuZ's build/deps-linux); every
  translated shader of a Killabilly dump (915) and all embedded runtime shaders compile with
  vkd3d. The Linux module + lavapipe run were not redone.
- WSL testing (Ubuntu 26.04, lavapipe, WSLg): scripts in build/linux (build_runtime.sh,
  module_build.sh, run_title.sh with a control file; nav_hideout.txt). Copy saves into
  ~/.local/share/LollipopChainsawRecomp/content or the game starts at character creation.
- Red speckles in dark areas on Linux (fixed 2026-12-30): UE3's color table pass (ps 39A07E9C5D75C16F, 512x16
  atlas) takes frac() of a coordinate that is exactly 0 on each slice's first texel; lavapipe interpolates it
  a rounding step lower and it wraps to 1. The pass is shifted by 1/256 pixel (lookup_atlas.h kColorLookupBias).
  Red speckles again = look at this table first. tests/lookup_atlas.cpp models the rounding (WARP and hardware).
- 2026-12-18 parity pass (WSL, lavapipe): title, menus, gameplay, Options > Recomp Settings (all
  pages), F12 (XDG Pictures folder via SDL_GetUserFolder), speakers = stereo (channels 3-6 silent),
  pause/mute in background, haze and fire-mask variants ("[d3d11] ps ... variant N ready") all work.
  The log is <LOLLIPOP_USER_DIR>/LollipopChainsaw.log, not stderr. Control-file presses need ~600 ms
  at lavapipe frame rates (150 ms taps are missed); on Windows 300 ms already repeats in menus.
  WSLg ignores xdotool windowminimize: test focus loss by activating another X window (xclock).
  lavapipe has no 2x MSAA (guest 2x runs at host 4x).
- Garbled menu letters on Linux (fixed 2026-12-18): Scaleform's glyph cache (k_8 1024x1024, e.g.
  020E9000) gains a few glyphs at a time. Textures written most frames are checked with a sampled
  hash every frame and a full hash every 64th frame; at lavapipe's few fps that left new glyphs
  stale for 10+ s, drawn from empty cache cells as bars. Volatile textures up to 2 MB now get a full
  hash every frame (larger ones also every 250 ms); no measurable cost on Windows.

## Status (2026-10-30, morning)
- Boots from the ISO through the logo movies (Bink, decoded by the title), title screen, LIVE
  prompts (answered No), new save (savedrive:AshGame.sav), main menu, the prologue's opening
  cutscene and into stage 00 gameplay: Juliet, zombies, HUD, pause menu (How to Cook Zombie).
  Audio plays (6 channels), ~30 fps. Navigation from boot (control file): wait 45000, start,
  wait 30000 (main menu), a (GAME START), wait 45000, start + a (skip the cutscene), ~20 s.
- Fixed on the way (git log has details): kernel/XAM imports; XAudio callback context
  pointer; 4 KiB-page allocations below 0x40000000 (UE3's allocator decides by address);
  EVENT_WRITE_ZPD sample counts; XMsgInProcessCall returns E_FAIL; XN_SYS_UI notifications
  after system UI (the title waited for the guide to close); LIVE prompts get No; missed
  inline jump tables; LOAD_ALU_CONSTANT (shader literal constants); XDK clears through the
  aliased half-size 4x surface, and their depth writes into the color target at that EDRAM
  base; volume (3D LUT) resolves from per-slice resolves; resolve exponent bias on fixed-point
  destinations only; k_24_8_FLOAT fetches of float depth; 7e3 target clamp; exp_adjust;
  getTextureWeights; 64 loop constants.
- Renderer fixes after first gameplay (git log): resolves from 4x surfaces read the aliased 1x
  target; alpha to coverage as an alpha >= 0.5 test (foliage); gamma texture components are
  linearized (sign 3) and signed ones reinterpreted (sign 1, 8_8 normal maps); XDK clear color
  comes from the stride-0 vertex float4; color formats 12/10 share the host target of 3/2
  (characters were missing from the scene); constant relative flags by Xenia's rule.
  Stage 00 now looks right (daylight courtyard, lit characters, HUD, sparks).
- Translator fixes from comparing with Xenia's shader_translator/ucode (worth repeating for
  any new shader bug): two-operand scalar ops read b from src3's Z slot when the vector op has
  three operands; MULsc/ADDsc/SUBsc negate (and abs) their temp too; maxas returns max(a, b);
  constant relative flags by earlier operands' select bits. These fixed the tree foliage and
  the height fog (fog starts at 1500 units; distant geometry was black, now hazes teal).
- Memexport: UE3 defragments its texture pool with a GPU memcpy (vs 45DE25B687582BDC, points,
  64 bytes per vertex from vertex fetch 95 to the memexport stream in c6). Memexport is not
  translated, so xenos_backend memCopy() runs that copy on the host (kMemCopyVs); without it moved
  textures showed their previous occupant's bytes (garbage trees). Shaders that use memexport are
  logged ("uses memexport"); any new one needs the same treatment or real memexport support.
- Generator: vpkd3d128/vupkd3d128 FLOAT16_2 (tools/patches/xenonrecomp-lollipop-float16.patch);
  grep build/generated for __builtin_debugtrap after regenerating (unimplemented forms).
- BLOCKER (2026-10-30): after the prologue courtyard fight, Juliet's character card and the street
  cutscene (grey comic panel "The mus..."), gameplay continues with the camera at Juliet's head
  height, Juliet not drawn (1 skinned draw instead of ~48), no zombies, and the area past the road
  empty (only St00_Heli_Kis streams in; St00_Sec01_Area_0_1_KIS and others never load). Input moves
  the view and attacks spark, so the game thread runs; it looks like UE3's first-person fallback
  camera (behind view off, owner mesh hidden). Happens with no input (build/runs/ctl12.txt: ctl3
  inputs until the courtyard fight ends, then idle). Not file I/O (all opens succeed), not the XMA
  decoder, no WAIT_REG_MEM stall. Next: find the camera mode / bBehindView logic or the Kismet
  wait (compare with the courtyard, where the camera works).
  Thread states: control command `threads` (recent functions + backtraces per guest thread).
- UnrealScript tracer (runtime/kernel/script_trace.cpp): hooks UObject::CallFunction 8227D538 and
  ProcessEvent 8227DC30 (vtable +0xF8), names via GNames 0x83367208 (entry name at +8); UObject:
  +0x28 Outer, +0x2C Name, +0x34 Class; FFrame +0x10 Node (caller), +0x18 Code; GNatives 0x832E7168.
  Control: scriptcount / scriptstop <file>, scriptlog <n>; env LOLLIPOP_SCRIPT_FILTER=a,b and
  LOLLIPOP_SCRIPT_LINECHECK=<function> (logs UWorld::SingleLineCheck 82572130 inside it). Memory
  dumps for offline RE: control `dump <addr> <size> <file>`.
  Street camera findings: ASH_CameraModeOverShoulder runs every frame; ASH_JulietPawn.TestCameraFade
  hides Juliet's meshes (camera too close); every PreventCameraPenetration line check misses, so the
  short camera distance comes from the mode's own calculation (CalcCameraDist / UpdateAndGetParams).
- Startup logos: [game] skip_intro (default on) serves Movies/CL_*.bik as LS_CM_Black.bik with its
  frame rate patched to 3000/1 (imports_io.cpp speedUpIntro); the title screen is up ~10 s after
  launch instead of ~40. A missing logo movie hangs TITLELOGO_PL, so do not make them fail.
- Packed mips (fetch word 5 bit 11): a base level 16 texels or less on its short side starts
  inside its tile (wide: 16 rows down, tall/square: 16 columns across; Xenia's
  GetPackedMipOffset). Without it Stages 3, 4 and 5 rendered black: their color-grading
  LUTs (256x16 A8R8G8B8, e.g. TX_FX_PPC_LUT_Stage03_base) read empty rows, so the tonemap's
  volume LUT was black. Guest mips beyond the base are read too (see Level-start freeze).
  Control `dump`/`peek` take guest virtual addresses: physical memory is at A0000000+.
- Level select for testing: control `trainer stages 1` then `trainer select` during gameplay
  (not in cutscenes or loads); the map cursor moves geographically (stage 2 is Stadium,
  6 Killabilly, 4 Fulci Fun Center, 5 Cathedral, 3 O'Bannon Farm).
- Known visual problems: some distant objects still render black in places; the exposure
  and fog strength were not compared with real hardware.
- Frame rate: ~58-60 fps in stage 00 with frame_rate_limit 60 or 0 (the title seems to cap
  itself at 60). Release flow verified 2026-10-30: package.ps1 -Zip, clean unzip in a path
  with spaces, brackets and non-ASCII, first start compiled the module from the ISO (~7 min).
- Screenshots (control 'shot') skip frames while the F1/Esc menu is open (by design).
- Debug aids added: LOLLIPOP_TRACE=watch,watchregs; failure register/memory dumps; control
  commands during boot; protect <addr> and LOLLIPOP_PROTECT_ON_FREE; membt; d3ddebug messages
  (needs the Graphics Tools feature); FP16 dumps in dumpframe; LOLLIPOP_TRACE_PS=<hash>;
  LOLLIPOP_TRACE=identitylut, biasall, texdump (build/textures, decode with a BC1/BC3 script);
  unhandled PM4 opcodes are logged once.
