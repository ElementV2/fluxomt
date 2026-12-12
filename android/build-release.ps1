# Compile l'APK de publication de FluxOMT pour Android, signé avec la clé de publication.
#   .\build-release.ps1          -> dist\FluxOMT-Android-x.y.z.apk (et son empreinte SHA-256)
# La clé et ses mots de passe sont hors du dépôt : %USERPROFILE%\.fluxomt\android-keystore.properties
# (ou le fichier désigné par FLUXOMT_KEYSTORE_PROPERTIES). Sans elle, le script s'arrête.
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

$props = if ($env:FLUXOMT_KEYSTORE_PROPERTIES) { $env:FLUXOMT_KEYSTORE_PROPERTIES } else { "$env:USERPROFILE\.fluxomt\android-keystore.properties" }
if (-not (Test-Path $props)) { throw "Clé de publication introuvable : $props" }

if (-not $env:JAVA_HOME) {
    $jdk = Get-ChildItem "C:\Program Files\Eclipse Adoptium" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $jdk) { throw "JDK 17 introuvable : winget install EclipseAdoptium.Temurin.17.JDK" }
    $env:JAVA_HOME = $jdk.FullName
}

# le numéro de FluxOMT, le même que pour Windows
$version = (Select-String -Path ..\CMakeLists.txt -Pattern 'project\(FluxOMT VERSION (\d+\.\d+\.\d+)').Matches[0].Groups[1].Value
& .\gradlew.bat --console=plain clean assembleRelease
if ($LASTEXITCODE -ne 0) { throw "La compilation a échoué." }

$apk = "app\build\outputs\apk\release\FluxOMT-Android-$version-release.apk"
$sdk = if ($env:ANDROID_HOME) { $env:ANDROID_HOME } else { "$env:LOCALAPPDATA\Android\Sdk" }
$apksigner = Get-ChildItem "$sdk\build-tools" -Directory | Sort-Object Name -Descending | Select-Object -First 1 | ForEach-Object { "$($_.FullName)\apksigner.bat" }
& $apksigner verify --print-certs $apk | Select-String 'Signer #1 certificate (DN|SHA-256)'
if ($LASTEXITCODE -ne 0) { throw "La signature de l'APK n'est pas valide." }

New-Item -ItemType Directory -Force dist | Out-Null
$out = "dist\FluxOMT-Android-$version.apk"
Copy-Item $apk $out -Force
$hash = (Get-FileHash $out -Algorithm SHA256).Hash.ToLower()
"OK : $out"
"SHA-256 : $hash"
