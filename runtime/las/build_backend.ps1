param([string]$Dependencies=$env:SWR_LAS_DEPS,[string]$VulkanHeaders=$env:SWR_VK_HEADERS)
$ErrorActionPreference='Stop'
# SWR_LAS_DEPS: the MSYS2 UCRT64 dependency folder; SWR_VK_HEADERS: Vulkan-Headers\include (default: next to the deps folder)
if (-not $Dependencies) { throw 'set SWR_LAS_DEPS (or -Dependencies) to the las-renderer-deps\ucrt64 folder' }
if (-not $VulkanHeaders) { $VulkanHeaders = Join-Path (Split-Path -Parent (Split-Path -Parent $Dependencies)) 'Vulkan-Headers\include' }
$repo=Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$cc=Join-Path $repo 'w64devkit\bin\gcc.exe'
$cxx=Join-Path $repo 'w64devkit\bin\g++.exe'
$ar=Join-Path $repo 'w64devkit\bin\ar.exe'
$gpu=Join-Path $repo 'third_party\lasrecomp\runtime\nvn'
$files=@("$repo\third_party\lasrecomp\runtime\hle\nvn_boot.c","$PSScriptRoot\bridge.c","$PSScriptRoot\platform.c","$PSScriptRoot\host.c","$gpu\smaa_data.c","$gpu\objects.c","$gpu\cmdbuf.c","$gpu\formats.c","$gpu\tegra.c","$gpu\rqueue.c","$gpu\maxwell\translate.c","$gpu\vulkan\device.c","$gpu\vulkan\exec.c","$gpu\vulkan\textures.c","$gpu\vulkan\record.c","$gpu\vulkan\shaders.c","$gpu\vulkan\vma.cpp")
# PC Settings menu: Dear ImGui (third_party/imgui, MIT), its Vulkan back end, the renderer's ImGui glue and the menu
$imgui=Join-Path $repo 'third_party\imgui'
$files+=@("$imgui\imgui.cpp","$imgui\imgui_draw.cpp","$imgui\imgui_tables.cpp","$imgui\imgui_widgets.cpp","$imgui\backends\imgui_impl_vulkan.cpp","$gpu\vulkan\imgui_glue.cpp","$PSScriptRoot\pc_menu.cpp")
$out=Join-Path $repo 'bin\las-backend'
New-Item -ItemType Directory -Force $out | Out-Null
$objects=@()
foreach($source in $files){
 $object=Join-Path $out ((Split-Path -Leaf $source)+'.o')
 $compiler=$cc;$standard='-std=c11'
 if($source.EndsWith('.cpp')){$compiler=$cxx;$standard='-std=c++17'}
 # (file-prefix-map: source paths built into the code, such as the asserts' file names, name no folder of the builder's)
 & $compiler $standard -O2 -fno-strict-aliasing "-ffile-prefix-map=$Dependencies=deps" "-ffile-prefix-map=$repo=src" -I "$Dependencies\include" -I $VulkanHeaders -I "$repo\third_party\lasrecomp\third_party\smaa" -I $imgui -I "$imgui\backends" -c $source -o $object
 if($LASTEXITCODE -ne 0){throw "Compilation failed: $source"}
 $objects+=$object
}
& $ar rcs (Join-Path $out 'las-backend.a') @objects
if($LASTEXITCODE -ne 0){throw 'Archive failed'}
Write-Output 'Built LAS backend static library. Host integration still required; this is not a game executable.'
