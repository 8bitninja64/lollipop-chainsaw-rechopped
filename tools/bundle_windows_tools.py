"""Bundle pinned, verified first-start tools. Run only when making a release."""
from pathlib import Path
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import urllib.request
import zipfile

TOOLS = {
    "python": ("https://www.python.org/ftp/python/3.14.10/python-3.14.10-embed-amd64.zip",
               "90905e64a840557d8c1bc4f5b74db3d7ee85e3ffb217611cac1c7813acea4159"),
    "zig": ("https://ziglang.org/download/0.17.1/zig-x86_64-windows-0.17.1.zip",
            "b03f477a1943673e02aca0f570e8030dffd536ce1f45cbc4d3326ec31159562e"),
}


TOP = "zig-x86_64-windows-0.17.1/"
# Uses what the game module uses of the C and C++ libraries, so that Zig builds them all.
PROBE = """
#include <cmath>
#include <csetjmp>
#include <cstdlib>
#include <cstring>
struct S { S(); ~S(); int v; };
S::S() : v(rand()) {}
S::~S() {}
extern "C" __declspec(dllexport) float probe(float a, char* d, const char* s, size_t n) {
    static S x;
    jmp_buf j;
    if (setjmp(j)) return 1;
    if (a < -9) longjmp(j, 1);
    if (a < -99) abort();
    memcpy(d, s, n);
    memset(d, x.v, n / 2);
    return log2f(a) + exp2f(a) + sqrt(a);
}
"""


def build_runtime(cache: Path) -> Path:
    """The runtime libraries Zig links into a Windows DLL (MinGW-w64, libc++abi, libunwind, import
    libraries). Zig builds them from its own sources on first use, which takes a player's PC minutes;
    here once per release. link.txt lists them in Zig's own order."""
    result = cache / ("winrt-" + TOOLS["zig"][1][:12])
    if (result / "link.txt").exists():
        return result
    work = cache / "winrt-work"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    print("Building the Windows runtime libraries (a few minutes, once)", flush=True)
    with zipfile.ZipFile(cache / "zig.zip") as package:
        package.extractall(work)
    (work / "probe.cpp").write_text(PROBE, encoding="utf-8", newline="\n")
    environment = dict(os.environ, ZIG_VERBOSE_LINK="1", ZIG_GLOBAL_CACHE_DIR=str((work / "c").resolve()),
                       ZIG_LOCAL_CACHE_DIR=str((work / "c").resolve()))
    run = subprocess.run([str((work / TOP / "zig.exe").resolve()), "c++", "-target", "x86_64-windows-gnu", "-O2", "-g0",
                          "-shared", "-s", "-static-libstdc++", "-static-libgcc", "-o", "probe.dll", "probe.cpp"],
                         cwd=work, env=environment, capture_output=True, text=True, encoding="utf-8")
    lines = [line for line in run.stderr.splitlines() if line.startswith("lld-link ")]
    if run.returncode or not lines:
        raise RuntimeError("Zig could not build the runtime libraries:\n" + run.stderr[-3000:])
    partial = cache / "winrt-partial"
    shutil.rmtree(partial, ignore_errors=True)
    partial.mkdir()
    names = []
    # Zig prints cache files relative to the work folder: c\o\<hash>\<name>.
    for path in re.findall(r"(?<!\S)(c\\o\\[0-9a-f]+\\\S+\.(?:lib|obj))(?!\S)", lines[-1]):
        name = path.split("\\")[-1]
        if name == "probe.obj":
            continue
        shutil.copyfile(work / path, partial / name)
        names.append(name)
    if "dllcrt2.obj" not in names or "unwind.lib" not in names or "kernel32.lib" not in names:
        raise RuntimeError("Unexpected link command from Zig: " + lines[-1][:2000])
    (partial / "link.txt").write_text("\n".join(names) + "\n", encoding="utf-8", newline="\n")
    shutil.rmtree(result, ignore_errors=True)
    partial.replace(result)
    shutil.rmtree(work, ignore_errors=True)
    return result


def bundle(destination: Path, cache: Path):
    cache.mkdir(parents=True, exist_ok=True)
    destination.mkdir(parents=True, exist_ok=True)
    for name, (url, expected) in TOOLS.items():
        archive = cache / (name + ".zip")
        if not archive.exists() or hashlib.sha256(archive.read_bytes()).hexdigest() != expected:
            temporary = archive.with_suffix(".download")
            print(f"Downloading {url}", flush=True)
            urllib.request.urlretrieve(url, temporary)
            if hashlib.sha256(temporary.read_bytes()).hexdigest() != expected:
                temporary.unlink()
                raise RuntimeError(f"{name} download failed SHA-256 verification")
            temporary.replace(archive)
        if name == "python":
            with zipfile.ZipFile(archive) as package:
                package.extractall(destination / "python")
        else:
            # Keep the compiler compressed until a module build needs it.
            shutil.copyfile(archive, destination / "zig.zip")
    shutil.copytree(build_runtime(cache), destination / "winrt", dirs_exist_ok=True)
    (destination / "bundled-tools.txt").write_text(
        "\n".join(f"{name}: {url}\nSHA-256: {sha}" for name, (url, sha) in TOOLS.items()) + "\n",
        encoding="utf-8", newline="\n")


def copy_licenses(destination: Path, cache: Path):
    """Zig's own license and those of the runtime libraries it links into the compiled game code."""
    with zipfile.ZipFile(cache / "zig.zip") as package:
        parts = [("Zig 0.17.1 (tools/zig.zip, the unmodified official release; tools/winrt is built from it)", "LICENSE"),
                 ("MinGW-w64 headers and libraries", "lib/libc/mingw/COPYING"),
                 ("LLVM libc++", "lib/libcxx/LICENSE.TXT"),
                 ("LLVM libc++abi", "lib/libcxxabi/LICENSE.TXT"),
                 ("LLVM libunwind", "lib/libunwind/LICENSE.TXT")]
        text = "".join(f"{'=' * 78}\n{name}\n{'=' * 78}\n{package.read(TOP + path).decode('utf-8')}\n"
                       for name, path in parts)
    destination.mkdir(parents=True, exist_ok=True)
    (destination / "zig.txt").write_text(text.replace("\r\n", "\n"), encoding="utf-8", newline="\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--cache", type=Path, default=Path("build/standalone-tools"))
    parser.add_argument("--licenses", action="store_true", help="write the compiler's license texts there instead")
    args = parser.parse_args()
    (copy_licenses if args.licenses else bundle)(args.destination, args.cache)
