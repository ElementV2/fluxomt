# FluxOMT

**Envoyez un écran ou une caméra sur le réseau local, avec le son, en Open Media Transport (OMT).**
Le flux se reçoit dans vMix, dans OBS Studio, ou dans le **FluxOMT Multiviewer** fourni avec.

[![Dernière version](https://img.shields.io/github/v/release/ElementV2/fluxomt?label=version)](https://github.com/ElementV2/fluxomt/releases/latest)
![Windows 10 et 11, 64 bits](https://img.shields.io/badge/Windows-10%20%7C%2011%20(64%20bits)-0078D4)

**[Télécharger FluxOMT](https://github.com/ElementV2/fluxomt/releases/latest)**

![FluxOMT en direct](docs/images/fluxomt.png)

## Points forts

- **Écran ou caméra** : n'importe quel écran, webcam, carte d'acquisition, caméra virtuelle d'OBS ou de vMix.
- **Image maîtrisée** : 720p à 2160p ou native, de 24 à 60 images/s, cadence exacte (59,94 compris).
- **Mixeur audio** : son du PC et micros, quatre pistes avec vumètres, limiteur, synchronisation son/image réglable. Le bouton **Mono** d'une piste envoie le son des deux côtés : pour un micro branché sur une seule entrée d'une paire (la gauche de « Analog 7+8 »), quelle que soit l'entrée.
- **Léger** : capture et conversion sur le GPU, moins de 1 % d'un cœur quand l'application attend en arrière-plan.
- **Multiviewer** : jusqu'à 16 sources OMT en mosaïque, en aperçu allégé, avec écoute du son.
- **Discret** : zone de notification, lancement avec Windows, mises à jour proposées automatiquement.

## Installation

1. Téléchargez `FluxOMT-Setup-x.y.z.exe` depuis la [dernière version](https://github.com/ElementV2/fluxomt/releases/latest).
2. Lancez-le. Aucun droit administrateur n'est demandé ; FluxOMT et FluxOMT Multiviewer s'ajoutent au menu Démarrer,
   et une icône sur le bureau peut être créée pour chacun.

> Les exécutables ne sont pas signés. Si Windows affiche « Windows a protégé votre ordinateur », choisissez
> **Informations complémentaires**, puis **Exécuter quand même**.

Au premier flux, le pare-feu Windows demande une autorisation : acceptez sur les **réseaux privés**.

## Démarrage rapide

1. Choisissez la **source**, la **résolution**, la **cadence** et la **qualité**. Une petite fenêtre
   **Aperçu** montre ce qui sera envoyé ; fermez-la une fois la source choisie, l'œil à côté de
   « Source » la rouvre.
2. Réglez les pistes audio (le son du PC est actif, les micros sont désactivés par défaut).
3. Cliquez sur **Démarrer le flux**. Il apparaît sur le réseau sous le nom `NOM-DU-PC (Nom du flux)`.

### Recevoir dans vMix (29 ou plus récent)

**Add Input** → onglet **NDI / OMT / Desktop Capture** → choisir la source.

### Recevoir dans OBS Studio (31 ou plus récent)

1. Dans FluxOMT : **OBS / vMix…** → **Installer le plugin OMT pour OBS**.
2. Relancez OBS, puis **Sources** → **+** → **OMT Source**.

Le PC qui reçoit n'a besoin que du plugin : lancez FluxOMT une fois sur ce PC, il propose de l'installer.

### Envoyer en OMT depuis vMix ou OBS (pour le Multiviewer)

- **vMix** : **Settings** → **Outputs / NDI / OMT / SRT** → bouton **OMT** d'**Output 1**. La sortie apparaît sous le nom `NOM-DU-PC (vMix - Output 1)`.
- **OBS** : avec le plugin OMT, **Outils** → **OMT Output Settings** → **Output Enabled**. Le son envoyé est celui de la piste 1 : cochez-la pour vos sources dans **Propriétés audio avancées**.

## FluxOMT Multiviewer

Plusieurs sources OMT du réseau (FluxOMT, vMix, OBS…) dans une seule fenêtre. Il est installé avec FluxOMT ;
pour l'ouvrir : le bouton **Multiviewer** en bas de FluxOMT, **Ouvrir le Multiviewer** dans le menu de l'icône de la
zone de notification, ou **FluxOMT Multiviewer** dans le menu Démarrer.

![FluxOMT Multiviewer](docs/images/multiviewer.png)

- **Dispositions** : 1, 2, 2 × 2, 3 × 3, 4 × 4, 1 grande + 5, 1 grande + 7, 2 grandes + 4.
- **Remplissage automatique** : les sources détectées sur le réseau occupent les vignettes libres. Glissez une vignette sur une autre pour les échanger.
- **Choisir une source** : un clic droit sur une vignette vide ouvre la liste des sources à l'endroit du pointeur. Un clic (gauche) sélectionne une vignette, ce qu'on voit sur la sortie et ce qu'on entend ; le clic droit ne change pas la sélection.
- **Aperçu allégé** : chaque vignette ne reçoit que la couche au 1/8 de l'image, soit environ dix fois moins de débit. En mode **Auto**, les grandes vignettes passent en pleine qualité.
- **Double-clic** : une source seule, en pleine qualité, sans reconnexion. **Échap** pour revenir.
- **Plein écran** (F11) : la mosaïque seule, sans barre de titre ni aucune surcouche (nom, vumètres, infos) ; le pointeur
  disparaît au bout de trois secondes.
- **Sortie sur un autre écran** : le bouton **Plein écran** › **Source sélectionnée sur** › un de vos écrans (listés par leur
  nom). La source sélectionnée dans la mosaïque y occupe tout l'écran, en pleine qualité et sans surcouche ; sélectionner
  une autre vignette (clic, ou touches **1** à **9**) change ce qu'elle montre, sans reconnexion. **Échap**, un double-clic
  ou **Fermer la sortie** la ferment ; ouverte à la fermeture du Multiviewer, elle revient à son lancement.
- **Son** : on entend la source de la vignette sélectionnée ; en sélectionner une autre fait entendre la sienne. Le bouton
  de la barre du haut (ou touche **M**) coupe et rétablit le son, le curseur règle le volume.

Un **clic droit** sur une vignette ouvre son menu ; **Changer de source** y ouvre la liste des sources du réseau en sous-menu :

![Menu d'une vignette](docs/images/multiviewer-menu.png)

Le bouton **Plein écran** envoie la source sélectionnée sur l'écran de votre choix :

![Sortie sur un autre écran](docs/images/multiviewer-output.png)

## Réglages

| Réglage | Choix |
|---|---|
| Source | un écran ou un périphérique vidéo (webcam, carte d'acquisition, caméra virtuelle) ; deux écrans identiques sont distingués par leur place (« à gauche », « à droite ») |
| Aperçu | petite image de ce qui est envoyé, 4 à 8 images/s ; rien n'est capturé quand elle est fermée |
| Résolution | native, 3840 × 2160, 2560 × 1440, 1920 × 1080, 1280 × 720 ; proportions conservées, bandes noires si besoin |
| Images par seconde | 60, 59,94, 50, 30, 29,97, 25, 24 |
| Qualité | Automatique (suit les récepteurs), Économique, Standard, Haute ; le débit estimé de chacune s'affiche à côté, pour la source, la résolution et la cadence choisies |
| Pistes audio | 2 sons du PC (n'importe quel périphérique de lecture) et 2 entrées ; niveau de −48 à +12 dB, coupure, vumètre ; mix 48 kHz stéréo limité à −1 dBFS |
| Synchronisation | retarder l'image ou le son, jusqu'à 500 ms, en millisecondes ou en images ; s'applique en direct |
| Zone de notification | réduire la fenêtre l'y range ; clic droit : démarrer, arrêter, quitter |
| Carte réseau | toutes, ou une seule (un VLAN vidéo par exemple) : le flux n'est annoncé et accepté que par elle |

**Options…** regroupe le lancement avec Windows, le démarrage réduit, le démarrage automatique du flux, les mises à jour
et la carte réseau.

![Options](docs/images/options.png)

## Mises à jour

Une fois par jour au plus, FluxOMT et le Multiviewer demandent à GitHub quelle est la dernière version publiée.
Si elle est plus récente, ils la proposent, jamais pendant un direct ni par-dessus un plein écran.

**Installer** télécharge l'installateur, vérifie sa taille et son empreinte SHA-256, l'exécute, puis relance l'application.
La recherche automatique se désactive dans **Options…**, où **Rechercher maintenant** la lance à la demande.
Aucune autre donnée n'est envoyée.

## Performances

Mesures sur un PC à 32 threads, Windows 11.

| Mesure | Résultat |
|---|---|
| Cadence, 5 minutes en 1080p60 | 18 001 images en 300,00 s, aucune perdue, horodatages réguliers |
| Débit, écran 5120 × 1440 à 60 images/s | 470 Mb/s en Haute, 320 en Standard, 140 en Économique |
| Débit reçu par un récepteur en aperçu | 47 Mb/s au lieu de 470 |
| Charge de l'émetteur, 5120 × 1440 à 60 images/s | 45 % d'un cœur, environ 2 ms d'encodage par image |
| Application cachée, flux arrêté | moins de 1 % d'un cœur, 23 Mo |
| Synchronisation son/image | le son suit l'image de 31 ms dans le flux, comme devant l'écran |
| Multiviewer, 16 sources 720p à 60 images/s | les 960 images/s affichées, 9 ms au plus entre deux affichages, 25 % d'un cœur |

## Réseau et sécurité

**Plusieurs cartes réseau** : par défaut, OMT écoute et s'annonce sur toutes les cartes, et un récepteur se connecte
par la première adresse qui répond. Pour forcer une carte (le VLAN vidéo d'une régie), choisissez-la dans
**Options… → Carte réseau** : FluxOMT ne s'annonce que sur elle et refuse les connexions arrivées par une autre
(celles du PC lui-même restent acceptées). Le Multiviewer suit ce choix à son lancement : il ne cherche les sources
que sur cette carte et s'y connecte par elle. FluxOMT utilise pour cela une version de libomt recompilée avec ce
réglage (voir `third_party/omt/README.md`).

OMT n'a **ni mot de passe ni chiffrement** : pendant la diffusion, toute personne qui peut joindre le PC
(ports TCP 6400 à 6600) peut recevoir l'image et le son. Diffusez sur un réseau local de confiance et
n'autorisez FluxOMT que sur les réseaux privés. Le nombre de récepteurs connectés est affiché dans **État du flux**.

Un réseau filaire Gigabit est conseillé : un 1080p60 en qualité Haute représente environ 200 Mb/s.

## Ligne de commande

| Option | Effet |
|---|---|
| `--start` | démarre le flux (ou le démarre dans l'instance déjà ouverte) |
| `--minimized` | démarre caché dans la zone de notification |
| `--show-in-capture` | laisse les fenêtres de FluxOMT visibles dans l'image (exclues par défaut pendant la diffusion) |
| `--list-sources` | affiche les identifiants des écrans et des caméras |

Les réglages sont dans `%APPDATA%\FluxOMT\` : `settings.ini`, `multiviewer.ini`, `update.ini`.

## Limites connues

- Une caméra déjà utilisée par une autre application ne peut pas être ouverte ; FluxOMT l'indique.
- En résolution native, une webcam MJPEG est limitée au 1080p.
- Un bureau HDR est converti en SDR : les hautes lumières sont écrêtées.
- Les noms de flux avec accents apparaissent en minuscules chez les récepteurs (comportement de la découverte OMT).

## Compiler

Prérequis : Visual Studio 2022 ou plus récent (charge **Développement Desktop en C++**), CMake,
et [Inno Setup 6](https://jrsoftware.org/isinfo.php) pour l'installateur.

```powershell
.\build.ps1              # dist\ : les applications prêtes à copier
.\build.ps1 -Installer   # en plus : build\installer\FluxOMT-Setup-x.y.z.exe
```

### Publier une version

Le numéro de version n'existe qu'à un endroit : `project(FluxOMT VERSION x.y.z ...)` dans `CMakeLists.txt`.

```powershell
.\build.ps1 -Installer
git tag vx.y.z
git push origin main vx.y.z
gh release create vx.y.z build\installer\FluxOMT-Setup-x.y.z.exe --title "FluxOMT x.y.z" --notes "…"
```

Les applications installées comparent leur version à l'étiquette `vx.y.z` de la dernière version publiée
et téléchargent le fichier `FluxOMT-Setup-….exe` qui y est joint.
Les notes de version commencent par la liste des nouveautés : c'est ce que la fenêtre de mise à jour
affiche, jusqu'au premier titre (par exemple `## Installation`).

### Outils de développement

Non livrés, compilés à la demande : `cmake --build build --config Release --target omtprobe omtgen avsync camtest motion`.

| Outil | Rôle |
|---|---|
| `omtprobe auto 20` | récepteur en ligne de commande : cadence, horodatages, niveaux audio, écart son/image |
| `omtgen 16 1280 720 60` | publie des sources OMT de test (mire animée et son) |
| `avsync 30` | mire de synchronisation (flash et bip) ; `avsync calibrate` mesure la latence de la carte son |
| `camtest "nom"` | ouvre un périphérique vidéo et liste ses modes |
| `motion 15` | fenêtre animée pour charger la capture |
| `tools\cpu.ps1` | charge réelle d'après les compteurs de cycles |

## Architecture

| Partie | Choix |
|---|---|
| Capture d'écran | DXGI Desktop Duplication ; conversion BGRA → UYVY, mise à l'échelle, pointeur et HDR dans un seul shader |
| Caméras | DirectShow avec un filtre de réception dédié ; mise à l'échelle multicœur |
| Encodage | VMX par libomt, sur un fil dédié, directement depuis la mémoire de capture |
| Cadence | horloge rationnelle exacte, minuteries haute résolution, MMCSS |
| Audio | WASAPI, rééchantillonneur sinc asservi à l'horloge du flux, limiteur à anticipation |
| Interface | Win32, Direct2D et DirectWrite, sans bibliothèque d'interface ; accessible au clavier et aux lecteurs d'écran |
| Multiviewer | rendu Direct3D/Direct2D sur un fil dédié, une image par rafraîchissement d'écran, sans copie |

Les exécutables sont compilés avec Control Flow Guard et la compatibilité CET, et ne chargent de DLL
que depuis `System32` ou, pour les bibliothèques OMT, par leur chemin complet.

## Licences

- `third_party/omt` : bibliothèques Open Media Transport (libomt, libvmx) et plugin OBS, licence MIT ; elles embarquent le runtime .NET (licence MIT).
- `third_party/inter` : police Inter, SIL Open Font License 1.1.
