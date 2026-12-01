"""Build and exercise the Windows RomFS loader with a synthetic install tree."""
from pathlib import Path
import struct
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[1]


def romfs_files(image):
    _, _, _, directories, _, _, _, files, file_table_size, data = struct.unpack_from(
        "<10Q", image
    )

    def directory(offset):
        parent, _, _, _, _, length = struct.unpack_from("<6I", image, directories + offset)
        if offset == 0:
            return ""
        start = directories + offset + 24
        return directory(parent) + image[start:start + length].decode() + "/"

    result = {}
    offset = files
    while offset < files + file_table_size:
        parent, _, start, size, _, length = struct.unpack_from("<IIQQII", image, offset)
        name = image[offset + 32:offset + 32 + length].decode()
        result[directory(parent) + name] = image[data + start:data + start + size]
        offset += 32 + ((length + 3) & ~3)
    return result


def run(root):
    exe = root / "romfs-probe.exe"
    subprocess.run([
        str(REPO / "w64devkit/bin/gcc.exe"), "-O2",
        "tests/mua3_mod_probe.c", "runtime/svc_fs.c", "runtime/plat.c",
        "-o", str(exe), "-lwinmm",
    ], cwd=REPO, check=True)

    def put(path, data):
        path = root / path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def probe(action):
        return subprocess.check_output([exe, root, action], cwd=root, text=True).strip()

    def image():
        probe("image")
        return romfs_files((root / "fixture.romfs").read_bytes())

    put("romfs/UI/screenlayout/main.bin", b"base")
    put("romfs/SHADER/package.spkg", b"original shader")
    put("romfs/next.bin", b"unchanged")
    put("romfs/empty.bin", b"")
    put("prompts/nintendo/UI/screenlayout/main.bin", b"icon")
    unmodded = image()
    assert unmodded["UI/screenlayout/main.bin"] == b"icon"
    baseline = probe("fingerprint")

    put("mods/A/romfs/ui/screenlayout/main.bin", b"long replacement")
    put("mods/A/romfs/SHADER/package.spkg", b"x")
    put("mods/A/romfs/empty.bin", b"filled")
    put("mods/A/romfs/absent.bin", b"new file")
    put("mods/A/romfs/action/ModAssets/thor.bin", b"thor")
    put("mods/B/romfs/ACTION/ModAssets/loki.bin", b"loki")
    put("mods/B/romfs/ABSENT.bin", b"second choice")
    put("mods/A/mod.ini", b"version=1\nname=Test mod\n")
    # The equal-sized replacement must still beat the controller prompt.
    put("mods/B/romfs/UI/screenlayout/main.bin", b"modB")
    put("mods/B/romfs/SHADER/package.spkg", b"")
    put("mods/0 Future/romfs/next.bin", b"future")
    put("mods/0 Future/mod.ini", b"version=2\n")
    assert image() == {
        "UI/screenlayout/main.bin": b"long replacement",
        "SHADER/package.spkg": b"x",
        "next.bin": b"unchanged",
        "empty.bin": b"filled",
        "absent.bin": b"new file",
        "ACTION/ModAssets/thor.bin": b"thor",
        "ACTION/ModAssets/loki.bin": b"loki",
    }
    first = probe("fingerprint")
    assert first != baseline and first == probe("fingerprint")
    put("mods/A/romfs/SHADER/package.spkg", b"y")
    edited = probe("fingerprint")
    assert edited != first

    put("mods/order.txt", b"+\tB\n+\tA\n")
    assert probe("fingerprint") != edited
    reordered = image()
    assert reordered["UI/screenlayout/main.bin"] == b"modB"
    assert reordered["ABSENT.bin"] == b"second choice"

    put("mods/order.txt", b"+\tA\n+\tB\n")
    probe("flip")
    assert (root / "mods/order.txt").read_bytes().splitlines() == [
        b"+\tB", b"-\tA", b"-\t0 Future",
    ]
    only_b = image()
    assert only_b["SHADER/package.spkg"] == b""
    assert only_b["empty.bin"] == b""
    assert only_b["ACTION/ModAssets/loki.bin"] == b"loki"
    assert "ACTION/ModAssets/thor.bin" not in only_b
    disabled = probe("fingerprint")
    put("mods/A/romfs/SHADER/package.spkg", b"z")
    assert probe("fingerprint") == disabled
    put("mods/order.txt", b"-\tA\n-\tB\n")
    assert probe("fingerprint") == baseline
    assert image() == unmodded
    assert (root / "romfs/SHADER/package.spkg").read_bytes() == b"original shader"

    costume_a = "ACTION/MOD_COSTUME/11/infinity-war"
    costume_b = "ACTION/MOD_COSTUME/11/another-thor"
    for folder, costume, label in (("Thor A", costume_a, b"A"), ("Thor B", costume_b, b"B"),
                                   ("Thor Duplicate", costume_a, b"duplicate")):
        mod = f"mods/{folder}"
        costume_id = costume.rsplit("/", 1)[1]
        put(f"{mod}/mod.ini", f"version=1\ncostume=11/{costume_id}\n".encode("ascii"))
        put(f"{mod}/romfs/{costume}/model.bin.ZL_", label + b" model")
        put(f"{mod}/romfs/{costume}/texture.g1t.ZL_", label + b" texture")
    put("mods/Incomplete/mod.ini", b"version=1\ncostume=11/incomplete\n")
    put("mods/Incomplete/romfs/ACTION/MOD_COSTUME/11/incomplete/model.bin.ZL_", b"incomplete")
    both = image()
    assert both[f"{costume_a}/model.bin.ZL_"] == b"A model"
    assert both[f"{costume_a}/texture.g1t.ZL_"] == b"A texture"
    assert both[f"{costume_b}/model.bin.ZL_"] == b"B model"
    assert both[f"{costume_b}/texture.g1t.ZL_"] == b"B texture"
    assert not any("/incomplete/" in path for path in both)
    put("mods/order.txt", b"-\tA\n-\tB\n-\tThor A\n-\tThor Duplicate\n+\tThor B\n")
    remaining = image()
    assert not any(path.startswith(costume_a + "/") for path in remaining)
    assert remaining[f"{costume_b}/model.bin.ZL_"] == b"B model"
    put("mods/order.txt", b"-\tA\n-\tB\n-\tThor A\n-\tThor Duplicate\n-\tThor B\n")
    assert image() == unmodded

    put("romfs.bin", (root / "fixture.romfs").read_bytes())
    put("mods/order.txt", b"+\tA\n")
    assert image() == unmodded
    print("MUA3 LayeredFS fixture passed")


if __name__ == "__main__":
    (REPO / "bin").mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="mua3-layeredfs-", dir=REPO / "bin") as temp:
        run(Path(temp))
