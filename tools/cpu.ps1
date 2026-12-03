param([int]$Seconds = 8)
$p = Get-Process FluxOMT -ErrorAction Stop
$c0 = $p.TotalProcessorTime.TotalSeconds; Start-Sleep -Seconds $Seconds
$p.Refresh(); $c1 = $p.TotalProcessorTime.TotalSeconds
$cores = [Environment]::ProcessorCount
"{0:N1} % d'un coeur ({1:N2} % du CPU total, {2} threads logiques), RAM {3:N0} Mo" -f (($c1-$c0)/$Seconds*100), (($c1-$c0)/$Seconds*100/$cores), $cores, ($p.WorkingSet64/1MB)
