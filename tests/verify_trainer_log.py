"""Verify resource changes from a real trainer combat test; never simulates the game.

Usage: python tests/verify_trainer_log.py build/astra-audit/trainer01/trace.log
See DEBUGGING.md for the required control commands and visual checks.
"""
import re
import sys
from pathlib import Path

text = Path(sys.argv[1]).read_text(errors="replace")
states = [tuple(map(int, row)) for row in re.findall(
    r"\[trainer\] status ready=(\d+) health=(\d+)/(\d+) special=(\d+)/(\d+) switches=(\d+),(\d+)", text)]
applied = [tuple(map(int, row)) for row in re.findall(
    r"\[trainer\] applied=(\d+) pawn=[0-9A-F]+ health=(\d+)/(\d+) special=(\d+)/(\d+)", text)]
checks = {
    "cheats initially off": bool(states) and states[0][-2:] == (0, 0),
    "damage while refill off": any(r and 0 < hp < cap and not h for r, hp, cap, sp, mx, h, s in states),
    "one-shot heal applied": any(a & 1 and hp == cap > 0 for a, hp, cap, sp, mx in applied),
    "health maintained": any(r and h and hp == cap > 0 for r, hp, cap, sp, mx, h, s in states),
    "one-shot special applied": any(a & 2 and sp == mx > 0 for a, hp, cap, sp, mx in applied),
    "special consumed after refill": False,
    "special maintained": any(r and s and sp == mx > 0 for r, hp, cap, sp, mx, h, s in states),
}
filled = False
for ready, hp, cap, sp, mx, h, s in states:
    if ready and sp == mx > 0:
        filled = True
    if ready and filled and sp == 0 and not s:
        checks["special consumed after refill"] = True
for label, passed in checks.items():
    print(f"{'PASS' if passed else 'FAIL'}: {label}")
sys.exit(0 if all(checks.values()) else 1)
