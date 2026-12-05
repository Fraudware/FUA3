"""FUA3 problem report: packs the game's logs and settings into one zip in the install's logs folder (made
when missing), with their
Windows user name, PC name, personal folders and online co-op details taken out, and opens a new GitHub issue
with a PC summary filled in. Nothing is sent anywhere: the player looks at the zip and attaches it themselves.

  python make_report.py [--crash] [--no-open] [--out DIR] [--dir INSTALL]

Runs with the bundled Python (tools/python/python.exe -I -B tools/make_report.py), started by the launcher's
REPORT A PROBLEM button and by the game's crash window. The install folder is the one above this file's folder.
"""
import ctypes
import datetime
import os
import re
import subprocess
import sys
import urllib.parse
import webbrowser
import zipfile

REPO = "Fraudware/FUA3"
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # the install (tools/ is below it)
# What goes in: logs and settings only. Never saves, keys, game files or the player's own pictures.
FILES = ["FUA3.log", "las.log", "prepare.log", "setup.log", "launcher_pad.log", "threads.txt",
         "FUA3.ini", "FUA3.default.ini", "launcher-setup.ini", "installation.json",
         "cache/gmem_chunks.txt", "cache/texel_pairs.txt"]
MAX_FILE = 64 << 20  # (a runaway log is cut to its last 64 MB: the end is where the problem is)
SECRET_KEYS = re.compile(r"^(\s*(online_join|online_password)\s*=).*$", re.I | re.M)
IPV4 = re.compile(r"\b(?!127\.0\.0\.1\b)(?:\d{1,3}\.){3}\d{1,3}\b")


def scrubber():
    """Replaces what could name the player: their profile folder, user name, PC name."""
    words = []
    for var in ("USERPROFILE", "HOMEPATH", "OneDrive", "OneDriveConsumer", "OneDriveCommercial"):
        v = os.environ.get(var, "")
        if len(v) > 3:
            words.append((v, "%USERPROFILE%" if var in ("USERPROFILE", "HOMEPATH") else "%OneDrive%"))
    user, pc = os.environ.get("USERNAME", ""), os.environ.get("COMPUTERNAME", "")
    rules = []
    for v, rep in sorted(words, key=lambda w: -len(w[0])):
        for form in {v, v.replace("\\", "/"), v.replace("\\", "\\\\")}:
            rules.append((re.compile(re.escape(form), re.I), rep.replace("\\", "\\\\")))
    if len(user) >= 2:  # (as a folder name anywhere, e.g. C:\Users\<name> on another drive)
        rules.append((re.compile(r"(?<=[\\/])" + re.escape(user) + r"(?=[\\/])", re.I), "<user>"))
    if len(user) >= 4:
        rules.append((re.compile(r"\b" + re.escape(user) + r"\b", re.I), "<user>"))
    if len(pc) >= 3:
        rules.append((re.compile(r"\b" + re.escape(pc) + r"\b", re.I), "<pc>"))

    def scrub(text):
        for rx, rep in rules:
            text = rx.sub(rep, text)
        text = SECRET_KEYS.sub(r"\1(removed)", text)
        return IPV4.sub("x.x.x.x", text)
    return scrub


def reg(path, name):
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, path) as k:
            return winreg.QueryValueEx(k, name)[0]
    except OSError:
        return None


def gpus():
    """Display adapters with their driver versions (Windows keeps them under the display class)."""
    out = []
    try:
        import winreg
        base = r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, base) as k:
            for i in range(64):
                try:
                    sub = winreg.EnumKey(k, i)
                except OSError:
                    break
                if not sub.isdigit():
                    continue
                desc, ver = reg(base + "\\" + sub, "DriverDesc"), reg(base + "\\" + sub, "DriverVersion")
                if desc and not VIRTUAL.search(desc) and desc not in [d for d, _ in out]:
                    out.append((desc, ver))
    except OSError:
        pass
    return [d for d, _ in out] or ["unknown"]


VIRTUAL = re.compile(r"basic|virtual|parsec|remote|indirect|spacedesk|meta |citrix|vmware|hyper-v", re.I)


def game_gpu():
    """The graphics card and driver the game itself used, from its last las.log."""
    name = driver = None
    try:
        with open(os.path.join(HERE, "las.log"), encoding="utf-8", errors="replace") as f:
            for i, l in enumerate(f):
                m = re.match(r"\[vk\] driver (.+?);", l)
                if m and not driver:
                    driver = m.group(1).strip()
                m = re.match(r"\[vk\] (.+?), swapchain \d+x\d+", l)
                if m and not name:
                    name = m.group(1).strip()
                if (name and driver) or i > 4000:
                    break
    except OSError:
        pass
    return f"{name} (driver {driver})" if name and driver else name


def ram_gb():
    class MS(ctypes.Structure):
        _fields_ = [("len", ctypes.c_ulong), ("load", ctypes.c_ulong)] + [(n, ctypes.c_ulonglong) for n in
                    ("total", "avail", "ptotal", "pavail", "vtotal", "vavail", "ext")]
    m = MS()
    m.len = ctypes.sizeof(MS)
    return m.total / 2**30 if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)) else 0


def fua3_version():
    for name in ("tools/fua3-version.txt", "README.txt"):  # (the first is written by the release packaging)
        try:
            with open(os.path.join(HERE, *name.split("/")), encoding="utf-8", errors="replace") as f:
                m = re.search(r"\b(\d+\.\d+(?:\.\d+)?)\b", f.read(2000))
                if m:
                    return m.group(1)
        except OSError:
            pass
    return "unknown"


def summary():
    win = reg(r"SOFTWARE\Microsoft\Windows NT\CurrentVersion", "ProductName") or "Windows"
    build = reg(r"SOFTWARE\Microsoft\Windows NT\CurrentVersion", "CurrentBuild") or "?"
    if build.isdigit() and int(build) >= 22000:
        win = win.replace("Windows 10", "Windows 11")  # (Windows 11 still names itself 10 there)
    disp = reg(r"SOFTWARE\Microsoft\Windows NT\CurrentVersion", "DisplayVersion") or ""
    ubr = reg(r"SOFTWARE\Microsoft\Windows NT\CurrentVersion", "UBR")
    cpu = (reg(r"HARDWARE\DESCRIPTION\System\CentralProcessor\0", "ProcessorNameString") or "unknown").strip()
    lines = [f"FUA3: {fua3_version()}",
             f"Windows: {win} {disp} (build {build}{'.' + str(ubr) if ubr is not None else ''})".replace("  ", " "),
             f"CPU: {cpu}",
             "GPU: " + (game_gpu() or "; ".join(gpus())),
             f"RAM: {ram_gb():.0f} GB"]
    return lines


def last_fatal(scrub):
    try:
        with open(os.path.join(HERE, "FUA3.log"), encoding="utf-8", errors="replace") as f:
            hits = [l.strip() for l in f if "FATAL:" in l]
        return scrub(hits[-1].split("FATAL:", 1)[1].strip()) if hits else ""
    except OSError:
        return ""


def desktop():
    buf = ctypes.create_unicode_buffer(260)
    if ctypes.windll.shell32.SHGetFolderPathW(None, 0x10, None, 0, buf) == 0 and os.path.isdir(buf.value):
        return buf.value  # (CSIDL_DESKTOPDIRECTORY: follows a desktop moved to OneDrive)
    return HERE


def read_tail(path):
    size = os.path.getsize(path)
    with open(path, "rb") as f:
        if size > MAX_FILE:
            f.seek(size - MAX_FILE)
        data = f.read()
    return data.decode("utf-8", errors="replace"), size > MAX_FILE


def main(argv):
    global HERE
    if "--dir" in argv:  # (tests: another install folder)
        HERE = os.path.abspath(argv[argv.index("--dir") + 1])
    crash = "--crash" in argv
    no_open = "--no-open" in argv
    if "--out" in argv:
        out_dir = argv[argv.index("--out") + 1]
    else:  # the install's logs folder, made when it isn't there (the desktop if it can't be)
        out_dir = os.path.join(HERE, "logs")
        try:
            os.makedirs(out_dir, exist_ok=True)
        except OSError:
            out_dir = desktop()
    scrub = scrubber()
    info = summary()
    fatal = last_fatal(scrub)
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M")
    name = f"FUA3-report-{stamp}.zip"
    path = os.path.join(out_dir, name)
    taken = []
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        for rel in FILES:
            src = os.path.join(HERE, *rel.split("/"))
            if not os.path.isfile(src):
                continue
            try:
                text, cut = read_tail(src)
            except OSError:
                continue
            if cut:
                text = "(only the last 64 MB of this file)\n" + text
            z.writestr(rel, scrub(text))
            taken.append(rel)
        about = ["FUA3 problem report, made " + datetime.datetime.now().strftime("%Y-%m-%d %H:%M"),
                 "Crash report" if crash else "Report from the launcher", ""] + info
        if fatal:
            about += ["", "Last error: " + fatal]
        about += ["", "Files: " + ", ".join(taken),
                  "Your Windows user name, PC name, personal folders and online co-op details were removed."]
        z.writestr("REPORT.txt", "\n".join(about) + "\n")

    here = os.path.normcase(os.path.abspath(out_dir))
    where = ("the logs folder in your FUA3 folder" if here == os.path.normcase(os.path.join(HERE, "logs"))
             else "your desktop" if here == os.path.normcase(desktop()) else scrub(out_dir))
    title = ("Crash: " + fatal[:80]) if crash and fatal else ("Crash" if crash else "")
    body = "\n".join([
        "**What happened?**", "<!-- What were you doing, and what went wrong? -->", "", "",
        "**PC**", *("- " + l for l in info), "",
        *(["**Error**", "`" + fatal + "`", ""] if fatal else []),
        "**Report file**",
        f"Drag `{name}` from {where} into this box. It holds the game's logs and settings "
        "(your user name, PC name and online details are removed).", ""])
    url = f"https://github.com/{REPO}/issues/new?" + urllib.parse.urlencode({"title": title, "body": body})
    print(path)
    if not no_open:
        try:
            subprocess.Popen(["explorer.exe", "/select,", path])
        except OSError:
            pass
        webbrowser.open(url)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except Exception as e:  # (the launcher shows why; the game is already gone)
        print("report failed: %s" % e, file=sys.stderr)
        sys.exit(1)
