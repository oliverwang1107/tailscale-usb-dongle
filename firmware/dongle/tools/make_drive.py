"""Make the read-only USB drive the stick shows: a FAT12 volume with the Windows setup files.

  python make_drive.py OUT.img [--host ../../host/windows] [--readme ../drive/README.txt]

Two files to double-click and a text file are visible; the scripts behind them are hidden. The image ends after the last
file (the firmware fills up the volume with zeros). The same input always gives the same image.

File names are ASCII only: on a Windows whose system language has no Chinese (code page 437), cmd.exe does not find a
Chinese name on a FAT drive ("No mapping for the Unicode character ...") and a double-click only flashes a window.
"""
import argparse, pathlib, struct, sys, zlib

HERE = pathlib.Path(__file__).resolve().parent
SECTOR, SECTORS, ROOT_ENTRIES = 512, 1024, 128      # a 512 KB volume, one sector per cluster
LABEL = b'TS-DONGLE  '
DATE = (2026 - 1980) << 9 | 1 << 5 | 1              # fixed, so that the image only changes when a file does
HIDDEN, READ_ONLY = 0x02, 0x01
SHOW = ['Setup.cmd', 'Undo.cmd']
HIDE = ['Easy-Dongle.ps1', 'Setup-Dongle.ps1', 'Test-Dongle.ps1', 'Undo-Dongle.ps1', 'DongleCommon.ps1']


def dir_entries(name, short, attr, cluster, size):
    """VFAT long-name entries, last part first, then the 8.3 entry."""
    check = 0
    for c in short:
        check = ((check & 1) << 7 | check >> 1) + c & 0xFF
    u = name.encode('utf-16-le')
    if len(u) % 26:
        u += b'\0\0'
    u += b'\xff' * (-len(u) % 26)
    parts = [u[i:i + 26] for i in range(0, len(u), 26)]
    out = b''
    for n in range(len(parts), 0, -1):
        p = parts[n - 1]
        out += struct.pack('<B10sBBB12sH4s', n | (0x40 if n == len(parts) else 0), p[:10], 0x0F, 0, check, p[10:22], 0, p[22:])
    return out + struct.pack('<11sBBBHHHHHHHI', short, attr, 0, 0, 0, DATE, DATE, 0, 0, DATE, cluster, size)


def build(files):
    """files: [(name, bytes, hidden)]"""
    fat_sectors = 1
    while True:                                     # the FAT's own size takes sectors away from the data
        data_start = 1 + 2 * fat_sectors + ROOT_ENTRIES * 32 // SECTOR
        clusters = SECTORS - data_start
        need = -(-((clusters + 2) * 3 // 2 + 1) // SECTOR)
        if need <= fat_sectors:
            break
        fat_sectors = need
    fat = [0xFF8, 0xFFF]
    root = struct.pack('<11sB10xHHHI', LABEL, 0x08, 0, DATE, 0, 0)
    data = b''
    for i, (name, body, hidden) in enumerate(files):
        n = -(-len(body) // SECTOR)
        first = len(fat) if n else 0
        fat += [len(fat) + k + 1 for k in range(n - 1)] + [0xFFF] * (n > 0)
        short = (b'FILE%04d' % (i + 1)) + name.rsplit('.', 1)[1].upper().encode('ascii').ljust(3)
        root += dir_entries(name, short, READ_ONLY | (HIDDEN if hidden else 0), first, len(body))
        data += body.ljust(n * SECTOR, b'\0')
    if len(root) > ROOT_ENTRIES * 32 or len(fat) > clusters + 2:
        sys.exit('make_drive.py: the files do not fit; raise SECTORS or ROOT_ENTRIES')
    packed = bytearray(fat_sectors * SECTOR)
    for i, v in enumerate(fat):
        at = i * 3 // 2
        w = packed[at] | packed[at + 1] << 8
        w |= v << 4 if i & 1 else v
        packed[at:at + 2] = struct.pack('<H', w)
    serial = zlib.crc32(data)                       # another content is another volume for Windows' cache
    boot = struct.pack('<3s8sHBHBHHBHHHIIBBBI11s8s', b'\xeb\x3c\x90', b'MSDOS5.0', SECTOR, 1, 1, 2, ROOT_ENTRIES, SECTORS, 0xF8,
                       fat_sectors, 63, 255, 0, 0, 0x80, 0, 0x29, serial, LABEL, b'FAT12   ')
    boot = boot.ljust(510, b'\0') + b'\x55\xaa'
    return boot + bytes(packed) * 2 + root.ljust(ROOT_ENTRIES * 32, b'\0') + data


def collect(host, readme):
    files = []
    for name in SHOW + HIDE:
        if not name.isascii():
            sys.exit(f'make_drive.py: {name}: cmd.exe finds only ASCII names on a FAT drive of a non-Chinese Windows')
        body = (host / name).read_bytes()
        if body.count(b'\n') != body.count(b'\r\n') or (name.endswith('.ps1') and not body.startswith(b'\xef\xbb\xbf')):
            sys.exit(f'make_drive.py: {name}: needs CRLF line ends, and a .ps1 a UTF-8 BOM')
        files.append((name, body, name in HIDE))
    text = readme.read_text('utf-8-sig').replace('\r\n', '\n').replace('\n', '\r\n')
    files.insert(len(SHOW), ('README.txt', b'\xef\xbb\xbf' + text.encode('utf-8'), False))
    return files


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('out', type=pathlib.Path)
    ap.add_argument('--host', type=pathlib.Path, default=HERE.parents[2] / 'host' / 'windows')
    ap.add_argument('--readme', type=pathlib.Path, default=HERE.parent / 'drive' / 'README.txt')
    a = ap.parse_args()
    img = build(collect(a.host, a.readme))
    a.out.parent.mkdir(parents=True, exist_ok=True)
    a.out.write_bytes(img)
    print(f'make_drive.py: {len(img)} bytes, {SECTORS * SECTOR // 1024} KB volume')
