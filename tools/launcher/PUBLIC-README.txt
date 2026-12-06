FRAUDWARE'S ULTIMATE ALLIANCE 3 (FUA3) 1.1.4
Made by Fraudware.

NEW IN 1.1.4:
- Fixed Star-Lord's heavy attack drawing big yellow wedges and spikes instead of
  thin sparks. Breaking crates and some other effects had the same glitch.
- When Game Setup stops, it now says in plain words what went wrong and what to
  do (for example a game still locked to your Switch, missing prod.keys, the
  wrong update or a damaged copy) instead of a technical error.

NEW IN 1.1.3:
- REPORT A PROBLEM: a new launcher button. If the game crashes, the crash window
  also offers it. It puts the game's logs and settings in one zip in the logs
  folder of your FUA3 folder and opens a GitHub issue with your PC details
  (Windows, CPU, graphics card, RAM) filled in. Describe the problem and drag
  the zip in. Your Windows user name, PC name, personal folders and online
  co-op details are removed from the zip. Nothing is sent unless you send it.

NEW IN 1.1.2:
- The game's memory limit now follows your PC: FUA3 picks it from what your PC
  can give, up to 6 GB. It is a limit, not what the game takes: the game only
  uses what it needs. Nothing to set (memory_gb=0, automatic, in FUA3.ini).
- Removed the low-memory warning 1.1.1 showed on PCs with less than 12 GB of
  RAM. It was wrong: FUA3 does not need that much.

NEW IN 1.1.1:
- Fixed "The game crashed (invalid memory access)" when starting the game: the
  game's memory limit is no longer the Switch's 3.2 GB, which ran out on PC.
- Updating no longer resets your settings. The zip carries FUA3.default.ini
  instead of FUA3.ini, so unpacking a new version over your FUA3 folder keeps
  your settings, co-op name and room password.
- Easy Setup with RecompLauncher (recomplauncher.com): recomplauncher.json
  describes the setup, settings and saves.

NEW IN 1.1.0:
- The launcher finds your base game and update even when their file names hold
  characters Windows' older file calls can't show (for example a look-alike
  colon such as "Ultimate Alliance 3꞉ The Black Order"). Before, those files
  were not detected.
- NSP files are recognised by the title ID inside them, so a renamed base game,
  update or Expansion Pass NSP is still detected correctly.
- FUA3 and the launcher get a window and taskbar icon, made on your PC from your
  own game files after Game Setup (cache\fua3.ico). No game art ships with FUA3.
- RecompLauncher achievements support. It turns on once FUA3 is listed on
  RecompLauncher; until then nothing changes. Starting FUA3 normally is not
  affected.

NEW IN 1.0.1: Game Setup no longer stops with "The game folder must contain
exefs/main and exefs/main.npdm" when no game was picked or "Extracted folder"
was pointed at a folder of XCI/NSP files. If the base game and update are both
selected, Setup imports them; otherwise it says what to select. Your XCI/NSP
files do not need decrypting: pick them with the Base Game, Update and Keys
stones and Setup decrypts them on your PC. "Extracted folder" is only for a dump
you already decrypted and unpacked yourself.

NEW IN 1.0: ONLINE CO-OP BETWEEN PCS (NEW AND NOT YET TESTED BETWEEN TWO PCS).
Rooms, the password check and game traffic were tested on one PC; playing
between two PCs over the internet is new. If it doesn't connect, send the
FUA3.log of both players (the lines starting with "net:" show where it stopped).
In game it is CO-OP > LOCAL (not ONLINE: that is Nintendo's service and does not
work on PC). Every player needs this build.
- Same home network: nothing to set up. Host: LOCAL > CREATE. Others: LOCAL > SEARCH.
- Over the internet:
  HOST: open FUA3 Launcher > ONLINE, type a room password, Save, press "Find my
        address" and send that address and the password to your friends. Press
        "Allow in Windows Firewall" once. Your router must let friends in: FUA3
        opens UDP port 39100 by itself if the router has UPnP on; otherwise
        forward UDP port 39100 to your PC in the router's settings.
  FRIENDS: FUA3 Launcher > ONLINE, type the host's address and the same password,
        Save. Then in game CO-OP > LOCAL > SEARCH and join.
  If "Find my address" says your line is shared (carrier-grade NAT), let a friend
  host instead. Room traffic is encrypted; only players with the password get in.

NEW IN 0.6.1: starting from Steam or a desktop shortcut no longer sits on a black
screen (the game prepares its shaders first and shows the progress), and
"Preparing shaders" shows 100% when it is really done. "Missing:
xlate\ac_xlate.exe" is fixed: the shader translator runs through the
Microsoft-signed .NET runtime that comes with FUA3. Add to Steam names the game
"Marvel Ultimate Alliance 3: The Black Order" and adds a cover, banner, logo and
wide picture made on your PC from your own game's key art and logo (pictures you
set yourself are kept; close Steam first). The launcher works with a controller:
D-pad or stick to move, A to press, Left / Right to change a setting, B to close
a window, Start to play.

NEW IN 0.6: smoother fights. Heavy fights hold close to 60 FPS from 720p to 1440p
(tested on an i7-8700K and GTX 1070); 4K holds 60 in normal play and dips in the
biggest team attacks on a GTX 1070. The game's own CPU work per frame is about a
fifth lower, the renderer no longer makes the game wait for it, compute effects
run side by side on the GPU, and the world no longer disappears for a moment
during big team attacks. The 100-200 ms freezes some effects caused in fights are
gone. "Match screen" resolution follows the screen you play on, also when the
display changes while the game runs. The graphics presets are now High, Medium and
Low (Low is the lightest). The launcher no longer flickers. CO-OP > LOCAL shows a
player screen like the Switch's: each player presses A (X / Space on the keyboard)
to take the next slot in press order, B (Z / Esc) leaves it, and player 1 presses
A or + (Enter) to start.

NEW IN 0.5: much faster GPU rendering, CPU and GPU working in parallel, and the
launcher prepares shaders before the game starts ("Preparing shaders for this PC")
after each update or driver change.

Windows x64. Extract the ENTIRE ZIP into a writable folder before opening
FUA3 Launcher.exe. No separate Python, compiler or .NET installation is needed.

THIS PACKAGE DOES NOT INCLUDE GAME FILES, TRANSLATED GAME CODE, CONSOLE KEYS,
FIRMWARE, SAVES OR DOWNLOADED EVENT DATA. Provide your own game dump.

GAME SETUP
1. Click one of the four stones (Base Game, Update, Expansion Pass, Keys) to open Game Setup. Select your own base game XCI or NSP, 4.0.1 update NSP and
   prod.keys. Compressed/split files are unsupported; use a complete XCI or NSP.
   An update-only file is not a standalone game. Choose the original 4.0.1 update.
2. Optional: select your own Expansion Pass NSP using Expansion Pass. The installer
   installs the pass from your file; the updated game supplies the DLC assets.
   You can also add it later using Install Expansion Pass without rebuilding the game.
3. Select Install / Rebuild. Setup decrypts your files locally, applies the update
   to the base using the standard Switch update (BKTR) process, verifies integrity,
   and generates/compiles your native game module. You do not merge files yourself.
   The two original event tracks are prepared from your own updated game data.
   Xbox/PlayStation icons, controller artwork and corrected action labels are
   also generated locally from your own assets using the included CC0 vector art.
4. First installation can take tens of minutes, depending on your PC. Progress
   appears in the launcher. The finished installation takes about 20 GB (mostly your
   unpacked game data); keep about 25 GB free during setup, which briefly needs room
   to build the game code. Your own dump files are not counted. Details are in setup.log.
   No game starts automatically.
5. When setup finishes, PLAY GAME becomes available. Settings save automatically
   on Play. Every launch checks installed files, keys and Expansion Pass presence.

Alternatively, choose Extracted folder for an already-decrypted MUA3 4.0.1 dump
containing exefs/main, exefs/main.npdm and a complete updated romfs folder.
This path does not need keys unless also installing the encrypted Expansion Pass.
You can place uniquely named packages in gamefiles/ and your own keys in
keys/prod.keys for automatic detection. Selecting files explicitly also works.
The launcher also detects prod.keys placed beside it or inside gamefiles/.
Startup detection checks presence; full content/key validation happens at install.

Your source dump remains unchanged. Generated code/data stay on your PC.
If setup fails, inspect setup.log. Completed imports are reused when the selected
inputs are unchanged. Incomplete imports are preserved as local-import-previous-*
before a retry. Generated compilation work is reused where possible on retry.
These local folders contain your own extracted/generated game data and must
never be added to a redistributed ZIP.

IMPORT YOUR SWITCH SAVE
Export MUA3's save using a compatible save-backup tool such as JKSV or Checkpoint.
Copy the exported backup to your PC. Do not select an encrypted NAND save image.
Close the game, press IMPORT SAVE, and select the folder that
directly contains save00 and savedatainfo. Confirm the import when prompted.
The known 4.0.1 layout is accepted (755712 and 180 bytes respectively). Other sizes
are rejected. This checks layout, not the save's internal checksum or authenticity.
The original export is never modified. Existing PC saves are preserved under
save-backups/before-import-*. Imported data goes in FUA3_data/save/user.
Only one local player profile is supported. Switch/PC gameplay compatibility of
an imported save has not yet been verified in-game.

SETTINGS
Display: fullscreen or windowed. Window size applies to windowed mode.
V-Sync: On synchronizes presentation; Fast favors low delay; Off may tear.
Movies: Smooth generates frames toward 60 FPS; Original keeps original 30 FPS.
Language applies at the next game launch. Settings cannot save while game is open.
New graphics wait for first-use preparation so menu effects are not skipped.
First encounters can cause loading pauses; later visits reuse your local cache.

KNOWN LIMITS
Full campaign completion is not certified. Reward completion/claiming is untested.
Only Professor's Premium Prizes and Beast's Bountiful Bonuses are restored from
your local game data. Event tab > Data Update refreshes them. The other five tracks
and monthly missions are absent. No Nintendo server connection or online data is
supplied; online co-op connects players' PCs directly.
Tearing may remain. Initial startup with V-Sync On may take over a minute.
If an older install lacks the accepted controller fixes, close the game and use
Game Setup > Restore controller fixes. This does not rebuild the game or change
your original RomFS or save. Xbox One black / PlayStation DualSense artwork is used.
The public first-install build path is experimental and has not been tested to
gameplay on another PC. Report problems with REPORT A PROBLEM in the launcher.

This is an unofficial fan project. No automatic uploads or telemetry. Do not
share keys, game files, save files or unredacted personal logs in issue reports.
Project/runtime and third-party notices are included in licenses and tools.
