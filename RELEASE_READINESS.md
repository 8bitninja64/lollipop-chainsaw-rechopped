# Windows alpha release readiness

Target: **v0.1.0-alpha**. Status: **HOLD — not approved for publication**.
Do not create a release/tag, change visibility or upload binaries until explicitly approved.

## Baseline and scope

**Current update (2026-10-31):** PR #2 synchronized the working development source
to master, including the previously uncommitted renderer changes. The earlier
local alpha candidate is withdrawn. See [docs/PROJECT_HANDOFF.md](docs/PROJECT_HANDOFF.md).
The paragraph below records preparation history, not the current branch.

At preparation start the branch was `codex/astra-transition-audit`. Its HEAD
was `d5e4dae`; the working tree additionally contained uncommitted renderer and
control diagnostics. Neither that HEAD nor the current experimental executable has
passed the final candidate tests. Preserve the experiments separately; do not
silently discard them or use the latest executable as an approved release.

Bus-fire investigation is on hold and listed as a known issue. No further campaign
playthrough is required from the developer: validate engine/installation smoke
tests, then let the owner test levels.

## Prepared safeguards

- Windows CI watches `master` and PRs; artifacts only, read-only repository permission.
- No tag-triggered release upload. Linux is optional manual artifact work.
- FFmpeg workflow produces an artifact, not a GitHub release.
- Windows packaging restricts output deletion to a child of `dist`, rejects reparse
  points, uses named DLL dependencies, verifies inventory and emits ZIP SHA-256.
- Installation, known issues and bug-report templates accompany preparation.

## Mandatory gates, in order

1. **Select source:** review the uncommitted rendering changes; retain only changes
   proven necessary for the candidate. Record the exact commit. Preserve deferred
   work separately. No dirty binary may be called the release candidate.
2. **Public-source review:** audit every reachable Git commit and any LFS objects,
   release assets and Actions artifacts for game files, generated code, credentials,
   private logs and personal information. Filename screening alone is insufficient.
   Resolve findings before making the repository public; do not rewrite history without
   separately reviewing that destructive action.
3. **Licenses/source:** verify provenance and notices for every shipped dependency,
   generator patches and runtime. Prepare corresponding source/build recipes for
   the exact binaries, including FFmpeg/XMA and generator dependencies. Pinned links
   and license text alone are not a completed redistribution review.
4. **Clean build:** from the selected clean checkout, run the commands below with
   no game data in the build context. Retain build logs privately and record compiler,
   OS, dependency versions, commit and executable SHA-256. Check the About version.
5. **Fresh ZIP:** verify the manifest after extraction to a folder containing spaces.
   Run first launch with an empty isolated `LOLLIPOP_USER_DIR`, selecting an owned
   disc, with no module override and no game DLL beside the EXE. Confirm compilation,
   unsupported-disc rejection, missing-tool messages, subsequent launch and no crash.
6. **Visible smoke test:** test new-game bicycle cinematic, courtyard, checkpoint
   reload, car/bus cinematics, audio, pause/resume, controller, keyboard, settings and
   save/load. Cheats off for normal gameplay. Test cheats separately on a disposable
   save. Test 720p/1080p/1440p/4K at 60 FPS and report frame-time percentiles and hardware,
   not only average FPS. Do not require every mode to hold 60 to label an alpha.
7. **Owner acceptance:** provide ZIP hash, candidate commit, evidence and outstanding
   issues. Only after approval prepare a GitHub prerelease. Keep publication manual.

## Candidate commands (after selecting a clean source revision)

```powershell
$env:LOLLIPOP_VERSION = 'v0.1.0-alpha'
# Use a new build directory so an older cached version cannot leak into the binary.
powershell -ExecutionPolicy Bypass -File tools/build.ps1 -SkipRecomp -BuildDir build/windows-alpha -Target LollipopChainsaw
python -m unittest discover -s tests -p test_release_package.py -v
powershell -ExecutionPolicy Bypass -File tools/package.ps1 -BuildDir build/windows-alpha -RecompHub (python -I tools/fetch_recomp_hub.py windows) -Out dist/alpha-candidate -Zip
python tools/verify_package.py dist/alpha-candidate
```

After extraction, run the verifier from the source checkout against the extracted
folder. For a private fresh-profile smoke test, set `LOLLIPOP_USER_DIR` to a new
absolute test directory before launching the extracted EXE. Unset `LOLLIPOP_MODULE`,
`LOLLIPOP_CONTROL` and diagnostic environment overrides. Never replace the owner's
normal save directory. Archive the exact ZIP/hash only after these gates pass.

## Preparation evidence (2026-10-31)

- Connected GitHub metadata confirms the repository is private, with default branch
  `master`. No remote mutations were performed. Workflow changes exist locally only
  until reviewed and pushed; the remote workflows have not been disabled.
- Four package boundary tests pass: inventory round-trip/tampering, blocked game/debug
  files, missing dependency and unexpected added file.
- Windows PowerShell packaging exposed a stale `py.exe` detection failure under
  `ErrorActionPreference=Stop`; the probe now continues to a working `python.exe`.
  The real packaging run succeeds with this fallback.
- Output outside `dist` is rejected before copying or deleting files.
- A packaging rehearsal using the existing experimental runtime succeeds. Its
  `build-info.json` explicitly marks publication unapproved and binary/source
  provenance unverified. It is not a release candidate or a gameplay validation.
- Filename screening of 605 objects reachable from local Git refs found no blocked
  file paths. Limited content screening of 342 blobs (8,214,103 bytes) found no private
  key markers, GitHub tokens, AWS access IDs or LFS pointers. These scans do not clear
  all secrets, copyrighted content, remote refs/assets or redistribution obligations.
  Private scan reports are under `build/release-audit`.

The initial rehearsal did not include gameplay or first-start compilation. Subsequent
isolated baseline validation is recorded in [ALPHA_VALIDATION.md](ALPHA_VALIDATION.md):
first-start compilation and visible startup pass, and checkpoint rendering/frame-time
tests have run at 720p, 1080p, 1440p and 4K. Public-release approval remains on hold.
