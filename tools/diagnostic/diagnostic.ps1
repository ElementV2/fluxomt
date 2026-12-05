# Diagnostic FluxOMT : rassemble dans rapport.txt ce qu'il faut pour comprendre pourquoi une source
# ne donne pas d'image. Ne modifie rien sur le PC. A lancer par diagnostic.cmd.
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$r = Join-Path $here ("rapport-" + $env:COMPUTERNAME + ".txt")
function Out($s) { Add-Content -Path $r -Value $s -Encoding UTF8 }
Set-Content -Path $r -Value ("=== Diagnostic FluxOMT, " + (Get-Date -Format "dd/MM/yyyy HH:mm")) -Encoding UTF8
Out ("Windows : " + [Environment]::OSVersion.VersionString)

Out ""; Out "=== FluxOMT installe"
$exe = Join-Path $env:LOCALAPPDATA "Programs\FluxOMT\FluxOMT.exe"
if (Test-Path $exe) { Out ("version " + (Get-Item $exe).VersionInfo.ProductVersion) } else { Out "introuvable dans $exe" }
$run = Get-Process FluxOMT -ErrorAction SilentlyContinue
Out ("en cours d'execution : " + $(if ($run) { "oui" } else { "non" }))

Out ""; Out "=== Cartes graphiques"
Get-CimInstance Win32_VideoController | ForEach-Object { Out ("{0} | pilote {1} | {2}x{3}" -f $_.Name, $_.DriverVersion, $_.CurrentHorizontalResolution, $_.CurrentVerticalResolution) }

Out ""; Out "=== Reglages (video et audio)"
$ini = Join-Path $env:APPDATA "FluxOMT\settings.ini"
if (Test-Path $ini) {
  $sec = ""
  foreach ($l in [IO.File]::ReadAllLines($ini)) {
    if ($l.StartsWith("[")) { $sec = $l }
    elseif (($sec -eq "[video]" -and $l -match "^(source|display|displayFriendly|resolution|fps|quality|overlay|pictureDelay)=") -or ($sec -eq "[audio]" -and $l -match "^device\d=")) { Out "$sec $l" }
  }
} else { Out "aucun reglage enregistre" }

Out ""; Out "=== Capture d'ecran (comme FluxOMT, 3 s)"
& (Join-Path $here "screentest.exe") 3 2>&1 | ForEach-Object { Out "   $_" }

Out ""; Out "=== Cameras vues par FluxOMT, et essai d'ouverture de chacune (4 s)"
$cams = & (Join-Path $here "camtest.exe") 2>&1 | ForEach-Object { "$_".Trim() } | Where-Object { $_ }
if (-not $cams) { Out "aucune camera" }
foreach ($c in $cams) {
  if ($c -match "^vMix|^OBS") { Out "$c (camera virtuelle, non essayee)"; continue }
  Out "--- $c"
  & (Join-Path $here "camtest.exe") $c 4 2>&1 | ForEach-Object { Out "   $_" }
}

Out ""; Out "=== Sortie audio par defaut (celle que capture 'Son du PC' sur 'Par defaut')"
try {
Add-Type -ErrorAction Stop @"
using System; using System.Runtime.InteropServices;
public static class FxAudio {
  [ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")] class En {}
  [Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
  interface IEn { [PreserveSig] int EnumAudioEndpoints(int f, int m, out IntPtr d); [PreserveSig] int GetDefaultAudioEndpoint(int f, int r, out IDev d); }
  [Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
  interface IDev { [PreserveSig] int Activate(ref Guid i, int c, IntPtr p, out IntPtr o); [PreserveSig] int OpenPropertyStore(int a, out IntPtr s);
                   [PreserveSig] int GetId([MarshalAs(UnmanagedType.LPWStr)] out string id); }
  public static string Default(int flow, int role) { IDev d; string id = null; if (((IEn)new En()).GetDefaultAudioEndpoint(flow, role, out d) == 0 && d != null) d.GetId(out id); return id; }
}
"@
} catch {}
function Out-Endpoint($id, $kind) {
  if (-not $id) { Out "$kind : aucune"; return }
  $guid = $id.Substring($id.LastIndexOf(".") + 1)
  $flow = if ($kind -like "Micro*") { "Capture" } else { "Render" }
  $base = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\$flow\$guid"
  try {
    $p = Get-ItemProperty "$base\Properties" -ErrorAction Stop
    Out ("{0} : {1} / {2}" -f $kind, $p.'{a45c254e-df1c-4efd-8020-67d146a850e0},2', $p.'{b3f8fa53-0004-438e-9003-51a46e139bfc},6')
    $bus = $p.'{a45c254e-df1c-4efd-8020-67d146a850e0},24'
    if ($bus) { Out "   bus : $bus" }
  } catch { Out "$kind : $id (proprietes illisibles)" }
  try {
    $fx = Get-ItemProperty "$base\FxProperties" -ErrorAction Stop
    $off = $fx.'{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},5'
    Out ("   ameliorations audio : " + $(if ($off -eq 1) { "desactivees" } else { "actives (ou non precise)" }))
    $apo = $fx.PSObject.Properties | Where-Object { $_.Name -match "^\{d04e05a6-594b-4fb6-a80d-01af5eed7d1d\}" -and $_.Value } | ForEach-Object { $_.Value }
    if ($apo) { Out ("   traitements du pilote : " + (($apo | Select-Object -Unique) -join ", ")) }
  } catch { Out "   traitements : aucun declare" }
}
Out-Endpoint ([FxAudio]::Default(0, 0)) "Sortie par defaut"
Out-Endpoint ([FxAudio]::Default(0, 1)) "Sortie multimedia"
Out-Endpoint ([FxAudio]::Default(1, 0)) "Micro par defaut"
$svc = Get-Service -ErrorAction SilentlyContinue | Where-Object { $_.Status -eq "Running" -and $_.DisplayName -match "Nahimic|Dolby|Sonic|Realtek|DTS|Waves|MaxxAudio|SteelSeries|Voicemod|Bluetooth Audio|Audio" } | ForEach-Object { $_.DisplayName }
Out ("logiciels audio en marche : " + $(if ($svc) { ($svc | Select-Object -Unique) -join " | " } else { "aucun repere" }))

Out ""; Out "=== Reseau"
try { Get-NetConnectionProfile | ForEach-Object { Out ("{0} | {1} | profil {2}" -f $_.InterfaceAlias, $_.Name, $_.NetworkCategory) } } catch { Out "profil reseau illisible" }
try {
  $rules = Get-NetFirewallRule -ErrorAction Stop | Where-Object { $_.DisplayName -match "FluxOMT|fluxomt" }
  if (-not $rules) { Out "pare-feu : aucune regle pour FluxOMT" }
  foreach ($x in $rules) { Out ("pare-feu : {0} | {1} | {2} | active {3} | profils {4}" -f $x.DisplayName, $x.Direction, $x.Action, $x.Enabled, $x.Profile) }
} catch { Out "pare-feu illisible" }

Out ""; Out "=== Flux OMT visibles depuis ce PC"
$found = & (Join-Path $here "omtprobe.exe") list 2>&1 | ForEach-Object { "$_" }
if (-not $found) { Out "aucun" }
foreach ($f in $found) { Out $f }
$mine = $found | Where-Object { $_ -match [regex]::Escape($env:COMPUTERNAME) } | ForEach-Object { $_ -replace "^found: ", "" }
if (-not $mine) { Out ""; Out "Aucun flux de ce PC : lancez 'Demarrer le flux' dans FluxOMT puis relancez ce diagnostic." }
foreach ($m in $mine) {
  Out ""; Out "=== Ce que ce PC envoie vraiment : $m (5 s)"
  & (Join-Path $here "omtprobe.exe") $m 5 2>&1 | ForEach-Object { "$_" } | Where-Object { $_ -match "frames:|distinct|size:|bytes received|timeout|audio|peak|failed" } | ForEach-Object { Out "   $_" }
}
Out ""; Out "=== Fin"
Start-Process notepad.exe $r
