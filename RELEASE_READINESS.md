# Making a release

Releases are made by hand. GitHub Actions only runs when it is started by hand, and only makes artifacts. A tag, a release
or a push happens only when the owner says so.

1. Choose the version and commit everything. Build from a clean clone, so nothing old gets in.
2. Windows, in the clone:

   ```powershell
   $env:LOLLIPOP_VERSION = 'v0.0.0'
   powershell -ExecutionPolicy Bypass -File tools/build.ps1 -SkipRecomp -Target LollipopChainsaw
   powershell -ExecutionPolicy Bypass -File tools/package.ps1 -RecompHub (python -I tools/fetch_recomp_hub.py windows) -Zip
   powershell -ExecutionPolicy Bypass -File tools/test_standalone_windows.ps1 -Package dist/LollipopChainsaw
   ```

3. Linux, in an Ubuntu 22.04 container, or it will not start on older systems:

   ```bash
   podman run --rm -e LOLLIPOP_VERSION=v0.0.0 -v "$PWD:/src" -v "$PWD/build/linux-release:/build" \
     ubuntu:22.04 sh /src/tools/build_linux_release.sh /src /build
   RECOMP_HUB_DIR=$(python3 -I tools/fetch_recomp_hub.py linux) LOLLIPOP_MAX_GLIBC=2.35 \
     sh tools/package_linux.sh build/linux-release
   ```

4. Unpack both packages into empty folders and test them with a new profile: setup in the launcher, play a level, save,
   load, settings. F1 > About must show the version. Never test with a player's own saves.
5. Run `python -m unittest discover -s tests -p "test_*.py"`.
6. Publish the packages with their `.sha256` files, download them again and check them.

The in-game updater offers full releases only, not pre-releases.

`tools/verify_package.py` and `tools/package_linux.sh` refuse packages with game data, generated game code or
missing license texts. The licenses are listed in [third_party_licenses](third_party_licenses/README.md).

## Never tested so far

- A full playthrough from start to end.
- A real Linux PC or Steam Deck.
- Hardware other than one laptop (i7-10750H, RTX 3070 Laptop).
