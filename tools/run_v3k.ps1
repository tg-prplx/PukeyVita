# Run a VPK in portable Vita3K (build\vita3k), take window screenshots, stop. Usage:
#   run_v3k.ps1 -Vpk build\vita\PukeyVita.vpk -Seconds 120 -Shots 30,60,90 -Out build\code\agent_X\v3k
# ux0:data/PukeyVita -> build\vita3k\pref\ux0\data\PukeyVita (Paks/video/audio are junctions).
# Diagnostic files (cpu.txt/gxmtest.txt/gxmsafe.txt) go into that folder; gxm.log is written there.
# Log: build\vita3k\bin\vita3k.log.
param([string]$Vpk='build\vita\PukeyVita.vpk',[int]$Seconds=90,[string[]]$Shots=@('45','80'),[string]$Out='build\code\v3k',[int]$Volume=0)
$root="$(Split-Path -Parent $PSScriptRoot)\build\vita3k"; New-Item -ItemType Directory -Force $Out | Out-Null
$vpkFull=(Resolve-Path $Vpk).Path
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public class V3W { [DllImport("user32.dll")] public static extern bool SetProcessDPIAware(); [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out R r); [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
public struct R { public int L,T,Rt,B; } }
"@ -ErrorAction SilentlyContinue
[V3W]::SetProcessDPIAware() | Out-Null   # whole window in the shots on a scaled desktop
# Silent by default (R079): the emulator otherwise plays the game aloud during every check.
# Only the output volume changes; audio.log still counts underruns.
$cfg="$root\bin\config.yml"
if(Test-Path $cfg){ $y=[IO.File]::ReadAllText($cfg); [IO.File]::WriteAllText($cfg,($y -replace '(?m)^audio-volume: \d+',"audio-volume: $Volume")) }
$p=Start-Process "$root\bin\Vita3K.exe" -ArgumentList '--frontend','sdl',"`"$vpkFull`"" -WorkingDirectory "$root\bin" -PassThru
$t0=Get-Date
# "-File ... -Shots 40,72" passes one string (as [int[]] it became 4072 and the run never ended).
$times=@($Shots | ForEach-Object { $_ -split '[,; ]+' } | Where-Object { $_ } | ForEach-Object { [int]$_ } | Where-Object { $_ -le $Seconds })
foreach($s in $times){
  while(((Get-Date)-$t0).TotalSeconds -lt $s){ Start-Sleep -Milliseconds 300; if($p.HasExited){break} }
  if($p.HasExited){ "exited early code $($p.ExitCode)"; break }
  $p.Refresh(); $h=$p.MainWindowHandle; $r=New-Object V3W+R; [V3W]::GetClientRect($h,[ref]$r)|Out-Null
  $bmp=New-Object Drawing.Bitmap ([Math]::Max(1,$r.Rt)),([Math]::Max(1,$r.B)),([Drawing.Imaging.PixelFormat]::Format24bppRgb); $g=[Drawing.Graphics]::FromImage($bmp); $dc=$g.GetHdc(); [V3W]::PrintWindow($h,$dc,3)|Out-Null; $g.ReleaseHdc($dc); $bmp.Save("$Out\shot_$s.png"); "shot $s"
}
while(((Get-Date)-$t0).TotalSeconds -lt $Seconds -and -not $p.HasExited){ Start-Sleep 1 }
if(-not $p.HasExited){ Stop-Process -Id $p.Id }
Copy-Item "$root\bin\vita3k.log" "$Out\vita3k.log" -Force -ErrorAction SilentlyContinue
Copy-Item "$root\pref\ux0\data\PukeyVita\gxm.log" "$Out\gxm.log" -Force -ErrorAction SilentlyContinue
"done"