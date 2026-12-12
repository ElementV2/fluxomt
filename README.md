# FluxOMT

**Envoyez un écran ou une caméra sur le réseau local, image et son, en Open Media Transport (OMT).**
Recevez-le dans vMix, OBS Studio ou le **FluxOMT Multiviewer** fourni avec.

[![Dernière version](https://img.shields.io/github/v/release/ElementV2/fluxomt?label=version)](https://github.com/ElementV2/fluxomt/releases/latest)
![Windows 10 et 11, 64 bits](https://img.shields.io/badge/Windows-10%20%7C%2011%20(64%20bits)-0078D4)

**[Télécharger FluxOMT](https://github.com/ElementV2/fluxomt/releases/latest)**

![FluxOMT en direct](docs/images/fluxomt.png)

## Points forts

- **Écran ou caméra** : n'importe quel écran, webcam, carte d'acquisition, caméra virtuelle d'OBS ou de vMix. Une **caméra incrustée** par-dessus l'écran, placée et redimensionnée à la souris.
- **Image maîtrisée** : native ou de 720p à 2160p, de 24 à 60 images/s à la cadence exacte (59,94 compris). Le débit estimé de chaque qualité s'affiche avant de diffuser.
- **Mixeur audio** : quatre pistes (deux sons du PC, deux entrées) avec vumètres et limiteur, un retard par piste, et une **mesure de la synchro** par mire ou par claps qui règle tout. Une piste peut prendre le son d'**une seule application** (le jeu, Chrome) ou **tout sauf une** (Discord : personne ne s'entend en retour). Le bouton **Mono** fait partir des deux côtés un micro branché sur une seule entrée d'une paire.
- **Léger** : capture et conversion sur le GPU. Sans récepteur, rien n'est encodé ni envoyé.
- **Multiviewer** : jusqu'à 16 sources OMT en mosaïque, la source sélectionnée en grand sur un autre écran, son de la source sélectionnée.
- **Discret** : zone de notification, lancement avec Windows, mises à jour proposées toutes seules.

## Installation

Téléchargez `FluxOMT-Setup-x.y.z.exe` depuis la [dernière version](https://github.com/ElementV2/fluxomt/releases/latest) et lancez-le.
Aucun droit administrateur : FluxOMT et FluxOMT Multiviewer s'ajoutent au menu Démarrer, avec une icône sur le bureau si vous le souhaitez.

> Les exécutables ne sont pas signés. Si Windows affiche « Windows a protégé votre ordinateur », choisissez
> **Informations complémentaires**, puis **Exécuter quand même**. Au premier flux, autorisez FluxOMT sur les **réseaux privés**.

## Démarrage rapide

1. Choisissez la **source**, la **résolution**, la **cadence** et la **qualité**. L'œil à côté de « Source » ouvre un petit aperçu de ce qui sera envoyé.
   Pour ajouter votre webcam par-dessus l'écran, choisissez-la dans **Caméra incrustée**, puis placez-la dans l'aperçu : glissez-la pour la déplacer, tirez un coin pour la redimensionner ; elle s'aimante aux bords.
2. Réglez les pistes audio : le son du PC est actif, les micros sont désactivés par défaut.
3. Cliquez sur **Démarrer le flux**. Il apparaît sur le réseau sous le nom `NOM-DU-PC (Nom du flux)`.

## Avec vMix et OBS Studio

| | Recevoir le flux de FluxOMT | Envoyer en OMT (pour le Multiviewer) |
|---|---|---|
| **vMix** 29 ou plus | **Add Input** › **NDI / OMT / Desktop Capture** › la source | **Settings** › **Outputs / NDI / OMT / SRT** › bouton **OMT** d'**Output 1** |
| **OBS** 31 ou plus | **Sources** › **+** › **OMT Source** | **Outils** › **OMT Output Settings** › **Output Enabled** |

OBS a besoin du plugin OMT : FluxOMT l'installe depuis **OBS / vMix…**, et le propose au lancement s'il trouve OBS sans lui.
La sortie OMT d'OBS envoie le son de la piste 1 : cochez-la pour vos sources dans **Propriétés audio avancées**.

## FluxOMT Multiviewer

Toutes les sources OMT du réseau (FluxOMT, vMix, OBS…) dans une seule fenêtre. Il s'ouvre depuis le bouton
**Multiviewer** de FluxOMT, le menu de son icône dans la zone de notification ou le menu Démarrer.

![FluxOMT Multiviewer](docs/images/multiviewer.png)

- **Mosaïque** : 1, 2, 2 × 2, 3 × 3, 4 × 4, 1 grande + 5, 1 grande + 7 ou 2 grandes + 4. Les nouvelles sources remplissent les vignettes libres ; glissez une vignette sur une autre pour les échanger.
- **Léger** : par défaut (**Aperçu**), chaque vignette reçoit l'aperçu intégré au flux, environ dix fois moins de débit. En **Auto**, les grandes vignettes (quatre au plus) passent en pleine qualité ; une source seule ou en plein écran est toujours en pleine qualité.
- **Saturation** : quand des images d'une source se perdent en route (moins d'images reçues qu'annoncées, des trous dans ses dates), son point devient jaune et le côté qui sature s'affiche après son nom : **« Wi-Fi saturé »** (ce PC reçoit par Wi-Fi, qui ne suit pas), **« Réseau saturé ici »** (sa carte réseau filaire est presque pleine) ou **« Émetteur saturé »** (le PC qui envoie, ou un maillon entre les deux, ne fait pas passer toutes les copies). Le détail donne la part d'images perdues sur les trois dernières secondes.
- **Une réception par source** : une source affichée sur plusieurs vignettes n'est reçue qu'une fois, en pleine qualité si l'une d'elles en a besoin. L'émetteur n'envoie donc qu'une copie à ce Multiviewer.
- **Sélection** : un clic sélectionne une vignette, celle qu'on entend et que montre la source en plein écran (touches **1** à **9**). Le clic droit ouvre le menu de la vignette sans changer la sélection ; sur une vignette vide, il ouvre la liste des sources.
- **Son** : celui de la source sélectionnée, synchronisé avec son image : la vignette écoutée et la source en plein écran affichent l'image de l'instant qu'on entend, d'après les dates du flux et l'horloge de la carte son. Le bouton de la barre (ou **M**) coupe et rétablit le son.
- **Double-clic** : une source seule, en pleine qualité, sans reconnexion. **Échap** pour revenir.
- **Plein écran** › **Multiviewer en plein écran** (F11) : la même mosaïque sur tout l'écran, sans la barre ni les informations des vignettes ; le cadre bleu montre toujours la source sélectionnée, et le pointeur disparaît au bout de trois secondes.

![Menu d'une vignette](docs/images/multiviewer-menu.png)

**Source sélectionnée en plein écran** : **Plein écran** › **Source sélectionnée en plein écran sur** › un de vos écrans. La source sélectionnée
y occupe tout l'écran, en pleine qualité et sans surcouche, et suit la sélection sans reconnexion. **Échap** (dans le
Multiviewer ou sur cet écran) ou un double-clic la ferment ; laissée ouverte, elle revient au lancement suivant.

![Source sélectionnée en plein écran](docs/images/multiviewer-output.png)

## Réglages

| Réglage | Choix |
|---|---|
| Source | un écran ou un périphérique vidéo ; deux écrans identiques sont distingués par leur place (« à gauche », « à droite ») |
| Caméra incrustée | une caméra par-dessus l'écran, placée dans l'aperçu ; composée sur la carte graphique, elle peut changer ou disparaître en direct |
| Résolution | native, 3840 × 2160, 2560 × 1440, 1920 × 1080, 1280 × 720 ; proportions conservées |
| Images par seconde | 60, 59,94, 50, 30, 29,97, 25, 24 |
| Qualité | Automatique (suit les récepteurs), Économique, Standard, Haute, avec le débit estimé de chacune |
| Pistes audio | 2 sons du PC (une sortie audio, **Une application** ou **Tout le son sauf** une application) et 2 entrées ; niveau de −48 à +12 dB, coupure, **Mono**, **retard** propre à la piste (jusqu'à 500 ms ; double-clic sur la pastille pour le saisir) ; mix 48 kHz stéréo limité à −1 dBFS |
| Décalage de l'image | retarder l'image jusqu'à 500 ms, en millisecondes ou en images, en direct ; le son se décale piste par piste (le **retard** de chaque piste). Pour un micro qui arrive 80 ms en retard (Bluetooth, traité) : image et piste du son du PC retardées de 80 ms, et tout repart ensemble |
| État du flux | à côté du titre, hors ligne ou en direct (durée, et ce qui ne va pas) ; images par seconde, débit réseau (ce qui part vers les autres PC ; un récepteur sur le même PC n'en consomme pas), temps d'encodage, récepteurs connectés et combien en aperçu ; « réseau saturé » quand des images n'ont pas pu partir vers un récepteur. Le bouton **ⓘ** ouvre la fiche **Capacité du réseau** : combien de flux en 1920 × 1080, 2560 × 1440 et 3840 × 2160 passent sur une carte à 1, 2,5 ou 5 Gb/s. En bas à gauche, toujours : le nom complet du flux, tel que les récepteurs le voient |

**Options…** : lancement avec Windows, démarrage réduit, démarrage automatique du flux, zone de notification,
mises à jour et carte réseau.

![Options](docs/images/options.png)

### Vérifier la synchro

**Mesurer…**, à côté de « Décalage de l'image », ouvre une fenêtre qui mesure l'écart entre l'image et le son de ce
qui est réellement envoyé, puis propose les réglages qui les remettent ensemble (**Appliquer**) :

- **Écran et son du PC** : une mire clignote et bipe 10 fois sur l'écran diffusé ;
- **Caméra et micro** : vous choisissez le micro, puis vous tapez 8 fois dans vos mains face à la caméra, en les gardant jointes un instant après chaque clap.

Ce qui arrive en avance attend ce qui arrive en retard (l'image, chaque piste) ; sous 15 ms d'écart, rien n'est
changé. Les pistes non mesurées gardent leur synchro avec l'image : mesurer un micro ne défait pas le réglage d'un
autre. Une nouvelle mesure après **Appliquer** doit trouver « synchro ».

### Le son d'une application

Dans le menu d'une piste **Son du PC** :

- **Une application** ▸ le jeu, Chrome… : on n'entend que lui dans le flux ;
- **Tout le son sauf** ▸ Discord, par exemple : tout le PC sauf lui.

Pour un spectateur en vocal avec vous, la seconde évite qu'il s'entende avec du retard dans son Multiviewer. La liste
montre les programmes qui jouent du son ; le choix est retenu par programme et retrouvé quand on le relance
(Windows 10 version 2004 ou plus récent).

## Réseau et sécurité

- **Carte réseau** : par défaut, OMT utilise toutes les cartes. Pour un VLAN vidéo, choisissez sa carte dans **Options…** : FluxOMT ne s'annonce et n'accepte de connexions que par elle (le PC lui-même reste accepté), et le Multiviewer ne cherche les sources que sur elle.
- **Pas de mot de passe ni de chiffrement** dans OMT : toute personne qui joint le PC (ports TCP 6400 à 6600) peut recevoir le flux. Restez sur un réseau local de confiance.
- **Débit** : un 1080p60 représente de 86 à 260 Mb/s selon la qualité. Un réseau filaire Gigabit est conseillé.
- **Captures d'écran** : pendant une diffusion, les fenêtres de FluxOMT s'excluent de toute capture (elles n'apparaissent pas dans le flux, ni dans vos captures). `--show-in-capture` les laisse visibles.

## Mises à jour

Une fois par jour au plus, FluxOMT et le Multiviewer demandent à GitHub la dernière version. Une version plus récente
est proposée, jamais pendant un direct ni en plein écran ; **Installer** la télécharge, vérifie son empreinte SHA-256,
l'installe et relance l'application. Rien d'autre n'est envoyé. Désactivable dans **Options…**.

Trouvée pendant un direct, elle n'apparaît pas à l'arrêt du flux : l'état, à côté de « État du flux », l'indique
(« Hors ligne · mise à jour x.y.z dans Options ») et **Options…** propose **Installer…**. **Rechercher maintenant** répond dans la fenêtre
Options elle-même, direct ou non.

## Performances

Mesures sur un PC à 32 threads, Windows 11.

| Mesure | Résultat |
|---|---|
| Cadence, 5 minutes en 1080p60 | 18 001 images en 300,00 s, aucune perdue |
| Écran 5120 × 1440 à 60 images/s, qualité Haute | 475 Mb/s, environ 2 ms d'encodage par image |
| Même flux, reçu en aperçu par le Multiviewer | environ 65 Mb/s |
| Application cachée, flux arrêté | moins de 1 % d'un cœur, 23 Mo |
| Synchronisation à l'émission | écran et son du PC : le son à 2 ms de l'image (de +1,5 à +3,6 ms sur 5 mesures), sans réglage |
| Synchronisation dans le Multiviewer | source écoutée : son et image à 0 ms d'écart (de −2,5 à +2,0 ms sur 14 mesures, en fenêtre comme en plein écran) |
| Multiviewer, 16 sources 720p à 60 images/s | 960 images/s affichées, 9 ms au plus entre deux affichages, 25 % d'un cœur |
| Derrière un jeu qui occupe toute la carte graphique | FluxOMT envoie 60 images nouvelles par seconde, le Multiviewer en affiche 85 (avant : 13 et 15). Il faut pour cela que Windows leur accorde la priorité graphique temps réel, réservée aux applications lancées en administrateur, comme pour OBS (sur une carte graphique Intel, la priorité reste normale, comme le fait OBS) |

## Ligne de commande

| Option | Effet |
|---|---|
| `--start` | démarre le flux (aussi dans l'instance déjà ouverte) |
| `--minimized` | démarre caché dans la zone de notification |
| `--show-in-capture` | laisse les fenêtres de FluxOMT visibles dans les captures pendant la diffusion |
| `--list-sources` | affiche les identifiants des écrans et des caméras |

Réglages : `%APPDATA%\FluxOMT\` (`settings.ini`, `multiviewer.ini`, `update.ini`).

## Limites connues

- Une caméra déjà utilisée par une autre application ne peut pas être ouverte ; FluxOMT l'indique.
- En résolution native, une webcam MJPEG est limitée au 1080p.
- Un bureau HDR est converti en SDR : les hautes lumières sont écrêtées.
- Les noms de flux accentués apparaissent en minuscules chez les récepteurs (découverte OMT).

## Développement

Prérequis : Visual Studio 2022 ou plus récent (**Développement Desktop en C++**), CMake,
et [Inno Setup 6](https://jrsoftware.org/isinfo.php) pour l'installateur.

```powershell
.\build.ps1              # dist\ : les applications prêtes à copier
.\build.ps1 -Installer   # en plus : build\installer\FluxOMT-Setup-x.y.z.exe
```

**Publier une version** : le numéro n'existe qu'à un endroit, `project(FluxOMT VERSION x.y.z ...)` dans `CMakeLists.txt` (Windows et Android).

```powershell
.\build.ps1 -Installer
android\build-release.ps1
gh release create vx.y.z build\installer\FluxOMT-Setup-x.y.z.exe android\dist\FluxOMT-Android-x.y.z.apk --title "FluxOMT x.y.z" --notes-file notes.md
```

Le même numéro sert à l'APK Android, qui part avec chaque version ; ce qui change sur Android va dans une section
`## Android` en fin de notes. Voir `android/README.md`.

Les applications installées comparent leur version à l'étiquette de la dernière version publiée et téléchargent le
`FluxOMT-Setup-….exe` joint. La fenêtre de mise à jour affiche le début des notes, jusqu'au premier titre.

**Outils** (non livrés) : `cmake --build build --config Release --target omtprobe omtgen avsync camtest motion clapreplay screentest gpuload`.

| Outil | Rôle |
|---|---|
| `omtprobe list` / `omtprobe "PC (Nom)" 10` | liste les sources ; reçoit une source et mesure cadence, débit, son (`OMTPROBE_PREVIEW=1` : en aperçu) |
| `omtgen 16 1280 720 60` | publie des sources de test, mire animée et son (`OMTGEN_STATS=1` : débit envoyé ; `OMTGEN_SYNC=1` : mire de synchro, flash et bip aux mêmes dates ; `OMTGEN_SYNC=53` : un flash toutes les 53 images) |
| `avsync 30` | mire de synchronisation son/image ; `avsync calibrate` mesure la latence de la carte son |
| `camtest "nom"` | ouvre un périphérique vidéo et liste ses modes |
| `screentest 3` | essaie la capture d'écran comme FluxOMT et affiche la réponse de Windows pour chaque carte graphique (`--pref-test` : avec le réglage « économie d'énergie ») |
| `gpuload 30` | fenêtre qui occupe la carte graphique et le processeur comme un jeu au premier plan |
| `tools\diagnostic` | kit à copier sur un autre PC : rapport complet (cartes graphiques, capture, caméras, sortie audio, réseau, flux) et journal de la mesure de synchro |
| `clapreplay serie.txt` | rejoue une mesure par claps enregistrée (`FLUXOMT_SYNC_LOG=fichier` dans FluxOMT) dans les détecteurs |
| `motion 15` | fenêtre animée pour charger la capture |

**Architecture**

| Partie | Choix |
|---|---|
| Capture d'écran | DXGI Desktop Duplication ; conversion en UYVY, mise à l'échelle, pointeur et HDR dans un seul shader |
| Caméras | DirectShow avec un filtre de réception dédié ; mise à l'échelle multicœur |
| Encodage | VMX par libomt, sur un fil dédié, directement depuis la mémoire de capture |
| Cadence | horloge rationnelle exacte, minuteries haute résolution, MMCSS |
| Audio | WASAPI, rééchantillonneur asservi à l'horloge du flux, limiteur à anticipation |
| Interface | Win32, Direct2D et DirectWrite, sans bibliothèque d'interface ; accessible au clavier et aux lecteurs d'écran |
| Multiviewer | rendu Direct3D/Direct2D sur un fil dédié, une image par rafraîchissement, sans copie |

Les exécutables sont compilés avec Control Flow Guard et la compatibilité CET, et ne chargent de DLL que depuis
`System32` ou, pour les bibliothèques OMT, par leur chemin complet. libomt est recompilée avec deux ajouts (choix de
la carte réseau, débit total dans les statistiques) : voir `third_party/omt/README.md`.

## Android

Une version pour téléphones et tablettes Android (caméra, écran avec caméra incrustée, micro et son de l'appareil
en OMT ; Multiviewer de poche) est dans [`android/`](android/README.md).

## Licences

- `third_party/omt` : Open Media Transport (libomt, libvmx, plugin OBS), licence MIT ; runtime .NET embarqué, licence MIT.
- `third_party/inter` : police Inter, SIL Open Font License 1.1.
