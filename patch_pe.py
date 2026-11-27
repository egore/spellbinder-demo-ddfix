#!/usr/bin/env python3
"""Append the ddfix blob to game.dll as a new RWX section and hook the entry point.

usage: patch_pe.py <in game.dll> <ddfix.bin> <out game.dll> <vsize> <entry_va>
"""
import struct
import sys

src, blob_path, dst, vsize, entry_va = sys.argv[1:6]
vsize = int(vsize, 0)
entry_va = int(entry_va, 0)
d = bytearray(open(src, "rb").read())
blob = open(blob_path, "rb").read()

IMAGE_BASE = 0x400000
pe = struct.unpack_from("<I", d, 0x3C)[0]
assert d[pe:pe + 4] == b"PE\0\0"
nsec, = struct.unpack_from("<H", d, pe + 6)
optsz, = struct.unpack_from("<H", d, pe + 20)
opt = pe + 24
file_align, = struct.unpack_from("<I", d, opt + 36)
sect_align, = struct.unpack_from("<I", d, opt + 32)
size_of_image, = struct.unpack_from("<I", d, opt + 56)
size_of_headers, = struct.unpack_from("<I", d, opt + 60)
old_entry, = struct.unpack_from("<I", d, opt + 16)

assert old_entry + IMAGE_BASE == 0x536380, hex(old_entry)
assert nsec == 4, "already patched?"

sec_table = opt + optsz
new_hdr = sec_table + nsec * 40
assert new_hdr + 40 <= size_of_headers

def align(v, a):
    return (v + a - 1) // a * a

new_rva = align(size_of_image, sect_align)
assert new_rva + IMAGE_BASE == 0x87C000, hex(new_rva)
raw_off = align(len(d), file_align)
d += b"\0" * (raw_off - len(d))
d += blob
d += b"\0" * (align(len(d), file_align) - len(d))
raw_size = align(len(blob), file_align)
vsz = align(vsize, sect_align)

struct.pack_into("<8sIIIIIIHHI", d, new_hdr, b".ddfix", vsize, new_rva, raw_size, raw_off,
                 0, 0, 0, 0, 0xE0000060)

struct.pack_into("<H", d, pe + 6, nsec + 1)
struct.pack_into("<I", d, opt + 56, new_rva + vsz)          # SizeOfImage
struct.pack_into("<I", d, opt + 16, entry_va - IMAGE_BASE)  # AddressOfEntryPoint

# make .rdata writable so the IAT can be patched without VirtualProtect
for i in range(nsec):
    o = sec_table + i * 40
    if d[o:o + 6] == b".rdata":
        ch, = struct.unpack_from("<I", d, o + 36)
        struct.pack_into("<I", d, o + 36, ch | 0x80000000)

open(dst, "wb").write(d)
print("patched %s: new section at 0x%x (vsize 0x%x, raw 0x%x), entry 0x%x" %
      (dst, new_rva + IMAGE_BASE, vsize, raw_size, entry_va))
