# Captures the real screen around the FluxOMT window (frame, corners, shadow), by raising it briefly.
param([string]$Out)
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public class E {
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint f);
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  public struct RECT { public int l, t, r, b; }
}
"@
[E]::SetProcessDpiAwarenessContext([IntPtr](-4)) | Out-Null
$p = Get-Process FluxOMT -ErrorAction Stop | Select-Object -First 1
$h = $p.MainWindowHandle
[E]::SetWindowPos($h, [IntPtr](-1), 0, 0, 0, 0, 0x13) | Out-Null   # topmost, no move/size/activate
Start-Sleep -Milliseconds 400
$r = New-Object E+RECT
[E]::GetWindowRect($h, [ref]$r) | Out-Null
$m = 28
$bmp = New-Object System.Drawing.Bitmap(($r.r - $r.l + 2 * $m), ($r.b - $r.t + 2 * $m))
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($r.l - $m, $r.t - $m, 0, 0, $bmp.Size)
[E]::SetWindowPos($h, [IntPtr](-2), 0, 0, 0, 0, 0x13) | Out-Null   # back to normal
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
Write-Output "$($bmp.Width)x$($bmp.Height)"
