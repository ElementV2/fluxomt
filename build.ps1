# Compile FluxOMT (Release) et prépare le dossier dist\ : tout ce qu'il faut copier sur un autre PC.
# Prérequis : Visual Studio 2022 ou plus récent (charge « Développement Desktop en C++ », Windows SDK
# compris) et CMake. CMake choisit lui-même la version de Visual Studio installée la plus récente.
#   .\build.ps1             -> dist\
#   .\build.ps1 -Installer  -> dist\ puis build\installer\FluxOMT-Setup-x.y.z.exe (Inno Setup 6 requis)
param([switch]$Installer)
$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
$build = Join-Path $root "build"
$out = Join-Path $build "Release"
$dist = Join-Path $root "dist"
$package = Join-Path $build "package"      # assemblé ici (personne ne lance rien depuis build\), puis copié dans dist\

cmake -S $root -B $build -A x64
if ($LASTEXITCODE -ne 0) { throw "La configuration CMake a échoué." }
cmake --build $build --config Release --target FluxOMT FluxOMTMultiviewer
if ($LASTEXITCODE -ne 0) { throw "La compilation a échoué." }

if (Test-Path $package) { Remove-Item $package -Recurse -Force }
New-Item -ItemType Directory -Force $package, (Join-Path $package "obs-plugin") | Out-Null

# l'application, le multiviewer, les bibliothèques OMT, et le plugin OBS que l'application sait installer
Copy-Item (Join-Path $out "FluxOMT.exe"), (Join-Path $out "FluxOMTMultiviewer.exe"), (Join-Path $out "libomt.dll"), (Join-Path $out "libvmx.dll") $package
Copy-Item (Join-Path $out "obs-plugin\omtplugin.dll") (Join-Path $package "obs-plugin")

# les licences des composants embarqués
Copy-Item (Join-Path $root "third_party\omt\LICENSE.txt") (Join-Path $package "LICENCE-OpenMediaTransport.txt")
Copy-Item (Join-Path $root "third_party\omt\THIRD-PARTY-NOTICES.txt") (Join-Path $package "LICENCE-runtime-NET.txt")
Copy-Item (Join-Path $root "third_party\inter\LICENSE.txt") (Join-Path $package "LICENCE-Inter.txt")

# dist\ : la même chose, à copier à la main. Un fichier en cours d'utilisation (une application lancée
# depuis dist\) est laissé tel quel, avec un avertissement : il n'empêche ni la compilation ni l'installateur.
New-Item -ItemType Directory -Force $dist, (Join-Path $dist "obs-plugin") | Out-Null
$locked = @()
foreach ($file in Get-ChildItem $package -Recurse -File) {
    $target = Join-Path $dist $file.FullName.Substring($package.Length + 1)
    try { Copy-Item $file.FullName $target -Force -ErrorAction Stop } catch { $locked += $target }
}
$size = (Get-ChildItem $package -Recurse -File | Measure-Object Length -Sum).Sum / 1MB
Write-Host ("OK -> {0}  ({1:N0} Mo)" -f (Join-Path $dist "FluxOMT.exe"), $size)
foreach ($l in $locked) { Write-Warning "En cours d'utilisation, pas mis à jour : $l" }

if ($Installer) {
    # la version : celle de project() dans CMakeLists.txt, la seule à changer pour une nouvelle version
    $version = [regex]::Match((Get-Content (Join-Path $root "CMakeLists.txt") -Raw), 'project\(FluxOMT VERSION ([0-9.]+)').Groups[1].Value
    if (-not $version) { throw "Version introuvable dans CMakeLists.txt." }
    $iscc = @((Get-Command ISCC.exe -ErrorAction SilentlyContinue).Source,
              "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe",
              "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
              "$env:ProgramFiles\Inno Setup 6\ISCC.exe") | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
    if (-not $iscc) { throw "Inno Setup 6 est introuvable (https://jrsoftware.org/isinfo.php)." }
    & $iscc /Qp "/DAppVersion=$version" "/DSourceDir=$package" (Join-Path $root "installer\FluxOMT.iss")
    if ($LASTEXITCODE -ne 0) { throw "La création de l'installateur a échoué." }
    $setup = Join-Path $build "installer\FluxOMT-Setup-$version.exe"
    Write-Host ("OK -> {0}  ({1:N1} Mo)" -f $setup, ((Get-Item $setup).Length / 1MB))
}
