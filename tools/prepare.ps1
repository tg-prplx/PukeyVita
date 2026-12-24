# Prepares the data of your own copy of the game (the Steam folder is only read). Usage:
#   powershell -ExecutionPolicy Bypass -File tools\prepare.ps1 [-Target pc|vita] [-Game <folder>] [-Ffmpeg <exe>]
# pc:   build\schema.txt and build\vita_audio (the sounds); pictures and video are read from the game.
# vita: build\vita_deploy\ux0\data\PukeyVita, the folder to copy to the memory card (about 1.3 GB):
#       Paks, schema.txt, video and audio made again for the decoders of the console, and cache with
#       the first pictures (-NoCache leaves it out: the console then makes them itself, slower).
# Needs build\pc (tools\build.cmd pc), Python 3.10+ and ffmpeg. What is ready is not made
# again, so the script can be started anew after an error.
param([ValidateSet('pc','vita')][string]$Target='vita',[string]$Game='',[string]$Ffmpeg='',[string]$Python='',[switch]$NoCache)
$ErrorActionPreference='Stop'
$name='PUKEY_GODDESS_SHOT_TRICK'
$root=Split-Path -Parent $PSScriptRoot; Set-Location $root

function Find-Game {
  $steam=@()
  foreach ($k in 'HKCU:\Software\Valve\Steam','HKLM:\SOFTWARE\WOW6432Node\Valve\Steam') {
    $v=Get-ItemProperty $k -ErrorAction SilentlyContinue
    if ($v) { $steam+=@($v.SteamPath,$v.InstallPath) | Where-Object { $_ } }
  }
  $steam+="${env:ProgramFiles(x86)}\Steam"
  foreach ($s in $steam | Select-Object -Unique) {
    $libraries=@($s)
    $list=Join-Path $s 'steamapps\libraryfolders.vdf'
    if (Test-Path -LiteralPath $list) {
      $libraries+=[regex]::Matches([IO.File]::ReadAllText($list),'"path"\s+"([^"]+)"') | ForEach-Object { $_.Groups[1].Value.Replace('\\','\') }
    }
    foreach ($l in $libraries) {
      $g=Join-Path $l "steamapps\common\$name"
      if (Test-Path -LiteralPath $g) { return (Resolve-Path -LiteralPath $g).ProviderPath }
    }
  }
}
function Invoke-Step([string]$Title,[string]$Exe,[string[]]$List) {
  Write-Host "== $Title"
  & $Exe @List | Out-Host
  if ($LASTEXITCODE) { throw "$Title`: exit code $LASTEXITCODE" }
}

if (-not $Game) { $Game=Find-Game }
if (-not $Game) { throw "The game is not found. Pass its folder: -Game 'D:\Steam\steamapps\common\$name'" }
$exe="$Game\$name\Binaries\Win64\$name-Win64-Shipping.exe"
$paks="$Game\$name\Content\Paks"
foreach ($p in $exe,"$paks\$name-Windows.utoc") { if (-not (Test-Path -LiteralPath $p)) { throw "No $p" } }
Write-Host "game: $Game"
if (-not $Python) {
  $found=Get-Command python,py -ErrorAction SilentlyContinue | Where-Object { $_.Source -notmatch 'WindowsApps' -or (& $_.Source --version) } | Select-Object -First 1
  if (-not $found) { throw 'Python 3.10+ is not found: https://www.python.org/downloads/' }
  $Python=$found.Source
}
New-Item -ItemType Directory -Force build | Out-Null
Invoke-Step 'schema' $Python @('tools\reflect.py',$exe)
if (-not $Ffmpeg) {
  $found=Get-Command ffmpeg -ErrorAction SilentlyContinue | Select-Object -First 1
  if (-not $found) { throw 'ffmpeg is not found: winget install Gyan.FFmpeg, then open a new window, or pass -Ffmpeg <exe>' }
  $Ffmpeg=$found.Source
}
foreach ($n in 'export_audio','check_ui') { if (-not (Test-Path "build\pc\$n.exe")) { throw "No build\pc\$n.exe: run tools\build.cmd pc first" } }
if (-not (Test-Path build\audio_ueba\manifest.tsv)) { Invoke-Step 'sounds' 'build\pc\export_audio.exe' @($paks,'build\audio_ueba') }
Invoke-Step 'audio (a minute or two)' $Python @('tools\vita_audio.py','build\audio_ueba','build\vita_audio','--ffmpeg',$Ffmpeg)
if ($Target -eq 'pc') { Write-Host 'ready: start build\pc\PukeyVita.exe'; exit 0 }

$out='build\vita_deploy\ux0\data\PukeyVita'
New-Item -ItemType Directory -Force "$out\Paks","$out\video","$out\audio" | Out-Null
Copy-Item build\schema.txt $out -Force
Write-Host '== Paks'
foreach ($f in 'global.utoc','global.ucas',"$name-Windows.pak","$name-Windows.ucas","$name-Windows.utoc") {
  $from=Get-Item -LiteralPath "$paks\$f"; $to="$out\Paks\$f"
  if (-not (Test-Path $to) -or (Get-Item $to).Length -ne $from.Length) { Copy-Item -LiteralPath $from.FullName $to }
}
Invoke-Step 'video (several minutes)' $Python @('tools\vita_video.py',$paks,"$out\video",'--ffmpeg',$Ffmpeg)
Copy-Item build\vita_audio\* "$out\audio" -Recurse -Force
if (-not $NoCache) {
  Invoke-Step 'pictures (several minutes)' 'powershell' @('-NoProfile','-ExecutionPolicy','Bypass','-File','tools\texcache.ps1','-Paks',$paks)
}
$files=Get-ChildItem $out -Recurse -File
"ready: $out, $($files.Count) files, $([math]::Round(($files | Measure-Object Length -Sum).Sum/1GB,2)) GB"
