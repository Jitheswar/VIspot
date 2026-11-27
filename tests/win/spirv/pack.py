# SPDX-License-Identifier: MIT OR Apache-2.0
"""Wrap the three validated test modules as VSPV DXBC containers."""
from pathlib import Path
import struct
import sys


def pack_words(*words):
    return struct.pack(f"<{len(words)}I", *words)


def container(path, resources):
    words = [word for (word,) in struct.iter_unpack("<I", path.read_bytes())]
    sets = {}
    bindings = {}
    offset = 5
    while offset < len(words):
        length, opcode = words[offset] >> 16, words[offset] & 0xffff
        if opcode == 71 and length == 4:  # OpDecorate
            target, decoration, literal = words[offset + 1:offset + 4]
            if decoration == 34:  # DescriptorSet
                sets[target] = offset + 3
            if decoration == 33:  # Binding
                bindings[literal] = (target, offset + 3)
        offset += length

    assert len(sets) == len(bindings) == len(resources)
    relocations = bytearray()
    for slot, (kind, register) in enumerate(resources):
        target, binding_word = bindings[slot]
        set_word = sets[target]
        relocations += pack_words(set_word, binding_word, kind, 2, register, 0x9)
        words[set_word] = words[binding_word] = 0xffffffff

    payload = pack_words(1, len(resources)) + relocations + pack_words(*words)
    return (b"DXBC" + bytes(16) + pack_words(1, 44 + len(payload), 1, 36)
            + b"VSPV" + pack_words(len(payload)) + payload)


output = Path(sys.argv[1])
with (output / "vspv_shaders.h").open("w") as header:
    for name, stem, resources in (
        ("vs", "triangle.vert", ()),
        ("ps", "triangle.frag", ((2, 3),)),
        ("cs", "dispatch.comp", ((2, 3), (3, 7))),
    ):
        data = container(output / f"{stem}.spv", resources)
        print(f"static const unsigned char {name}_bytecode[] = {{", file=header)
        for i in range(0, len(data), 16):
            print("    " + ", ".join(f"0x{byte:02x}" for byte in data[i:i + 16]) + ",",
                  file=header)
        print("};", file=header)
