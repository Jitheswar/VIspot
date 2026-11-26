"""Print NUL-terminated strings (ASCII and UTF-16LE) at VAs in a PE image (read-only).
Usage: python3 -I scripts/rdstr.py FILE VA [VA...]"""
import struct, sys
f = open(sys.argv[1], 'rb'); d = f.read(4096)
lf = struct.unpack_from('<I', d, 0x3c)[0]
ns = struct.unpack_from('<H', d, lf + 6)[0]; oh = struct.unpack_from('<H', d, lf + 20)[0]
base = struct.unpack_from('<Q', d, lf + 24 + 24)[0]
secs = [struct.unpack_from('<8sIIII', d, lf + 24 + oh + 40 * i)[1:] for i in range(ns)]
def rd(va, n=256):
    rva = va - base
    for vs, sva, rs, ro in secs:
        if sva <= rva < sva + vs:
            f.seek(ro + rva - sva); return f.read(n)
    return b''
for a in sys.argv[2:]:
    b = rd(int(a, 16))
    s8 = b.split(b'\0')[0]
    s16 = b.decode('utf-16le', 'replace').split('\0')[0] if len(b) > 1 and b[1] == 0 else ''
    print(a, repr(s8.decode('latin1')), ('u16=' + repr(s16)) if s16 else '')
