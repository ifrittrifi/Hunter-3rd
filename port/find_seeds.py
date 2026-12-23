#!/usr/bin/env python3
"""Cari alamat fungsi yang dibentuk dengan pasangan lui + addiu/ori (dipanggil lewat pointer).
pakai: find_seeds.py EBOOT.elf > tools/seeds.txt"""
import struct
import sys

LO, HI = 0x08804000, 0x089609E8      # .text game, sampai awal stub impor

d = open(sys.argv[1], "rb").read()
phoff = struct.unpack_from("<I", d, 28)[0]
off, vaddr = struct.unpack_from("<II", d, phoff + 4)
words = struct.unpack_from("<%dI" % ((HI - LO) // 4), d, off + LO - vaddr)
found = set()
for i, w in enumerate(words):
    if w >> 26 != 0x0F:                          # lui
        continue
    reg, hi = (w >> 16) & 31, w & 0xFFFF
    for x in words[i + 1:i + 9]:
        op, rs, imm = x >> 26, (x >> 21) & 31, x & 0xFFFF
        if rs == reg and op in (0x09, 0x0D):      # addiu, ori
            if op == 0x09 and imm & 0x8000:
                imm -= 0x10000
            a = ((hi << 16) + imm if op == 0x09 else (hi << 16) | imm) & 0xFFFFFFFF
            if LO <= a < HI and not a & 3:
                found.add(a)
for a in sorted(found):
    print("0x%08X" % a)
