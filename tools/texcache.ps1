# Prepares the texture cache of the Vita on the PC (R080). Usage:
#   powershell -ExecutionPolicy Bypass -File tools\texcache.ps1 [-Paks <Content\Paks>] [-Every 8]
# Three silent playthroughs of the start of the game run at the same time through the null GPU
# backend and write every texture they need, with the size limits of the Vita, in the format of
# ux0:data/PukeyVita/cache. The result goes to build\vita_deploy\ux0\data\PukeyVita\cache: copy
# it to the memory card. It holds pictures of the game and must not be put into Git.
# A texture that is missing here is decoded on the console once, as before.
# R085: the pictures of the animations are cut to what is not empty and asked for ahead, all frames
# of an animation at once (PV_TEXAHEAD); --books adds the animations these games do not play.
# The files are made anew every time: old limits must not stay in the folder.
param([string]$Paks='C:\Program Files (x86)\Steam\steamapps\common\PUKEY_GODDESS_SHOT_TRICK\PUKEY_GODDESS_SHOT_TRICK\Content\Paks',
      [int]$Every=8,[string]$Exe='build\pc\check_ui.exe',[string]$Out='build\vita_deploy\ux0\data\PukeyVita\cache')
$root=Split-Path -Parent $PSScriptRoot; Set-Location $root
$work="$root\build\texcache"; New-Item -ItemType Directory -Force $work,$Out | Out-Null
$boot='--boot','--key','7','--accept','12','--down','12.5','--down','13','--accept','14'
$skip=@(); for ($t=24;$t -le 111;$t+=3) { $skip+='--accept',"$t" }
$skip+='--down','121','--accept','122'
function New-Turns([int]$End,[int]$From=0,[int]$To=-1) {     # between From and To only confirm
  $a=@(); for ($t=126;$t -le $End;$t+=2) { if ($t -lt $From -or $t -gt $To) { $a+='--down',"$($t-0.5)" }; $a+='--accept',"$t" }; $a
}
$runs=@(
  @{ name='round';  end=250; env=@{}; turns=New-Turns 250 },
  @{ name='lost';   end=600; env=@{ PV_PLAYER_ALCOHOL_MAX='2' }; turns=New-Turns 600 },
  @{ name='search'; end=560; env=@{ PV_CHOBI_RANDOM_SKIP='1' }; turns=New-Turns 560 205 223 })
$env:PV_AUDIO_OFF='1'; $env:PV_TEST_BLIND='1'; $env:PV_TEXAHEAD='1'
$jobs=foreach ($r in $runs) {
  # A folder each: no shared files. check_ui saves its last frame in build\png below it.
  $dir="$work\$($r.name)"; New-Item -ItemType Directory -Force $dir,"$dir\build\png" | Out-Null
  Get-ChildItem $dir -File -Filter *.rgba | Remove-Item
  $env:PV_TEXCACHE=$dir
  foreach ($k in $r.env.Keys) { Set-Item "Env:$k" $r.env[$k] }
  $list=@("`"$Paks`"","`"$root\build\schema.txt`"",'en')+$boot+$skip+$r.turns+@('--time',"$($r.end)",'--frames',"$($r.end)",'--null','--render-every',"$Every",$(if ($r.name -eq 'round') { '--books' }))
  $p=Start-Process (Resolve-Path $Exe).Path -ArgumentList ($list -join ' ') -WorkingDirectory $dir -RedirectStandardOutput "$dir\out.txt" -RedirectStandardError "$dir\err.txt" -PassThru -WindowStyle Hidden
  $null=$p.Handle
  foreach ($k in $r.env.Keys) { Remove-Item "Env:$k" }
  @{ name=$r.name; p=$p; dir=$dir }
}
Remove-Item Env:PV_TEXCACHE,Env:PV_TEXAHEAD
$bad=0
foreach ($j in $jobs) { $j.p.WaitForExit(); if ($j.p.ExitCode) { $bad++ } }
if (-not $bad) { Get-ChildItem $Out -File -Filter *.rgba | Remove-Item }      # the folder of this script only
foreach ($j in $jobs) {
  $files=@(Get-ChildItem $j.dir -File -Filter *.rgba)
  "$($j.name): exit $($j.p.ExitCode), $($files.Count) textures"
  $files | ForEach-Object { if (-not (Test-Path "$Out\$($_.Name)")) { Copy-Item $_.FullName $Out } }
}
$all=@(Get-ChildItem $Out -File -Filter *.rgba)
"$Out`: $($all.Count) textures, $([math]::Round(($all | Measure-Object Length -Sum).Sum/1MB,1)) MB"
exit $bad
