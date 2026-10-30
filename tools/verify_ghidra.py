"""Reject incorrect/misaligned Ghidra output for known native query and VMX sites."""
import argparse
import re
from pathlib import Path

def verify(path: Path):
    text = path.read_text(encoding='utf-8')
    instructions = dict(re.findall(r'^([0-9a-f]{8}) (.+)$', text, re.MULTILINE))
    expected = {
        '829ef300': 'lwz r9,0x14(r11)',
        '829ef308': 'lwz r10,0x10(r11)',
        '829ef378': 'cmpwi cr6,r10,-0x113',
        '829ef380': 'cmpwi cr6,r9,-0x113',
    }
    for register in range(64, 128):
        address = 0x82BD64D8 + (register - 64) * 8
        expected[f'{address:08x}'] = f'stvx128 vr{register},r11,r12'
    failures = [(address, asm, instructions.get(address)) for address, asm in expected.items()
                if instructions.get(address) != asm]
    if failures:
        raise ValueError(f'Original-binary instruction checks failed: {failures}')
    print(f'PASS: {len(expected)} aligned query/VMX128 instruction checks')

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('export', type=Path)
    verify(parser.parse_args().export)
