"""Build only from the player's local decrypted 4.0.1 dump; import exported saves.
No game assets, generated guest code, key values or user saves belong in releases.
"""
from pathlib import Path
import argparse
import configparser
import ctypes
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import threading
import time
import uuid

ROOT = Path(__file__).absolute().parent.parent
DATA = ROOT / 'FUA3_data'
BUILD_ID = bytes.fromhex('E853C44FDF18B88F435925BA22EAD115')


def plain_reason(exc):
    """The player-facing reason for an error (setup_errors.py); the error's own text if that can't be loaded."""
    here = str(Path(__file__).absolute().parent)
    if here not in sys.path:
        sys.path.insert(0, here)   # (-I leaves the script's folder off the path)
    try:
        import setup_errors
        return setup_errors.explain(exc)
    except Exception:
        return str(exc)


def stopped(exc, write):
    """The end of a stopped setup in setup.log: the original error as a Details line (bug reports), then the plain
    reason as the 'Setup stopped:' line the launcher and RecompLauncher show."""
    plain = plain_reason(exc)
    if plain != str(exc).strip():
        write('Details (for bug reports): %s: %s' % (type(exc).__name__, exc))
    write('Setup stopped: ' + plain)


def extracted_folder(path):
    return path is not None and (path / 'exefs/main').is_file() and (path / 'romfs').is_dir()


def nsp_title(path):
    """Which MUA3 title an NSP holds, from the file names inside it (its ticket is named after the title ID):
    'base', 'update', 'dlc' or None (no ticket inside: the file name decides). Mirrors detect_files.inc."""
    try:
        with open(path, 'rb') as f:
            head = f.read(65536)
    except OSError:
        return None
    if head[:4] != b'PFS0':
        return None
    head = head.lower()
    for kind, tid in (('dlc', b'010060700ac51001'), ('update', b'010060700ac50800'), ('base', b'010060700ac50000')):
        if tid in head:
            return kind
    return None


def local_candidates(kind):
    """Mirror the native launcher: root files plus two levels under gamefiles."""
    def visit(folder, depth):
        if extracted_folder(folder):
            if kind == 'game':
                yield folder
                return
            if depth > 0:
                return
        if not folder.is_dir():
            return
        for path in folder.iterdir():
            if path.is_dir():
                if depth and not path.is_symlink() and not path.is_junction():
                    yield from visit(path, depth - 1)
            elif path.is_file() and kind != 'game':
                name, ext = path.name.lower(), path.suffix.lower()
                update = any(t in name for t in ('update', '[upd]', 'ac50800'))
                expansion = any(t in name for t in ('dlc', 'pass', 'ac51001'))
                title = nsp_title(path) if kind != 'keys' and ext in ('.nsp', '.ns0') else None
                if title:   # the title ID inside wins over the file name
                    update, expansion = title == 'update', title == 'dlc'
                match = (name == 'prod.keys') if kind == 'keys' else (
                    ext in ('.xci', '.xc0') or (ext in ('.nsp', '.ns0') and not update and not expansion)
                ) if kind == 'base' else ext == '.nsp' and (update if kind == 'update' else expansion)
                if match:
                    yield path
    roots = [(ROOT, 0), (ROOT / 'gamefiles', 2)]
    if kind == 'keys':
        roots.append((ROOT / 'keys', 0))
    return list(dict.fromkeys(path for folder, depth in roots for path in visit(folder, depth)))


def configured(key, default=''):
    if os.name == 'nt':
        buf = ctypes.create_unicode_buffer(32768)
        ctypes.windll.kernel32.GetPrivateProfileStringW('Files', key, str(default), buf, len(buf), str(ROOT / 'launcher-setup.ini'))
        value = buf.value
    else:
        c = configparser.ConfigParser(); c.read(ROOT / 'launcher-setup.ini')
        value = c.get('Files', key, fallback=str(default))
    selected = Path(value) if value else None
    if key in ('keys', 'game'):
        if (selected and selected.is_file()) if key == 'keys' else extracted_folder(selected):
            return selected
        choices = local_candidates(key)
        if len(choices) == 1:
            return choices[0]
        return None if key == 'keys' else selected
    return selected


def selected_package(key):
    configured_path = configured(key)
    if configured_path and configured_path.is_file():
        return configured_path
    choices = local_candidates(key)
    return choices[0] if len(choices) == 1 else None


def add_expansion_pass():
    require_game_closed(); refuse_linked_destination(DATA / 'aoc')
    dlc = selected_package('dlc')
    keys = configured('keys', ROOT / 'keys/prod.keys')
    if not dlc or not dlc.is_file() or not keys or not keys.is_file():
        raise ValueError('Select your own Expansion Pass NSP and prod.keys in Game Setup first.')
    sys.path.insert(0, str(ROOT / 'tools/importer'))
    import import_packages
    import_packages.install_dlc(dlc, keys, DATA)


def require_game_closed():
    if os.name == 'nt' and ctypes.windll.user32.FindWindowW('SwitchRecompWnd', None):
        raise ValueError('Close the game before running setup or importing a save.')


def refuse_linked_destination(path):
    for part in (path, *path.parents):
        if part == ROOT:
            break
        if part.is_symlink() or part.is_junction():
            raise ValueError('Setup refuses a linked data/save destination. Use a freshly extracted release folder.')


def validate_game(source):
    source = Path(source).resolve(strict=True)
    if not source.is_dir():
        raise ValueError('Choose an extracted, merged 4.0.1 folder, not an XCI or NSP. Separate updates are not merged by this installer.')
    main = source / 'exefs/main'
    if not main.is_file() or not (source / 'exefs/main.npdm').is_file():
        raise ValueError('The game folder must contain exefs/main and exefs/main.npdm.')
    with main.open('rb') as f:
        header = f.read(0x60)
    if len(header) < 0x60 or header[:4] != b'NSO0' or header[0x40:0x50] != BUILD_ID:
        raise ValueError('Unsupported game version. FUA3 requires the original MUA3 4.0.1 executable.')
    if not (source / 'romfs').is_dir() or not any((source / 'romfs').iterdir()):
        raise ValueError('The game folder needs its complete merged romfs directory.')
    table = source / 'romfs/DATA/DataBattlePass.bin'
    if not table.is_file() or hashlib.sha256(table.read_bytes()).hexdigest() != '3fff0f805246374fa3ebd4f458c7697b9aa46193b432b01a5cf4ff363a61aad0':
        raise ValueError('The merged 4.0.1 data table is missing or different. Use an unmodified complete dump.')
    return source


def make_events(romfs, destination):
    original = (romfs / 'DATA/DataBattlePass.bin').read_bytes()
    if len(original) != 7192:
        raise ValueError('Unsupported event table.')
    delivery = bytearray(original[:1792])
    for slot in (0, 1):
        struct.pack_into('<III', delivery, slot * 112 + 56, 1577836800 + slot * 86400, 2114380800, 2114380800)
    for track in range(4):
        for tier in range(1, 61):
            if track < 2 and tier <= 30:
                offset = 1792 + (track * 30 + tier - 1) * 60
                row = original[offset:offset + 60]
                if struct.unpack_from('<ii', row, 4) != (track, tier):
                    raise ValueError('Unexpected original event reward layout.')
            else:
                row = struct.pack('<15i', -1, track, tier, *([-1] * 12))
            delivery.extend(row)
    assert len(delivery) == 16192
    destination.mkdir(parents=True, exist_ok=True)
    (destination / 'DataDeliveryBattlePass_ver4.bin').write_bytes(delivery)
    shutil.copyfile(romfs / 'DATA/DataDepot.bin', destination / 'DataDeliveryDepot.bin')
    (destination / 'DataDeliveryMonthlyMission.bin').write_bytes(bytes(10400))


def cpu_flags():
    """Compiler flags for this PC's processor. With AVX2 (Intel since 2013, AMD since 2015) the game code is built for
    x86-64-v3 (AVX2 + FMA): its vector maths runs several numbers per instruction. Older processors get the plain
    build, which runs everywhere. MUA3_BUILD_FLAGS=plain forces the plain build."""
    if os.environ.get('MUA3_BUILD_FLAGS', '').lower() == 'plain':
        return []
    try:
        import ctypes
        PF_AVX2_INSTRUCTIONS_AVAILABLE = 40
        if ctypes.windll.kernel32.IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE):
            return ['-march=x86-64-v3']
    except (AttributeError, OSError):
        pass
    return []


def build_compiler():
    """The bundled clang (llvm-mingw) at -O1 when present - about 5x faster to compile the game code than gcc -O2 and
    as fast in play (measured 2026-11-09) - else the bundled gcc at -O2."""
    clang = ROOT / 'tools/recompiler/llvm/bin/clang.exe'
    if clang.is_file():
        return str(clang), '1'
    return str(ROOT / 'tools/recompiler/w64devkit/bin/gcc.exe'), '2'


def compile_jobs(cc):
    """One compile per hardware thread, as far as free memory allows (a chunk's compile peaks around 0.3 GB with
    clang -O1, more with gcc -O2), leaving 2 GB for Windows."""
    threads = os.cpu_count() or 2
    per_job = 0.4 if 'clang' in Path(cc).name.lower() else 0.8
    try:
        import ctypes
        class MEMSTAT(ctypes.Structure):
            _fields_ = [('dwLength', ctypes.c_ulong), ('dwMemoryLoad', ctypes.c_ulong), ('ullTotalPhys', ctypes.c_ulonglong),
                        ('ullAvailPhys', ctypes.c_ulonglong), ('ullTotalPageFile', ctypes.c_ulonglong),
                        ('ullAvailPageFile', ctypes.c_ulonglong), ('ullTotalVirtual', ctypes.c_ulonglong),
                        ('ullAvailVirtual', ctypes.c_ulonglong), ('ullAvailExtendedVirtual', ctypes.c_ulonglong)]
        m = MEMSTAT(); m.dwLength = ctypes.sizeof(MEMSTAT)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)):
            free_gb = m.ullAvailPhys / 2**30 - 2.0
            threads = min(threads, max(1, int(free_gb / per_job)))
    except (AttributeError, OSError):
        threads = min(threads, 4)
    return max(1, threads)


def link_data(source, data, say):
    """The game's exefs and romfs into the install: hard links when on the same drive (instant, no extra space; the game
    only reads these files), copies otherwise. Files already identical in place are left alone."""
    import filecmp
    linked = copied = 0
    for part in ('exefs', 'romfs'):
        src_root = Path(source) / part
        if not src_root.is_dir():
            continue
        for root, _dirs, names in os.walk(src_root):
            droot = Path(data) / part / Path(root).relative_to(src_root)
            droot.mkdir(parents=True, exist_ok=True)
            for n in names:
                s, d = Path(root) / n, droot / n
                if d.exists():
                    if os.path.samefile(s, d) or (d.stat().st_size == s.stat().st_size and filecmp.cmp(s, d, shallow=part == 'romfs')):
                        continue
                    d.unlink()
                try:
                    os.link(s, d); linked += 1
                except OSError:
                    shutil.copy2(s, d); copied += 1
    say('Game data in place: %d files linked, %d copied.' % (linked, copied))


def repair_controls():
    require_game_closed()
    refuse_linked_destination(DATA / 'prompts')
    if not (DATA / 'romfs/UI/screenlayout').is_dir():
        raise ValueError('Install your game files before restoring controller graphics.')
    import subprocess
    print('Generating the accepted controller icons, settings artwork and action text from your game files...', flush=True)
    subprocess.run([sys.executable, '-I', '-B', str(ROOT / 'tools/make_mua3_prompts.py'),
                    str(DATA / 'romfs'), str(DATA), str(ROOT / 'tools/controller-art')], check=True,
                   stdout=sys.stdout, stderr=sys.stderr)
    print('Controller graphics and text restored. Original RomFS unchanged.', flush=True)


def build_code(source):
    """Translate and compile the game's code from source/exefs into setup-work/FUA3_code.dll. Needs only the exefs,
    so the package import starts it while the game files are still unpacking (disk work and CPU work overlap)."""
    source = Path(source).resolve(strict=True)
    with (source / 'exefs/main').open('rb') as f:
        header = f.read(0x60)
    if len(header) < 0x60 or header[:4] != b'NSO0' or header[0x40:0x50] != BUILD_ID:
        raise ValueError('Unsupported game version. FUA3 requires the original MUA3 4.0.1 executable.')
    if str(ROOT / 'tools/recompiler') not in sys.path:
        sys.path.insert(0, str(ROOT / 'tools/recompiler'))
    import switchrecomp as swr
    import nxloader
    import codegen
    say = lambda text: print(text, flush=True)
    cc, opt = build_compiler()
    work = ROOT / 'setup-work'
    refuse_linked_destination(work)
    if source.is_relative_to(work.resolve()):
        raise ValueError('Choose your source game folder outside the reserved setup-work folder.')
    work.mkdir(exist_ok=True)
    say('Loading your own executable modules...')
    mods, npdm, romfs = nxloader.load_program(str(source))
    if nxloader.parse_npdm(npdm)['title_id'] != 0x010060700AC50000:
        raise ValueError('This dump does not identify as MUA3.')
    prog = codegen.Program(mods, [])
    say('Analyzing your game code...'); prog.analyze(say)
    # Quick build: the functions a play profile shows running often (and what they call) at full optimisation, the
    # rest at -O0 (about 3x faster to compile). finish_build() then rebuilds that rest at full optimisation in the
    # background and swaps it in while the game is closed. MUA3_BUILD_FULL=1 builds everything fully up front.
    hot_list = ROOT / 'tools/recompiler/mua3_hot.txt'
    quick = 'clang' in Path(cc).name.lower() and hot_list.is_file() and os.environ.get('MUA3_BUILD_FULL') != '1'
    hot = {'F_' + l.strip().upper() for l in hot_list.read_text().split() if l.strip()} if quick else None
    files = swr.gen_module(prog, mods, npdm, str(work), 'FUA3', 30000, say, hot=hot)
    jobs = compile_jobs(cc)
    extra = cpu_flags()
    say('Compiling your native game module with %d parallel jobs%s...' %
        (jobs, ' for your processor (AVX2)' if extra else ''))
    opt_for = (lambda src: '0' if os.path.basename(src).startswith('cold_') else opt) if quick else None
    objs = swr.compile_all(files, cc, opt, str(work), True, jobs, say, extra, opt_for=opt_for)
    module = work / 'FUA3_code.dll'
    swr.link_module(objs, cc, str(module), True, say)
    if quick:
        (work / 'finish-build.json').write_text(json.dumps(
            {'files': [os.path.basename(f) for f in files], 'cc': cc, 'opt': opt, 'extra': extra}, indent=2))
    return module


def game_running():
    return os.name == 'nt' and bool(ctypes.windll.user32.FindWindowW('SwitchRecompWnd', None))


def start_finish_build(folder):
    """The background full build: its own process (low priority, no window), so setup ends and Play is available."""
    flags = 0x00004000 | 0x08000000   # BELOW_NORMAL_PRIORITY_CLASS | CREATE_NO_WINDOW (a hidden console its compilers share)
    subprocess.Popen([sys.executable, '-I', '-B', str(ROOT / 'tools/setup_game.py'), '--finish-build', '--source', str(folder)],
                     cwd=str(ROOT), creationflags=flags, close_fds=True,
                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def finish_build(folder):
    """Rebuild a quick build's -O0 files at full optimisation (pausing while the game runs), link the full module and
    swap it in as FUA3_code.dll once the game is closed. Safe to stop at any point: finished objects are reused."""
    folder = Path(folder).resolve(strict=True)
    info = json.loads((folder / 'finish-build.json').read_text())
    lock = ROOT / 'finish-build.lock'
    if lock.exists() and time.time() - lock.stat().st_mtime < 6 * 3600:
        print('A background build is already running.', flush=True); return
    lock.write_text(str(os.getpid()))
    try:
        sys.path.insert(0, str(ROOT / 'tools/recompiler'))
        import switchrecomp as swr
        say = lambda text: print(time.strftime('%H:%M:%S ') + text, flush=True)

        def gate():
            while game_running():
                time.sleep(15)
            lock.touch()
        say('Optimising the rest of the game code in the background (pauses while you play)...')
        files = [str(folder / f) for f in info['files']]
        objs = swr.compile_all(files, info['cc'], info['opt'], str(folder), True, max(1, compile_jobs(info['cc'])), say,
                               info['extra'], gate=gate)
        full = folder / 'FUA3_code.full.dll'
        swr.link_module(objs, info['cc'], str(full), True, say)
        while True:   # swap only while the game is closed; a loaded DLL can't be replaced, so a failure just waits
            gate()
            try:
                os.replace(full, ROOT / 'FUA3_code.dll'); break
            except OSError:
                time.sleep(15)
        (folder / 'finish-build.json').rename(folder / 'finish-build.done.json')
        say('Fully optimised game code installed. It is used from your next launch.')
    finally:
        try: lock.unlink()
        except OSError: pass


def install(source, validate_only=False, module=None):
    """module: the code DLL already built while the import ran (None: build it here)."""
    source = validate_game(source)
    if validate_only:
        print('Compatible 4.0.1 source detected. No files changed.', flush=True); return
    require_game_closed()
    refuse_linked_destination(DATA / 'exefs')
    refuse_linked_destination(DATA / 'romfs')
    if source == DATA.resolve():
        raise ValueError('Choose your original extracted game folder, separate from the installed data folder.')
    say = lambda text: print(text, flush=True)
    if module is None:
        module = build_code(source)
    work = module.parent
    require_game_closed()
    say('Linking your own game data into place. Your original dump stays unchanged...')
    link_data(source, DATA, say)
    make_events(DATA / 'romfs', DATA / 'bcat/directories/DeliveryEvent')
    repair_controls()
    os.replace(module, ROOT / module.name)
    # All generated files remain local to this player's machine, never in the ZIP.
    (ROOT / 'installation.json').write_text(json.dumps({'version': '0.3', 'build_id': BUILD_ID.hex(), 'generated_locally': True}, indent=2))
    # Keep the generated source for debugging/rebuild; no recursive deletion.
    kept = ROOT / ('local-build-' + time.strftime('%Y%m%d-%H%M%S'))
    work.rename(kept)
    if (kept / 'finish-build.json').is_file():
        start_finish_build(kept)
        say('The rest of the game code is being optimised in the background; it pauses while you play and is used from a later launch.')
    say('Installation finished. Open the launcher and Play.')


def install_packages(base, update, keys, on_imported=None):
    """Import the player's base game and 4.0.1 update packages (decrypted here with their prod.keys) and install them.
    The game code builds in its own process while the game files unpack."""
    sys.path.insert(0, str(ROOT / 'tools/importer'))
    import import_packages
    built = {}

    def start_build(imported):   # called once the update's exefs is in place
        # its own process, writing into this setup.log: the translation is heavy Python, and in this process
        # it would hold up the unpacking that runs at the same time
        sys.stdout.flush()
        relay = isinstance(sys.stdout, PrepareOutput)   # (RecompLauncher's step: its lines become progress lines)
        built['proc'] = subprocess.Popen([sys.executable, '-I', '-B', str(ROOT / 'tools/setup_game.py'), '--build-code',
                                          '--source', str(imported)], cwd=str(ROOT), stdin=subprocess.DEVNULL,
                                         stdout=subprocess.PIPE if relay else sys.stdout,
                                         stderr=subprocess.STDOUT if relay else sys.stdout, creationflags=0x08000000,
                                         **({'text': True, 'encoding': 'utf-8', 'errors': 'replace'} if relay else {}))
        if relay:
            def pump(stream=built['proc'].stdout, out=sys.stdout):
                for line in stream:
                    out.write(line)
            threading.Thread(target=pump, daemon=True).start()
    try:
        source = import_packages.prepare(base, update, keys, ROOT / 'local-import', on_exefs=start_build)
    except BaseException:
        if 'proc' in built: built['proc'].kill()
        raise
    if on_imported:
        on_imported()
    if 'proc' in built:
        if built['proc'].wait():
            raise ValueError('Building the game code did not finish; the reason is above in this log.')
        built['module'] = ROOT / 'setup-work/FUA3_code.dll'
    install(source, False, built.get('module'))


# ---- RecompLauncher's setup step (recomplauncher.json "prepare"): no window, files from the arguments, progress lines
# on stdout. Only used with --prepare; the FUA3 Launcher's own Game Setup is unchanged.

class WrongInput(Exception):
    """A file the player picked is the wrong one: RecompLauncher marks that row (input id) with the reason."""
    def __init__(self, input_id, reason):
        super().__init__(reason); self.input_id = input_id


class PrepareOutput:
    """setup.log gets every line; RecompLauncher gets each line as 'progress <fraction> <text>'."""
    def __init__(self, console, log):
        self.console, self.log, self.fraction, self.part = console, log, 0.0, ''
        self.lock = threading.Lock()   # (the code build's lines arrive from a second thread)

    def write(self, text):
        with self.lock:
            self.log.write(text)
            self.part += text
            while '\n' in self.part:
                line, self.part = self.part.split('\n', 1)
                line = line.strip()
                if line:
                    self.console.write('progress %.2f %s\n' % (self.fraction, line)); self.console.flush()
        return len(text)

    def flush(self):
        self.log.flush(); self.console.flush()

    def fileno(self):   # a child process given this as its output writes straight into setup.log
        return self.log.fileno()

    def raw(self, line):   # a line RecompLauncher reads as it is (the reason a setup stopped, wrong-input)
        self.log.write(line + '\n'); self.log.flush()
        self.console.write(line + '\n'); self.console.flush()


def step(fraction, text):
    out = sys.stdout
    if isinstance(out, PrepareOutput):
        out.fraction = fraction
    print(text, flush=True)


def code_version():
    """What the built game code depends on: this release's game exe and the recompiler it ships. RecompLauncher runs the
    setup step again after every update; the same value means the code in place is current."""
    h = hashlib.sha256()
    recompiler = ROOT / 'tools/recompiler'
    for path in [ROOT / 'FUA3.exe', recompiler / 'mua3_hot.txt', *sorted(recompiler.glob('*.py')),
                 *sorted((recompiler / 'runtime').glob('*'))]:
        if path.is_file():
            h.update(path.name.encode() + b'\0'); h.update(path.read_bytes())
    return h.hexdigest()[:16]


def installed_code_version():
    try:
        return json.loads((ROOT / 'installation.json').read_text()).get('code_version')
    except (OSError, ValueError):
        return None


def game_data_ready():
    try:
        validate_game(DATA); return True
    except (OSError, ValueError):
        return False


def clean_leftover_run():
    """A setup step that was stopped can leave a background optimisation, its lock and a half-built code folder: end
    the first, remove the other two. A new build would otherwise race the old one for FUA3_code.dll."""
    lock = ROOT / 'finish-build.lock'
    if lock.is_file():
        try:
            pid = int(lock.read_text().strip() or '0')
        except (OSError, ValueError):
            pid = 0
        if pid and os.name == 'nt':
            subprocess.run(['taskkill', '/PID', str(pid), '/T', '/F'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try: lock.unlink()
        except OSError: pass
    work = ROOT / 'setup-work'
    if work.is_dir() and not work.is_symlink() and not work.is_junction():
        shutil.rmtree(work, ignore_errors=True)


def resume_finish_build():
    """The background optimisation of the newest build, if it was stopped before it finished."""
    if (ROOT / 'finish-build.lock').exists():
        return
    builds = sorted(p for p in ROOT.glob('local-build-*') if (p / 'finish-build.json').is_file())
    if builds:
        start_finish_build(builds[-1])


def make_app_icon():
    """The window and taskbar icon from the player's own key art (the FUA3 Launcher makes it after its Game Setup)."""
    try:
        subprocess.run([sys.executable, '-I', '-B', str(ROOT / 'tools/make_steam_art.py'), '--icon', str(DATA / 'romfs'),
                        str(ROOT / 'cache/fua3.ico')], cwd=str(ROOT), stdout=sys.stdout, stderr=sys.stdout,
                       creationflags=0x08000000 if os.name == 'nt' else 0)
    except OSError:
        pass


def check_package(path, expected, input_id, what):
    if not path.is_file():
        raise WrongInput(input_id, 'That file is gone. Choose ' + what + ' again.')
    title = nsp_title(path) if path.suffix.lower() in ('.nsp', '.ns0') else None
    names = {'base': 'the base game', 'update': 'the update', 'dlc': 'the Expansion Pass'}
    if title and title != expected:
        raise WrongInput(input_id, 'That file is %s. Choose %s.' % (names[title], what))


def prepare(game, update, dlc, keys):
    """RecompLauncher's setup step. Builds only what is missing or out of date: with the game data in place and the
    game code built by this release, it ends at once; with the data in place it rebuilds the code from it (no copy
    needed); otherwise it installs from the player's copy (an extracted 4.0.1 folder, or base + update with keys)."""
    require_game_closed()
    version = code_version()
    if dlc:
        check_package(dlc, 'dlc', 'dlc', 'your Expansion Pass NSP')
    have_data = game_data_ready()
    if have_data and installed_code_version() == version and (ROOT / 'FUA3_code.dll').is_file():
        add_dlc(dlc, keys)
        resume_finish_build()
        step(1, 'Already built'); return
    clean_leftover_run()
    (ROOT / 'installation.json').unlink(missing_ok=True)   # written again only once this build has finished
    if have_data:
        step(0.05, 'Building the game code from your installed game data (no copy needed)...')
        module = build_code(DATA)
        step(0.85, 'Restoring the controller graphics...')
        repair_controls()
        os.replace(module, ROOT / module.name)
        work = module.parent
        kept = ROOT / ('local-build-' + time.strftime('%Y%m%d-%H%M%S'))
        work.rename(kept)
        if (kept / 'finish-build.json').is_file():
            start_finish_build(kept)
    elif game is None:
        raise WrongInput('game', 'Choose your game: an XCI or NSP with the 4.0.1 update and prod.keys, or an extracted 4.0.1 folder.')
    elif game.is_dir():
        try:
            validate_game(game)
        except ValueError as e:
            raise WrongInput('game', str(e))
        step(0.05, 'Installing from your extracted game folder...')
        install(game)
    else:
        check_package(game, 'base', 'game', 'your base game XCI or NSP')
        if update is None:
            raise WrongInput('update', 'Choose the 4.0.1 update NSP.')
        check_package(update, 'update', 'update', 'the 4.0.1 update NSP')
        if keys is None or not keys.is_file():
            raise WrongInput('prod', "Choose your Switch's prod.keys.")
        step(0.05, 'Importing your game: decrypting it with your keys and applying the update...')
        try:
            install_packages(game, update, keys, on_imported=lambda: step(0.7, 'Game files unpacked. Finishing the game code...'))
        except ValueError as e:
            if 'update' in str(e).lower() and '4.0.1' in str(e):
                raise WrongInput('update', str(e))
            raise
    step(0.92, 'Adding the extras...')
    add_dlc(dlc, keys)
    make_app_icon()
    info = json.loads((ROOT / 'installation.json').read_text()) if (ROOT / 'installation.json').is_file() else {
        'version': '0.3', 'build_id': BUILD_ID.hex(), 'generated_locally': True}
    info['code_version'] = version
    (ROOT / 'installation.json').write_text(json.dumps(info, indent=2))
    step(1, 'Ready to play')


def add_dlc(dlc, keys):
    if not dlc:
        return
    if (DATA / 'aoc/010060700ac51001/romfs.bin').exists():
        return
    if keys is None or not keys.is_file():
        raise WrongInput('prod', "The Expansion Pass NSP needs your Switch's prod.keys.")
    step(0.94, 'Installing your Expansion Pass...')
    refuse_linked_destination(DATA / 'aoc')
    sys.path.insert(0, str(ROOT / 'tools/importer'))
    import import_packages
    import_packages.install_dlc(dlc, keys, DATA)


def save_files(source):
    source = Path(source).resolve(strict=True)
    if not source.is_dir():
        raise ValueError('Select the exported save folder, not an encrypted NAND image or ZIP.')
    candidates = [p for p in (source, source / 'user', source / 'save/user') if (p / 'save00').is_file() and (p / 'savedatainfo').is_file()]
    if len(candidates) != 1:
        raise ValueError('Choose the one exported MUA3 backup folder directly containing save00 and savedatainfo.')
    src = candidates[0]
    # Only the known 4.0.1 layout is accepted. This is not a checksum/authenticity check.
    if (src / 'save00').stat().st_size != 755712 or (src / 'savedatainfo').stat().st_size != 180:
        raise ValueError('Unsupported save layout. Expected a 4.0.1 MUA3 save export; no PC save was changed.')
    if any(p.is_symlink() for p in (src, src / 'save00', src / 'savedatainfo')):
        raise ValueError('Use real exported save files, not symbolic links.')
    return src


def import_save(source):
    require_game_closed()
    src = save_files(source)
    dest = DATA / 'save/user'
    refuse_linked_destination(dest)
    if src == dest.resolve():
        raise ValueError('This folder is already the active PC save. Choose a Switch backup instead.')
    dest.parent.mkdir(parents=True, exist_ok=True)
    stage = dest.parent / ('import-' + uuid.uuid4().hex)
    stage.mkdir()
    for name in ('save00', 'savedatainfo'):
        shutil.copyfile(src / name, stage / name)
    require_game_closed()
    backup = None
    if dest.exists():
        backups = ROOT / 'save-backups'; backups.mkdir(exist_ok=True)
        backup = backups / ('before-import-' + time.strftime('%Y%m%d-%H%M%S') + '-' + uuid.uuid4().hex[:6])
        dest.rename(backup)
    try:
        stage.rename(dest)
    except BaseException:
        if backup is not None:
            backup.rename(dest)
        raise
    print('Switch save imported. Previous PC save is preserved in save-backups.' if backup else 'Switch save imported. No previous PC save existed.', flush=True)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--install', action='store_true'); p.add_argument('--import-save', action='store_true')
    p.add_argument('--validate-only', action='store_true'); p.add_argument('--install-dlc', action='store_true')
    p.add_argument('--repair-controls', action='store_true'); p.add_argument('--finish-build', action='store_true')
    p.add_argument('--build-code', action='store_true')
    p.add_argument('--source', type=Path)
    # RecompLauncher's setup step: --prepare --game=<XCI/NSP or extracted folder> [--update=<NSP>] [--dlc=<NSP>]
    # [--prod-keys=<prod.keys>]
    p.add_argument('--prepare', action='store_true')
    p.add_argument('--game', type=Path); p.add_argument('--update', type=Path); p.add_argument('--dlc', type=Path)
    p.add_argument('--prod-keys', type=Path)
    args = p.parse_args()
    if args.prepare:
        prepare(args.game, args.update, args.dlc, args.prod_keys)
    elif args.build_code:
        build_code(args.source)
    elif args.finish_build:
        finish_build(args.source)
    elif args.import_save:
        import_save(args.source or configured('save_source'))
    elif args.install_dlc:
        add_expansion_pass()
    elif args.repair_controls:
        repair_controls()
    else:
        refuse_linked_destination(DATA / 'exefs')
        refuse_linked_destination(DATA / 'romfs')
        source = args.source or configured('game', ROOT / 'gamefiles')
        base, update = selected_package('base'), selected_package('update')
        use_folder = str(configured('use_folder', '0')) == '1' or (extracted_folder(source) and not (base and update))
        if use_folder and args.source is None and base and update and not extracted_folder(source):
            use_folder = False   # the chosen folder is not an extracted dump, but both packages are selected: import them
        if args.source is None and not use_folder and bool(base) != bool(update):
            raise ValueError('Select both your base game and the 4.0.1 update in Game Setup.')
        if args.source is None and not use_folder and base is not None and update is not None:
            require_game_closed()
            keys = configured('keys', ROOT / 'keys/prod.keys')
            if not keys or not keys.is_file():
                raise ValueError('Select your own prod.keys before importing encrypted game packages.')
            if args.validate_only:
                raise ValueError('Package validation needs extraction; choose Install to import your files locally.')
            install_packages(base, update, keys)
            if selected_package('dlc'):
                add_expansion_pass()
            return
        if args.source is None and not extracted_folder(Path(source)):
            many = [k for k in ('base', 'update') if len(local_candidates(k)) > 1]
            raise ValueError(
                ('More than one ' + ' and '.join(many) + ' file was found in gamefiles; pick the right ones with the stones in Game Setup. ' if many else '')
                + 'No game was selected. In Game Setup pick your base game (XCI or NSP), the 4.0.1 update NSP and prod.keys, then Install. '
                '"Extracted folder" is only for an already-decrypted dump with exefs\\main, exefs\\main.npdm and romfs; '
                'a folder holding your XCI/NSP files is not one. Checked: ' + str(source))
        install(source, args.validate_only)
        if not args.validate_only and selected_package('dlc'):
            add_expansion_pass()


if __name__ == '__main__' and '--build-code' in sys.argv:
    # started by the install: its stdout is the install's setup.log
    sys.stdout.reconfigure(encoding='utf-8', line_buffering=True); sys.stderr = sys.stdout
    try:
        main()
    except BaseException as exc:
        stopped(exc, lambda line: print(line, flush=True))
        raise SystemExit(1)
elif __name__ == '__main__' and '--prepare' in sys.argv:
    # RecompLauncher: no window, never asks anything; progress lines on stdout (UTF-8), everything also in setup.log.
    # The reason a setup stopped is printed last, as a plain line.
    console = sys.stdout
    console.reconfigure(encoding='utf-8', line_buffering=True)
    with (ROOT / 'setup.log').open('w', encoding='utf-8', buffering=1) as log:
        out = sys.stdout = sys.stderr = PrepareOutput(console, log)
        try:
            main()
        except WrongInput as exc:
            out.raw('wrong-input %s %s' % (exc.input_id, plain_reason(exc)))
            raise SystemExit(2)
        except Exception as exc:
            out.raw('The full log is setup.log in the game folder.')
            stopped(exc, out.raw)
            raise SystemExit(1)
        finally:
            sys.stdout = sys.stderr = console   # (exit flushes sys.stdout: not the log closed here)
elif __name__ == '__main__':
    # No key contents are read or printed by this installer. Logs stay local.
    # the background build keeps its own log, so it never overwrites the install's setup.log
    with (ROOT / ('finish-build.log' if '--finish-build' in sys.argv else 'setup.log')).open('w', encoding='utf-8', buffering=1) as log:
        sys.stdout = sys.stderr = log
        try:
            main()
        except Exception as exc:
            stopped(exc, lambda line: print(line, flush=True))
            raise SystemExit(1)
