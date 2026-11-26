#!/usr/bin/env python3
"""Regenerates the synthetic gfx1030 decoder test vectors (offline only).

Every vector is synthetic: either an encoding built here from canonical
operand fields (one per opcode in the crate's tables) or a hand-written
assembly line from `handwritten_*.s`. The expected text is produced by
disassembling the bytes with LLVM's `llvm-mc` (used strictly as an offline
oracle; the crate never links or runs LLVM). No game data is involved.

Usage: tests/vectors/gen_vectors.py  (from crates/vispot-rdna2)
Writes tests/vectors/gfx1030_w32.txt and gfx1030_w64.txt.
"""
import os, re, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', '..', 'src', 'isa', 'opcodes.rs')
LLVM_MC = os.environ.get('LLVM_MC', 'llvm-mc')


def tables():
    text = open(SRC).read()
    out = {}
    for m in re.finditer(r'table!\((\w+):(.*?)\);', text, re.S):
        out[m.group(1)] = [int(a, 0) for a, _ in re.findall(r'(\d+) => "(\w+)"', m.group(2))]
    vop3 = re.search(r'pub const VOP3: .*?= &\[(.*?)\];', text, re.S).group(1)
    out['VOP3'] = [int(a, 0) for a in re.findall(r'\((0x[0-9a-f]+), "', vop3)]
    vop3p = re.search(r'pub const VOP3P: .*?= &\[(.*?)\];', text, re.S).group(1)
    out['VOP3P'] = [int(a, 0) for a in re.findall(r'\((\d+), "', vop3p)]
    return out


def words(*ws):
    return b''.join(struct.pack('<I', w & 0xffffffff) for w in ws)


def enumerate_encodings(t, wave64):
    enc = []
    for op in t['SOP2']:
        enc.append(words(0x80000000 | op << 23 | 6 << 16 | 4 << 8 | 2))
    for op in t['SOPK']:
        e = 0xb0000000 | op << 23 | 4 << 16 | 0x1234
        enc.append(words(e, 0x5) if op == 21 else words(e))
    for op in t['SOP1']:
        enc.append(words(0xbe800000 | 4 << 16 | op << 8 | 2))
    for op in t['SOPC']:
        enc.append(words(0xbf000000 | op << 16 | 4 << 8 | 2))
    for op in t['SOPP']:
        enc.append(words(0xbf800000 | op << 16 | 3))
    for op in t['SMEM']:
        enc.append(words(0xf4000000 | op << 18 | 8 << 6 | 2, 0xfa000010))
        enc.append(words(0xf4000000 | op << 18 | 8 << 6 | 2 | 1 << 16, 3 << 25 | 0x20))
    for op in t['VOP2']:
        e = op << 25 | 4 << 17 | 2 << 9 | 0x101
        enc.append(words(e, 0x3f800000) if op in (44, 45, 55, 56) else words(e))
    for op in t['VOP1']:
        enc.append(words(0x7e000000 | 4 << 17 | op << 9 | 0x102))
    for op in range(256):
        enc.append(words(0x7c000000 | op << 17 | 4 << 9 | 0x102))
    vop3_ops = list(range(256)) + [0x100 + o for o in t['VOP2']] + [0x180 + o for o in t['VOP1']] + t['VOP3']
    for op in vop3_ops:
        enc.append(words(0xd4000000 | op << 16 | 4, 0x106 << 18 | 0x104 << 9 | 0x102))
    for op in t['VOP3P']:
        enc.append(words(0xcc000000 | op << 16 | 1 << 14 | 4, 3 << 27 | 0x106 << 18 | 0x104 << 9 | 0x102))
    for op in range(3):
        enc.append(words(0xc8000000 | 5 << 18 | op << 16 | 3 << 10 | 2 << 8 | 1))
    for op in t['DS']:
        enc.append(words(0xd8000000 | op << 18 | 8 << 8 | 4, 6 << 24 | 4 << 16 | 2 << 8 | 1))
    for op in t['MUBUF']:
        enc.append(words(0xe0000000 | op << 18 | 1 << 12 | 16, 1 << 24 | 2 << 16 | 4 << 8 | 1))
    for op in t['MTBUF']:
        enc.append(words(0xe8000000 | 22 << 19 | (op & 7) << 16 | 1 << 12 | 16,
                         1 << 24 | (op >> 3) << 21 | 2 << 16 | 4 << 8 | 1))
    for op in t['MIMG']:
        enc.append(words(0xf0000000 | (op & 0x7f) << 18 | 1 << 12 | 0xf << 8 | 1 << 3 | (op >> 7),
                         4 << 21 | 2 << 16 | 4 << 8 | 2))
    for seg in range(3):
        for op in t['FLAT']:
            enc.append(words(0xdc000000 | op << 18 | seg << 14 | 8, 6 << 24 | 0x7d << 16 | 4 << 8 | 2))
            if seg:
                enc.append(words(0xdc000000 | op << 18 | seg << 14 | 1 << 16 | 8, 6 << 24 | 2 << 16 | 4 << 8 | 2))
    return enc


def disasm_one(blob, wave64):
    """Disassembles one instruction; returns oracle text or None if rejected
    or if the oracle does not consume exactly these bytes as one instruction."""
    args = [LLVM_MC, '-triple=amdgcn', '-mcpu=gfx1030', '--disassemble', '-show-encoding']
    if wave64:
        args.append('-mattr=+wavefrontsize64')
    r = subprocess.run(args, input=' '.join('0x%02x' % b for b in blob) + '\n', capture_output=True, text=True)
    outs = [l for l in r.stdout.splitlines() if 'encoding:' in l]
    if r.returncode != 0 or 'warning' in r.stderr or len(outs) != 1:
        return None
    text, encb = outs[0].split(';', 1)
    enc = bytes(int(x, 16) for x in re.search(r'\[(.*)\]', encb).group(1).split(','))
    # -show-encoding re-encodes (unused fields canonicalised), so only the
    # consumed length is compared.
    return ' '.join(text.split()) if len(enc) == len(blob) else None


def disasm_lines(blobs, wave64):
    from concurrent.futures import ThreadPoolExecutor
    with ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
        texts = list(ex.map(lambda b: disasm_one(b, wave64), blobs))
    return list(zip(blobs, texts))


def assemble(path, wave64):
    args = [LLVM_MC, '-triple=amdgcn', '-mcpu=gfx1030', '-show-encoding', path]
    if wave64:
        args.append('-mattr=+wavefrontsize64')
    r = subprocess.run(args, capture_output=True, text=True)
    if r.returncode != 0 or 'error' in r.stderr:
        sys.exit('assembler error in %s:\n%s' % (path, r.stderr))
    blobs = []
    for l in r.stdout.splitlines():
        m = re.search(r'encoding: \[(.*)\]', l)
        if m:
            blobs.append(bytes(int(x, 16) for x in m.group(1).split(',')))
    return blobs


def main():
    t = tables()
    for wave64, name in ((False, 'w32'), (True, 'w64')):
        blobs = assemble(os.path.join(HERE, 'handwritten_%s.s' % name), wave64)
        blobs += enumerate_encodings(t, wave64)
        seen, uniq = set(), []
        for b in blobs:
            if b not in seen:
                seen.add(b)
                uniq.append(b)
        res = disasm_lines(uniq, wave64)
        with open(os.path.join(HERE, 'gfx1030_%s.txt' % name), 'w') as f:
            f.write('# Synthetic gfx1030 vectors (%s). Format: <hex bytes> | <llvm-mc text> or | <invalid>\n' % name)
            f.write('# Generated by gen_vectors.py with LLVM llvm-mc as offline oracle. No game data.\n')
            for blob, text in res:
                f.write('%s | %s\n' % (blob.hex(), text if text is not None else '<invalid>'))
        print(name, len(res), 'vectors,', sum(1 for _, x in res if x is None), 'rejected by oracle')


if __name__ == '__main__':
    main()
