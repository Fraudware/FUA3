$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    $rc = 'launcher.rc'
    # optional local app icon (SWR_APP_ICON=path\to\file.ico); not set for releases, the icon is never shipped
    if ($env:SWR_APP_ICON -and (Test-Path $env:SWR_APP_ICON)) {
        $rc = Join-Path $env:TEMP 'fua3_launcher_icon.rc'
        $icon = (Resolve-Path $env:SWR_APP_ICON).Path -replace '\\', '/'
        $here = $PSScriptRoot -replace '\\', '/'
        "1 ICON `"$icon`"`n" + (((Get-Content launcher.rc) -replace '"(launcher\.manifest|background\.bmp)"', "`"$here/`$1`"") -join "`n") | Set-Content -Encoding ascii $rc
    }
    & ..\..\w64devkit\bin\windres.exe $rc -O coff -o launcher.res.o
    if ($LASTEXITCODE) { throw 'Launcher resource build failed' }
    & ..\..\w64devkit\bin\gcc.exe launcher.c ..\..\runtime\net_upnp.c launcher.res.o -o 'FUA3 Launcher.exe' -mwindows -Os -Wall -Wextra -Werror -lcomctl32 -lgdi32 -lmsimg32 -lshell32 -lcomdlg32 -lole32 -lws2_32 -lcrypt32
    if ($LASTEXITCODE) { throw 'Launcher build failed' }
} finally { Pop-Location }
