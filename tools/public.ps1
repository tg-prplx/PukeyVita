# Makes the copy for GitHub: the files of the last commit without the working journals (export-ignore
# in .gitattributes), as a new repository with one commit. Nothing is sent anywhere. Usage:
#   powershell -ExecutionPolicy Bypass -File tools\public.ps1 -Name <author> -Email <address> [-Git <git.exe>]
param([Parameter(Mandatory)][string]$Name,[Parameter(Mandatory)][string]$Email,[string]$Git='git',[string]$Out='build\github\PukeyVita')
$ErrorActionPreference='Stop'
$root=Split-Path -Parent $PSScriptRoot; Set-Location $root
if (Test-Path $Out) { throw "$Out already exists: move it away or pass another -Out" }
New-Item -ItemType Directory -Force $Out | Out-Null
$zip="$root\build\github\export.zip"
& $Git archive --format=zip -o $zip HEAD; if ($LASTEXITCODE) { throw 'git archive' }
Expand-Archive $zip $Out; Remove-Item $zip
# Nothing of the game and nothing personal may leave.
$files=Get-ChildItem $Out -Recurse -File -Force
$bad=@($files | Where-Object { $_.Extension -match '^\.(pak|utoc|ucas|uasset|umap|exe|dll|vpk|mp4|aac|wav|ueba|rgba|bin|suprx|skprx|self|elf|log)$' })
$own=@($files | Where-Object { $_.Extension -notin '.png','.pvs' } | Select-String -SimpleMatch -Pattern $env:USERPROFILE,"\Users\$env:USERNAME\")
if ($bad.Count -or $own.Count) { $bad.FullName; $own | ForEach-Object { "$($_.Path):$($_.LineNumber)" }; throw 'files that must not be published' }
Set-Location $Out
& $Git init -q -b main; & $Git add -A
& $Git -c "user.name=$Name" -c "user.email=$Email" commit -q -m 'PukeyVita'
if ($LASTEXITCODE) { throw 'git commit' }
"ready: $Out, $($files.Count) files, $([math]::Round(($files | Measure-Object Length -Sum).Sum/1MB,1)) MB"
