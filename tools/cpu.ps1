# Measures the real CPU use of FluxOMT with QueryProcessCycleTime. The usual counters
# (Task Manager, Get-Process) sample on the timer tick and miss threads that work in short bursts.
param([int]$Seconds = 8)
Add-Type @"
using System; using System.Runtime.InteropServices;
public class Cyc {
  [DllImport("kernel32.dll")] public static extern bool QueryProcessCycleTime(IntPtr h, out ulong c);
  [DllImport("kernel32.dll")] public static extern ulong __rdtsc_dummy();
}
"@ -ErrorAction SilentlyContinue
$p = Get-Process FluxOMT -ErrorAction Stop | Select-Object -First 1
$mhz = (Get-CimInstance Win32_Processor | Select-Object -First 1).MaxClockSpeed
[uint64]$a = 0; [uint64]$b = 0
[Cyc]::QueryProcessCycleTime($p.Handle, [ref]$a) | Out-Null
$t0 = $p.TotalProcessorTime.TotalSeconds
$w = [Diagnostics.Stopwatch]::StartNew(); Start-Sleep -Seconds $Seconds
[Cyc]::QueryProcessCycleTime($p.Handle, [ref]$b) | Out-Null
$p.Refresh(); $t1 = $p.TotalProcessorTime.TotalSeconds
$el = $w.Elapsed.TotalSeconds
$cpu = ($b - $a) / ($mhz * 1e6)
"{0:N1} % d'un coeur d'apres les cycles ({1:N1} % d'apres le compteur classique), {2} threads logiques, RAM {3:N0} Mo" -f ($cpu / $el * 100), (($t1 - $t0) / $el * 100), [Environment]::ProcessorCount, ($p.WorkingSet64 / 1MB)
