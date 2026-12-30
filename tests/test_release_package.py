"""Packaging boundary tests, requiring no game data or native build."""
import importlib.util
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[1] / "tools/verify_package.py"
spec = importlib.util.spec_from_file_location("verify_package", SCRIPT)
package = importlib.util.module_from_spec(spec)
spec.loader.exec_module(package)


class PackageTests(unittest.TestCase):
    def setUp(self):
        scratch = SCRIPT.parents[1] / "build" / "package-tests"
        scratch.mkdir(parents=True, exist_ok=True)
        self.temp = tempfile.TemporaryDirectory(prefix="alpha kit ", dir=scratch)
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        for rel in package.REQUIRED:
            path = self.root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"test fixture, not a binary")

    def run_verify(self, *args):
        return subprocess.run([sys.executable, str(SCRIPT), str(self.root), *args],
                              capture_output=True, text=True)

    def test_manifest_roundtrip_and_tampering(self):
        self.assertEqual(self.run_verify("--write-manifest").returncode, 0)
        self.assertEqual(self.run_verify().returncode, 0)
        (self.root / "LollipopChainsaw.exe").write_bytes(b"changed")
        self.assertNotEqual(self.run_verify().returncode, 0)

    def test_forbidden_files(self):
        for name in ("DEFAULT.XEX", "lollipop_game.dll", "Content.xxx", "Movie.bik",
                     "ppc_recomp.001.cpp", "profile.sav", ".env", "capture.dmp",
                     "menu.ttf", "logo.png", "background.jpg"):
            with self.subTest(name=name):
                path = self.root / name
                path.write_bytes(b"fixture")
                errors, _ = package.audit(self.root)
                self.assertTrue(any("Forbidden file" in x for x in errors))
                path.unlink()
        nested = self.root / "tools/winrt/ppc_recomp.0.obj"
        nested.write_bytes(b"fixture")
        self.assertTrue(any("Forbidden file" in x for x in package.audit(self.root)[0]))

    def test_missing_dependency(self):
        (self.root / "SDL3.dll").unlink()
        self.assertNotEqual(self.run_verify("--write-manifest").returncode, 0)

    def test_launcher_ships_with_its_license(self):
        (self.root / "launcher.exe").write_bytes(b"fixture")
        self.assertNotEqual(self.run_verify("--write-manifest").returncode, 0)
        for name in package.LAUNCHER:
            (self.root / name).write_bytes(b"fixture")
        self.assertEqual(self.run_verify("--write-manifest").returncode, 0)

    def test_added_file_invalidates_manifest(self):
        self.assertEqual(self.run_verify("--write-manifest").returncode, 0)
        (self.root / "unexpected.txt").write_text("extra")
        self.assertNotEqual(self.run_verify().returncode, 0)


if __name__ == "__main__":
    unittest.main()
