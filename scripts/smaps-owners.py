#!/usr/bin/env python3
"""Aggregate one Linux smaps sample without saving individual mappings."""
import re
import sys
from collections import defaultdict
from pathlib import Path

pid, elapsed, log = sys.argv[1:]
allocation = re.compile(
    r"XMemVirtualAlloc\([^,]+, (0x[0-9a-f]+), [^\n]+? -> ([0-9A-Fa-f]+) \(err=0\)"
)
backing = re.compile(r"xmem: physical backing view ([0-9A-Fa-f]+)")
guest_span = re.compile(r"alloc-trace: map (0x[0-9a-f]+) (0x[0-9a-f]+) (guest_\w+)")
arenas, chunk_views = [], set()
spans, pending = [], []
try:
    with open(log, errors="replace") as stream:
        for line in stream:
            if match := allocation.search(line):
                size, base = (int(value, 16) for value in match.groups())
                arenas.append((base, base + size))
            if match := backing.search(line):
                chunk_views.add(int(match[1], 16))
            if "alloc-trace: map begin " in line:
                pending = []
            elif "alloc-trace: map end " in line:
                spans = pending
            elif match := guest_span.search(line):
                base, size = int(match[1], 16), int(match[2], 16)
                pending.append((base, base + size, match[3]))
except FileNotFoundError:
    pass

header = re.compile(r"^([0-9a-f]+)-([0-9a-f]+) \S+ \S+ (\S+) (\d+)\s*(.*)$")
xmem_sections = set()
with Path(f"/proc/{pid}/maps").open() as stream:
    for line in stream:
        if match := header.match(line):
            first, _, device, inode, path = match.groups()
            if int(first, 16) in chunk_views and inode != "0" and path.startswith("/memfd:"):
                xmem_sections.add((device, inode))

fields = {"Rss:": 0, "Pss:": 1, "Swap:": 2, "SwapPss:": 3}
totals = defaultdict(lambda: [0, 0, 0, 0])
owner = None
with Path(f"/proc/{pid}/smaps").open() as stream:
    for line in stream:
        mapping = header.match(line)
        if mapping:
            first, last, device, inode, path = mapping.groups()
            lo, hi = int(first, 16), int(last, 16)
            if (device, inode) in xmem_sections:
                owner = "xmem_physical_sections"
            elif path.startswith("/memfd:wine-mapping"):
                owner = "wine_shared_sections"
            elif (not path or path.startswith("[anon:")) and any(a <= lo and hi <= b for a, b in arenas):
                owner = "title_xmem_private_arenas"
            elif (not path or path.startswith("[anon:")) and (
                guest := next((owner for a, b, owner in spans if a <= lo and hi <= b), None)
            ):
                owner = guest
            elif path == "[heap]":
                owner = "native_brk_heap_unattributed"
            elif path.startswith("/dev/nvidia"):
                owner = "nvidia_device_mappings"
            elif "/pipelines/" in path or "/shaders/" in path:
                owner = "pipeline_shader_cache_files"
            elif "/wine/" in path or "/drive_c/windows/" in path:
                owner = "wine_images"
            elif "d3d12core.dll" in path or "libnvidia-" in path:
                owner = "vkd3d_driver_images"
            elif path.startswith("[anon:vispot-native-"):
                owner = path.removeprefix("[anon:vispot-native-").removesuffix("]").replace("-", "_")
                owner = "native_mmap_" + owner
            elif not path or path.startswith("[anon:"):
                owner = "anonymous_unattributed"
            else:
                owner = "other"
        elif owner and (key := line.partition(" ")[0]) in fields:
            totals[owner][fields[key]] += int(line.split()[1])

for owner, values in sorted(totals.items()):
    print(elapsed, pid, owner, *values, sep=",")
