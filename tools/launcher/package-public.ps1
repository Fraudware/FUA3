param([string]$Version = '0.5', [string]$ReleaseRoot = '')
$ErrorActionPreference = 'Stop'
# A local build may embed the builder's own app icon (SWR_APP_ICON, e.g. third-party character art): never shipped.
# Refuse any exe that carries an icon resource; rebuild the game and launcher without SWR_APP_ICON first.
Add-Type -Namespace Fua3Pack -Name Res -MemberDefinition @'
[DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)] public static extern System.IntPtr LoadLibraryExW(string f, System.IntPtr h, uint flags);
[DllImport("kernel32.dll")] public static extern System.IntPtr FindResourceW(System.IntPtr m, System.IntPtr name, System.IntPtr type);
[DllImport("kernel32.dll")] public static extern bool FreeLibrary(System.IntPtr m);
'@
function Assert-NoIcon([string]$exe) {
    $m = [Fua3Pack.Res]::LoadLibraryExW($exe, [IntPtr]::Zero, 0x22)   # LOAD_LIBRARY_AS_DATAFILE | AS_IMAGE_RESOURCE
    if ($m -eq [IntPtr]::Zero) { throw "Could not inspect $exe" }
    $icon = [Fua3Pack.Res]::FindResourceW($m, [IntPtr]1, [IntPtr]14)   # group icon 1 (RT_GROUP_ICON)
    [void][Fua3Pack.Res]::FreeLibrary($m)
    if ($icon -ne [IntPtr]::Zero) { throw "$exe has an app icon embedded (a local SWR_APP_ICON build). Rebuild it without SWR_APP_ICON before packaging." }
}
$repoRoot = (Resolve-Path "$PSScriptRoot\..\..").Path
$workspaceRoot = (Resolve-Path "$repoRoot\..\..").Path
# runtime/, xlate/, licenses/, the support DLLs and the game exe come from a tested install folder (-ReleaseRoot;
# default: the FUA3 install the builds are tested in). Only those code/tool files are taken from it.
$releaseRoot = if ($ReleaseRoot) { $ReleaseRoot } else { "$workspaceRoot\outputs\release\FUA3" }
$currentExe = "$releaseRoot\FUA3.exe"
$packageRoot = "$workspaceRoot\outputs\release\FUA3-$Version"
Assert-NoIcon $currentExe
Assert-NoIcon "$PSScriptRoot\FUA3 Launcher.exe"
if (Test-Path -LiteralPath $packageRoot) { throw 'Staging folder already exists. Preserve or rename it before rebuilding.' }
New-Item -ItemType Directory -Force "$packageRoot\tools\recompiler\runtime", "$packageRoot\tools\python", "$packageRoot\gamefiles", "$packageRoot\keys", "$packageRoot\Support" | Out-Null
Copy-Item -LiteralPath "$PSScriptRoot\FUA3 Launcher.exe" -Destination "$packageRoot\FUA3 Launcher.exe"
# The current runtime build; the game exe is FUA3.exe (it finds FUA3.ini, FUA3_code.dll and FUA3_data by that name).
Copy-Item -LiteralPath $currentExe -Destination "$packageRoot\FUA3.exe"
foreach ($filename in @('SDL3.dll','vulkan-1.dll','libshaderc_shared.dll','LETsGO-FLOW-LICENSE.txt')) {
    Copy-Item -LiteralPath "$releaseRoot\$filename" -Destination "$packageRoot\$filename"
}
foreach ($dirname in @('runtime', 'xlate', 'licenses')) {
    # Resolve only these known code/tool directories; never traverse the release's data links.
    # (ac_xlate.exe: .NET's unsigned launcher stub, which antivirus removed on players' PCs; the game runs the translator
    #  through the Microsoft-signed runtime\dotnet\dotnet.exe instead, so it is left out)
    & robocopy "$releaseRoot\$dirname" "$packageRoot\$dirname" /E /XJ /NFL /NDL /NJH /NJS /NP /XF *.pdb ac_xlate.exe | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "Copy failed: $dirname" }
}
foreach ($filename in @('switchrecomp.py','codegen.py','a64.py','nxloader.py','package_import.py','LICENSE.txt','NOTICE.txt')) {
    Copy-Item -LiteralPath "$repoRoot\$filename" -Destination "$packageRoot\tools\recompiler\$filename"
}
# Guest function addresses seen in a play profile (no game code): the quick setup build fully optimises these first.
Copy-Item -LiteralPath "$PSScriptRoot\mua3_hot.txt" -Destination "$packageRoot\tools\recompiler\mua3_hot.txt"
foreach ($filename in @('cpu.h','cpu_helpers.c')) { Copy-Item -LiteralPath "$repoRoot\runtime\$filename" -Destination "$packageRoot\tools\recompiler\runtime\$filename" }
Copy-Item -LiteralPath "$PSScriptRoot\setup_game.py" -Destination "$packageRoot\tools\setup_game.py"
# the plain-words reason (and what to do) for a stopped setup: setup_game.py shows it
Copy-Item -LiteralPath "$PSScriptRoot\setup_errors.py" -Destination "$packageRoot\tools\setup_errors.py"
# REPORT A PROBLEM (launcher button and crash window): logs into one zip in logs\, opens a GitHub issue
Copy-Item -LiteralPath "$PSScriptRoot\make_report.py" -Destination "$packageRoot\tools\make_report.py"
[IO.File]::WriteAllText("$packageRoot\tools\fua3-version.txt", "$Version`n", (New-Object Text.UTF8Encoding $false))
Copy-Item -LiteralPath "$repoRoot\tools\make_mua3_prompts.py" -Destination "$packageRoot\tools\make_mua3_prompts.py"
# Add to Steam's library artwork: made on the player's PC from their own game's key art and logo (no art ships)
Copy-Item -LiteralPath "$repoRoot\tools\make_steam_art.py" -Destination "$packageRoot\tools\make_steam_art.py"
# the title menu's PC SETTINGS label (our own art, raw RGBA): make_mua3_prompts.py puts it in the eShop slot
Copy-Item -LiteralPath "$repoRoot\tools\pc_settings_label.rgba", "$repoRoot\tools\pc_settings_label_on.rgba" -Destination "$packageRoot\tools"
Copy-Item -LiteralPath "$repoRoot\third_party\imgui\LICENSE.txt" -Destination "$packageRoot\licenses\Dear-ImGui-MIT.txt"
foreach ($kind in @('Xbox Series', 'PlayStation Series')) {
    New-Item -ItemType Directory -Force "$packageRoot\tools\controller-art\$kind" | Out-Null
    Copy-Item -LiteralPath "$workspaceRoot\tools\kenney-input-prompts\extracted\$kind\Vector" -Destination "$packageRoot\tools\controller-art\$kind" -Recurse
}
Copy-Item -LiteralPath "$PSScriptRoot\launcher.c", "$PSScriptRoot\setup.inc", "$PSScriptRoot\comic_ui.inc", "$PSScriptRoot\detect_files.inc", "$PSScriptRoot\stone_art.inc", "$PSScriptRoot\mods_dialog.inc", "$PSScriptRoot\pad_nav.inc", "$PSScriptRoot\online_dialog.inc", "$PSScriptRoot\upath.inc", "$PSScriptRoot\report.inc" -Destination "$packageRoot\tools"
New-Item -ItemType Directory -Force "$packageRoot\tools\importer\hactool" | Out-Null
Copy-Item -LiteralPath "$workspaceRoot\refs\astral-chain-recomp\tools\extract.py" -Destination "$packageRoot\tools\importer\astral_extract.py"
Copy-Item -LiteralPath "$PSScriptRoot\import_packages.py" -Destination "$packageRoot\tools\importer\import_packages.py"
Copy-Item -LiteralPath "$PSScriptRoot\fast_import.py" -Destination "$packageRoot\tools\importer\fast_import.py"
Copy-Item -LiteralPath "$repoRoot\unpack_addon.py" -Destination "$packageRoot\tools\importer\unpack_addon.py"
$hactoolRoot = "$workspaceRoot\outputs\release\build-tools\hactool-1d64a83450e025622f3468c28fc4164dad2c5ef6"
Copy-Item -LiteralPath "$hactoolRoot\hactool.exe" -Destination "$packageRoot\tools\importer\hactool\hactool.exe"
Copy-Item -LiteralPath "$hactoolRoot\LICENSE" -Destination "$packageRoot\licenses\hactool-ISC.txt"
Copy-Item -LiteralPath "$workspaceRoot\refs\astral-chain-recomp\LICENSE" -Destination "$packageRoot\licenses\Astral-Chain-extractor-MIT.txt"
Copy-Item -LiteralPath "$workspaceRoot\refs\astral-chain-recomp\tools\vendor\macnativegames\LICENSE" -Destination "$packageRoot\licenses\MacNativeGames-MIT.txt"
foreach ($dirname in @('bin','include','lib','libexec')) {
    & robocopy "$repoRoot\w64devkit\$dirname" "$packageRoot\tools\recompiler\w64devkit\$dirname" /E /XJ /NFL /NDL /NJH /NJS /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "Compiler copy failed: $dirname" }
}
# clang (llvm-mingw): the setup's game-code compiler (about 5x faster to build than gcc -O2). x86-64 parts only;
# no debugger / editor tools.
$llvmRoot = "$workspaceRoot\tools\llvm-mingw\llvm-mingw-20261020-ucrt-x86_64"
if (Test-Path -LiteralPath $llvmRoot) {
    foreach ($dirname in @('bin','include','lib','x86_64-w64-mingw32')) {
        & robocopy "$llvmRoot\$dirname" "$packageRoot\tools\recompiler\llvm\$dirname" /E /XJ /NFL /NDL /NJH /NJS /NP `
            /XF 'lldb*' 'liblldb*' 'clangd*' 'clang-tidy*' 'libpython*' '*asan*' 'clang-doc*' 'clang-query*' 'clang-format*' | Out-Null
        if ($LASTEXITCODE -ge 8) { throw "llvm-mingw copy failed: $dirname" }
    }
    Copy-Item -LiteralPath "$llvmRoot\LICENSE.TXT" -Destination "$packageRoot\licenses\llvm-mingw-LICENSE.txt"
}
Copy-Item -LiteralPath "$repoRoot\w64devkit\COPYING.MinGW-w64-runtime.txt", "$repoRoot\w64devkit\README.md", "$repoRoot\w64devkit\VERSION.txt", "$repoRoot\w64devkit\Dockerfile" -Destination "$packageRoot\tools\recompiler\w64devkit"
Copy-Item -LiteralPath "$repoRoot\w64devkit\src" -Destination "$packageRoot\tools\recompiler\w64devkit\src" -Recurse
foreach ($file in Get-ChildItem -LiteralPath "$repoRoot\python" -File) {
    if ($file.Extension -in @('.exe','.dll','.pyd','.zip','.txt','._pth')) { Copy-Item -LiteralPath $file.FullName -Destination "$packageRoot\tools\python" }
}
# The importer decrypts the player's game packages with the cryptography library (and its cffi / pycparser): they live in
# tools\site-packages, and python's ._pth must list ../site-packages (v0.4 shipped without both: imports failed).
$sitePackages = "$workspaceRoot\tools\python-site-packages"
& robocopy $sitePackages "$packageRoot\tools\site-packages" /E /XJ /XF *._pth /NFL /NDL /NJH /NJS /NP | Out-Null
if ($LASTEXITCODE -ge 8) { throw 'site-packages copy failed' }
Copy-Item -Path "$sitePackages\*._pth" -Destination "$packageRoot\tools\python" -Force
# No machine-specific preferences, test controls, proprietary frame-generation DLLs or paths.
$settings = Get-Content -LiteralPath "$PSScriptRoot\FUA3.default.ini" -Raw  # (the starting settings; the game fills in the rest)
$settings = $settings -replace '(?m)^lsfg=1\s*$', 'lsfg=0'
$settings = $settings -replace '(?m)^launcher_pad_(model|colour)=.*\r?\n?', ''
$settings = $settings -replace '(?m)^launcher_profile=.*\r?\n?', ''
$settings = $settings -replace '(?m)^docked=.*$', 'docked=1'   # TV mode; the size comes from render_height (0 = match the screen)
if ($settings -notmatch '(?m)^render_height=') { $settings += "`r`nrender_height=0`r`n" }
# Shipped as FUA3.default.ini, never FUA3.ini: an update unpacked over the folder (RecompLauncher does this) would
# replace the player's FUA3.ini and reset their settings. The game loads the defaults under FUA3.ini, and the
# launcher makes FUA3.ini from them on its first start.
# (UTF-8 without a BOM: the launcher's reader saw a BOM as part of the first key)
[IO.File]::WriteAllText("$packageRoot\FUA3.default.ini", $settings, (New-Object Text.UTF8Encoding $false))
# RecompLauncher reads this from the top of the release zip (Easy Setup, settings, saves): every release carries it
Copy-Item -LiteralPath "$repoRoot\recomplauncher.json" -Destination "$packageRoot\recomplauncher.json"
Copy-Item -LiteralPath "$PSScriptRoot\PUBLIC-README.txt" -Destination "$packageRoot\README.txt"
Copy-Item -LiteralPath "$PSScriptRoot\PUBLIC-README.txt" -Destination "$packageRoot\Support\START HERE.txt"
Copy-Item -LiteralPath "$releaseRoot\Support\REPORT TEMPLATE.txt" -Destination "$packageRoot\Support\REPORT TEMPLATE.txt"
Set-Content -LiteralPath "$packageRoot\gamefiles\READ ME.txt" -Value 'Place your own base XCI/NSP, 4.0.1 update NSP and optional Expansion Pass NSP here for detection, or select them in Game Setup. An already-decrypted exefs/romfs folder also works. No game files are included.'
Set-Content -LiteralPath "$packageRoot\keys\READ ME.txt" -Value 'Place your own prod.keys here for detection, or select it in Game Setup. Keys are read only locally for decryption. No keys are included.'
Set-Content -LiteralPath "$packageRoot\licenses\Toolchain-source.txt" -Value 'Bundled compiler: w64devkit (https://github.com/skeeto/w64devkit), GCC/binutils/MinGW-w64. Corresponding sources and build recipes: https://github.com/skeeto/w64devkit (see bundled VERSION.txt for version), https://ftp.gnu.org/gnu/gcc/ and https://ftp.gnu.org/gnu/binutils/. Keep all bundled license notices with redistribution.'
Write-Output $packageRoot
