# Fraudware's Ultimate Alliance 3 (FUA3)

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

A native Windows PC version of *Marvel Ultimate Alliance 3: The Black Order* (Switch, version 4.0.1), made by **Fraudware**.

The game's Switch code is recompiled ahead of time into a Windows program, with a Vulkan renderer, PC controls, a launcher, and co-op on one PC or between PCs. No emulator is involved.

**No game files, keys or firmware are included.** Players supply their own legally dumped game, update and Expansion Pass. The launcher's Game Setup imports them.

## For players

Download **FUA3-1.1.3.zip** from the [Releases page](../../releases/latest), unpack it, run **FUA3 Launcher.exe** and follow Game Setup. To update, unpack a new version over your FUA3 folder: your settings and saves are kept. The zip's `README.txt` covers settings, mods, Add to Steam and online co-op.

Found a problem? Click **REPORT A PROBLEM** in the launcher (the crash window offers it too). It packs the game's logs into one zip, with your user name and PC name removed, and opens a new issue here with your PC details filled in.

With [RecompLauncher](https://recomplauncher.com), Easy Setup asks for the same files (base game XCI/NSP, the 4.0.1 update NSP and your prod.keys, or an extracted 4.0.1 folder) and runs the same setup without a window; `recomplauncher.json` in the zip describes it.

### Co-op

In game, co-op is **CO-OP > LOCAL** (CO-OP > ONLINE is Nintendo's service and does not work on PC).

- **One PC:** several controllers. CO-OP > LOCAL shows four player slots, and each player presses a button to join.
- **Home network:** rooms are found automatically.
- **Internet** (new in 1.0, not yet tested between two PCs; please report problems with both players' `FUA3.log`): in the launcher, open **ONLINE**.
  - The friends type the host's address and the room password.
  - The host's router port (UDP 39100) is opened by UPnP while hosting. If the router doesn't support UPnP, forward that port by hand.
  - Traffic is encrypted and needs the room password.

## For developers

Requirements: Windows 10/11 x64 and this repository. From the repository root:

```powershell
# 1. Prebuilt libraries: unpack FUA3-dev-libs.zip (on the release page) into the repository root
# 2. Vulkan renderer backend (needs the LAS renderer dependencies; set SWR_LAS_DEPS to their ucrt64 folder)
powershell -File runtime\las\build_backend.ps1
# 3. Game runtime (FUA3.exe)
$env:SWR_LAS_DEPS = '<path to the LAS dependencies>\ucrt64'
python switchrecomp.py --build-runtime --backend win32 --cc .\w64devkit\bin\gcc.exe -O 2
# 4. Launcher
powershell -File tools\launcher\build-launcher.ps1
```

The recompiled game code (`FUA3_code.dll`) is generated from each user's own game files and is never stored here.

| Area | Where |
| --- | --- |
| Recompiler and build driver | `switchrecomp.py`, `codegen.py`, `a64.py` |
| Runtime (system services, input, audio) | `runtime/` |
| Vulkan renderer | `runtime/las/`, `runtime/vulkan/` |
| Co-op rooms (LAN / internet) | `runtime/net_room.c`, `runtime/net_secure.c`, `runtime/net_upnp.c`, `runtime/svc_ldn_probe.inc`, `runtime/svc_bsd_room.inc` |
| Launcher | `tools/launcher/` |
| Mods | `MUA3-MODS.md` |

## License

See [LICENSE.txt](LICENSE.txt) and [NOTICE.txt](NOTICE.txt). Bundled third-party components keep their own licenses (the `licenses` folder of the release).

FUA3 is an unofficial fan project. It is not affiliated with or endorsed by Marvel, Nintendo or Koei Tecmo.
