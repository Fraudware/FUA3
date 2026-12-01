"""One-pass MUA3 game import: base game + 4.0.1 update -> verified, unpacked RomFS files.

The older path (astral_extract + hactool) writes the game to disk four times: a joined copy of a split dump, the base
Program NCA copied out of its container, hactool's merged romfs.bin, then the unpacked files. This reads the player's
own files in place (split dumps straight from their parts), applies the update's BKTR patch in memory, checks every
block against the update's IVFC hash tree (all six levels, back to the hash in the NCA header), and writes each game
file once. AES and SHA-256 run in OpenSSL (hardware AES-NI / SHA extensions), so the disks are the limit.

Formats (public; as read by hactool and LibHac): an update RomFS section is "indirect" storage over two sources, the
base game's RomFS section (storage 0) and the update's own section data (storage 1), given by a bucket tree of
(virtual offset, physical offset, storage) entries. The update's data is AES-CTR with a per-range "generation" in the
counter, given by a second bucket tree. Both trees sit in the update section, encrypted with its plain counter.
No key material is printed or written by this module.
"""
from pathlib import Path
import bisect
import hashlib
import json
import queue
import struct
import threading

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

import astral_extract as ac

CHUNK = 32 << 20   # bytes per streamed read: big sequential reads for hard drives


class Unsupported(ValueError):
    """The dump uses a layout this reader doesn't handle; the caller falls back to the hactool path."""


class Damaged(ValueError):
    """A block failed its hash check: the base game or the update file is damaged or incomplete."""


def need(cond, message, kind=Unsupported):
    if not cond:
        raise kind(message)


class SplitFile:
    """One read-only stream over a dump's parts (name.xc0, .xc1, ... or .ns0, ...), or a single file."""

    def __init__(self, first):
        first = Path(first)
        if first.suffix.lower() in ('.xc0', '.ns0'):
            stem, kind = first.with_suffix(''), first.suffix[:3]
            self.paths = []
            while (stem.with_suffix('%s%d' % (kind, len(self.paths)))).is_file():
                self.paths.append(stem.with_suffix('%s%d' % (kind, len(self.paths))))
        else:
            self.paths = [first]
        self.starts, total = [], 0
        for p in self.paths:
            self.starts.append(total); total += p.stat().st_size
        self.size, self.pos = total, 0
        self.files = [p.open('rb', buffering=0) for p in self.paths]
        self.lock = threading.Lock()

    def seek(self, offset, whence=0):
        self.pos = offset if whence == 0 else (self.pos + offset if whence == 1 else self.size + offset)
        return self.pos

    def tell(self):
        return self.pos

    def read(self, n=-1):
        if n is None or n < 0:
            n = self.size - self.pos
        out = self.pread(self.pos, n); self.pos += len(out)
        return out

    def pread(self, offset, n):
        n = max(0, min(n, self.size - offset)); parts = []
        with self.lock:
            while n > 0:
                i = bisect.bisect_right(self.starts, offset) - 1
                f = self.files[i]; local = offset - self.starts[i]
                take = min(n, self.paths_size(i) - local)
                f.seek(local); data = f.read(take)
                if not data:
                    break
                parts.append(data); offset += len(data); n -= len(data)
        return b''.join(parts)

    def paths_size(self, i):
        return (self.starts[i + 1] if i + 1 < len(self.starts) else self.size) - self.starts[i]

    def close(self):
        for f in self.files:
            f.close()


def ctr_read(stream, nca_offset, key, upper, section_abs, rel, size):
    """size bytes at rel in a section, AES-CTR with the 8-byte upper counter `upper` (big-endian form)."""
    absolute = section_abs + rel; aligned = absolute & ~15; skip = absolute - aligned
    data = stream.pread(nca_offset + aligned, size + skip)
    need(len(data) == size + skip, 'Game file ends early', Damaged)
    ctx = Cipher(algorithms.AES(key), modes.CTR(upper + (aligned // 16).to_bytes(8, 'big'))).decryptor()
    return (ctx.update(data) + ctx.finalize())[skip:]


def bucket_tree(raw, header, entry_size):
    """[entries as bytes], end offset: a BKTR bucket tree (0x4000-byte nodes: one offset node, then entry sets)."""
    need(header[:4] == b'BKTR', 'Not a BKTR table')
    version, count = struct.unpack_from('<Ii', header, 4)
    need(version == 1 and 0 <= count, 'Unsupported BKTR table version')
    if count == 0:
        return [], 0
    _, sets, end = struct.unpack_from('<iiq', raw, 0)
    per_set = (0x4000 - 16) // entry_size
    need(0 < sets <= (0x4000 - 16) // 8 and len(raw) >= 0x4000 * (1 + sets), 'Unsupported BKTR table layout')
    entries = []
    for s in range(sets):
        node = 0x4000 * (1 + s)
        _, n, _ = struct.unpack_from('<iiq', raw, node)
        need(0 < n <= per_set, 'Invalid BKTR entry set')
        entries += [raw[node + 16 + i * entry_size: node + 16 + (i + 1) * entry_size] for i in range(n)]
    need(len(entries) == count, 'BKTR entry count mismatch')
    return entries, end


class Package:
    """The MUA3 Program NCA inside a base or update file, its key, and its RomFS section header."""

    def __init__(self, path, keys, update):
        self.stream = SplitFile(path)
        kind, entries = ac.container_entries(self.stream, self.stream.size)
        tickets = ac.common_tickets(self.stream, entries)
        self.record, self.hdr = ac.program_nca(ac.nca_inventory(self.stream, entries, keys), update=update)
        self.key = ac.nca_ctr_key(self.hdr, keys, tickets)
        wanted = 4 if update else 3
        found = []
        for i in range(4):
            start, end = struct.unpack_from('<II', self.hdr, 0x240 + i * 16)
            fs = self.hdr[0x400 + 512 * i:0x600 + 512 * i]
            if start and fs[2:4] == bytes([0, 3]) and fs[4] == wanted:
                need(hashlib.sha256(fs).digest() == self.hdr[0x280 + 32 * i:0x2A0 + 32 * i], 'NCA section header hash', Damaged)
                found.append((i, start * 512, (end - start) * 512, fs))
        need(len(found) == 1, 'Expected one %s RomFS section' % ('update (BKTR)' if update else 'base'))
        self.index, self.start, self.length, self.fs = found[0]
        self.upper = self.fs[0x140:0x148][::-1]

    def plain(self, rel, size):
        need(0 <= rel and rel + size <= self.length, 'Section read out of bounds', Damaged)
        return ctr_read(self.stream, self.record['nca_offset'], self.key, self.upper, self.start, rel, size)


class Patched:
    """The update's RomFS section with the base game's data filled in: read(virtual offset, size)."""

    def __init__(self, base, update):
        fs = update.fs
        need(fs[0x148:0x178] == bytes(0x30), 'Sparse/compressed update sections are not handled here')
        ind_off, ind_size = struct.unpack_from('<QQ', fs, 0x100)
        ctr_off, ctr_size = struct.unpack_from('<QQ', fs, 0x120)
        need(ind_size <= 64 << 20 and ctr_size <= 64 << 20, 'BKTR tables too large')
        rel, self.rel_end = bucket_tree(update.plain(ind_off, ind_size), fs[0x110:0x120], 0x14)
        sub, self.sub_end = bucket_tree(update.plain(ctr_off, ctr_size), fs[0x130:0x140], 0x10)
        self.virt = [struct.unpack_from('<q', e, 0)[0] for e in rel]
        self.phys = [struct.unpack_from('<q', e, 8)[0] for e in rel]
        self.store = [struct.unpack_from('<i', e, 16)[0] for e in rel]
        need(self.virt and self.virt[0] == 0 and all(s in (0, 1) for s in self.store), 'Invalid BKTR relocation table')
        self.sub_off = [struct.unpack_from('<q', e, 0)[0] for e in sub]
        self.sub_gen = [struct.unpack_from('<I', e, 12)[0] for e in sub]
        need(self.sub_off and self.sub_off[0] == 0, 'Invalid BKTR counter table')
        self.base, self.update = base, update

    def patch(self, rel, size):
        """Update-section data with each range's own counter generation."""
        out = []
        while size > 0:
            i = bisect.bisect_right(self.sub_off, rel) - 1
            end = self.sub_off[i + 1] if i + 1 < len(self.sub_off) else self.sub_end
            need(rel < end, 'Read past the update data', Damaged)
            take = min(size, end - rel)
            upper = self.update.upper[:4] + self.sub_gen[i].to_bytes(4, 'big')
            out.append(ctr_read(self.update.stream, self.update.record['nca_offset'], self.update.key, upper,
                                self.update.start, rel, take))
            rel += take; size -= take
        return b''.join(out)

    def read(self, v, size):
        need(0 <= v and v + size <= self.rel_end, 'Read past the updated game data', Damaged)
        out = []
        while size > 0:
            i = bisect.bisect_right(self.virt, v) - 1
            end = self.virt[i + 1] if i + 1 < len(self.virt) else self.rel_end
            take = min(size, end - v); p = self.phys[i] + (v - self.virt[i])
            out.append(self.base.plain(p, take) if self.store[i] == 0 else self.patch(p, take))
            v += take; size -= take
        return b''.join(out)


class ImageView:
    """The RomFS image (IVFC level 6) as the path-like object ac.index_romfs reads its tables from."""

    def __init__(self, read, offset, size):
        self.r, self.offset, self.size, self.pos = read, offset, size, 0

    def open(self, mode='rb'):
        return self

    def __enter__(self):
        return self

    def __exit__(self, *a):
        return False

    def stat(self):
        return type('S', (), {'st_size': self.size})()

    def seek(self, pos, whence=0):
        self.pos = pos

    def read(self, n):
        n = max(0, min(n, self.size - self.pos)); data = self.r(self.offset + self.pos, n); self.pos += n
        return data


def import_romfs(base_path, update_path, keys_path, dest, say=print):
    """Verify and unpack the updated RomFS into dest (must not exist). Returns the file list (path, offset, size)."""
    keys = ac.load_keys(Path(keys_path))
    base = Package(base_path, keys, update=False)
    update = Package(update_path, keys, update=True)
    try:
        need(base.index == update.index, 'Base and update RomFS sections differ')
        game = Patched(base, update)
        fs = update.fs
        need(fs[8:12] == b'IVFC' and struct.unpack_from('<III', fs, 12) == (0x20000, 32, 7), 'Unsupported IVFC layout')
        levels = [struct.unpack_from('<QQII', fs, 0x18 + j * 24) for j in range(6)]
        say('Checking the update against its hash tree...')
        parent = fs[0xc8:0xe8]
        for level, (offset, size, power, reserved) in enumerate(levels[:5]):   # the five hash levels: small
            need(12 <= power <= 24 and reserved == 0 and size <= 256 << 20, 'IVFC block size')
            block = 1 << power; data = game.read(offset, size)
            need(len(parent) >= (size + block - 1) // block * 32, 'IVFC parent size')
            for index, j in enumerate(range(0, size, block)):
                payload = data[j:j + block]
                need(hashlib.sha256(payload + bytes(block - len(payload))).digest() == parent[index * 32:index * 32 + 32],
                     'IVFC level %d block %d failed' % (level, index), Damaged)
            parent = data
        offset, size, power, reserved = levels[5]
        need(12 <= power <= 24 and reserved == 0, 'IVFC block size')
        block = 1 << power
        need(len(parent) >= (size + block - 1) // block * 32, 'IVFC parent size')
        files = ac.index_romfs(ImageView(game.read, offset, size))   # tables are re-checked as their blocks stream
        order = sorted(files, key=lambda f: f['offset'])
        need(all(a['offset'] + a['size'] <= b['offset'] for a, b in zip(order, order[1:])), 'Overlapping RomFS files')
        stream_files(game, offset, size, block, parent, order, Path(dest), say)
        return files
    finally:
        base.stream.close(); update.stream.close()


def stream_files(game, offset, size, block, hashes, order, dest, say):
    """Read the image in big sequential chunks on a reader thread; verify each block, write each file's bytes once."""
    import import_packages as ip   # safe_relative: the same filename rules as the older extractor
    dest.mkdir(parents=True, exist_ok=False)
    chunk = CHUNK - CHUNK % block
    q = queue.Queue(maxsize=4); failure = []

    def reader():
        try:
            for pos in range(0, size, chunk):
                q.put((pos, game.read(offset + pos, min(chunk, size - pos))))
        except BaseException as e:
            failure.append(e)
        q.put(None)

    t = threading.Thread(target=reader, daemon=True); t.start()
    fi, out, made_dirs, written = 0, None, set(), 0
    total_files = len(order); last_report = -1
    root = dest.resolve()

    def open_file(item):
        target = dest / ip.safe_relative(item['path'])
        need(target.resolve().is_relative_to(root), 'RomFS output escapes the install folder', Damaged)
        if target.parent not in made_dirs:
            target.parent.mkdir(parents=True, exist_ok=True); made_dirs.add(target.parent)
        return target.open('xb')

    try:
        while True:
            got = q.get()
            if got is None:
                break
            pos, data = got
            first = pos // block
            for k, j in enumerate(range(0, len(data), block)):
                payload = data[j:j + block]; idx = first + k
                if hashlib.sha256(payload + bytes(block - len(payload))).digest() != hashes[idx * 32:idx * 32 + 32]:
                    raise Damaged('The base game or update file is damaged or incomplete (game data block %d fails its '
                                  'hash check). Copy them again from their source and retry.' % idx)
            end = pos + len(data)
            while fi < total_files:   # write every file byte inside [pos, end)
                item = order[fi]; fstart = item['offset']; fend = fstart + item['size']   # offsets: image-relative
                if fstart >= end:
                    break
                if out is None:
                    out = open_file(item); written = 0
                lo, hi = max(fstart + written, pos), min(fend, end)
                if hi > lo:
                    out.write(data[lo - pos:hi - pos]); written += hi - lo
                if fstart + written >= fend:
                    out.close(); out = None; fi += 1
                    if fi // 500 != last_report:
                        last_report = fi // 500; say('Unpacked game files: %d/%d' % (fi, total_files))
                else:
                    break
        if failure:
            raise failure[0]
        while fi < total_files and order[fi]['size'] == 0 and order[fi]['offset'] == size:   # empty, at the end
            open_file(order[fi]).close(); fi += 1
        need(fi == total_files, 'RomFS ended before its last file', Damaged)
        say('Unpacked game files: %d/%d' % (total_files, total_files))
    finally:
        if out is not None:
            out.close()
