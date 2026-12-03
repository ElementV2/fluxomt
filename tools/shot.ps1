# Captures the FluxOMT window to a PNG (PrintWindow, works even when the window is covered).
param([string]$Out, [string]$Class = "FluxOMTWindow", [int]$ClickX = -1, [int]$ClickY = -1)
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public class W {
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindowW(string c, string t);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll")] public static extern IntPtr SendMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  public struct RECT { public int l, t, r, b; }
}
"@
[W]::SetProcessDpiAwarenessContext([IntPtr](-4)) | Out-Null
if ($ClickX -ge 0) {
  $m = [W]::FindWindowW("FluxOMTWindow", [NullString]::Value)
  $lp = [IntPtr](($ClickY -shl 16) -bor $ClickX)
  [W]::SendMessageW($m, 0x0201, [IntPtr]1, $lp) | Out-Null   # WM_LBUTTONDOWN (client pixels)
  Start-Sleep -Milliseconds 300
}
$h = [W]::FindWindowW($Class, [NullString]::Value)
if ($h -eq [IntPtr]::Zero) { Write-Output "window not found"; exit 1 }
$r = New-Object W+RECT
[W]::GetClientRect($h, [ref]$r) | Out-Null
$bmp = New-Object System.Drawing.Bitmap($r.r, $r.b)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$dc = $g.GetHdc()
[W]::PrintWindow($h, $dc, 3) | Out-Null   # PW_CLIENTONLY | PW_RENDERFULLCONTENT
$g.ReleaseHdc($dc)
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
Write-Output "$($r.r)x$($r.b)"
