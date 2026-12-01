param(
    [string]$Headers = $env:SWR_VK_HEADERS
)
$ErrorActionPreference='Stop'
if (-not $Headers -and $env:SWR_LAS_DEPS) { $Headers = Join-Path (Split-Path -Parent (Split-Path -Parent $env:SWR_LAS_DEPS)) 'Vulkan-Headers\include' }
if (-not $Headers) { throw 'set SWR_VK_HEADERS (or -Headers) to Vulkan-Headers\include' }
$repoRoot=Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$compiler=Join-Path $repoRoot 'w64devkit\bin\gcc.exe'
$source=Join-Path $PSScriptRoot 'native.c'
$outDir=Join-Path $repoRoot 'bin'
if(!(Test-Path -LiteralPath (Join-Path $Headers 'vulkan\vulkan_core.h'))){throw 'Pass -Headers with the official Vulkan-Headers include directory.'}
$exe=Join-Path $outDir 'native-vulkan-check.exe'
& $compiler -std=c11 -O2 -Wall -Wextra -Werror -Wno-misleading-indentation -DSWR_VK_SELFTEST -I $Headers $source -o $exe
if($LASTEXITCODE -ne 0){throw 'Native Vulkan compilation failed.'}
& $exe
if($LASTEXITCODE -ne 0){throw 'Native Vulkan GPU verification failed.'}
