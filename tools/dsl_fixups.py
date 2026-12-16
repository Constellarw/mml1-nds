#!/usr/bin/env python3
"""Addend fixups for DSL overlays.

The libnds DSL loader writes the plain symbol value S for an R_ARM_ABS32 relocation against a symbol of the main
binary and drops the addend A stored in place, so a literal such as `table + 0x3C` in an overlay ends up as `table`.
This tool lists those relocations from an overlay ELF and writes a sidecar file the port applies after dlopen():

  "MFX1", u32 anchor (st_value of mml1_ovl_desc in the overlay), u32 count, count x (u32 offset, s32 addend)

usage: dsl_fixups.py <overlay.elf> <out.fix>    (or --scan <elf>... to print counts)
"""
import struct, sys

R_ARM_ABS32 = 2
R_ARM_TARGET1 = 38


def parse(path):
    d = open(path, 'rb').read()
    if d[:4] != b'\x7fELF':
        raise SystemExit(path + ': not an ELF')
    shoff, = struct.unpack_from('<I', d, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', d, 0x2e)
    secs = []
    for i in range(shnum):
        secs.append(struct.unpack_from('<10I', d, shoff + i * shentsize))
    def sstr(tab, off):
        o = secs[tab][4] + off
        return d[o:d.index(b'\0', o)].decode()
    names = [sstr(shstrndx, s[0]) for s in secs]
    symtab = next(i for i, s in enumerate(secs) if s[1] == 2)
    strtab = secs[symtab][6]
    syms = []
    so, ss = secs[symtab][4], secs[symtab][5]
    for k in range(ss // 16):
        nm, val, size, info, other, shndx = struct.unpack_from('<IIIBBH', d, so + 16 * k)
        syms.append((sstr(strtab, nm), val, shndx))
    return d, secs, names, syms


def fixups(path):
    d, secs, names, syms = parse(path)
    out = []
    anchor = None
    for nm, val, shndx in syms:
        if nm == 'mml1_ovl_desc':
            anchor = val
    for i, s in enumerate(secs):
        if s[1] != 9:  # SHT_REL
            continue
        target = secs[s[7]]
        for k in range(s[5] // 8):
            off, info = struct.unpack_from('<II', d, s[4] + 8 * k)
            typ, si = info & 0xff, info >> 8
            if typ not in (R_ARM_ABS32, R_ARM_TARGET1):
                continue
            nm, val, shndx = syms[si]
            if shndx != 0:
                continue  # defined in the overlay: the loader adds the load address to the stored value
            a, = struct.unpack_from('<i', d, target[4] + off)
            if a != 0:
                out.append((target[3] + off, a, nm))
    return anchor, out


def main(argv):
    if argv and argv[0] == '--scan':
        tot = 0
        for p in argv[1:]:
            anchor, fx = fixups(p)
            tot += len(fx)
            print(p, len(fx), ' '.join(sorted(set(f[2] for f in fx)))[:150])
        print('total', tot)
        return
    anchor, fx = fixups(argv[0])
    if anchor is None:
        raise SystemExit(argv[0] + ': no mml1_ovl_desc')
    with open(argv[1], 'wb') as f:
        f.write(b'MFX1' + struct.pack('<II', anchor, len(fx)))
        for off, a, _ in fx:
            f.write(struct.pack('<Ii', off, a))


if __name__ == '__main__':
    main(sys.argv[1:])
