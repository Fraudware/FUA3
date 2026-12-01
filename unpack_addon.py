#!/usr/bin/env python3
"""Unpack one add-on content NSP (DLC) into <data>/aoc/<title id>/romfs.bin, for the runtime's aoc service.

Follows the NCA, ticket and IVFC handling of Astral Chain Recomp's tools/vendor/macnativegames/extract_exefs.py and
extract_romfs.py (MacNativeGames, MIT), which reject DLC. Standard library only: AES is here so that no package is needed.

Key values and title keys stay in memory. Nothing here prints or writes them, and the input files are only read.
A common ticket is required. The FS header and all six IVFC levels are checked before the output appears.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import sys

# ------------------------------------------------------------------ AES-128/256
SBOX = [0] * 256
INV = [0] * 256
p = q = 1
while True:
    p = (p ^ (p << 1) ^ (0x1B if p & 0x80 else 0)) & 0xFF
    q ^= (q << 1) & 0xFF
    q ^= (q << 2) & 0xFF
    q ^= (q << 4) & 0xFF
    if q & 0x80:
        q ^= 0x09
    x = q ^ (q << 1 | q >> 7) & 0xFF ^ (q << 2 | q >> 6) & 0xFF ^ (q << 3 | q >> 5) & 0xFF ^ (q << 4 | q >> 4) & 0xFF
    SBOX[p] = (x ^ 0x63) & 0xFF
    if p == 1:
        break
SBOX[0] = 0x63
for i, v in enumerate(SBOX):
    INV[v] = i


def _xt(a):
    return ((a << 1) ^ 0x1B) & 0xFF if a & 0x80 else a << 1


M2 = [_xt(i) for i in range(256)]
M3 = [M2[i] ^ i for i in range(256)]
M9 = [_xt(_xt(_xt(i))) ^ i for i in range(256)]
M11 = [_xt(_xt(_xt(i))) ^ _xt(i) ^ i for i in range(256)]
M13 = [_xt(_xt(_xt(i))) ^ _xt(_xt(i)) ^ i for i in range(256)]
M14 = [_xt(_xt(_xt(i))) ^ _xt(_xt(i)) ^ _xt(i) for i in range(256)]


class AES:
    def __init__(self, key):
        n = len(key) // 4
        self.rounds = n + 6
        w = [list(key[i * 4:i * 4 + 4]) for i in range(n)]
        rcon = 1
        for i in range(n, 4 * (self.rounds + 1)):
            t = list(w[i - 1])
            if i % n == 0:
                t = [SBOX[t[1]] ^ rcon, SBOX[t[2]], SBOX[t[3]], SBOX[t[0]]]
                rcon = _xt(rcon)
            elif n > 6 and i % n == 4:
                t = [SBOX[b] for b in t]
            w.append([a ^ b for a, b in zip(w[i - n], t)])
        self.rk = [sum(w[i:i + 4], []) for i in range(0, len(w), 4)]

    def encrypt(self, block):
        s = [a ^ b for a, b in zip(block, self.rk[0])]
        for r in range(1, self.rounds + 1):
            s = [SBOX[s[(i + 4 * (i % 4)) % 16]] for i in range(16)]
            if r != self.rounds:
                m = []
                for c in range(0, 16, 4):
                    a, b, d, e = s[c:c + 4]
                    m += [M2[a] ^ M3[b] ^ d ^ e, a ^ M2[b] ^ M3[d] ^ e, a ^ b ^ M2[d] ^ M3[e], M3[a] ^ b ^ d ^ M2[e]]
                s = m
            s = [a ^ b for a, b in zip(s, self.rk[r])]
        return bytes(s)

    def decrypt(self, block):
        s = [a ^ b for a, b in zip(block, self.rk[self.rounds])]
        for r in range(self.rounds - 1, -1, -1):
            s = [INV[s[(i - 4 * (i % 4)) % 16]] for i in range(16)]
            s = [a ^ b for a, b in zip(s, self.rk[r])]
            if r:
                m = []
                for c in range(0, 16, 4):
                    a, b, d, e = s[c:c + 4]
                    m += [M14[a] ^ M11[b] ^ M13[d] ^ M9[e], M9[a] ^ M14[b] ^ M11[d] ^ M13[e],
                          M13[a] ^ M9[b] ^ M14[d] ^ M11[e], M11[a] ^ M13[b] ^ M9[d] ^ M14[e]]
                s = m
        return bytes(s)


def ecb_decrypt(key, data):
    a = AES(key)
    return b''.join(a.decrypt(data[i:i + 16]) for i in range(0, len(data), 16))


def xts_sector(key, sector, data):
    k1, k2 = AES(key[:16]), AES(key[16:32])
    t = int.from_bytes(k2.encrypt(sector.to_bytes(16, 'big')), 'little')
    out = bytearray()
    for i in range(0, len(data), 16):
        tb = t.to_bytes(16, 'little')
        out += bytes(a ^ b for a, b in zip(k1.decrypt(bytes(a ^ b for a, b in zip(data[i:i + 16], tb))), tb))
        t = (t << 1) ^ (0x87 if t >> 127 else 0)
        t &= (1 << 128) - 1
    return bytes(out)


def ctr_crypt(key, iv, data):
    a = AES(key)
    c = int.from_bytes(iv, 'big')
    out = bytearray()
    for i in range(0, len(data), 16):
        ks = a.encrypt(c.to_bytes(16, 'big'))
        out += bytes(x ^ y for x, y in zip(data[i:i + 16], ks))
        c = (c + 1) & ((1 << 128) - 1)
    return bytes(out)


# ------------------------------------------------------------------ containers
def require(ok, message):
    if not ok:
        raise ValueError(message)


def read_at(f, offset, length):
    f.seek(offset)
    data = f.read(length)
    require(len(data) == length, 'Truncated input')
    return data


def nsp_entries(f, size):
    head = read_at(f, 0, 16)
    require(head[:4] == b'PFS0', 'Expected an NSP (PFS0)')
    count, strings = struct.unpack_from('<II', head, 4)
    require(count <= 64 and strings <= 65536, 'Invalid NSP table')
    table = 16 + count * 24 + strings
    raw = read_at(f, 0, table)
    names = raw[16 + count * 24:]
    out = []
    for i in range(count):
        off, length, nameoff = struct.unpack_from('<QQI', raw, 16 + i * 24)
        end = names.find(b'\0', nameoff)
        require(end >= 0 and table + off + length <= size, 'Invalid NSP entry')
        out.append((names[nameoff:end].decode('utf-8'), table + off, length))
    return out


def load_keys(path):
    keys = {}
    for number, line in enumerate(path.read_text().splitlines(), 1):
        line = line.split('#', 1)[0].strip()
        if '=' in line:
            name, value = line.split('=', 1)
            try:
                keys[name.strip().lower()] = bytes.fromhex(value.strip())
            except ValueError:
                raise ValueError(f'Invalid key encoding at line {number}') from None
    return keys


def common_tickets(f, entries):
    bodies = {0x10000: 0x240, 0x10001: 0x140, 0x10002: 0x80, 0x10003: 0x240, 0x10004: 0x140, 0x10005: 0x80}
    tickets = {}
    for name, offset, size in entries:
        if not name.lower().endswith('.tik'):
            continue
        sig = struct.unpack('<I', read_at(f, offset, 4))[0]
        require(sig in bodies, 'Unsupported ticket signature type')
        data = read_at(f, offset + bodies[sig], 0x180)
        require(data[0x141] == 0, 'This pass has a personalized ticket: a common ticket is required')
        tickets[data[0x160:0x170]] = data[0x40:0x50]
    return tickets


def nca_header(f, offset, size, keys):
    require('header_key' in keys, 'Missing header_key in the keys file')
    raw = read_at(f, offset, 0xC00)
    hdr = b''.join(xts_sector(keys['header_key'], i, raw[i * 512:(i + 1) * 512]) for i in range(6))
    require(hdr[0x200:0x204] == b'NCA3', 'Expected NCA3 (check the keys file and the game file)')
    require(struct.unpack_from('<Q', hdr, 0x208)[0] == size, 'NCA size does not match the NSP')
    return hdr


def ctr_key(hdr, keys, tickets):
    gen = max(max(hdr[0x206], hdr[0x220]) - 1, 0)
    rights = hdr[0x230:0x240]
    if rights != bytes(16):
        require(rights in tickets, 'No ticket for this NCA in the NSP')
        name = f'titlekek_{gen:02x}'
        require(name in keys, f'Missing {name} in the keys file')
        return ecb_decrypt(keys[name], tickets[rights])
    require(hdr[0x207] < 3, 'Unsupported NCA key area')
    name = f'key_area_key_{("application", "ocean", "system")[hdr[0x207]]}_{gen:02x}'
    require(name in keys, f'Missing {name} in the keys file')
    return ecb_decrypt(keys[name], hdr[0x300:0x340])[32:48]


def romfs_image(f, nca_offset, hdr, key):
    for i in range(4):
        start, end = struct.unpack_from('<II', hdr, 0x240 + i * 16)
        if not start:
            continue
        fs = hdr[0x400 + 512 * i:0x600 + 512 * i]
        require(hashlib.sha256(fs).digest() == hdr[0x280 + 32 * i:0x2A0 + 32 * i], 'FS header hash failed')
        if fs[2:4] != bytes([0, 3]) or fs[4] not in (1, 3):
            continue
        require(fs[8:12] == b'IVFC' and struct.unpack_from('<III', fs, 12) == (0x20000, 32, 7), 'Unsupported IVFC layout')

        def read(relative, size):
            require(relative + size <= (end - start) * 512, 'Section bounds')
            absolute = start * 512 + relative
            aligned = absolute & ~15
            skip = absolute - aligned
            data = read_at(f, nca_offset + aligned, size + skip)
            if fs[4] == 3:
                data = ctr_crypt(key, fs[0x140:0x148][::-1] + (aligned // 16).to_bytes(8, 'big'), data)
            return data[skip:]

        parent = fs[0xC8:0xE8]
        image = None
        for j in range(6):
            offset, size, power, reserved = struct.unpack_from('<QQII', fs, 0x18 + j * 24)
            require(12 <= power <= 24 and reserved == 0, 'IVFC block size')
            block = 1 << power
            data = read(offset, size)
            for k in range(0, max(size, 1), block):
                piece = data[k:k + block]
                good = hashlib.sha256(piece + bytes(block - len(piece))).digest() == parent[k // block * 32:k // block * 32 + 32]
                require(good, f'IVFC level {j} block {k // block} failed')
            parent = data
            image = data
        return image
    raise ValueError('No RomFS section in the data NCA')


def romfs_files(img):
    h = struct.unpack_from('<10Q', img, 0)
    require(h[0] == 80, 'RomFS header')
    dirs, files, data_off = img[h[3]:h[3] + h[4]], img[h[7]:h[7] + h[8]], h[9]
    out = []

    def walk(d, prefix):
        _, sib, child, file_off, _, nlen = struct.unpack_from('<6I', dirs, d)
        name = dirs[d + 24:d + 24 + nlen].decode('utf-8')
        here = prefix + '/' + name if d else ''
        while file_off != 0xFFFFFFFF:
            _, nxt, off, size, _, fl = struct.unpack_from('<IIQQII', files, file_off)
            out.append((here + '/' + files[file_off + 32:file_off + 32 + fl].decode('utf-8'), size))
            file_off = nxt
        if child != 0xFFFFFFFF:
            walk(child, here)
        if sib != 0xFFFFFFFF:
            walk(sib, prefix)

    walk(0, '')
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--nsp', type=Path, required=True)
    ap.add_argument('--keys', type=Path, required=True)
    ap.add_argument('--data', type=Path, required=True, help="the game's data folder; output goes in its aoc folder")
    ap.add_argument('--base', default='010060700AC50000', help='base game title id; the add-on must belong to it')
    a = ap.parse_args()
    keys = load_keys(a.keys)
    with a.nsp.open('rb') as f:
        entries = nsp_entries(f, a.nsp.stat().st_size)
        tickets = common_tickets(f, entries)
        found = []
        for name, offset, size in entries:
            if name.lower().endswith('.nca'):
                hdr = nca_header(f, offset, size, keys)
                found.append((name, offset, size, hdr, hdr[0x205], struct.unpack_from('<Q', hdr, 0x210)[0]))
        data = [e for e in found if e[4] in (4, 5)]   # Data or PublicData; add-on content is normally PublicData
        require(len(data) == 1, f'Expected one data NCA, found content types {[e[4] for e in found]}')
        name, offset, size, hdr, _, tid = data[0]
        base = int(a.base, 16)
        require((tid & ~0xFFF) == base + 0x1000 and tid & 0xFFF, f'NCA title {tid:016x} is not an add-on of {base:016x}')
        image = romfs_image(f, offset, hdr, ctr_key(hdr, keys, tickets))
    files = romfs_files(image)
    outdir = a.data / 'aoc' / f'{tid:016x}'
    out = outdir / 'romfs.bin'
    require(not out.exists(), f'{out} already exists')
    outdir.mkdir(parents=True, exist_ok=True)
    tmp = out.with_suffix('.tmp')
    tmp.write_bytes(image)
    os.replace(tmp, out)
    print(json.dumps(dict(status='pass', title=f'{tid:016x}', source_nca=name, romfs_size=len(image),
                          romfs_sha256=hashlib.sha256(image).hexdigest(), integrity='FS header and six IVFC levels verified',
                          output=str(out), file_count=len(files), files=files[:200]), indent=1))


if __name__ == '__main__':
    try:
        main()
    except (ValueError, OSError) as e:
        print(f'{type(e).__name__}: {e}', file=sys.stderr)
        sys.exit(1)
