#!/usr/bin/env python3
"""Pack an app .uf2 and data files (e.g. a Doom WAD) into one .uf2 for the
Pico handheld boot loader's SD card.

    make_game_uf2.py OUT.uf2 APP.uf2 [DATA.bin@ADDRESS ...]

    make_game_uf2.py Doom.uf2 doom_tiny_st7735_loader.uf2 doom1.whx@0x10044000

The output is an ordinary RP2040 UF2: the loader flashes it from the SD card,
or it can be dropped on the BOOTSEL drive once the loader is installed.

Copyright (c) 2026 Praneel7015. MIT License. Written with the help of an AI
assistant (Anthropic's Claude).
"""
import struct
import sys

MAGIC0, MAGIC1, MAGIC_END = 0x0A324655, 0x9E5D5157, 0x0AB16F30
FLAG_FAMILY = 0x2000
RP2040 = 0xE48BFF56
APP_BASE = 0x10004000
PAYLOAD = 256


def read_uf2(path):
    data = open(path, 'rb').read()
    out = []
    for i in range(0, len(data) - 511, 512):
        m0, m1, flags, addr, size, _, _, fam = struct.unpack_from('<8I', data, i)
        if (m0, m1) != (MAGIC0, MAGIC1) or struct.unpack_from('<I', data, i + 508)[0] != MAGIC_END:
            sys.exit(f'{path}: block {i // 512} is not UF2')
        if flags & 1 or (flags & FLAG_FAMILY and fam != RP2040):
            continue
        out.append((addr, data[i + 32:i + 32 + size]))
    return out


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out_path, app = sys.argv[1], sys.argv[2]
    chunks = read_uf2(app)
    for spec in sys.argv[3:]:
        path, _, addr = spec.rpartition('@')
        if not path:
            sys.exit(f'{spec}: give FILE@ADDRESS')
        addr = int(addr, 0)
        blob = open(path, 'rb').read()
        for off in range(0, len(blob), PAYLOAD):
            chunks.append((addr + off, blob[off:off + PAYLOAD]))
    chunks.sort()
    for (a, d), (b, _) in zip(chunks, chunks[1:]):
        if a + len(d) > b:
            sys.exit(f'overlap at 0x{b:08x}: the data runs into the app (or each other)')
    low = chunks[0][0]
    if low < APP_BASE:
        sys.exit(f'{app} starts at 0x{low:08x}: build it for the loader (0x{APP_BASE:08x})')
    with open(out_path, 'wb') as f:
        for n, (addr, d) in enumerate(chunks):
            hdr = struct.pack('<8I', MAGIC0, MAGIC1, FLAG_FAMILY, addr, len(d), n, len(chunks), RP2040)
            f.write(hdr + d.ljust(476, b'\0') + struct.pack('<I', MAGIC_END))
    end = chunks[-1][0] + len(chunks[-1][1])
    print(f'{out_path}: {len(chunks)} blocks, 0x{low:08x}..0x{end:08x} ({(end - 0x10000000) / 1048576:.2f} MiB of flash used)')


if __name__ == '__main__':
    main()
