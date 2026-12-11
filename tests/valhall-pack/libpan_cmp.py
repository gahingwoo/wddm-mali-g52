#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
#
# Compares two libpan_shaders_vN.c files written by panfrost_compile, one
# built with GCC and one with clang-cl. Each kernel's array is a struct
# bifrost_precompiled_kernel_info (a struct pan_shader_info and the local
# size, ending in binary_size) followed by the GPU binary. The struct is
# copied with the compiler's own layout and only read back by the driver
# built with the same compiler, so it may differ; the GPU binaries may not.
#
#   libpan_cmp.py gcc/libpan_shaders_v10.c clang-cl/libpan_shaders_v10.c
import re
import sys


def kernels(path):
    text = open(path, encoding='utf-8').read()
    out = {}
    for m in re.finditer(r'static const uint32_t (\w+)\[(\d+)\] = \{([^}]*)\}', text):
        words = [int(w, 16) for w in re.findall(r'0x[0-9a-fA-F]+', m.group(3))]
        assert len(words) == int(m.group(2)), m.group(1)
        out[m.group(1)] = words


    return out


def split(name, words):
    """The header size h: the last header word is binary_size, and the
    binary fills the rest of the array (rounded up to words)."""
    total = len(words) * 4
    for h in range(16, total, 4):
        size = words[h // 4 - 1]
        if size and size % 4 == 0 and h + size <= total and total - (h + size) < 16:
            return h, words[h // 4:(h + size) // 4]
    raise SystemExit('%s: cannot find the binary' % name)


a, b = kernels(sys.argv[1]), kernels(sys.argv[2])
if sorted(a) != sorted(b):
    raise SystemExit('different kernels: %s / %s' % (sorted(a), sorted(b)))
bad = 0
hdr = set()
for name in sorted(a):
    ha, ba = split(name, a[name])
    hb, bb = split(name, b[name])
    hdr.add((ha, hb))
    if ba != bb:
        bad += 1
        first = next(i for i in range(min(len(ba), len(bb))) if ba[i] != bb[i]) \
            if any(x != y for x, y in zip(ba, bb)) else min(len(ba), len(bb))
        print('%s: GPU binary DIFFERS (%d vs %d bytes, first at byte %d)' %
              (name, len(ba) * 4, len(bb) * 4, first * 4))
print('%d kernels, GPU binaries %s; kernel info header %s bytes' %
      (len(a), 'DIFFER in %d' % bad if bad else 'identical',
       ', '.join('%d (first) / %d (second)' % h for h in sorted(hdr))))
sys.exit(1 if bad else 0)
