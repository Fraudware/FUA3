# MUA3 LayeredFS mods on Windows

With the game closed, open **Mods** in the launcher and select **Open Mods folder**.
Put each unpacked mod in its own folder with the same asset paths as the game's
extracted RomFS. For example:

```text
mods/
  My texture mod/
    mod.ini
    romfs/
      UI/
        screenlayout/
          example.bin
```

Reopen **Mods** after copying files. Enable or disable mods, move them up or
down, and select **Save**. The top enabled mod that supplies a path wins.
New mods start enabled and appear below saved entries in alphabetical order.
Changes take effect the next time the game starts.

`mod.ini` is optional for unpacked LayeredFS mods. If present, it must declare
`version=1` and can set the launcher display name:

```ini
version=1
name=My texture mod
```

An invalid or unsupported manifest disables that mod. The folder name identifies
the mod in the saved order, so renaming the folder gives it a new entry.

For development builds, a costume package can declare a character and a stable
costume ID with `costume=11/infinity-war`. The ID uses lowercase letters, digits
and hyphens. The loader expects both files under
`romfs/ACTION/MOD_COSTUME/11/infinity-war/`, named `model.bin.ZL_` and
`texture.g1t.ZL_`. Two costumes for the same character can mount concurrently
with distinct IDs. The MUA3 4.0.1 development build adds an experimental Thor
picker under `SWR_MUA3_EXPERIMENTAL_COSTUMES=1`. Its selection is saved by
costume ID in the development copy's data folder. If the package is disabled,
the game uses its saved stock costume. Other heroes and in-game validation
are still pending.

Mods can add files or replace existing files in the extracted base RomFS.
Paths match case-insensitively, and files can be any size, including zero bytes.
Packed RomFS images, separate DLC RomFS images, ExeFS patches and cheats are
outside this phase. Keep each file compatible with the
installed game version. If a mod replaces a controller prompt file, it takes
priority over the built-in prompt variants for that file.

Play checks the enabled mods' order and file contents when checking shader
preparation. The first check after an asset change warms the recorded shader
variants again. New variants can still compile when first encountered.

For offline verification, run `python tests/test_mua3_mods.py` from the source
workspace with the bundled Windows compiler available. It uses synthetic files
and a temporary folder under `bin`.
