# Pre-commit safety check. Fails (exit 1) if any staged file is forbidden or looks sensitive.
$ErrorActionPreference='Stop'
$repo = Split-Path $PSScriptRoot -Parent; Set-Location $repo
$files = @(git diff --cached --name-only --diff-filter=ACMR)
$allowFile = Join-Path $PSScriptRoot 'check-allow.txt'
$allow = if(Test-Path $allowFile){ Get-Content $allowFile | ? { $_ -and $_ -notmatch '^#' } } else { @() }
$pathBad = '(^|/)MUA3-4\.0\.1-decrypted/','(^|/)(romfs|exefs)(/|$)','\.(nsp|xci|nca|nso|nro|keys|exe|dll|so|o|obj|a|lib|res|aps|png|bmp|jpg|log|bin|zip|7z|dmp|rdc)$',
  '(^|/)MUA3_data/','(^|/)[^/]*_build/','(^|/)code_[^/]*\.c$','(^|/)module\.c$','_code\.(dll|so)$','(^|/)cache/prep/','las_samples\.txt$',
  '(^|/)save[^/]*','save-backups','save00-before-gate-test','(^|/)(prod|title)\.keys$','launcher-setup\.ini$','(^|/)MUA3\.ini$','net-probe','w64devkit','(^|/)dotnet/','shaderc','Kenney'
$fail=@()
foreach($f in $files){
  foreach($p in $pathBad){ if($f -match $p){ $fail += "FORBIDDEN PATH [$p]: $f"; break } }
  $fi = Get-Item -LiteralPath $f -EA SilentlyContinue
  if($fi -and $fi.Length -gt 2MB){ $fail += "TOO BIG (>2MB): $f" }
}
$pat = '\b[0-9a-fA-F]{32}\b','prod\.keys\s*[=:]','(?i)gh[pousr]_[A-Za-z0-9]{30,}','-----BEGIN [A-Z ]*PRIVATE KEY','(?i)\b(aes|title|header)_?key\w*\s*[=:]\s*[0-9a-f]{16,}'
$warnPat = '(?i)c:[\\/]+users[\\/]+[^\\/\s"'']+'
$warns = 0
$localFile = Join-Path $PSScriptRoot "local-patterns.txt"   # untracked: personal strings that must never be committed (hard fail)
$local = if(Test-Path $localFile){ @(Get-Content $localFile | ? { $_ -and $_ -notmatch "^#" }) } else { @() }
$pat += $local
foreach($f in $files){
  if($fail -match [regex]::Escape($f)){ continue }
  $fi = Get-Item -LiteralPath $f -EA SilentlyContinue; if(-not $fi){ continue }
  $i=0
  foreach($line in [IO.File]::ReadLines($fi.FullName)){
    $i++
    foreach($w in $warnPat){ if($line -match $w){ $warns++; break } }
    foreach($p in $pat){ if($line -match $p){ $key="$f`:$i"; if($allow -contains $key -or $allow -contains "$f" -or ($allow | ? { $_ -like "text:*" -and $line.Contains($_.Substring(5)) })){ break }; $fail += "SUSPICIOUS [$p] ${key}: " + $line.Trim().Substring(0,[Math]::Min(100,$line.Trim().Length)); break } }
  }
}
if($fail){ $fail | Select -First 60 | % { Write-Host $_ -ForegroundColor Red }; Write-Host "CHECK FAILED: $($fail.Count) problem(s)" -ForegroundColor Red; exit 1 }
if($warns){ Write-Host "note: $warns line(s) contain the local Windows user name/path (non-secret; private repo only)" -ForegroundColor Yellow }
Write-Host "check OK ($($files.Count) staged files)" -ForegroundColor Green; exit 0


