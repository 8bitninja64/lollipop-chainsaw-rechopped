"""Find the jump-table switches in the decoded XEX image and write them as XenonRecomp TOML.

XenonAnalyse matches fixed instruction sequences (lis, addi, rlwinm, lwzx, mtctr, bctr).
This title's compiler schedules them differently (lis, slwi, addi, lwzx, ...), so the
analyzer finds none. This walks back from every bctr instead and follows the registers:
  absolute  mtctr rT <- lwzx rT, base, index*4
  offsets   mtctr rT <- add rT, base2, off (off <- lbzx/lhzx table, optionally shifted)
The index is bounded by the closest cmplwi crN, rI, N before a bgt/ble crN. Tables whose
targets leave the function (.pdata bounds) are indirect calls, not switches, and are skipped.
Needs capstone (pip install capstone).
Usage: python tools/find_switch_tables.py [xex] [out.toml]
"""
from __future__ import annotations

import argparse
from pathlib import Path
import re
import struct
import sys

import capstone

from xex_image import read_image

ROOT = Path(__file__).resolve().parents[1]
BASE = 0x82000000
BCTR = 0x4E800420
MAX_BACK = 40


def sections(image: bytes):
    pe = struct.unpack_from("<I", image, 0x3C)[0]
    count = struct.unpack_from("<H", image, pe + 6)[0]
    optional = struct.unpack_from("<H", image, pe + 20)[0]
    offset = pe + 24 + optional
    for _ in range(count):
        name = image[offset:offset + 8].rstrip(b"\0").decode("ascii", "replace")
        size, address = struct.unpack_from("<II", image, offset + 8)
        flags = struct.unpack_from("<I", image, offset + 36)[0]
        yield name, address, size, flags
        offset += 40


def functions(image: bytes):
    """(start, end) of every function in .pdata, sorted."""
    out = []
    for name, address, size, _ in sections(image):
        if name != ".pdata":
            continue
        for entry in range(address, address + size - 7, 8):
            start, info = struct.unpack_from(">II", image, entry)
            length = ((info >> 8) & 0x3FFFFF) * 4
            if start and length:
                out.append((start, start + length))
    return sorted(out)


def containing(funcs, address):
    lo, hi = 0, len(funcs)
    while lo < hi:
        mid = (lo + hi) // 2
        if funcs[mid][0] <= address:
            lo = mid + 1
        else:
            hi = mid
    if lo and funcs[lo - 1][0] <= address < funcs[lo - 1][1]:
        return funcs[lo - 1]
    return None


class Disassembler:
    def __init__(self, image: bytes):
        self.image = image
        self.md = capstone.Cs(capstone.CS_ARCH_PPC, capstone.CS_MODE_32 | capstone.CS_MODE_BIG_ENDIAN)

    def word(self, address):
        return struct.unpack_from(">I", self.image, address - BASE)[0]

    def at(self, address):
        code = self.image[address - BASE:address - BASE + 4]
        for insn in self.md.disasm(code, address):
            ops = [o.strip() for o in insn.op_str.split(",")] if insn.op_str else []
            return insn.mnemonic, ops
        return None, []


def imm(text):
    return int(text, 0)


def reg(text):
    m = re.fullmatch(r"r(\d+)", text)
    return int(m.group(1)) if m else None


ENDS = ("b", "blr", "bctr", "bl", "bctrl", "blrl")


def analyse(dis: Disassembler, funcs, bctr: int):
    """Return (index register, default, labels) for the switch ending at bctr, or None."""
    window = []  # (address, mnemonic, operands), nearest first
    for i in range(1, MAX_BACK + 1):
        address = bctr - 4 * i
        mnemonic, ops = dis.at(address)
        if mnemonic is None:
            break
        if mnemonic in ENDS:
            break
        window.append((address, mnemonic, ops))
    if not window:
        return None

    def definition(register, before):
        """Nearest instruction before index `before` in window that writes register."""
        for k in range(before, len(window)):
            address, mnemonic, ops = window[k]
            if not ops or mnemonic.startswith(("st", "cmp", "b", "mt", "dcb", "tw")):
                continue
            if reg(ops[0]) == register:
                return k
        return None

    def constant(register, before):
        """Value of register built by lis/addi (or lis/ori) before window index `before`."""
        k = definition(register, before)
        if k is None:
            return None
        _, mnemonic, ops = window[k]
        if mnemonic == "lis":
            return (imm(ops[1]) & 0xFFFF) << 16
        if mnemonic in ("addi", "ori") and reg(ops[1]) is not None:
            base = constant(reg(ops[1]), k + 1)
            if base is None:
                return None
            value = imm(ops[2])
            return (base + value) & 0xFFFFFFFF if mnemonic == "addi" else base | (value & 0xFFFF)
        return None

    def scaled_index(register, before):
        """(index register, shift) if register = index << shift (slwi/rlwinm), or (register, 0)."""
        k = definition(register, before)
        if k is not None:
            _, mnemonic, ops = window[k]
            if mnemonic in ("slwi", "rotlwi") and len(ops) == 3:
                return reg(ops[1]), imm(ops[2]), k
            if mnemonic == "rlwinm" and len(ops) == 5 and imm(ops[3]) == 0 and imm(ops[4]) == 31 - imm(ops[2]):
                return reg(ops[1]), imm(ops[2]), k
            if mnemonic in ("add",) and len(ops) == 3 and ops[1] == ops[2]:
                return reg(ops[1]), 1, k
        return register, 0, k

    # mtctr rT
    k_mtctr = next((k for k, (_, m, _o) in enumerate(window) if m == "mtctr"), None)
    if k_mtctr is None or k_mtctr > 3:
        return None
    target = reg(window[k_mtctr][2][0])
    k_def = definition(target, k_mtctr + 1)
    if k_def is None:
        return None
    _, mnemonic, ops = window[k_def]
    labels_of = None
    index_reg = None
    inline = False
    count_hint = None
    if mnemonic == "lwzx":
        a, b = reg(ops[1]), reg(ops[2])
        for table_reg, other in ((a, b), (b, a)):
            table = constant(table_reg, k_def + 1)
            if table is None:
                continue
            index, shift, k_scale = scaled_index(other, k_def + 1)
            if shift != 2:
                continue
            index_reg = index

            def labels_of(n, table=table):
                return [dis.word(table + 4 * i) for i in range(n)]
            inline = table == bctr + 4
            break
    elif mnemonic == "add":
        a, b = reg(ops[1]), reg(ops[2])
        for base_reg, other in ((a, b), (b, a)):
            base2 = constant(base_reg, k_def + 1)
            if base2 is None:
                continue
            off_reg, post_shift, k_shift = scaled_index(other, k_def + 1)
            k_load = definition(off_reg, (k_shift + 1) if post_shift else k_def + 1)
            if k_load is None:
                continue
            _, lm, lops = window[k_load]
            if lm not in ("lbzx", "lhzx"):
                continue
            size = 1 if lm == "lbzx" else 2
            la, lb = reg(lops[1]), reg(lops[2])
            for t_reg, i_reg in ((la, lb), (lb, la)):
                table = constant(t_reg, k_load + 1)
                if table is None:
                    continue
                index, shift, _ = scaled_index(i_reg, k_load + 1)
                if (1 << shift) != size:
                    continue
                index_reg = index

                def labels_of(n, table=table, size=size, base2=base2, post_shift=post_shift):
                    out = []
                    for i in range(n):
                        if size == 1:
                            value = dis.image[table - BASE + i]
                        else:
                            value = struct.unpack_from(">H", dis.image, table - BASE + 2 * i)[0]
                        out.append((base2 + (value << post_shift)) & 0xFFFFFFFF)
                    return out
                inline = False
                break
            if labels_of:
                break
    if labels_of is None or index_reg is None:
        return None

    # Bound: bgt/ble crN (target = default) then cmplwi crN, rI, N.
    default = 0
    bound = None
    cr = None
    for address, m, o in window:
        if cr is None and m in ("bgt", "ble", "bgtlr", "blelr"):
            cr = o[0] if o and o[0].startswith("cr") else "cr0"
            if m in ("bgt", "ble") and o:
                default = imm(o[-1])
            continue
        if cr is not None and m == "cmplwi":
            if (len(o) == 3 and o[0] == cr) or (len(o) == 2 and cr == "cr0"):
                compared = reg(o[-2])
                bound = imm(o[-1]) + 1
                break
    func = containing(funcs, bctr)
    if bound is None:
        # No range check: an absolute table placed right after the bctr ends at its first
        # case body (the generator's rule for inline tables).
        if not (mnemonic == "lwzx" and inline):
            return None
        first, count = None, 0
        while count < 4096:
            target = dis.word(bctr + 4 + 4 * count)
            if target & 3 or not (bctr < target < bctr + 0x10000) or (first is not None and bctr + 4 + 4 * count >= first):
                break
            first = target if first is None else min(first, target)
            count += 1
        if not count or bctr + 4 + 4 * count != first:
            return None
        bound, compared = count, index_reg
    if compared != index_reg:
        # The compare must bound the register the table reads with, or a copy of it
        # (mr index, compared) made before the dispatch.
        if not any(m == "mr" and reg(o[0]) == index_reg and reg(o[1]) == compared for _, m, o in window):
            return ("mismatch", compared, index_reg)
    labels = labels_of(bound)
    # Functions without .pdata: cases must stay near the dispatch.
    if func is None:
        func = (bctr - 0x10000, bctr + 0x10000)
    if any(not (func[0] <= label < func[1]) or label & 3 for label in labels):
        return ("outside", index_reg, labels)
    return index_reg, default, labels


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xex", type=Path, nargs="?", default=ROOT / "game/default.xex")
    parser.add_argument("output", type=Path, nargs="?", default=ROOT / "config/lollipop_switch_tables.toml")
    args = parser.parse_args()
    image = read_image(args.xex)
    dis = Disassembler(image)
    funcs = functions(image)
    lines = ["# Generated by tools/find_switch_tables.py"]
    found = skipped = 0
    for name, address, size, flags in sections(image):
        if not flags & 0x20:
            continue
        start = BASE + address
        for offset in range(0, size - 3, 4):
            if struct.unpack_from(">I", image, address + offset)[0] != BCTR:
                continue
            bctr = start + offset
            result = analyse(dis, funcs, bctr)
            if result is None:
                continue
            if result[0] in ("mismatch", "outside"):
                skipped += 1
                print(f"skipped {bctr:08X}: {result[0]} {result[1]}", file=sys.stderr)
                continue
            index, default, labels = result
            lines += ["[[switch]]", f"base = 0x{bctr:X}", f"r = {index}", f"default = 0x{default:X}", "labels = ["]
            lines += [f"    0x{label:X}," for label in labels]
            lines += ["]", ""]
            found += 1
    args.output.write_bytes(("\n".join(lines) + "\n").encode())
    print(f"{found} switch tables written to {args.output} ({skipped} skipped)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
