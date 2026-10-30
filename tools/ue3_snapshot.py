"""Read Lollipop UE3 control-file dumps; emit reflected transition state as JSON.

Usage: python tools/ue3_snapshot.py build/astra-audit > build/astra-audit/state.json
Requires data.bin (82EC0000), heap1.bin (10000000), heap4.bin (40000000).
Snapshots are sequential, not atomic. Keep all dumps and output local (game data).
"""
import argparse
import json
import struct
from pathlib import Path


class Snapshot:
    def __init__(self, directory):
        self.regions = [(base, (directory / filename).read_bytes()) for base, filename in
                        [(0x82EC0000, 'data.bin'), (0x10000000, 'heap1.bin'), (0x40000000, 'heap4.bin')]]
        self.names = self.word(0x83367208)
        self.name_count = self.word(0x8336720C)
        count = self.word(0x8336724C)
        if not 0 < self.name_count < 1000000 or not 0 < count < 1000000:
            raise ValueError('Invalid name/object tables: wrong or incomplete snapshot')
        table = self.word(0x83367248)
        self.objects = [self.word(table + i * 4) for i in range(count)]
        self.objects = [o for o in self.objects if o]
        self.properties = {}
        for o in self.objects:
            kind = self.kind(o)
            if kind.endswith('Property'):
                self.properties.setdefault(self.word(o + 0x28), []).append(o)

    def read(self, address, size):
        for base, data in self.regions:
            offset = address - base
            if 0 <= offset and offset + size <= len(data):
                return data[offset:offset + size]
        raise ValueError(f'Address {address:08X}+{size:X} outside captured regions')

    def word(self, address):
        return struct.unpack('>I', self.read(address, 4))[0]

    def name(self, index, number=0):
        if index >= self.name_count:
            return f'?name{index}'
        entry = self.word(self.names + index * 4)
        text = self.read(entry + 8, 64).split(b'\0')[0].decode('latin1') if entry else '?'
        return text + (f'_{number - 1}' if number else '')

    def object_name(self, obj):
        return self.name(self.word(obj + 0x2C), self.word(obj + 0x30)) if obj else 'None'

    def path(self, obj):
        parts, visited = [], set()
        while obj and obj not in visited and len(parts) < 32:
            visited.add(obj)
            parts.append(self.object_name(obj))
            obj = self.word(obj + 0x28)
        return '.'.join(reversed(parts))

    def kind(self, obj):
        return self.object_name(self.word(obj + 0x34))

    def string(self, address):
        data, count = self.word(address), self.word(address + 4)
        if not data or not count:
            return ''
        if count > 16384:
            raise ValueError('Invalid FString length')
        return self.read(data, count * 2).decode('utf-16-be', errors='replace').rstrip('\0')

    def outputs(self, address):
        data, count = self.word(address), self.word(address + 4)
        if count > 1024:
            raise ValueError('Invalid output link count')
        result = []
        for i in range(count):
            link = data + i * 0x30
            targets, size = self.word(link), self.word(link + 4)
            if size > 4096:
                raise ValueError('Invalid target count')
            result.append({'index': i, 'description': self.string(link + 0xC),
                           'targets': [{'object': self.path(self.word(targets + j * 8)),
                                        'input': self.word(targets + j * 8 + 4)} for j in range(size)]})
        return result

    def fields(self, obj, cls=None, depth=0, names=None):
        result, seen = {}, set()
        if cls is None:
            cls = self.word(obj + 0x34)
        while cls and cls not in seen:
            seen.add(cls)
            for prop in self.properties.get(cls, []):
                key, kind = self.object_name(prop), self.kind(prop)
                if names is not None and key not in names:
                    continue
                offset = self.word(prop + 0x54)
                address = obj + offset
                if kind == 'BoolProperty':
                    value = bool(self.word(address) & self.word(prop + 0x74))
                elif kind == 'FloatProperty':
                    value = struct.unpack('>f', self.read(address, 4))[0]
                elif kind == 'IntProperty':
                    value = struct.unpack('>i', self.read(address, 4))[0]
                elif kind == 'ByteProperty':
                    value = self.read(address, 1)[0]
                elif kind == 'NameProperty':
                    value = self.name(self.word(address), self.word(address + 4))
                elif kind in ('ObjectProperty', 'ComponentProperty', 'ClassProperty'):
                    value = self.path(self.word(address))
                elif kind == 'StrProperty':
                    value = self.string(address)
                elif kind == 'StructProperty' and depth < 4:
                    value = self.fields(address, self.word(prop + 0x74), depth + 1)
                elif kind == 'ArrayProperty':
                    value = self.outputs(address) if key == 'OutputLinks' else {
                        'data': f'{self.word(address):08X}', 'count': self.word(address + 4)}
                    inner = self.word(prop + 0x74)
                    if inner and self.kind(inner) in ('NameProperty', 'ObjectProperty'):
                        data, count = self.word(address), self.word(address + 4)
                        if count > 1000000:
                            raise ValueError('Invalid array count')
                        value = [self.name(self.word(data + i * 8), self.word(data + i * 8 + 4))
                                 if self.kind(inner) == 'NameProperty' else self.path(self.word(data + i * 4))
                                 for i in range(count)]
                    if inner and self.kind(inner) == 'StructProperty' and key in ('EventLinks', 'VariableLinks'):
                        data, count = self.word(address), self.word(address + 4)
                        if count > 4096:
                            raise ValueError('Invalid sequence link count')
                        stride, structure = self.word(inner + 0x44), self.word(inner + 0x74)
                        value = [self.fields(data + i * stride, structure, depth + 1) for i in range(count)]
                    if key == 'Levels' and self.object_name(cls) == 'SeqAct_MultiLevelStreaming':
                        data, count = self.word(address), self.word(address + 4)
                        if count > 4096:
                            raise ValueError('Invalid streaming level count')
                        value = [{'level': self.path(self.word(data + i * 12)),
                                  'name': self.name(self.word(data + i * 12 + 4),
                                                    self.word(data + i * 12 + 8))} for i in range(count)]
                else:
                    continue
                result.setdefault(key, {'offset': f'{offset:X}', 'value': value})
            cls = self.word(cls + 0x40)  # UStruct::SuperField, verified against reflected classes
        return result

    def report(self):
        for obj in self.objects:
            kind, path = self.kind(obj), self.path(obj)
            if 'Default__' in path:
                continue
            if kind.startswith(('SeqAct_', 'ASH_SeqAct_', 'GHM_SeqAct_', 'SeqEvent_', 'ASH_SeqEvent_',
                                'GHM_SeqEvent_', 'LevelStreaming')) or kind in (
                'Sequence', 'ASH_CameraModeOverShoulder', 'ASH_ActorFollowCamera', 'ASH_SplineCameraActor', 'InterpData',
                'ASH_CameraManager', 'ASH_JulietPawn', 'ASH_PlayerController_Test', 'SkeletalMeshComponent'):
                yield {'address': f'{obj:08X}', 'class': kind, 'path': path, 'fields': self.fields(obj)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    args = parser.parse_args()
    print(json.dumps(list(Snapshot(args.directory).report()), indent=2))


if __name__ == '__main__':
    main()
