"""recomp-hub.toml against the game's own settings file, without a build or game data.

The launcher writes LollipopChainsaw.ini: every key must be one the game saves, and every default
must be what a new file holds, or the launcher would show or write something else than F1 does.
"""
import configparser
import re
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = tomllib.loads((ROOT / "recomp-hub.toml").read_text(encoding="utf-8"))
SOURCE = (ROOT / "runtime/host/settings.cpp").read_text(encoding="utf-8")
ROWS = [row for category in MANIFEST["options"]["categories"] for row in category["rows"]]


def new_settings():
    ini = configparser.ConfigParser(comment_prefixes=(";",), interpolation=None)
    ini.read_string(re.search(r'kDefaultFile = R"\((.*?)\)";', SOURCE, re.S).group(1))
    return {f"{section}/{key}": value for section in ini.sections() for key, value in ini[section].items()}


def saved_keys():
    keys = {f"{a}/{b}" for a, b in re.findall(r'\{"(\w+)", "(\w+)",', SOURCE)}
    return keys | {key for key in new_settings() if key.startswith("controller/")}


class ManifestTests(unittest.TestCase):
    def test_rows_fit_the_launcher(self):
        self.assertLessEqual(len(ROWS), 64)
        for category in MANIFEST["options"]["categories"]:
            self.assertLessEqual(sum(row.get("kind") == "button" for row in category["rows"]), 24)
        ids = [row["id"] for row in ROWS]
        self.assertEqual(len(ids), len(set(ids)))

    def test_defaults_are_those_of_a_new_file(self):
        new = new_settings()
        for row in ROWS:
            with self.subTest(row=row["id"]):
                if "key" in row:
                    self.assertEqual(row["default"], new[row["key"]])
                    continue
                choice = next(c for c in row["choices"] if c["id"] == row["default"])
                for key, value in choice["set"].items():
                    self.assertEqual(value, new[key])

    def test_every_key_is_saved_by_the_game(self):
        keys = saved_keys()
        written = [preset["set"] for preset in MANIFEST["graphics"]["presets"]] + [MANIFEST["safe_mode"]["config"]]
        for row in ROWS:
            written += [{row["key"]: ""}] if "key" in row else [choice["set"] for choice in row["choices"]]
        for values in written:
            for key in values:
                self.assertIn(key, keys)

    def test_theme_matches_the_f1_menu(self):
        look = (ROOT / "runtime/host/menu_look.h").read_text(encoding="utf-8")
        self.assertIn(f"primary {MANIFEST['theme']['primary']} and accent {MANIFEST['theme']['accent']}", look)


if __name__ == "__main__":
    unittest.main()
