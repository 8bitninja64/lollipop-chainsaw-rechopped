# Release readiness

Current: **v0.1.1-alpha** (Windows), v0.1.0-alpha plus the Discord and Buy me a coffee buttons in the
F1 menu. v0.1.1-alpha also has the first
Linux package (Ubuntu 22.04 container, tested in WSL only). Both are prereleases in the **private repository**, made at the owner's request and before a
full play test. The repository is not public.
Publishing a release, a tag or the repository itself is the owner's decision; nothing does it
automatically (GitHub Actions only runs when started by hand and only makes artifacts).

## Done

- **History audit (2026-12-29).** Every version of every file in all commits and pull requests (689
  blobs, 115 commits), all commit messages and pull request texts: no game files or data, no
  generated game code, no keys or tokens, no binary files.
- **Commit addresses (2026-12-30).** Every commit uses a noreply address. The project moved to a fresh
  repository for this; pull requests 1-15 mentioned in the history are not here.
- **License review (2026-12-29).** Every component in the packages has its license text; the list is
  [third_party_licenses/README.md](third_party_licenses/README.md). The missing notices (FidelityFX
  CAS, XeGTAO, Xenia's export tables, SDL_GameControllerDB, and inside the Linux package dxbc-spirv,
  libdisplay-info and tiny-AES-c) were added, and `tools/verify_package.py` refuses a Windows
  package without them. The executable no longer carries a build path. This is an engineering
  review, not legal advice.
- **Packages from a clean folder (2026-12-22).** Windows and Linux (WSL) packages unpacked into an empty
  folder, built the game code from the disc and started; the second start skipped the build.
- **Launcher (2026-12-29).** Setup, code build, settings and Play on Windows. On Linux (WSL, 2026-12-30)
  it opens at the setup screen; its later steps have not been run there.

## Left before the repository goes public or a full release

1. **Final package** (done for v0.1.0-alpha and v0.1.1-alpha on Windows) from a clean checkout of the chosen commit: the official Recomp Hub release, a real
   version number (F1 > About must show it), `verify_package.py` passing, SHA-256 noted.
2. **Owner play test of that package**: new game, the opening cinematic, save, load, a real
   controller with one button remapped, pause, settings; then a full playthrough or testers for it.
3. **A PC that never had the build tools**: the messages for missing Python / Visual Studio parts.
4. **Linux**: a real PC or Steam Deck. The package must come from the Ubuntu 22.04 container
   (`tools/build_linux_release.sh`; GitHub Actions or Docker), or it will not start on older systems.
5. **Owner approval** for each release, made by hand. The in-game updater only sees full
   releases, not prereleases.

## Candidate commands (after selecting a clean source revision)

```powershell
$env:LOLLIPOP_VERSION = 'v0.1.1-alpha'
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
