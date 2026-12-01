"""Audit only the explicitly staged public directory, then archive and verify it."""
from pathlib import Path
import hashlib
import json
import zipfile
import argparse

ROOT = Path(__file__).resolve().parents[4]
STAGE = ROOT / 'outputs/release/FUA3'
OUT = STAGE.parent
blocked_suffixes = {'.keys', '.key', '.tik', '.xci', '.nsp', '.nsz', '.xcz', '.nca', '.nso', '.bk2', '.kslt', '.bntx', '.nacp', '.hints', '.log', '.png', '.pyc'}
blocked_names = {'save00', 'savedatainfo', 'launcher-setup.ini', 'installation.json'}
# This machine's own paths (the packager's home folder and workspace), from the system - not written into the repo
MACHINE_PATHS = {p.lower().encode() for p in (str(Path.home()), str(ROOT)) if len(p) > 3}
MACHINE_PATHS |= {p.replace(b'\\', b'/') for p in MACHINE_PATHS}   # (also written with forward slashes)


def audit():
    entries = []
    for path in sorted(STAGE.rglob('*')):
        if path.is_symlink() or path.is_junction():
            raise ValueError('Public package contains a filesystem link: ' + str(path.relative_to(STAGE)))
        if not path.is_file():
            continue
        rel = path.relative_to(STAGE).as_posix()
        if rel == 'package-manifest.json':
            continue
        if path.suffix.lower() in blocked_suffixes or path.name.lower() in blocked_names or path.name.endswith('_code.dll'):
            raise ValueError('Forbidden personal/game file in package: ' + rel)
        if rel.startswith(('FUA3_data/', 'MUA3_data/', 'cache/', 'save-backups/', 'setup-work/', 'local-build-')):
            raise ValueError('Generated game/user data in package: ' + rel)
        with path.open('rb') as f:
            header = f.read(4)
        if header in (b'NSO0', b'NRO0', b'NCA3', b'NCA2'):
            raise ValueError('Game-container header in package: ' + rel)
        # every file, programs included: a build can carry its source paths (0.6's FUA3.exe named the home folder)
        content = path.read_bytes().lower()
        if any(p in content or p.decode().encode('utf-16-le') in content for p in MACHINE_PATHS):
            raise ValueError('Development-machine path in package: ' + rel)
        digest = hashlib.file_digest(path.open('rb'), 'sha256').hexdigest()
        entries.append({'path': rel, 'bytes': path.stat().st_size, 'sha256': digest})
    return entries


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--stage', type=Path, default=STAGE)
    parser.add_argument('--output', type=Path, default=OUT)
    parser.add_argument('--version', default='0.3')
    args = parser.parse_args()
    STAGE = args.stage.resolve(); OUT = args.output.resolve()
    entries = audit()
    report = {'version': args.version, 'game_files_included': False, 'keys_included': False, 'user_saves_included': False,
              'translated_game_code_included': False, 'files': entries}
    manifest = STAGE / 'package-manifest.json'
    manifest.write_text(json.dumps(report, indent=2), encoding='utf-8')
    archive = OUT / ('FUA3-%s.zip' % args.version)
    with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED, compresslevel=6, allowZip64=True) as z:
        for path in sorted(STAGE.rglob('*')):
            if path.is_file():
                z.write(path, 'FUA3-%s/' % args.version + path.relative_to(STAGE).as_posix())
    with zipfile.ZipFile(archive) as z:
        bad = z.testzip()
        if bad:
            raise ValueError('ZIP integrity check failed: ' + bad)
        if len(z.infolist()) != len(entries) + 1:
            raise ValueError('ZIP entry count changed unexpectedly.')
    with archive.open('rb') as stream:
        digest = hashlib.file_digest(stream, 'sha256').hexdigest()
    (OUT / (archive.name + '.sha256')).write_text(digest + '  ' + archive.name + '\n')
    print(json.dumps({'archive': str(archive), 'bytes': archive.stat().st_size, 'sha256': digest, 'files': len(entries) + 1, 'audit': 'passed', 'zip_integrity': 'passed'}, indent=2))
