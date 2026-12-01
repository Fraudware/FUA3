"""Synthetic save-import checks: never open the owner's save or start the game."""
import importlib.util
from pathlib import Path
import tempfile
import unittest
import os
import ctypes

spec = importlib.util.spec_from_file_location('setup_game', Path(__file__).with_name('setup_game.py'))
setup = importlib.util.module_from_spec(spec); spec.loader.exec_module(setup)


class SaveImportTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(dir=Path(__file__).parent); self.root = Path(self.temp.name)
        setup.ROOT = self.root; setup.DATA = self.root / 'data'
        setup.require_game_closed = lambda: None
        self.source = self.root / 'switch-export'; self.source.mkdir()
        (self.source / 'save00').write_bytes(b'S' * 755712)
        (self.source / 'savedatainfo').write_bytes(b'I' * 180)

    def tearDown(self):
        self.temp.cleanup()

    def test_import_preserves_original_and_backs_up_pc_save(self):
        target = setup.DATA / 'save/user'; target.mkdir(parents=True)
        (target / 'save00').write_bytes(b'old save')
        (target / 'savedatainfo').write_bytes(b'old info')
        setup.import_save(self.source)
        self.assertEqual((target / 'save00').read_bytes(), (self.source / 'save00').read_bytes())
        backup = next((self.root / 'save-backups').iterdir())
        self.assertEqual((backup / 'save00').read_bytes(), b'old save')
        self.assertEqual((self.source / 'savedatainfo').stat().st_size, 180)

    def test_wrong_save_rejected_without_changing_pc_save(self):
        target = setup.DATA / 'save/user'; target.mkdir(parents=True)
        (target / 'save00').write_bytes(b'keep this')
        (self.source / 'savedatainfo').write_bytes(b'bad')
        with self.assertRaises(ValueError): setup.import_save(self.source)
        self.assertEqual((target / 'save00').read_bytes(), b'keep this')
        self.assertFalse((self.root / 'save-backups').exists())

    def test_first_import_creates_pc_save(self):
        setup.import_save(self.source)
        self.assertEqual((setup.DATA / 'save/user/save00').stat().st_size, 755712)
        self.assertFalse((self.root / 'save-backups').exists())

    def test_wrong_game_version_rejected(self):
        game = self.root / 'wrong-game'; (game / 'exefs').mkdir(parents=True)
        (game / 'exefs/main').write_bytes(b'NSO0' + bytes(100))
        (game / 'exefs/main.npdm').write_bytes(b'META')
        with self.assertRaisesRegex(ValueError, 'Unsupported game version'):
            setup.validate_game(game)


class FileDiscoveryTests(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory(dir=Path(__file__).parent)
        self.root=Path(self.temp.name);setup.ROOT=self.root

    def tearDown(self):
        self.temp.cleanup()

    def file(self,relative):
        path=self.root/relative;path.parent.mkdir(parents=True,exist_ok=True);path.touch();return path

    def check(self,kind,expected):
        found=setup.local_candidates(kind)
        self.assertEqual(set(found),set(expected))
        library=os.environ.get('MUA3_DISCOVERY_TEST_DLL')
        if library:
            native=ctypes.CDLL(library);native.detect_at.argtypes=[ctypes.c_char_p,ctypes.c_int,ctypes.c_void_p]
            output=ctypes.create_string_buffer(520)
            count=native.detect_at(str(self.root).encode('mbcs'),('base','update','dlc','keys','game').index(kind),output)
            self.assertEqual(count,len(expected))
            self.assertEqual(Path(output.value.decode('mbcs')).resolve() if output.value else None,expected[0].resolve() if len(expected)==1 else None)

    def test_packages_in_root_and_nested_gamefiles_match_native(self):
        base=self.file('owned.XCI');update=self.file('gamefiles/Update/patch [UPD].NSP');dlc=self.file('gamefiles/Extras/Expansion Pass.nsp')
        self.check('base',[base]);self.check('update',[update]);self.check('dlc',[dlc])

    def test_title_id_names(self):
        update=self.file('gamefiles/010060700AC50800.nsp');dlc=self.file('gamefiles/010060700AC51001.nsp')
        self.check('update',[update]);self.check('dlc',[dlc]);self.check('base',[])

    def test_stale_package_path_falls_back_to_discovery(self):
        base=self.file('gamefiles/owned.xci')
        (self.root/'launcher-setup.ini').write_text('[Files]\nbase=Z:\\no-longer-present.xci\n')
        self.assertEqual(setup.selected_package('base'),base)

    def test_stale_keys_path_does_not_hide_local_file(self):
        keys=self.file('gamefiles/Keys/prod.keys')
        (self.root/'launcher-setup.ini').write_text('[Files]\nkeys=Z:\\no-longer-present.keys\n')
        self.assertEqual(setup.configured('keys'),keys);self.check('keys',[keys])

    def test_ambiguous_files_are_not_guessed(self):
        first=self.file('gamefiles/first.xci');second=self.file('gamefiles/second.xci')
        self.check('base',[first,second]);self.assertIsNone(setup.selected_package('base'))

    def test_explicit_valid_selection_wins(self):
        first=self.file('gamefiles/first.xci');self.file('gamefiles/second.xci')
        (self.root/'launcher-setup.ini').write_text('[Files]\nbase='+str(first)+'\n')
        self.assertEqual(setup.selected_package('base'),first)

    def test_merged_folder_detected_without_scanning_assets(self):
        self.file('gamefiles/Merged/exefs/main');(self.root/'gamefiles/Merged/romfs').mkdir()
        self.file('gamefiles/Merged/romfs/not-a-package.xci')
        self.check('game',[self.root/'gamefiles/Merged']);self.check('base',[])
        self.assertEqual(setup.configured('game'),self.root/'gamefiles/Merged')

    def test_scan_does_not_escape_scope_or_depth(self):
        self.file('unrelated/hidden.xci');self.file('gamefiles/one/two/three/too-deep.xci')
        self.check('base',[])

    def test_keys_at_root_and_keys_folder(self):
        first=self.file('prod.keys');second=self.file('keys/prod.keys')
        self.check('keys',[first,second]);self.assertIsNone(setup.configured('keys'))

    def test_launcher_root_can_also_be_extracted_game(self):
        self.file('exefs/main');(self.root/'romfs').mkdir();keys=self.file('prod.keys')
        self.check('game',[self.root]);self.check('keys',[keys])


if __name__ == '__main__': unittest.main()
