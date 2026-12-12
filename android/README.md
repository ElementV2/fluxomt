# FluxOMT pour Android

**Envoyez la caméra, l'écran et le micro d'un téléphone ou d'une tablette en Open Media Transport (OMT), et regardez les
sources OMT du réseau dans un Multiviewer de poche.**
Version Android de [FluxOMT](https://github.com/ElementV2/fluxomt) (Windows), compatible avec FluxOMT, le FluxOMT
Multiviewer, vMix et OBS Studio (plugin OMT).

Android 8.0 ou plus récent, processeur ARM 64 bits (arm64-v8a : la quasi-totalité des téléphones et tablettes
depuis 2017).

## Ce que fait l'application

**Envoyer**

- **Caméra** avant ou arrière (et les autres objectifs que l'appareil expose), en 720p, 1080p, 1440p ou 4K selon
  la caméra, de 24 à 60 images/s selon ce qu'elle tient. L'image suit l'orientation de l'appareil : tenu en paysage,
  le flux est en paysage.
- **Écran de l'appareil** (choisir « Écran de l'appareil » dans **Source**) : en taille native ou réduite (côté
  court 720, 1080, 1440), de 24 à 60 images/s à cadence fixe, même quand l'écran ne bouge pas. Android demande
  votre accord à chaque démarrage du flux. Suit la rotation.
- **Caméra incrustée** sur l'écran : une caméra (avant, arrière…) posée dans un coin, de 20 à 50 % du petit côté ;
  coin et taille se changent en direct.
- **Son de l'appareil** pendant le partage de l'écran (vidéos, jeux… ; Android 10 et plus), mélangé au micro.
- **Micro** de l'appareil en 48 kHz, stéréo s'il l'est, avec gain de −24 à +24 dB, vumètre et limiteur doux à −1 dBFS.
- **Qualité** : Automatique (suit ce que demandent les récepteurs), Économique, Standard, Haute (profils VMX OMT).
- **Léger** : sans récepteur, rien n'est encodé ni envoyé. Un récepteur en aperçu ne reçoit que l'aperçu intégré
  au flux (environ dix fois moins de débit).
- **Tally** : « À L'ANTENNE » (rouge) ou « EN PRÉPARATION » (vert) sur l'aperçu quand vMix ou un autre récepteur
  met la source au programme ou en preview.
- **En arrière-plan** : le direct continue écran éteint ; une notification permet de l'arrêter. Le Wi-Fi est tenu
  en mode faible latence pendant le direct.
- Le flux apparaît sur le réseau sous le nom `NOM-DE-L'APPAREIL (Nom du flux)` (le nom de l'appareil se règle dans
  **Paramètres › À propos du téléphone**).

**Recevoir**

- **Mosaïque** de 1, 2, 2 × 2, 3 × 3 ou 4 × 4 sources ; les sources trouvées remplissent les vignettes libres.
- **Appui** : sélectionne la vignette qu'on entend. **Double appui** : la source en plein écran, en pleine qualité
  (retour arrière pour revenir). **Appui long** : choisir la source de la vignette, la libérer, ou **ajouter une
  source par son adresse** (`192.168.1.20:6400`) quand la découverte automatique ne passe pas (réseau invité,
  multicast filtré).
- **Vignettes en aperçu** (léger, par défaut) ou en pleine qualité ; une source sur plusieurs vignettes n'est
  reçue qu'une fois. Chaque vignette affiche taille, images/s, débit et un vumètre.

## Installer l'APK

**[Télécharger FluxOMT pour Android](https://github.com/ElementV2/fluxomt/releases/latest)** : le fichier
`FluxOMT-Android-x.y.z.apk`, joint à chaque version de FluxOMT à côté de l'installateur Windows.

L'APK n'est pas publié sur le Play Store : il s'installe à la main (« sources inconnues »).

**Par fichier** : copiez l'APK sur l'appareil (câble USB,
Google Drive, e-mail…), ouvrez-le depuis l'application **Fichiers**, et autorisez l'installation depuis cette
application quand Android le demande.

**Par adb** (appareil branché en USB, **Options pour les développeurs › Débogage USB** activé), depuis la racine du dépôt :

```powershell
& "$env:LOCALAPPDATA\Android\Sdk\platform-tools\adb.exe" install -r android\app\build\outputs\apk\debug\FluxOMT-Android-1.0.0-debug.apk
```

Au premier lancement, autorisez la caméra et le micro (onglet **Envoyer**) et les notifications (pour celle du
direct).

> Une version de test (APK « debug » compilé sur un PC) ne se met pas à jour par une version publiée : leurs
> signatures diffèrent. Désinstallez-la d'abord.

## Mises à jour

Une fois par jour au plus, à l'ouverture, l'application cherche dans les versions publiées de FluxOMT le
`FluxOMT-Android-x.y.z.apk` le plus récent.
Une version plus récente est proposée (jamais pendant un direct) : **Télécharger** ouvre l'APK dans le
navigateur, qu'on installe par-dessus l'ancienne (réglages et autorisations gardés). **Ignorer cette version**
ne la propose plus. Rien d'autre n'est envoyé.

## Vérifié

Dans un émulateur Android 14 (x86_64, qui traduit le code arm64 de l'APK), face à la libomt officielle de FluxOMT
Windows (`omtprobe`, `omtgen`) :

- caméra envoyée : reçue en 1080 × 1920, couleurs et sens justes, son 48 kHz stéréo daté comme l'image ;
- écran envoyé, avec et sans caméra incrustée : reçu en 1080 × 2400 ;
- réception : une mire `omtgen` trouvée par mDNS, affichée en 1280 × 720 à 29 images/s avec son vumètre ;
- annonce DNS-SD du flux Android vue par les récepteurs.

Pas encore essayé sur un vrai téléphone : dans l'émulateur, l'encodage traduit d'ARM est lent (5 à 8 images/s,
150 à 200 ms par image) ; sur un appareil arm64, libvmx tourne en NEON natif.

## Compiler

Prérequis, déjà installés sur ce PC :

- JDK 17 (Eclipse Temurin) : `winget install EclipseAdoptium.Temurin.17.JDK`
- SDK Android dans `%LOCALAPPDATA%\Android\Sdk` avec `platforms;android-35`, `build-tools;35.0.0`,
  `ndk;28.2.13676358`, `cmake;3.22.1`, `platform-tools` (Android Studio les installe aussi ; en ligne de commande :
  `cmdline-tools\latest\bin\sdkmanager.bat`).
- `local.properties` indique où est le SDK (`sdk.dir=...`) ; Android Studio le crée tout seul, sinon :
  `sdk.dir=C\:\\Users\\<vous>\\AppData\\Local\\Android\\Sdk`.

Dans PowerShell, depuis le dossier `android` du dépôt :

```powershell
$env:JAVA_HOME = (Get-ChildItem "C:\Program Files\Eclipse Adoptium" | Select-Object -First 1).FullName
```

```powershell
.\gradlew.bat assembleDebug
```

L'APK est dans `app\build\outputs\apk\debug\FluxOMT-Android-1.0.0-debug.apk`. Gradle (8.11.1) se télécharge tout seul au
premier lancement.

Le projet s'ouvre aussi tel quel dans Android Studio.

## Publier une version

Le numéro n'existe qu'à un endroit : `versionName` dans `app/build.gradle.kts`, avec `versionCode` augmenté de 1
à chaque version publiée (Android refuse une mise à jour dont le `versionCode` n'augmente pas).

```powershell
.\build-release.ps1
```

`build-release.ps1` compile, signe avec la clé de publication, vérifie la signature et donne
`dist\FluxOMT-Android-X.Y.Z.apk` avec son empreinte SHA-256. L'APK se joint à la version de FluxOMT, à côté de
l'installateur Windows : à sa création (voir « Publier une version » dans le README principal), ou après coup
sur la dernière version publiée :

```powershell
gh release upload vA.B.C dist\FluxOMT-Android-X.Y.Z.apk
```

Retirez alors l'APK précédent de cette version (`gh release delete-asset vA.B.C FluxOMT-Android-ancienne.apk`) et
ajoutez à ses notes, en fin de texte, une section `## Android` : l'application en montre le début dans sa
proposition de mise à jour. Ne créez pas de version à part pour Android : l'app Windows se met à jour depuis
la version marquée « Latest », qui doit toujours contenir son installateur.

**Clé de publication** : `%USERPROFILE%\.fluxomt\fluxomt-android-release.jks`, ses mots de passe dans
`%USERPROFILE%\.fluxomt\android-keystore.properties` (hors du dépôt, jamais committés ; `FLUXOMT_KEYSTORE_PROPERTIES`
peut désigner un autre fichier). **Sauvegardez ces deux fichiers** : sans eux, aucune nouvelle version ne pourra
s'installer par-dessus celles déjà distribuées. Empreinte SHA-256 du certificat :
`64:2f:92:1b:98:54:51:e6:78:2c:81:53:b7:e3:a1:2e:42:73:2c:ed:5b:77:d5:1c:fc:5d:3b:f2:1c:e6:e3:08`.

## Architecture

| Partie | Choix |
|---|---|
| Langage | Kotlin, interface en vues Android, sans bibliothèque externe |
| Codec vidéo | **libvmx** officielle (MIT), sources non modifiées dans `app/src/main/cpp/libvmx`, compilée par le NDK avec son chemin ARM NEON ; pont JNI `vmxjni.cpp` (YUV de la caméra → NV12 avec rotation → VMX ; VMX → Bitmap) |
| Protocole OMT | réécrit en Kotlin d'après `PROTOCOL.md` et le code de libomtnet v1.0.0.19 : trames TCP petit-boutistes, abonnements, aperçu, qualité suggérée, tally, informations de l'émetteur (`omt/Omt.kt`, `OmtSender.kt`, `OmtReceiver.kt`) |
| Audio | FPA1 : flottants 32 bits en plans, canaux silencieux omis, comme libomtnet |
| Découverte | DNS-SD `_omt._tcp` par `NsdManager` (annonce et recherche), plus les adresses ajoutées à la main |
| Caméra | Camera2, YUV_420_888, horodatage sur l'horloge « boot » partagée avec le micro (synchro son/image) |
| Écran | MediaProjection → VirtualDisplay → ImageReader RGBA, dernière image renvoyée à cadence fixe ; incrustation de la caméra composée en C++ avant l'encodage |
| Ports | 6400 à 6600, comme libomt |

Pourquoi pas libomt (la bibliothèque officielle) : libomtnet est en .NET et ne connaît pas Android (sa découverte
passe par Avahi, absent d'Android) ; NativeAOT pour Android reste expérimental. Le protocole est court et documenté,
et seul le codec VMX demande le code officiel : il est donc compilé tel quel.

## Limites connues

- Le son de l'appareil ne part qu'avec l'écran (pas avec une caméra), et certaines applications le refusent
  (vidéos protégées) : elles restent muettes dans le flux.
- La caméra incrustée n'a pas d'aperçu sur l'appareil (on la voit dans les récepteurs) et n'est pas en miroir.
- Un seul micro (celui de l'appareil ou du casque branché), plus le son de l'appareil pendant le partage de
  l'écran ; pas de mixeur multi-pistes comme sur Windows.
- Le son reçu est joué dès qu'il arrive (environ 40 à 150 ms de file), sans resynchronisation fine sur l'image.
- Pas de serveur de découverte OMT (Discovery Server) ; utiliser « Ajouter une adresse… » à la place.
- Comme toute app OMT : pas de mot de passe ni de chiffrement, à garder sur un réseau local de confiance.
- Le Wi-Fi limite le débit : un 1080p30 en qualité Standard demande environ 100 Mb/s ; préférez le Wi-Fi 5 GHz ou
  un adaptateur USB-C Ethernet.

## Licences

- `app/src/main/cpp/libvmx` : codec VMX d'Open Media Transport, licence MIT (`LICENSE.txt`), commit `31724bb`.
- Le reste du projet : comme FluxOMT pour Windows (aucune licence publiée à ce jour).
