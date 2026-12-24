#!/usr/bin/env python3
"""emp.py PLUGIN.elf plugin.toml OUT.EMP   pack a plugin
emp.py --info FILE.EMP [LOGO.png]        show what one says about itself

Packs a plugin linked with sdk/plugin.ld and `ld -q` into the loader's EMP1
format:

  header  "EMP1", api, text_size, data_size, bss_size, nreloc, entry, info_size
  text    struct em_info (sdk/em10.h), then code + rodata, padded to 32 bytes
  data    .data
  relocs  u32 per absolute word: offset in text, or bit 31 set for data

The loader adds the text base (cached view) to words below 0x10000000 and
the data base (uncached view) - 0x10000000 to the rest. PC-relative
relocations are kept only when both ends are in the same segment, since the
loader moves the segments apart.

plugin.toml:

  id = "FILMSIM"              up to 8 of A-Z 0-9 _; also the SETTINGS.TXT key
  name = "Film looks"         up to 16 characters
  version = "1.0"             up to 11
  author = "cmdada"           up to 23
  description = "..."         up to 159; the page shows about 100
  firmware = ["E-M10 1.4"]    up to 4
  api = 3                     the oldest loader API it runs on
  logo = "logo.png"           square; .svg needs resvg. Fill the whole square,
                              the page rounds the corners
  uses = ["color-key"]        optional: color-key, chroma-curves, focus
  enabled = false             optional: not loaded until switched on

Needs Pillow for the logo."""
import io, re, struct, subprocess, sys, tomllib, zlib
from pathlib import Path

R_MN10300_32 = 1
PCREL = {4, 5, 6}           # PCREL32, PCREL16, PCREL8
R_MN10300_ALIGN = 34        # relaxation marker, no bytes to fix
API = 8                     # of sdk/em10.h

INFO_SIZE = 3552
INFO = struct.Struct('<IHH12s20s12s24s16s16s16s16s160sI16I1060s1800s324x')
assert INFO.size == INFO_SIZE
CARD, PANEL = 46, 60
USES = {'color-key': 1, 'chroma-curves': 2, 'focus': 4}
KEYS = {'id', 'name', 'version', 'author', 'description', 'firmware', 'api', 'logo', 'uses', 'enabled'}


def sections(elf):
    shoff, = struct.unpack_from('<I', elf, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', elf, 0x2e)
    secs = [struct.unpack_from('<IIIIIIIIII', elf, shoff + i * shentsize) for i in range(shnum)]
    strtab = secs[shstrndx]
    name = lambda off: elf[strtab[4] + off:elf.index(b'\0', strtab[4] + off)].decode()
    return [dict(name=name(s[0]), type=s[1], addr=s[3], off=s[4], size=s[5], link=s[6], info=s[7])
            for s in secs]


def logo(path):
    """the 15 colors and the two 4-bit pictures"""
    from PIL import Image
    if path.suffix.lower() == '.svg':
        png = subprocess.run(['resvg', '-w', '480', '-h', '480', str(path), '-c'],
                             check=True, capture_output=True).stdout
        im = Image.open(io.BytesIO(png))
    else:
        im = Image.open(path)
    im = im.convert('RGBA')
    if im.width != im.height:
        sys.exit(f'{path}: {im.width}x{im.height}, the logo has to be square')
    sizes = [im.resize((n, n), Image.LANCZOS) for n in (CARD, PANEL)]
    # one set of colors for both sizes
    strip = Image.new('RGB', (CARD + PANEL, PANEL))
    strip.paste(sizes[0].convert('RGB'), (0, 0))
    strip.paste(sizes[1].convert('RGB'), (CARD, 0))
    strip.paste(sizes[0].convert('RGB').crop((0, 0, CARD, PANEL - CARD)), (0, CARD))
    pal = strip.quantize(15, method=Image.Quantize.MEDIANCUT, kmeans=4, dither=Image.Dither.NONE)
    rgb = (pal.getpalette() + [0] * 45)[:45]
    colors = [0] + [rgb[i] << 16 | rgb[i + 1] << 8 | rgb[i + 2] for i in range(0, 45, 3)]
    out = []
    for s in sizes:
        px = s.convert('RGB').quantize(palette=pal, dither=Image.Dither.NONE).tobytes()
        a = s.getchannel('A').tobytes()
        v = [0 if a[i] < 128 else px[i] + 1 for i in range(len(px))]
        out.append(bytes(v[i] | v[i + 1] << 4 for i in range(0, len(v), 2)))
    return colors, out


def info(path):
    m = tomllib.loads(path.read_text())
    bad = lambda why: sys.exit(f'{path}: {why}')
    if set(m) - KEYS:
        bad(f'unknown key {", ".join(sorted(set(m) - KEYS))}')

    def text(key, most):
        v = m.get(key)
        if not isinstance(v, str) or not v:
            bad(f'{key} is missing')
        if len(v) > most or not all(' ' <= c <= '~' for c in v):
            bad(f'{key} has to be ASCII, up to {most} characters')
        return v.encode()

    ident = text('id', 8)
    if not re.fullmatch(rb'[A-Z0-9_]+', ident):
        bad('id takes A-Z, 0-9 and _')
    fw = m.get('firmware')
    if not isinstance(fw, list) or not 1 <= len(fw) <= 4 or not all(
            isinstance(f, str) and f.isascii() and 0 < len(f) < 16 for f in fw):
        bad('firmware is a list of 1 to 4 names such as "E-M10 1.4"')
    api = m.get('api')
    if type(api) is not int or not 1 <= api <= API:
        bad(f'api is a number from 1 to {API}')
    uses = 0
    for u in m.get('uses', []):
        if u not in USES:
            bad(f'uses: {u!r} is not one of {", ".join(USES)}')
        uses |= USES[u]
    colors, (card, panel) = logo(path.parent / text('logo', 200).decode())
    fw = [f.encode() for f in fw] + [b''] * (4 - len(fw))
    return api, INFO.pack(0, 1, 0 if m.get('enabled', True) else 1, ident, text('name', 16),
                          text('version', 11), text('author', 23), *fw, text('description', 159),
                          uses, *colors, card, panel)


def main(src, manifest, dst):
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
    assert entry >= INFO_SIZE and not any(tbytes[:INFO_SIZE]), 'link with sdk/plugin.ld'
    api, tbytes[:INFO_SIZE] = info(Path(manifest))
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
            off, inf, addend = struct.unpack_from('<IIi', elf, s['off'] + i * 12)
            rtype, symi = inf & 0xff, inf >> 8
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
    hdr = struct.pack('<4s7I', b'EMP1', api, len(tbytes), len(dbytes), bss['size'], len(relocs), entry, INFO_SIZE)
    out = bytearray(hdr + bytes(tbytes) + bytes(dbytes) + b''.join(struct.pack('<I', r) for r in relocs))
    struct.pack_into('<I', out, len(hdr), zlib.crc32(out))
    open(dst, 'wb').write(out)
    print(f'{dst}: text {len(tbytes)} data {len(dbytes)} bss {bss["size"]} relocs {len(relocs)}')


def show(path, png=None):
    b = bytearray(open(path, 'rb').read())
    magic, api, text, data, bss, nreloc, _, size = struct.unpack_from('<4s7I', b)
    if magic != b'EMP1':
        sys.exit(f'{path}: not a plugin')
    if size != INFO_SIZE:
        sys.exit(f'{path}: a plugin without a name and logo (made before API 8)')
    f = INFO.unpack_from(b, 32)
    crc, flags, s = f[0], f[2], [x.rstrip(b'\0').decode() for x in f[3:12]]
    struct.pack_into('<I', b, 32, 0)
    whole = len(b) == 32 + text + data + 4 * nreloc and zlib.crc32(b) == crc
    print(f'{s[1]} ({s[0]}) {s[2]} by {s[3]}\n{s[8]}')
    print(f'firmware  {", ".join(x for x in s[4:8] if x)}\napi       {api} or newer')
    print(f'uses      {", ".join(k for k, v in USES.items() if f[12] & v) or "nothing shared"}')
    print(f'starts    {"switched off" if flags & 1 else "switched on"}')
    print(f'memory    {text + data + bss} bytes, plus what it allocates\nchecksum  {"ok" if whole else "WRONG"}')
    if png:
        from PIL import Image
        im = Image.new('RGBA', (PANEL, PANEL))
        for i, v in enumerate(n for c in f[30] for n in (c & 15, c >> 4)):
            if v:
                im.putpixel((i % PANEL, i // PANEL), (*f[13 + v].to_bytes(3, 'big'), 255))
        im.save(png)
    return whole


if __name__ == '__main__':
    if sys.argv[1:2] == ['--info'] and len(sys.argv) in (3, 4):
        sys.exit(0 if show(*sys.argv[2:]) else 1)
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    main(*sys.argv[1:4])
