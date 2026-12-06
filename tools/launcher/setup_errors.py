"""Plain-language reasons for a stopped setup.

Setup's checks (setup_game.py, the importer, the game import) raise exact, technical errors. explain() turns each into
what happened and what the player can do, in a line or two. setup_game.py prints the original as a "Details:" line in
setup.log (for bug reports) and the explanation as the "Setup stopped:" line the launcher and RecompLauncher show.
ASCII only: the launcher shows it in an ANSI message box.
"""
import errno
import re
from pathlib import Path

REPORT = 'Press REPORT A PROBLEM in the launcher and send the report, so we can fix it.'
REDUMP = 'Dump it again with nxdumptool with "Remove console specific data" turned on, then choose the new file.'
COPY_AGAIN = 'Copy your base game and update again (or dump them again from your Switch), then run setup again.'

# Already written for players: shown as they are.
PLAIN = re.compile(r'^(Close the game|More than one|Select your own Expansion Pass|The Expansion Pass|Install your game files'
                   r'|Select the exported save|Choose the one exported|Unsupported save layout|Use real exported save'
                   r'|This folder is already the active PC save|Package validation needs|That file is |Choose your |Choose the 4\.0\.1'
                   r"|Choose your Switch's)")

# (pattern, explanation), first match wins: the specific causes before the broad "damaged" one.
RULES = [
    (r'[Pp]ersonalized',
     'This game was bought on the eShop and is still locked to your Switch. ' + REDUMP),
    (r'No matching common ticket|Missing common ticket|requires its decrypted title key',
     'Your game file is missing the ticket that unlocks it. ' + REDUMP),
    (r'Conflicting (NSP |common )?tickets',
     'Your game file holds two different unlock tickets for the same game. ' + REDUMP),
    (r'Select your own prod\.keys|Keys file not found',
     'No prod.keys was chosen. In Game Setup, choose the prod.keys dumped from your own Switch.'),
    (r'header_key|in prod\.keys|Invalid key encoding|must be 16 bytes|check prod\.keys|title\.keys',
     "Your prod.keys doesn't fit this game or is incomplete. Dump prod.keys again from your Switch (after updating "
     'it to its latest system version) and choose that file.'),
    (r'NSZ|XCZ|[Cc]ompressed',
     "Compressed game files (NSZ or XCZ) can't be used. Decompress them first, or dump the game again as a normal NSP "
     'or XCI.'),
    (r'No game was selected|Select both your base game',
     'Choose your files first: in Game Setup pick your base game (XCI or NSP), the 4.0.1 update NSP and your '
     'prod.keys, then press Install.'),
    (r'XCI is not supported|Update must be an NSP',
     'The 4.0.1 update has to be an NSP file. Dump the update from your Switch as an NSP and choose that.'),
    (r'4\.0\.1 update|update package|not an Astral Chain update|^Update \S+: |matches no supported version',
     "That update isn't the 4.0.1 update of Marvel Ultimate Alliance 3. Choose the 4.0.1 update NSP (the game's "
     'latest update).'),
    (r'Expected one Program NCA|Expected exactly one MUA3 Program NCA|not Astral Chain 1\.0\.0|does not identify as MUA3'
     r'|Expected an NSP|contains another title',
     "That file isn't the Marvel Ultimate Alliance 3 base game on its own (it may be another game, an update, or "
     'several titles packed into one file). Choose the MUA3 base game, as an XCI or NSP.'),
    (r'exefs/main and exefs/main\.npdm|complete merged romfs|Choose an extracted, merged',
     "That folder isn't an extracted MUA3 4.0.1 game. Choose your base game and 4.0.1 update files instead (and "
     'your prod.keys).'),
    (r'Unsupported game version|original MUA3 4\.0\.1 executable|data table is missing or different|event table'
     r'|reward layout|Extracted files differ',
     "Your game files aren't an unmodified MUA3 4.0.1. Use a clean dump of the base game and the 4.0.1 update, "
     'without mods.'),
    (r'Base game not found|Update not found|That file is gone',
     'A file setup needs was moved or deleted. In Game Setup, choose your base game, update and prod.keys again.'),
    (r'hactool not found|No module named',
     'Part of FUA3 is missing. Download FUA3 again, extract it to a new folder and run setup there.'),
    (r'linked|setup-work folder|escapes the install folder',
     "Setup can't write into this folder safely. Extract FUA3 to a new, normal folder (not a link, OneDrive or "
     'Program Files) and run setup there.'),
    (r'Building the game code did not finish|compile|linker|gcc|clang',
     'Building the game for your PC failed. ' + REPORT),
    (r'damaged|incomplete|[Tt]runcated|ends early|ended before|hash|Read past|IVFC|BKTR|out of bounds|bounds'
     r'|mismatch|merge failed|Invalid|Unsafe|Duplicate|Overlapping|cyclic|RomFS|ExeFS|NCA|PFS0|partition'
     r'|Unexpected original',
     "One of your game files is damaged or didn't copy completely. " + COPY_AGAIN),
]
RULES = [(re.compile(p), text) for p, text in RULES]


def explain(exc):
    """What the player sees for exception `exc` (or an error message string)."""
    message = str(exc).strip()
    if isinstance(exc, MemoryError):
        return 'Your PC ran out of memory during setup. Close other programs and run setup again.'
    if isinstance(exc, KeyboardInterrupt):
        return 'Setup was stopped before it finished. Run it again to continue.'
    if isinstance(exc, OSError) and not isinstance(exc, (FileNotFoundError,)):
        if exc.errno == errno.ENOSPC or getattr(exc, 'winerror', None) in (39, 112):
            return "There isn't enough free disk space. Free up about 25 GB on the drive where FUA3 is, then run setup again."
        if isinstance(exc, PermissionError) or getattr(exc, 'winerror', None) in (5, 32, 33):
            return ('Windows blocked setup from using a file. Close the game and anything else that may have it open, '
                    "make sure FUA3 isn't in Program Files or OneDrive, then run setup again. If your antivirus "
                    'blocked it, allow the FUA3 folder.')
    if isinstance(exc, FileNotFoundError):
        return 'A file setup needs was moved or deleted. In Game Setup, choose your base game, update and prod.keys again.'
    if getattr(exc, 'path', None) is not None and type(exc).__name__ == 'DamagedFile':
        return ("Your file %s is damaged or didn't copy completely. Copy it again (or dump it again from your Switch), "
                'then run setup again.' % Path(exc.path).name)
    space = re.search(r'Need (\d+) GiB free', message)
    if space or 'No space left' in message:
        need = space.group(1) if space else '25'
        return "There isn't enough free disk space. Setup needs about %s GB free on the drive where FUA3 is. Free up " \
               'space, then run setup again.' % need
    if not message:
        return "Setup couldn't finish. " + REPORT
    if PLAIN.match(message):
        return message
    for pattern, text in RULES:
        if pattern.search(message):
            return text
    return "Setup couldn't finish. " + REPORT
