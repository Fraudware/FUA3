from pathlib import Path
import io
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
from types import SimpleNamespace
ROOT = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(ROOT / 'outputs/release/FUA3/tools/importer'))
import import_packages as imp


class ImportChecks(unittest.TestCase):
    def test_complete_import_is_reused_for_unchanged_inputs(self):
        with tempfile.TemporaryDirectory(dir=Path(__file__).parent) as temp:
            root = Path(temp)
            base, update, keys = (root / p for p in ('base.xci','update.nsp','prod.keys'))
            for p in (base,update,keys): p.write_bytes(b'synthetic fixture')
            output = root / 'import'; (output / 'merged').mkdir(parents=True); (output / 'romfs/DATA').mkdir(parents=True)
            (output / 'romfs/DATA/test').write_bytes(b'abc')
            inputs = {label: {'path':str(p.resolve()), 'bytes':p.stat().st_size, 'modified_ns':p.stat().st_mtime_ns} for label,p in (('base',base),('update',update))}
            import json
            (output / 'import-state.json').write_text(json.dumps({'complete':True,'inputs':inputs}))
            (output / 'merged/index.json').write_text(json.dumps({'files':[{'path':'DATA/test','size':3}]}))
            with patch.object(imp.ac, 'extract_exefs', side_effect=AssertionError('must reuse')):
                self.assertEqual(imp.prepare(base,update,keys,output),output)

    def test_integrity_tags_retained_without_hashes_or_key_diagnostics(self):
        raw = '\n'.join('Level %d (GOOD): %s' % (i, 'a' * 64) for i in range(6)).encode()
        with patch.object(imp.subprocess, 'run', return_value=SimpleNamespace(stdout=raw, stderr=b'', returncode=0)):
            code, output = imp.run_hactool([], {})
        self.assertEqual(code, 0)
        self.assertEqual(output.count('(GOOD)'), 6)
        self.assertNotIn('a' * 32, output)

    def test_unsafe_romfs_paths_rejected(self):
        for value in ('../bad', '/absolute', 'folder/file:stream', 'NUL.txt', 'folder/trailing.', 'x\\y'):
            with self.subTest(value=value), self.assertRaises(ValueError): imp.safe_relative(value)

    def test_extract_uses_verified_offsets(self):
        with tempfile.TemporaryDirectory(dir=Path(__file__).parent) as temp:
            root = Path(temp); image = root / 'image'; image.write_bytes(b'prefixPAYLOADsuffix')
            imp.extract_romfs_image(image, [{'path': 'DATA/test.bin', 'offset': 6, 'size': 7}], root / 'out')
            self.assertEqual((root / 'out/DATA/test.bin').read_bytes(), b'PAYLOAD')

    def test_wrong_title_and_update_rejected(self):
        with self.assertRaises(ValueError): imp.program_nca([({'content_type': 0, 'title_id': '0000000000000000'}, b'')])
        with self.assertRaises(ValueError): imp.program_nca([({'content_type': 0, 'title_id': '010060700AC50000'}, b'')], update=True)

    def test_container_rejects_truncated_xci(self):
        with self.assertRaises(ValueError): imp.container_entries(io.BytesIO(bytes(512)), 512)


if __name__ == '__main__': unittest.main()
