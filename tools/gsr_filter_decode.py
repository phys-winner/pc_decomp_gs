"""Decode the original 2D filter bytecode, including its constant preshaders.

No DirectX runtime required. Evaluates instructions against random inputs and
checks all twelve formulas. --repair-data repairs the two truncated oracle
blobs in effect_data.c using the exact bytes from the supplied original EXE.
"""
from pathlib import Path
import argparse
import hashlib
import random
import re
import struct

ROOT = Path(__file__).resolve().parents[1]
# Raw file offsets in the original JP exe, not guest VAs.
OFFSETS = [0x236B90, 0x235DE8, 0x237C48, 0x2379E4,
           0x233AAC, 0x23392C, 0x2337FC, 0x233658,
           0x233380, 0x233230, 0x233124, 0x232FB8]
NAMES = [family + source for family in ('Default/', 'Monochro/', 'Negative/')
         for source in ('Base0', 'Base1', 'Color0', 'Color1')]


def u32(data, offset=0):
    return struct.unpack_from('<I', data, offset)[0]


def bytecode(data, start):
    assert u32(data, start) == 0xFFFF0200
    cursor = start + 4
    code, comments = [], []
    while cursor < len(data):
        token = u32(data, cursor)
        op = token & 0xFFFF
        if token == 0xFFFF:
            return data[start:cursor + 4], code, comments
        count = (token >> 16) & 0x7FFF if op == 0xFFFE else (token >> 24) & 15
        assert count and cursor + 4 * (count + 1) <= len(data)
        payload = data[cursor + 4:cursor + 4 * (count + 1)]
        if op == 0xFFFE:
            comments.append(payload)
        else:
            code.append((op, struct.unpack('<%dI' % count, payload)))
        cursor += 4 * (count + 1)
    raise AssertionError('missing END')


def preshader(payload, diffuse, constants):
    assert payload[:8] == b'PRES\x01\x02XF'
    cursor, blocks = 8, {}
    while cursor < len(payload):
        token = u32(payload, cursor)
        if token & 0xFFFF != 0xFFFE:
            break  # preshader trailer
        size = ((token >> 16) & 0x7FFF) * 4
        blocks[payload[cursor + 4:cursor + 8]] = payload[cursor + 8:cursor + 4 + size]
        cursor += 4 + size
    lit = blocks[b'CLIT']
    literals = list(struct.unpack_from('<%dd' % u32(lit), lit, 4))
    words = struct.unpack('<%dI' % (len(blocks[b'FXLC']) // 4), blocks[b'FXLC'])
    values = {1: literals, 2: list(diffuse), 4: [v for c in constants for v in c], 7: [0.] * 64}
    i = 1
    for _ in range(words[0]):
        token, sources = words[i:i + 2]
        i += 2
        operands = []
        for _ in range(sources + 1):
            arrays, kind, item = words[i:i + 3]
            assert arrays == 0
            operands.append((kind, item))
            i += 3
        op, count = token >> 16, token & 255
        result = []
        for k in range(count):
            a = [values[t][idx + (0 if op >= 0xA000 and j == 0 else k)]
                 for j, (t, idx) in enumerate(operands[:-1])]
            result.append({0x1000: lambda: a[0], 0x1010: lambda: -a[0],
                           0x2040: lambda: a[0] + a[1], 0xA040: lambda: a[0] + a[1],
                           0x2050: lambda: a[0] * a[1], 0xA050: lambda: a[0] * a[1]}[op]())
        kind, index = operands[-1]
        values[kind][index:index + count] = result
    constants[:] = [values[4][i:i + 4] for i in range(0, len(values[4]), 4)]


def execute(shader, diffuse, texture, vertex, blend):
    _, code, comments = shader
    c = [list(blend)] + [[0.] * 4 for _ in range(31)]
    for payload in comments:
        if payload[:4] == b'CTAB':
            ctab = payload[4:]
            for i in range(u32(ctab, 12)):
                info = u32(ctab, 16) + 20 * i
                name = ctab[u32(ctab, info):].split(b'\0', 1)[0]
                if name == b'colorDiffuse0':
                    reg = struct.unpack_from('<H', ctab, info + 6)[0]
                    c[reg] = list(diffuse)
        if payload[:4] == b'PRES':
            preshader(payload, diffuse, c)
    regs = {0: [[0.] * 4 for _ in range(32)], 1: [list(vertex)], 2: c,
            8: [[0.] * 4], 3: [[0.] * 4], 10: [[0.] * 4]}
    def kind(token):
        return ((token >> 28) & 7) | ((token >> 8) & 24)
    def source(token):
        v = regs[kind(token)][token & 2047]
        v = [v[(token >> (16 + 2 * k)) & 3] for k in range(4)]
        modifier = (token >> 24) & 15
        assert modifier in (0, 1)
        return [-x for x in v] if modifier else v
    for op, args in code:
        dst = args[0]
        if op == 31:
            continue
        if op == 81:
            c[dst & 2047] = list(struct.unpack('<4f', struct.pack('<4I', *args[1:])))
            continue
        # All actual filters have no saturate, shift, or alpha premultiplication.
        assert not dst & 0x0F100000
        a = [source(t) for t in args[1:]]
        if op == 66:
            value = texture
        elif op == 1:
            value = a[0]
        elif op == 5:
            value = [x * y for x, y in zip(*a)]
        elif op == 4:
            value = [x * y + z for x, y, z in zip(*a)]
        elif op == 18:
            value = [x * y + (1 - x) * z for x, y, z in zip(*a)]
        else:
            raise AssertionError('unhandled filter instruction %s' % op)
        dest = regs[kind(dst)][dst & 2047]
        for k in range(4):
            if dst & (1 << (16 + k)):
                dest[k] = value[k]
    return regs[8][0]


def audit(path):
    """Record every embedded pixel program using Microsoft's disassembler."""
    import ctypes as C
    dll = C.WinDLL('d3dcompiler_47.dll')
    disassemble = dll.D3DDisassemble
    disassemble.argtypes = [C.c_void_p, C.c_size_t, C.c_uint, C.c_char_p, C.POINTER(C.c_void_p)]
    disassemble.restype = C.c_long
    data = (ROOT / 'app/native/host/effect_data.c').read_text()
    text = ['Embedded pixel shader audit (complete token streams, PRES comments skipped for listing).',
            'Instruction equations: mov d=a; mul d=a*b; mad d=a*b+c; lrp d=a*b+(1-a)*c;',
            'dp3/dp4=dot; texld=sample; _sat=clamp(0,1); _pp=partial precision hint.',
            'Base0 PRES equations and the twelve 2D formulas are in app/native/host/gsr_filters.md.',
            'Material/postprocess programs below are audited but remain unsupported by the quad renderer.']
    count = 0
    for match in re.finditer(r'static const uint8_t fx_blob_(\d+)\[\] = \{(.*?)\};', data, re.S):
        blob = bytes(int(x, 16) for x in re.findall(r'0x([0-9A-Fa-f]{2})', match[2]))
        if u32(blob) >> 16 != 0xFFFF:
            continue
        cursor, stripped = 4, blob[:4]
        while cursor + 4 <= len(blob):
            token = u32(blob, cursor)
            if token == 0xFFFF:
                stripped += blob[cursor:cursor + 4]
                cursor += 4
                break
            comment = token & 0xFFFF == 0xFFFE
            size = 4 * (1 + (((token >> 16) & 0x7FFF) if comment else (token >> 24) & 15))
            # Keep CTAB names. PRES is a separate constant program, not pixel instructions.
            if not comment or blob[cursor + 4:cursor + 8] == b'CTAB':
                stripped += blob[cursor:cursor + size]
            cursor += size
        assert cursor == len(blob), match[1]
        ptr = C.c_void_p()
        hr = disassemble(stripped, len(stripped), 0, None, C.byref(ptr))
        assert hr == 0 and ptr, (match[1], hr)
        vt = C.cast(ptr, C.POINTER(C.POINTER(C.c_void_p))).contents
        address = C.WINFUNCTYPE(C.c_void_p, C.c_void_p)(vt[3])(ptr)
        size = C.WINFUNCTYPE(C.c_size_t, C.c_void_p)(vt[4])(ptr)
        listing = C.string_at(address, size).decode().rstrip('\0')
        C.WINFUNCTYPE(C.c_ulong, C.c_void_p)(vt[2])(ptr)
        text += ['', 'BLOB ' + match[1] + ' SHA256 ' + hashlib.sha256(blob).hexdigest(), listing]
        count += 1
    path.write_text('\n'.join(text))
    print(f'Audited {count} pixel programs: {path}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--repair-data', action='store_true')
    parser.add_argument('--audit', type=Path, help='Windows: write a D3DDisassemble inventory of every pixel blob')
    args = parser.parse_args()
    exe = (ROOT / 'decoded_original/griefsyndrome-jp.exe').read_bytes()
    effect = exe[0x231B30:0x231B30 + 26640]
    assert hashlib.sha256(effect).hexdigest() == '6a84082c677abdb1e29b2316931b2a5a0d4425f7551205fe02e67048b533be0a'
    shaders = [bytecode(exe, p) for p in OFFSETS]
    rng = random.Random(0x469450)
    for mode, shader in enumerate(shaders):
        for _ in range(300):
            d, t, v = [[rng.random() for _ in range(4)] for _ in range(3)]
            b = [rng.uniform(-0.5, 1.5) for _ in range(4)]
            x = [d, t, v, [a * z for a, z in zip(t, v)]][mode % 4]
            expected = list(x)
            if mode >= 8:
                expected[:3] = [x[k] + b[k] * (1 - 2 * x[k]) for k in range(3)]
            elif mode >= 4:
                # The Base0 preshader uses double literals, runtime shaders float DEF.
                weights = (0.298912, 0.586611, 0.114478) if mode == 4 else (0.298911988735199, 0.5866109728813171, 0.11447799950838089)
                l = sum(a * z for a, z in zip(x, weights))
                expected[:3] = [x[k] + b[k] * (l - x[k]) for k in range(3)]
            actual = execute(shader, d, t, v, b)
            assert max(abs(a - z) for a, z in zip(actual, expected)) < 1e-12, (mode, actual, expected)
        print('%2d %-19s file=%08X bytes=%d instructions=%d PASS' %
              (mode + 1, NAMES[mode], OFFSETS[mode], len(shader[0]), len(shader[1])))
    if args.repair_data:
        path = ROOT / 'app/native/host/effect_data.c'
        text = path.read_text()
        for blob, mode in [(1, 0), (10, 4)]:
            data = shaders[mode][0]
            lines = ['static const uint8_t fx_blob_%d[] = {' % blob]
            lines += ['    ' + ','.join('0x%02X' % v for v in data[i:i + 12]) + ',' for i in range(0, len(data), 12)]
            lines += ['};', '/* %s */' % hashlib.sha256(data).hexdigest()]
            text = re.sub(r'static const uint8_t fx_blob_%d\[\] = \{.*?\};\n/\* .*? \*/' % blob,
                          '\n'.join(lines), text, flags=re.S)
            text = re.sub(r'\{fx_blob_%d, \d+u\}' % blob, '{fx_blob_%d, %du}' % (blob, len(data)), text)
        path.write_text(text)
        print('Repaired full Base0 default/monochrome bytecode, including PRES comments.')
    if args.audit:
        audit(args.audit)
    print('PASS: 3600 decoded bytecode/formula comparisons; vector and extrapolated blends; unchanged alpha.')


if __name__ == '__main__':
    main()
