#!/usr/bin/env python3
"""emp.py PLUGIN.elf OUT.EMP [API] — pack a plugin linked with sdk/plugin.ld
and `ld -q` into the loader's EMP1 format:

  header  "EMP1", api, text_size, data_size, bss_size, nreloc, entry, 0
  text    .text (code + rodata), padded to 32 bytes
  data    .data
  relocs  u32 per absolute word: offset in text, or bit 31 set for data

The loader adds the text base (cached view) to words below 0x10000000 and
the data base (uncached view) - 0x10000000 to the rest. PC-relative
relocations are kept only when both ends are in the same segment, since the
loader moves the segments apart."""
import struct, sys

R_MN10300_32 = 1
PCREL = {4, 5, 6}           # PCREL32, PCREL16, PCREL8
R_MN10300_ALIGN = 34        # relaxation marker, no bytes to fix
API = 3                     # the oldest loader API (sdk/em10.h) the plugin runs on, unless given


def sections(elf):
    shoff, = struct.unpack_from('<I', elf, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', elf, 0x2e)
    secs = [struct.unpack_from('<IIIIIIIIII', elf, shoff + i * shentsize) for i in range(shnum)]
    strtab = secs[shstrndx]
    name = lambda off: elf[strtab[4] + off:elf.index(b'\0', strtab[4] + off)].decode()
    return [dict(name=name(s[0]), type=s[1], addr=s[3], off=s[4], size=s[5], link=s[6], info=s[7])
            for s in secs]


def main(src, dst, api=API):
    elf = open(src, 'rb').read()
    assert elf[:4] == b'\x7fELF' and elf[4] == 1 and elf[5] == 1, 'not ELF32 LE'
    secs = sections(elf)
    by = {s['name']: s for s in secs}
    text, data = by['.text'], by['.data']
    bss = by.get('.bss', dict(size=0))
    entry, = struct.unpack_from('<I', elf, 0x18)
    assert text['addr'] == 0 and data['addr'] == 0x10000000, 'link with sdk/plugin.ld'
    allowed = {k for k, s in enumerate(secs) if s['name'] in ('.text', '.data', '.bss')}
    seg = lambda k: 'text' if secs[k]['name'] == '.text' else 'data'

    tbytes = bytearray(elf[text['off']:text['off'] + text['size']])
    tbytes += b'\0' * (-len(tbytes) % 32)
    dbytes = elf[data['off']:data['off'] + data['size']] if data['type'] != 8 else b''
    dbytes += b'\0' * (-len(dbytes) % 4)                  # relocs follow, read as words
    relocs = []
    for s in secs:
        if s['type'] != 4:                                   # SHT_RELA
            continue
        target = secs[s['info']]
        if target['name'] not in ('.text', '.data'):
            continue
        symtab = secs[s['link']]
        for i in range(s['size'] // 12):
            off, info, addend = struct.unpack_from('<IIi', elf, s['off'] + i * 12)
            rtype, symi = info & 0xff, info >> 8
            _, _, _, _, _, shndx = struct.unpack_from('<IIIBBH', elf, symtab['off'] + symi * 16)
            where = seg(s['info'])
            at = off - target['addr']
            if rtype == R_MN10300_32:
                if shndx not in allowed:
                    sys.exit(f'{src}: absolute reloc at {where}+{at:#x} to section {shndx} outside text/data')
                relocs.append(at | (0x80000000 if where == 'data' else 0))
            elif rtype in PCREL:
                if shndx in allowed and seg(shndx) != where:
                    sys.exit(f'{src}: pc-relative reloc at {where}+{at:#x} crosses segments')
            elif rtype and rtype != R_MN10300_ALIGN:
                sys.exit(f'{src}: unsupported relocation type {rtype} at {where}+{at:#x}')
    hdr = struct.pack('<4s7I', b'EMP1', int(api), len(tbytes), len(dbytes), bss['size'], len(relocs), entry, 0)
    out = hdr + bytes(tbytes) + bytes(dbytes) + b''.join(struct.pack('<I', r) for r in relocs)
    open(dst, 'wb').write(out)
    print(f'{dst}: text {len(tbytes)} data {len(dbytes)} bss {bss["size"]} relocs {len(relocs)}')


if __name__ == '__main__':
    main(*sys.argv[1:4])
