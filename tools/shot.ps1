# Captures a FluxOMT window to a PNG (PrintWindow, works even when the window is covered).
#   -Popup          : capture the newest other visible window of the app (menu, dialog) instead
param([string]$Out, [switch]$Popup)
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Text; using System.Runtime.InteropServices; using System.Collections.Generic;
public class W {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindowW(string c, string t);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc p, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  public struct RECT { public int l, t, r, b; }
  public static List<IntPtr> Windows(uint pid) {      // visible top-level windows, front to back
    var list = new List<IntPtr>();
    EnumWindows((h, l) => { uint p; GetWindowThreadProcessId(h, out p); RECT r; GetClientRect(h, out r);
      if (p == pid && IsWindowVisible(h) && r.r > 40 && r.b > 20) list.Add(h); return true; }, IntPtr.Zero);
    return list;
  }
}
"@
[W]::SetProcessDpiAwarenessContext([IntPtr](-4)) | Out-Null
$proc = Get-Process FluxOMT -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $proc) { Write-Output "FluxOMT is not running"; exit 1 }
$all = [W]::Windows([uint32]$proc.Id)
if ($all.Count -eq 0) { Write-Output "window not found"; exit 1 }
# the main window is the largest one; -Popup takes the frontmost (menu, dialog, alert)
$h = $all[0]
if (-not $Popup) {
  $best = 0
  foreach ($w in $all) { $rr = New-Object W+RECT; [W]::GetClientRect($w, [ref]$rr) | Out-Null; if ($rr.r * $rr.b -gt $best) { $best = $rr.r * $rr.b; $h = $w } }
}
$r = New-Object W+RECT
[W]::GetClientRect($h, [ref]$r) | Out-Null
$bmp = New-Object System.Drawing.Bitmap($r.r, $r.b)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$dc = $g.GetHdc()
[W]::PrintWindow($h, $dc, 3) | Out-Null   # PW_CLIENTONLY | PW_RENDERFULLCONTENT
$g.ReleaseHdc($dc)
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
Write-Output "$($r.r)x$($r.b)"
