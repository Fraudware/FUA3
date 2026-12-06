"""setup_errors.explain: every known setup / importer error becomes a plain reason with what to do."""
import errno
import importlib.util
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location('setup_errors', Path(__file__).with_name('setup_errors.py'))
se = importlib.util.module_from_spec(spec)
spec.loader.exec_module(se)

# (error text as raised today, a phrase its explanation must hold)
CASES = [
    # the importer (astral_extract.py)
    ('Personalized NSP tickets are unsupported; a common ticket is required', 'eShop'),
    ('This pass has a personalized ticket: a common ticket is required', 'eShop'),
    ('The matching ticket is personalized; export its decrypted title key from your console.', 'eShop'),
    ('Missing common ticket for rights-managed NCA in the NSP', 'Remove console specific data'),
    ('Missing common ticket', 'Remove console specific data'),
    ('Conflicting NSP tickets', 'two different unlock tickets'),
    ('Conflicting common tickets', 'two different unlock tickets'),
    ('Missing header_key in prod.keys', 'prod.keys'),
    ('Missing titlekek_10 in prod.keys', 'prod.keys'),
    ('Missing key_area_key_application_0b in prod.keys', 'prod.keys'),
    ('Expected NCA3 (check prod.keys and the game file)', 'prod.keys'),
    ('Invalid key encoding at line 4', 'prod.keys'),
    ('header_key must be 16 bytes', 'prod.keys'),
    ('Keys file not found: C:/x/prod.keys', 'No prod.keys was chosen'),
    ('Expected an NSP (PFS0) game file; XCI is not supported', 'has to be an NSP'),
    ('Update must be an NSP', 'has to be an NSP'),
    ('Expected one Program NCA; updates, DLC and combined packages are unsupported', 'base game'),
    ('Expected Astral Chain (0100A6F00A520000); this file contains another title', 'base game'),
    ('The file is not an Astral Chain update', '4.0.1 update'),
    ('Update main 0123456789abcdef... matches no supported version (1.0.2)', '4.0.1 update'),
    ('Base game is not Astral Chain 1.0.0: main differ', 'base game'),
    ('Truncated NCA header', 'damaged'),
    ('Truncated input', 'damaged'),
    ('NCA size does not match container entry', 'damaged'),
    ('FS header hash mismatch', 'damaged'),
    ('ExeFS hash-table mismatch', 'damaged'),
    ('Unsupported IVFC layout', 'damaged'),
    ('hactool did not verify all six IVFC levels', 'damaged'),
    ('hactool merge failed; see C:/x/logs/merge.log', 'damaged'),
    ('Merged RomFS does not match 4.0.1: size 1, sha256 abcd...', 'damaged'),
    ('Source Program NCA changed; extract ExeFS again', 'damaged'),
    ('Extracted files differ from expected-v4.0.1.json: romfs. Copy the game files again from their source and retry.',
     'unmodified'),
    ('Need 19 GiB free in D:/FUA3', '19 GB free'),
    ('Base game not found: C:/x/base.nsp', 'moved or deleted'),
    ('Update not found: C:/x/up.nsp (set input.update in the config or pass --update)', 'moved or deleted'),
    ('hactool not found: tools/hactool.exe (run tools/build_hactool.py)', 'Download FUA3 again'),
    ('Invalid XCI header; compressed or split images are unsupported.', 'Compressed'),
    # the game import (fast_import.py, import_packages.py)
    ('The base game or update file is damaged or incomplete (game data block 12 fails its hash check).', 'damaged'),
    ('Game file ends early', 'damaged'),
    ('RomFS ended before its last file', 'damaged'),
    ('Expected exactly one MUA3 Program NCA in the selected base/update file.', 'base game'),
    ('The selected update is not a MUA3 update package.', '4.0.1 update'),
    ('Choose the MUA3 4.0.1 update. This executable build is unsupported.', '4.0.1 update'),
    ('Refusing a linked import destination. Extract the release to a new folder.', 'new, normal folder'),
    ('Truncated merged RomFS image.', 'damaged'),
    # setup_game.py
    ('Select your own prod.keys before importing encrypted game packages.', 'No prod.keys was chosen'),
    ('Select both your base game and the 4.0.1 update in Game Setup.', 'Choose your files first'),
    ('No game was selected. In Game Setup pick your base game (XCI or NSP), the 4.0.1 update NSP and prod.keys, '
     'then Install. Checked: C:/x', 'Choose your files first'),
    ('Unsupported game version. FUA3 requires the original MUA3 4.0.1 executable.', 'unmodified'),
    ('The merged 4.0.1 data table is missing or different. Use an unmodified complete dump.', 'unmodified'),
    ('Choose an extracted, merged 4.0.1 folder, not an XCI or NSP. Separate updates are not merged by this installer.',
     "isn't an extracted MUA3"),
    ('The game folder must contain exefs/main and exefs/main.npdm.', "isn't an extracted MUA3"),
    ('This dump does not identify as MUA3.', 'base game'),
    ('Setup refuses a linked data/save destination. Use a freshly extracted release folder.', 'new, normal folder'),
    ('Building the game code did not finish; the reason is above in this log.', 'REPORT A PROBLEM'),
    ('something nobody planned for', 'REPORT A PROBLEM'),
]

# Messages already written for players: kept word for word.
KEPT = [
    'Close the game before running setup or importing a save.',
    'Choose the one exported MUA3 backup folder directly containing save00 and savedatainfo.',
    'Unsupported save layout. Expected a 4.0.1 MUA3 save export; no PC save was changed.',
    'That file is the update. Choose your base game XCI or NSP.',
    "Choose your Switch's prod.keys.",
    'Choose the 4.0.1 update NSP.',
]


class DamagedFile(ValueError):   # the importer's own class: matched by name, with .path
    def __init__(self, path, detail):
        self.path = Path(path)
        super().__init__(f'{path} is damaged or incomplete ({detail}).')


class Explain(unittest.TestCase):
    def test_known_errors(self):
        for text, phrase in CASES:
            with self.subTest(text=text):
                self.assertIn(phrase, se.explain(ValueError(text)))

    def test_player_text_is_plain(self):
        for text, _ in CASES:
            out = se.explain(ValueError(text))
            with self.subTest(text=text):
                out.encode('ascii')   # the launcher's message box is ANSI
                for word in ('Astral Chain', 'NCA', 'IVFC', 'BKTR', 'hactool', 'PFS0', 'RomFS', 'ExeFS'):
                    self.assertNotIn(word, out)
                self.assertTrue(out.endswith('.'))

    def test_player_messages_kept(self):
        for text in KEPT:
            self.assertEqual(se.explain(ValueError(text)), text)

    def test_damaged_file_names_the_file(self):
        out = se.explain(DamagedFile(r'D:\games\MUA3 [base].nsp', 'its game data fails the hash check'))
        self.assertIn('MUA3 [base].nsp', out)
        self.assertNotIn(r'D:\games', out)

    def test_os_errors(self):
        self.assertIn('disk space', se.explain(OSError(errno.ENOSPC, 'No space left on device')))
        self.assertIn('Windows blocked', se.explain(PermissionError(errno.EACCES, 'Permission denied')))
        self.assertIn('moved or deleted', se.explain(FileNotFoundError(errno.ENOENT, 'No such file')))
        self.assertIn('out of memory', se.explain(MemoryError()))
        self.assertIn('REPORT A PROBLEM', se.explain(ValueError('')))


if __name__ == '__main__':
    unittest.main()
