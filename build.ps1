# Compile FluxOMT (Release) et prépare le dossier dist\ : tout ce qu'il faut copier sur un autre PC.
# Prérequis : Visual Studio 2022 ou plus récent (charge « Développement Desktop en C++ », Windows SDK
# compris) et CMake. CMake choisit lui-même la version de Visual Studio installée la plus récente.
$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
$build = Join-Path $root "build"
$out = Join-Path $build "Release"
$dist = Join-Path $root "dist"

cmake -S $root -B $build -A x64
if ($LASTEXITCODE -ne 0) { throw "La configuration CMake a échoué." }
cmake --build $build --config Release --target FluxOMT FluxOMTMultiviewer
if ($LASTEXITCODE -ne 0) { throw "La compilation a échoué." }

if (Test-Path $dist) { Remove-Item $dist -Recurse -Force }
New-Item -ItemType Directory -Force $dist, (Join-Path $dist "obs-plugin") | Out-Null

# l'application, le multiviewer, les bibliothèques OMT, et le plugin OBS que l'application sait installer
Copy-Item (Join-Path $out "FluxOMT.exe"), (Join-Path $out "FluxOMTMultiviewer.exe"), (Join-Path $out "libomt.dll"), (Join-Path $out "libvmx.dll") $dist
Copy-Item (Join-Path $out "obs-plugin\omtplugin.dll") (Join-Path $dist "obs-plugin")

# les licences des composants embarqués
Copy-Item (Join-Path $root "third_party\omt\LICENSE.txt") (Join-Path $dist "LICENCE-OpenMediaTransport.txt")
Copy-Item (Join-Path $root "third_party\omt\THIRD-PARTY-NOTICES.txt") (Join-Path $dist "LICENCE-runtime-NET.txt")
Copy-Item (Join-Path $root "third_party\inter\LICENSE.txt") (Join-Path $dist "LICENCE-Inter.txt")

$size = (Get-ChildItem $dist -Recurse -File | Measure-Object Length -Sum).Sum / 1MB
Write-Host ("OK -> {0}  ({1:N0} Mo)" -f (Join-Path $dist "FluxOMT.exe"), $size)
