"""Decode the authorized local XEX to an ignored, memory-mapped Ghidra input."""
import argparse
import hashlib
import json
import struct
from pathlib import Path
from xex_image import decode_xex

def prepare(source: Path, output: Path):
    raw = source.read_bytes()
    header, image = decode_xex(raw)
    count = struct.unpack_from('>I', header, 20)[0]
    fields = dict(struct.unpack_from('>II', header, 24 + i * 8) for i in range(count))
    pe = struct.unpack_from('<I', image, 0x3c)[0]
    if image[pe:pe + 4] != b'PE\0\0':
        raise ValueError('Decoded image has no PE header')
    machine, sections = struct.unpack_from('<HH', image, pe + 4)
    optional_size = struct.unpack_from('<H', image, pe + 20)[0]
    table = pe + 24 + optional_size
    result = {'source': str(source.resolve()), 'xex_sha256': hashlib.sha256(raw).hexdigest(),
              'image_sha256': hashlib.sha256(image).hexdigest(), 'image_size': len(image),
              'base': '0x82000000', 'entry': hex(fields[0x10100]), 'pe_machine': hex(machine),
              'language': 'PowerPC:BE:64:Xenon', 'sections': []}
    for i in range(sections):
        start = table + 40 * i
        name = image[start:start + 8].split(b'\0')[0].decode('ascii')
        size, rva, raw_size, raw_offset = struct.unpack_from('<IIII', image, start + 8)
        flags = struct.unpack_from('<I', image, start + 36)[0]
        result['sections'].append(dict(name=name, address=hex(0x82000000+rva),
            virtual_size=size, raw_size=raw_size, raw_offset=raw_offset, flags=hex(flags)))
    output.mkdir(parents=True, exist_ok=True)
    (output / 'lollipop_mapped.bin').write_bytes(image)
    (output / 'binary.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result, indent=2))

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--xex', type=Path, default=Path('game/default.xex'))
    parser.add_argument('--output', type=Path, default=Path('build/ghidra'))
    args = parser.parse_args()
    prepare(args.xex, args.output)
