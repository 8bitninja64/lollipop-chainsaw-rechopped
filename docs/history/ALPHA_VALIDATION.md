# Windows alpha candidate validation (history)

> A record of one withdrawn candidate from October 2026. Current state: [KNOWN_ISSUES.md](../../KNOWN_ISSUES.md)
> and [RELEASE_READINESS.md](../../RELEASE_READINESS.md).

Publication status: **WITHDRAWN — failed owner testing**. The v0.1.0-alpha
candidate has a reported black first-person bicycle sequence and severe frame-time
problems. Its stationary warm-cache measurements did not validate that sequence or
normal cold-cache gameplay. Do not use this report as release acceptance. Recovery
must compare against the later working renderer, including uncommitted fixes that
were omitted from this candidate. Nothing in this report authorizes publication.

## Build selected for testing

The runtime is built from an isolated `git archive` export of
`d5e4dae877e0371c6410928081e51c21f1d07f39`, without the unfinished bus-fire changes.
Those changes remain untouched in the development working tree. Compiler:
Visual Studio 2022 Clang 19.1.5, Ninja, Release, version `v0.1.0-alpha`.
The build has no generated game sources. Packaging uses the current release-preparation
scripts and documentation, including the Python detection fix.

Private evidence lives in `build/alpha-validation`; no game-derived artifacts belong
in Git or a release. Runtime source archive: `baseline-source.zip`. Build logs:
`native-build.log` and `version-build.log`. The latter corrects a command-line
quoting error in the initial CMake version argument; the Update menu visibly confirms
the final version is `v0.1.0-alpha`.

## Installation evidence

- Extracted the ZIP into `First Install`, a path containing spaces.
- Verified the extracted inventory against its SHA-256 manifest before launching.
- Started with an empty `fresh-profile` through `LOLLIPOP_USER_DIR`; no module
  override or game DLL beside the EXE. The local owned disc was selected through
  `LOLLIPOP_DISC`, and `LOLLIPOP_AUTO_BUILD=1` accepted the build prompt automatically.
  This tests automatic first-start compilation, not the file-picker interaction.
- Compiled the game module successfully in **138 seconds**, then reached the title
  screen. Verified F1 settings, mouse navigation, embedded version and isolated save
  path visually. Closed through the native Quit confirmation.
- The default sandbox launch exited without producing a log or window. The visible
  unsandboxed launch succeeded. This is an execution-environment limitation, not a
  confirmed runtime crash.
- Test machine already has the required compiler/Python installed. This does not
  establish compatibility with a clean Windows installation or missing prerequisites.

## Dependency/source review

The pinned generator upstream plus all five shipped patches was reconstructed in
`generator-source`. All 55 non-submodule files match the shared generator checkout
after CRLF/LF normalization. Submodule revisions were read independently. This
establishes source recipe agreement, not a bit-for-bit reproducible generator binary.

Found and repaired a packaging omission: `XenonUtils/CMakeLists.txt` includes
`tiny-AES-c/aes.c`, but the ZIP did not include its Unlicense notice. Packaging and
the required-file verifier now include it.

| Component | Evidence / remaining work |
| --- | --- |
| Runtime | GPLv3 COPYING; source baseline and build recipe available locally |
| Generator | MIT upstream with GPL patch/disassembler lineage; notices and patch recipe included |
| FFmpeg | Local PROVENANCE pins `1c2c67c0b9f7f66ab32c19dcf7f227bcd290aa4c`, decoder hash and configure flags; LGPL-2.1-or-later, modified XMA build recipe included |
| SDL3 | Fetch recipe pins 3.4.18 and archive SHA-256; notice included |
| Dear ImGui | Fetch recipe pins 1.91.9b and archive SHA-256; MIT notice included |
| SIMDe / generator libraries | Notices included for SIMDe, fmt, xxHash, toml++, libmspack, TinySHA1 and tiny-AES-c |
| Windows runtime DLLs | Copied from installed Visual Studio redist; final redistribution/source-delivery review still required |

Before publication, prepare corresponding source delivery for the exact distributed
binaries and review all notices. This engineering inventory is not a legal clearance.

## Remote audit limitation

Connected GitHub metadata confirms private visibility and `master` as default branch.
The connector has repository access, but the available tools do not provide a general
release/artifact inventory. A read-only GitHub CLI attempt failed because `gh` is not
authenticated. No credentials were changed. Remote assets and unseen refs are therefore
not cleared for publication. Local history screening is recorded in RELEASE_READINESS.md.

## Checkpoint rendering and frame times

Hardware: RTX 3070 Laptop GPU, 8 GiB VRAM, driver 617.42. Each run uses an
independent copy of the same Stage 00 checkpoint, a 60 FPS limit, VSync off,
2x MSAA, AO off, and a 20-second marked window. Internal render resolutions
were confirmed in logs; screenshots are the window's downsampled output.
Juliet, the street, buses and enemies are visible. No cheats were enabled.
These are stationary checkpoint samples, not sustained combat or campaign benchmarks.

| Internal resolution / cache | Average FPS | 1% low FPS | p99 ms | Worst ms |
| --- | ---: | ---: | ---: | ---: |
| 720p, cold | 39.91 | 1.18 | 22.768 | 6086.392 |
| 1080p, warm | 59.85 | 48.03 | 19.288 | 22.306 |
| 1440p, warm | 59.95 | 51.74 | 17.247 | 23.267 |
| 4K, warm | 59.89 | 43.74 | 20.613 | 30.270 |

The cold run includes first-use shader stalls and part of the checkpoint's
cinematic; it is not directly comparable to the warm stationary samples. Its
long black loading period was followed by rendered gameplay, not a permanent hang.
No slow frames were discarded from the reported windows. Warm 4K is close to 60
on average here but has more outliers; this does not establish locked 4K60.
Recommend starting at 1080p/60 and increasing resolution per machine.

The benchmark helper now accepts an explicit executable, optional suppression of
cache merging, and a configurable load wait. This keeps candidate tests away from
the development executable and the player's normal profile.

Missing-Python prerequisite detection was also tested with Python removed from the
child shell PATH: it correctly reports that Python 3.11+ is required. No installed
software or system environment was changed.

## New-game and rejection checks

The original empty test profile was used for Game Start, without copying a checkpoint
into it. After a long first-use shader load, the opening cinematic visibly advanced
to the school gates and courtyard gameplay. F1 pause/resume and scripted movement
worked. Visible cheat toggles were unchecked, and the control log reported health
100/100, special 0/35, gold/platinum/tickets 0. Screenshots and trace are in
`new-game`. This is a startup smoke test, not a replay of all Stage 00 events.

A synthetic `default.xex` containing only test text was rejected by the native
runtime with an explicit actual/expected SHA-256 message. Dismissing the dialog
returned exit code 1; it did not attempt compilation. The test games were closed.

## Remaining approval gates

The baseline is suitable for owner evaluation, not certified for public release.
Physical-controller behavior and audible output were not independently verified in
this pass; automated pad input, keyboard F1 and mouse menu navigation were exercised.
Save-file round trips, every cheat, car/bus event timing and broader scene transitions
need owner/regression acceptance. Missing-tool tests cover Python detection only;
a clean Windows machine without developer tools has not been tested.
Remote asset/history coverage and final corresponding-source/redistribution review
remain open. The bus-fire artifact remains deferred. No push, tag, release, visibility
change or public upload was performed.
