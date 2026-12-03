# Compile FluxOMT (Release) et prépare le dossier dist\ : tout ce qu'il faut copier sur un autre PC.
$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
$out = Join-Path $root "build\Release"
$dist = Join-Path $root "dist"

cmake -S $root -B (Join-Path $root "build") -G "Visual Studio 17 2022" -A x64 | Out-Null
cmake --build (Join-Path $root "build") --config Release --target FluxOMT
if ($LASTEXITCODE -ne 0) { throw "La compilation a échoué." }

if (Test-Path $dist) { Remove-Item $dist -Recurse -Force }
New-Item -ItemType Directory -Force $dist, (Join-Path $dist "obs-plugin") | Out-Null

# l'application, les bibliothèques OMT, et le plugin OBS que l'application sait installer
Copy-Item (Join-Path $out "FluxOMT.exe"), (Join-Path $out "libomt.dll"), (Join-Path $out "libvmx.dll") $dist
Copy-Item (Join-Path $out "obs-plugin\omtplugin.dll") (Join-Path $dist "obs-plugin")

# les licences des composants embarqués
Copy-Item (Join-Path $root "third_party\omt\LICENSE.txt") (Join-Path $dist "LICENCE-OpenMediaTransport.txt")
Copy-Item (Join-Path $root "third_party\inter\LICENSE.txt") (Join-Path $dist "LICENCE-Inter.txt")

$size = (Get-ChildItem $dist -Recurse -File | Measure-Object Length -Sum).Sum / 1MB
Write-Host ("OK -> {0}  ({1:N0} Mo)" -f (Join-Path $dist "FluxOMT.exe"), $size)
