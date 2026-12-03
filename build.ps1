# Compile FluxOMT (Release) et prépare le dossier dist\ prêt à copier.
$ErrorActionPreference = "Stop"
cmake -S $PSScriptRoot -B "$PSScriptRoot\build" -G "Visual Studio 17 2022" -A x64 | Out-Null
cmake --build "$PSScriptRoot\build" --config Release --target FluxOMT
New-Item -ItemType Directory -Force "$PSScriptRoot\dist" | Out-Null
Copy-Item "$PSScriptRoot\build\Release\FluxOMT.exe", "$PSScriptRoot\build\Release\libomt.dll", "$PSScriptRoot\build\Release\libvmx.dll" "$PSScriptRoot\dist" -Force
Write-Host "OK -> $PSScriptRoot\dist\FluxOMT.exe"
