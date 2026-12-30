"""Audit an unpacked Windows package and verify its SHA-256 inventory.

No game data is read. Run with --write-manifest only while assembling a kit.
This is a packaging guard, not a copyright, secrets or license clearance.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re

REQUIRED = (
    "LollipopChainsaw.exe", "recomp-hub.toml", "README.md", "COPYING", "INSTALL.md",
    "KNOWN_ISSUES.md", "build-info.json", "gamecontrollerdb.txt", "tools/XenonRecomp.exe",
    "tools/make_module.ps1", "tools/recompile.py", "tools/compile_module.py",
    "tools/xex_image.py", "tools/python.ps1", "tools/prerequisites.ps1", "tools/bundled-tools.txt",
    "tools/zig.zip", "tools/winrt/link.txt", "tools/winrt/dllcrt2.obj",
    "tools/python/python.exe", "tools/python/LICENSE.txt", "licenses/zig.txt",
    "tools/setup_generator.py", "config/lollipop.toml",
    "config/lollipop_switch_tables.toml", "config/lollipop_switch_tables_manual.toml",
    "config/overrides.txt", "runtime/guest/module_abi.h",
    "runtime/guest/module_rt.cpp", "runtime/guest/ppc_config.h",
    "runtime/guest/ppc_context.template.h", "third_party/simde/COPYING",
    "SDL3.dll", "avcodec-tenchu-62.dll", "avformat-tenchu-62.dll",
    "avutil-tenchu-60.dll", "libwinpthread-1.dll", "msvcp140.dll",
    "vcruntime140.dll", "vcruntime140_1.dll", "licenses/imgui/LICENSE.txt",
    "licenses/ffmpeg/PROVENANCE.json", "licenses/ffmpeg/COPYING.LGPLv2.1",
    "licenses/xenonrecomp/LICENSE.md", "licenses/simde/COPYING",
    "licenses/xenonrecomp/tiny-AES-c-UNLICENSE.txt", "licenses/sdl3/LICENSE.txt",
    "licenses/README.md", "licenses/GPL-2.0.txt", "licenses/LGPL-2.1.txt", "licenses/FidelityFX-CAS.txt",
    "licenses/XeGTAO.txt", "licenses/Xenia.txt", "licenses/SDL_GameControllerDB.txt",
)
# With the launcher (Recomp Hub, GPL-3.0-or-later) go its license and notices.
LAUNCHER = ("launcher.exe", "LICENSE-launcher.txt", "THIRD_PARTY_NOTICES.txt")
FORBIDDEN_EXT = {".iso", ".xex", ".xbe", ".xxx", ".upk", ".tfc", ".bik",
                 ".sav", ".obj", ".pdb", ".dmp", ".log", ".bmp", ".pem", ".key", ".pfx"}
# The one object file allowed: MinGW-w64's DLL startup code (tools/bundle_windows_tools.py).
ALLOWED = {"tools/winrt/dllcrt2.obj"}
FORBIDDEN_NAME = re.compile(
    r"^(lollipop_game\..*|ppc_recomp.*|ppc_func_mapping\.cpp|ppc_module\.cpp|"
    r"LollipopChainsaw\.ini|Coalesced.*\.bin|GlobalShaderCache.*\.bin|Xbox360TOC.*|\.env.*|"
    r"menu\.ttf|logo\.png|background\.jpg)$", re.I)


def audit(root):
    errors, inventory = [], {}
    for path in sorted(root.rglob("*")):
        rel = path.relative_to(root).as_posix()
        if path.is_symlink() or getattr(path, "is_junction", lambda: False)():
            errors.append(f"Link is not allowed: {rel}")
            continue
        if not path.is_file() or rel == "package-manifest.json":
            continue
        if rel not in ALLOWED and path.suffix.lower() in FORBIDDEN_EXT or FORBIDDEN_NAME.match(path.name):
            errors.append(f"Forbidden file: {rel}")
        inventory[rel] = {"bytes": path.stat().st_size,
                          "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
    for rel in REQUIRED:
        if rel not in inventory or not inventory[rel]["bytes"]:
            errors.append(f"Missing or empty required file: {rel}")
    if any(rel in inventory for rel in LAUNCHER):
        for rel in LAUNCHER:
            if rel not in inventory or not inventory[rel]["bytes"]:
                errors.append(f"The launcher is incomplete: {rel}")
    return errors, inventory


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--write-manifest", action="store_true")
    args = parser.parse_args()
    errors, inventory = audit(args.directory)
    manifest = args.directory / "package-manifest.json"
    if args.write_manifest and not errors:
        manifest.write_text(json.dumps({"schema": 1, "files": inventory}, indent=2) + "\n", encoding="utf-8")
    elif not args.write_manifest:
        if not manifest.is_file():
            errors.append("Missing package-manifest.json")
        else:
            expected = json.loads(manifest.read_text(encoding="utf-8"))["files"]
            if inventory != expected:
                errors.append("Package contents differ from SHA-256 manifest")
    for error in errors:
        print(error)
    print(f"{'FAIL' if errors else 'PASS'}: {len(inventory)} files inspected")
    return bool(errors)


if __name__ == "__main__":
    raise SystemExit(main())
