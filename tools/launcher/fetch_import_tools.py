"""Fetch public, hash-checked tool dependencies; never access player data/keys."""
from pathlib import Path
import hashlib
import json
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[4]
BUILD = ROOT / 'outputs/release/build-tools'
SITE = ROOT / 'outputs/release/FUA3/tools/site-packages'
BUILD.mkdir(parents=True, exist_ok=True); SITE.mkdir(parents=True, exist_ok=True)

def extract(archive, target):
    with zipfile.ZipFile(archive) as z:
        for item in z.infolist():
            if not (target / item.filename).resolve().is_relative_to(target.resolve()):
                raise ValueError('Unsafe dependency archive path')
        z.extractall(target)

pins = []
for package, version in (('cryptography','50.0.2'), ('cffi','2.1.1'), ('pycparser','3.12')):
    with urllib.request.urlopen('https://pypi.org/pypi/' + package + '/' + version + '/json') as response:
        info = json.load(response)
    wheels = [x for x in info['urls'] if x['filename'].endswith('.whl') and
              ('py3-none-any' in x['filename'] or 'py2.py3-none-any' in x['filename'] or
               'cp314-cp314-win_amd64' in x['filename'] or
               ('win_amd64' in x['filename'] and '-abi3-' in x['filename'] and
                any(('cp' + str(v) + '-') in x['filename'] for v in (37, 38, 39, 310, 311, 312, 313))))]
    if not wheels:
        raise ValueError('No compatible Windows x64 Python 3.14 wheel for ' + package)
    wheel = sorted(wheels, key=lambda x: x['filename'])[-1]
    path = BUILD / wheel['filename']
    urllib.request.urlretrieve(wheel['url'], path)
    if hashlib.sha256(path.read_bytes()).hexdigest() != wheel['digests']['sha256']:
        raise ValueError('Dependency hash mismatch')
    extract(path, SITE)
    pins.append({'package': package, 'version': info['info']['version'], 'filename': wheel['filename'], 'sha256': wheel['digests']['sha256']})
    print(package, info['info']['version'], flush=True)

commit = '1d64a83450e025622f3468c28fc4164dad2c5ef6'
archive = BUILD / 'hactool-source.zip'
urllib.request.urlretrieve('https://codeload.github.com/SciresM/hactool/zip/' + commit, archive)
extract(archive, BUILD)
(BUILD / 'dependency-pins.json').write_text(json.dumps(pins, indent=2))
print('Pinned hactool source downloaded.', flush=True)
