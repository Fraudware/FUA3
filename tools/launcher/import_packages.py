"""MUA3 adapter for the MIT Astral Chain/MacNativeGames extractor.
Original extractor remains unchanged; XCI parsing and title checks are adapted here.
No game or key material is included in this file.
"""
from pathlib import Path
import contextlib
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import uuid

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE)); sys.path.insert(0, str(HERE.parent / 'recompiler'))
import astral_extract as ac
import package_import as packages

ac.GAME_TITLE_ID = '010060700AC50000'
ac.UPDATE_TITLE_ID = '010060700AC50800'


def container_entries(stream, size):
    stream.seek(0); magic = stream.read(4)
    extension = '.nsp' if magic == b'PFS0' else '.xci'
    return extension[1:], packages.package_entries(stream, extension, size)


def program_nca(records, update=False):
    programs = [(r, h) for r, h in records if r['content_type'] == 0 and r['title_id'] == ac.GAME_TITLE_ID]
    if len(programs) != 1:
        raise ValueError('Expected exactly one MUA3 Program NCA in the selected base/update file.')
    if update and ac.UPDATE_TITLE_ID not in [r['title_id'] for r, _ in records if r['content_type'] == 1]:
        raise ValueError('The selected update is not a MUA3 update package.')
    return programs[0]


ac.container_entries = container_entries
ac.program_nca = program_nca


def run_hactool(command, environment):
    # Never persist upstream output: malformed keys can appear in parser diagnostics.
    result = subprocess.run(command, env=environment, capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)
    text = (result.stdout + result.stderr).decode('utf-8', errors='replace')
    # Keep only integrity-status lines. No keys or raw parser output reach logs.
    # hactool appends hashes after integrity labels. Retain just the label/status.
    lines = [label + ' (' + state + ')' for label, state in
             re.findall(r'((?:Level \d|Superblock Hash|Hash Table|Fixed-Key Signature|NPDM Signature)) \((GOOD|FAIL)\)', text)]
    if result.returncode or ac.HACTOOL_ERROR.search('\n'.join(line for line in text.splitlines() if not ac.UNSIGNED.match(line))):
        lines.append('Error: extractor could not complete verification; check file integrity and key compatibility.')
    return result.returncode, '\n'.join(lines)


ac.run_hactool = run_hactool


def safe_relative(name):
    parts = name.split('/')
    for part in parts:
        if (not part or part in ('.', '..') or part.endswith((' ', '.')) or
                any(ord(c) < 32 or c in '<>:"\\|?*' for c in part) or
                part.split('.')[0].upper() in {'CON','PRN','AUX','NUL', *('COM%d' % i for i in range(1,10)), *('LPT%d' % i for i in range(1,10))}):
            raise ValueError('Unsafe filename in RomFS index.')
    return Path(*parts)


def extract_romfs_image(image, files, dest):
    dest.mkdir(parents=True, exist_ok=False)
    with image.open('rb') as src:
        for i, item in enumerate(files):
            target = dest / safe_relative(item['path'])
            if not target.resolve().is_relative_to(dest.resolve()):
                raise ValueError('RomFS output escapes the install folder.')
            target.parent.mkdir(parents=True, exist_ok=True)
            src.seek(item['offset']); remaining = item['size']
            with target.open('xb') as out:
                while remaining:
                    block = src.read(min(8 << 20, remaining))
                    if not block:
                        raise ValueError('Truncated merged RomFS image.')
                    out.write(block); remaining -= len(block)
            if i % 500 == 0:
                print('Extracted game files: %d/%d' % (i, len(files)), flush=True)


SPLIT_SUFFIXES = ('.xc0', '.ns0')


def join_split(first, folder):
    """A split dump (name.xc0, .xc1, ... as cartridge dumpers save them for FAT32 cards; same for .ns0): its parts
    joined in order into one temporary file in `folder` (the import's own folder, deleted with it)."""
    stem, kind = first.with_suffix(''), first.suffix[:3]
    parts = []
    while True:
        p = stem.with_suffix('%s%d' % (kind, len(parts)))
        if not p.is_file():
            break
        parts.append(p)
    joined = Path(folder) / ('joined' + ('.xci' if kind == '.xc' else '.nsp'))
    print('Joining your split dump (%d parts)...' % len(parts), flush=True)
    with joined.open('wb') as out:
        for i, p in enumerate(parts):
            with p.open('rb') as f:
                shutil.copyfileobj(f, out, 16 << 20)
            print('Joined part %d/%d' % (i + 1, len(parts)), flush=True)
    return joined


def prepare(base, update, keys, output, on_exefs=None):
    """on_exefs(output): called once output/exefs holds the checked 4.0.1 code, before the long RomFS import, so the
    caller can build the game code at the same time."""
    base, update, keys = (Path(p).resolve(strict=True) for p in (base, update, keys))
    inputs = {label: {'path': str(p), 'bytes': p.stat().st_size, 'modified_ns': p.stat().st_mtime_ns}
              for label, p in (('base',base), ('update',update))}
    if output.exists():
        if output.is_symlink() or output.is_junction():
            raise ValueError('Refusing a linked import destination. Extract the release to a new folder.')
        state = output / 'import-state.json'
        if state.is_file() and state.stat().st_size < 65536:
            saved = json.loads(state.read_text())
            if saved.get('complete') and saved.get('inputs') == inputs:
                files = json.loads((output / 'merged/index.json').read_text())['files']
                if all((output / 'romfs' / safe_relative(item['path'])).is_file() and
                       (output / 'romfs' / safe_relative(item['path'])).stat().st_size == item['size'] for item in files):
                    print('Reusing your previously verified game import.', flush=True)
                    return output
        previous = output.with_name(output.name + '-previous-' + time.strftime('%Y%m%d-%H%M%S') + '-' + uuid.uuid4().hex[:6])
        output.rename(previous)
        print('Previous incomplete import preserved. Starting a fresh import.', flush=True)
    output.mkdir(parents=True)
    # Use the existing key-normalizer for BOM-aware input and redundant malformed sources.
    # The normalized copy lives only inside this private temporary directory.
    with tempfile.TemporaryDirectory(prefix='private-import-', dir=output) as temp:
        temp = Path(temp)
        normalized = packages.normalize_keyset(keys, temp / 'keyset.keys')
        print('Reading the update executable...', flush=True)
        ac.extract_exefs(update, normalized, output / 'exefs', update=True)
        with (output / 'exefs/main').open('rb') as f:
            f.seek(0x40); build_id = f.read(16)
        if build_id.hex().upper() != 'E853C44FDF18B88F435925BA22EAD115':
            raise ValueError('Choose the MUA3 4.0.1 update. This executable build is unsupported.')
        if on_exefs:
            on_exefs(output)
        # One pass: reads the dump in place (split parts too), applies the update in memory, checks every block,
        # writes each game file once. The older path below stays for layouts this reader doesn't handle.
        if os.environ.get('MUA3_IMPORT') != 'hactool':
            import fast_import
            try:
                print('Game import: one pass. Applying your update and unpacking your game files...', flush=True)
                files = fast_import.import_romfs(base, update, normalized, output / 'romfs',
                                                 say=lambda text: print(text, flush=True))
                (output / 'merged').mkdir()
                (output / 'merged/index.json').write_text(json.dumps(
                    {'status': 'pass', 'files': files, 'integrity': 'BKTR applied in one pass; all six IVFC levels verified'}, indent=2))
                (output / 'import-state.json').write_text(json.dumps({'complete': True, 'inputs': inputs}, indent=2))
                return output
            except fast_import.Unsupported as e:
                print('Using the slower import path (%s)...' % e, flush=True)
                if (output / 'romfs').exists():
                    shutil.rmtree(output / 'romfs')   # this import's own partial output
        if base.suffix.lower() in SPLIT_SUFFIXES:
            base = join_split(base, temp)
        print('Applying your update to your base game (same BKTR merge used by Astral Chain)...', flush=True)
        # MUA3's image is under 19 GiB; reserve that in addition to both Program NCAs.
        report = ac.merge_update_romfs(base, update, normalized, HERE / 'hactool/hactool.exe', output / 'merged', output / 'logs', 19 << 30,
            phase=lambda phase: print('Game import: ' + phase, flush=True))
        print('Unpacking your updated game data...', flush=True)
        extract_romfs_image(output / 'merged/romfs.bin', report['files'], output / 'romfs')
        # This verified image is temporary generated data, not the user's source.
        (output / 'merged/romfs.bin').unlink()
    (output / 'import-state.json').write_text(json.dumps({'complete': True, 'inputs': inputs}, indent=2))
    return output


def install_dlc(source, keys, data):
    import unpack_addon as addon
    source, keys = Path(source).resolve(strict=True), Path(keys).resolve(strict=True)
    destination = Path(data) / 'aoc/010060700ac51001/romfs.bin'
    if destination.exists():
        print('Expansion Pass is already installed; preserving the existing copy.', flush=True); return
    Path(data).mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='private-dlc-', dir=data) as temp:
        normalized = packages.normalize_keyset(keys, Path(temp) / 'keyset.keys')
        original = sys.argv
        try:
            sys.argv = ['unpack_addon.py', '--nsp', str(source), '--keys', str(normalized), '--data', str(data)]
            # The underlying tool reads keys locally and verifies the six IVFC levels.
            addon.main()
        finally:
            sys.argv = original
