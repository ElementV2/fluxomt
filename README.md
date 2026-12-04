# FluxOMT

Émetteur **Open Media Transport** pour Windows : publie un écran ou une caméra, avec un mix audio,
comme source OMT sur le réseau local, à recevoir dans vMix ou dans OBS.

Livré avec **FluxOMT Multiviewer** : plusieurs sources OMT du réseau dans une même fenêtre, en
mosaïque (voir plus bas).

## Installation

Téléchargez `FluxOMT-Setup-x.y.z.exe` sur la page des
[versions](https://github.com/ElementV2/fluxomt/releases/latest) et lancez-le. L'installation se
fait pour l'utilisateur courant, sans droits administrateur (« pour tous les utilisateurs » reste
possible), avec FluxOMT et FluxOMT Multiviewer dans le menu Démarrer. Windows 10 ou 11, 64 bits.

Les exécutables ne sont pas signés : au premier lancement de l'installateur, Windows peut afficher
« Windows a protégé votre ordinateur » ; choisir « Informations complémentaires » puis « Exécuter
quand même ».

**Mises à jour** : une fois par jour au plus, l'application demande à GitHub quelle est la
dernière version publiée. S'il y en a une plus récente, elle la propose (jamais pendant un
direct ni par-dessus un plein écran) : « Installer » télécharge l'installateur, vérifie sa taille
et son empreinte SHA-256, l'exécute et relance l'application ; « Ignorer cette version » n'en
reparle plus. La recherche automatique se coupe dans Options…, où « Rechercher maintenant » la
lance à la demande. Rien d'autre que la demande elle-même n'est envoyé.

## Fonctions

- **Source vidéo** : un écran, ou n'importe quel périphérique vidéo — webcam, carte d'acquisition,
  caméra virtuelle d'OBS (*OBS Virtual Camera*) ou de vMix (*vMix Video*).
- **Image** : résolution native ou 2160p / 1440p / 1080p / 720p, pour un écran comme pour une
  caméra (un écran 2K ou une caméra 4K peut partir en 1920×1080 ; proportions gardées, bandes
  noires si besoin), 60 · 59,94 · 50 · 30 · 29,97 · 25 · 24 images/s, pointeur de souris affiché
  ou non.
- **Qualité** : les niveaux d'OMT (Économique, Standard, Haute), ou Automatique : le niveau le
  plus haut demandé par les récepteurs connectés.
- **Aperçu allégé** : un récepteur en mode aperçu (*Preview*, par exemple un multiviewer) ne
  reçoit que la couche au 1/8 de chaque image, soit environ dix fois moins de débit.
- **Audio** : mixeur à quatre pistes — deux sorties du PC (capture en boucle de n'importe quel
  périphérique de lecture) et deux entrées (micros, cartes son). Chaque piste a son périphérique,
  son niveau d'envoi (−48 à +12 dB), sa coupure et son vumètre. Le mix part en 48 kHz stéréo,
  protégé par un limiteur à −1 dBFS.
- **Synchronisation** : retarder l'image ou retarder le son, jusqu'à 500 ms, saisi en
  millisecondes ou en images. La valeur est convertie dans l'autre unité selon la cadence
  choisie (3 images à 60 images/s = 50 ms) et le changement d'unité convertit le nombre saisi.
  Un changement en direct s'applique tout de suite, avec un fondu de 5 ms.
- Le **son du PC** est placé dans le flux au moment où la carte son le joue réellement (et non
  au moment, plus tôt, où Windows le mixe) : l'écart entre le son et l'image est celui que l'on
  a devant l'écran, quelle que soit la latence de la carte son.
- Les micros sont **désactivés par défaut** : rien n'est capté tant qu'on n'en a pas choisi un.
- Les périphériques « Par défaut » suivent le choix de Windows ; un périphérique débranché est
  repris automatiquement à son retour.
- **Zone de notification** : FluxOMT y a toujours son icône (à côté de l'horloge), avec l'état du
  flux. Réduire la fenêtre l'y range (réglable) ; un clic sur l'icône ouvre la fenêtre, le clic
  droit démarre ou arrête le flux, ou quitte.
- **Options…** : lancer FluxOMT au démarrage de Windows, et dans ce cas démarrer réduit dans la
  zone de notification et/ou démarrer le flux automatiquement.
- L'application détecte OBS (installation classique ou Steam) et propose d'y installer le plugin
  OMT en un clic.
- **Accessibilité** : tout se règle au clavier (Tab, Maj+Tab, Espace, Entrée, flèches) ; les
  lecteurs d'écran (Narrateur, NVDA, JAWS) lisent chaque réglage ; les thèmes à contraste élevé
  et la taille de texte de Windows sont respectés ; la fenêtre se réduit si l'écran est trop petit.

Options de lancement :

- `--start` : démarre le flux tout de suite. Si FluxOMT est déjà ouvert, il démarre le flux de
  l'instance ouverte.
- `--minimized` : démarre caché dans la zone de notification.
- `--autorun` : utilisé par le lancement avec Windows ; suit les deux réglages des Options.
- `--show-in-capture` : laisse les fenêtres de FluxOMT visibles dans l'image (elles en sont
  exclues par défaut pendant la diffusion ; avant Windows 10 2004, elles apparaissent en noir).
- `--list-sources` : écrit dans la console les identifiants des écrans et des caméras, à utiliser
  dans `%APPDATA%\FluxOMT\settings.ini`.

Pendant la diffusion, le PC ne se met pas en veille et l'écran ne se verrouille pas tout seul
(l'écran de verrouillage ne peut pas être capturé).

## Recevoir le flux

Le flux apparaît sur le réseau sous le nom `NOM-DU-PC (Nom du flux)`. L'émetteur et le récepteur
doivent être sur le même réseau local ; un réseau filaire Gigabit ou plus rapide est conseillé
(en qualité Haute, un 1080p60 représente environ 200 Mb/s).

### vMix (version 29 ou plus récente)

Rien à installer.

1. **Add Input**, puis l'onglet **NDI / OMT / Desktop Capture**.
2. Choisir la source dans la liste OMT, puis valider.

### OBS Studio (version 31 ou plus récente)

1. Installer le plugin OMT : dans FluxOMT, bouton **Recevoir dans OBS ou vMix…**, puis
   **Installer le plugin OMT pour OBS** (une demande d'autorisation Windows s'affiche).
2. Relancer OBS.
3. Dans **Sources**, cliquer sur **+**, ajouter une **OMT Source** et choisir la source.

Le PC qui reçoit n'a pas besoin de FluxOMT, seulement du plugin. Pour l'installer sur un autre PC,
y lancer FluxOMT une fois : il propose l'installation.

L'installation se fait toujours avec les droits administrateur, parce qu'OBS charge du code depuis
ce dossier (y compris quand OBS tourne en administrateur). Les fichiers copiés sont vérifiés par
leur empreinte SHA-256, et le dossier `C:\ProgramData\obs-studio\plugins\omtplugin` est réservé
aux administrateurs (lecture seule pour les autres comptes). Un plugin installé par une version
précédente de FluxOMT reste modifiable par l'utilisateur tant qu'il n'a pas été réinstallé depuis
cette version. Les installations portables d'OBS ne sont pas détectées.

### Réseau et sécurité

OMT n'a **ni mot de passe ni chiffrement** : pendant la diffusion, toute personne qui peut joindre
le PC sur le réseau (ports TCP 6400 à 6600) peut recevoir l'image et le son, et chaque récepteur
reçoit le débit complet. La bibliothèque OMT ne permet pas de restreindre l'accès. Diffusez donc
sur un réseau local de confiance, et quand le pare-feu Windows le demande, autorisez FluxOMT sur
les **réseaux privés uniquement**. Le nombre de récepteurs connectés est affiché dans « État du
flux ».

## Comment c'est fait

| Étape | Choix | Pourquoi |
|---|---|---|
| Capture d'écran | DXGI Desktop Duplication | l'image reste sur le GPU, aucun coût quand l'écran ne change pas |
| Conversion | un seul shader : BGRA → UYVY 4:2:2 BT.709, mise à l'échelle, rotation, pointeur, bureau HDR | aucune conversion de couleur sur le processeur, lecture de 2 octets par pixel au lieu de 4 |
| Caméras | DirectShow, avec notre propre filtre de réception, ouverture sur un thread à part | seul DirectShow voit les caméras virtuelles ; NV12, YUY2, UYVY, YV12 vont à l'encodeur sans conversion ; un changement de format en cours de route est suivi |
| Encodage | VMX par libomt, sur un thread d'envoi à part, directement depuis la mémoire de capture | aucune copie ; libomt envoie aux récepteurs en aperçu la seule couche au 1/8 et suit la qualité qu'ils suggèrent ; la cadence de capture ne dépend jamais de l'encodeur ni du GPU |
| Image fixe | aucun rendu GPU : la dernière image est renvoyée | charge minimale sur un écran immobile |
| Cadence | horloge rationnelle exacte (60000/1001…), timers haute résolution, MMCSS, échantillonnage décalé quand la source et le flux ont la même cadence | pas de dérive, pas de saccades, pas de rafales après un blocage |
| Audio | WASAPI, rééchantillonneur sinc 32 points asservi à l'horloge du flux, marge adaptative par piste | chaque carte son a son quartz : la dérive est corrigée sans couper ni répéter d'échantillons ; un périphérique irrégulier (Bluetooth, carte virtuelle) obtient plus de marge |
| Périphériques audio | ouverts et surveillés sur un thread à part, réveillé par Windows à chaque changement | un périphérique lent à s'ouvrir ne provoque aucun trou dans le mix |

Sans récepteur vidéo connecté, rien n'est rendu ni encodé (un récepteur audio seul compte comme
un récepteur : OMT ne permet pas de les distinguer).

Mesures sur un écran 5120×1440 à 60 images/s, qualité Haute (environ 470 Mb/s ; Standard 320,
Économique 140), processeur 32 threads : environ 2 ms d'encodage par image et 45 % d'un cœur
avec un récepteur ; un récepteur en aperçu reçoit 640×180 à 47 Mb/s.
Sans récepteur : 5 % en direct, 2 % application simplement ouverte, moins de 1 % cachée dans la
zone de notification. Écran perdu (veille, débranchement) : la dernière image reste à l'antenne.
Synchronisation mesurée avec `avsync` : le son suit l'image de 31 ms dans le flux, pour 27 à
31 ms devant l'écran (carte son à 35 ms de latence). Les compteurs habituels de
Windows (Gestionnaire des tâches) sous-estiment ces chiffres ; `tools\cpu.ps1` mesure avec les
compteurs de cycles. Sur 6 minutes continues : 21 602 images à 60,002 images/s, aucune perdue,
horodatages vidéo et audio parfaitement réguliers.

### Limites connues

- Une caméra est mise à l'échelle par le processeur (réductions exactes 2:1 puis bilinéaire) ;
  quand une résolution est choisie, FluxOMT demande d'abord à la caméra le mode le plus proche
  qui la couvre, puis répartit le calcul sur plusieurs cœurs (une webcam 1080p agrandie en 2160p
  tient 60 images/s). En « Native », une webcam MJPEG est limitée au 1080p (au-delà, le décodage
  coûte plus qu'il ne rapporte).
- Une caméra déjà ouverte par une autre application ne peut pas être ouverte une seconde fois ;
  l'application l'indique en bas de la fenêtre.
- Sur un bureau HDR, l'image est convertie en SDR : les hautes lumières au-delà du blanc SDR
  sont écrêtées.

## FluxOMT Multiviewer

`FluxOMTMultiviewer.exe` affiche plusieurs sources OMT du réseau (FluxOMT, vMix, OBS…) dans une
même fenêtre redimensionnable.

- **Dispositions** : 1 source, 2 côte à côte, 2 × 2, 3 × 3, 4 × 4, 1 grande + 5, 1 grande + 7,
  2 grandes + 4.
- **Sources** : les nouvelles sources du réseau remplissent toutes seules les vignettes libres.
  Un clic sur le nom d'une vignette choisit sa source ; « Aucune source » la vide pour de bon.
  Glisser une vignette sur une autre les échange.
- **Clic droit sur une vignette** : écouter le son, afficher seule, qualité de cette vignette
  (automatique, aperçu ou pleine), garder les infos affichées, changer ou retirer la source.
- **Écoute** : le son d'une source à la fois, sur le périphérique de lecture par défaut de
  Windows. Clic sur le vumètre de la vignette, touche M sur la vignette sélectionnée, ou le
  menu ; un haut-parleur marque la vignette écoutée. Volume et coupure dans la barre du haut.
- **Qualité** : chaque vignette reçoit l'**aperçu** de sa source (la couche au 1/8 de chaque
  image : environ dix fois moins de débit et de décodage). En « Auto », les vignettes assez
  grandes pour que l'aperçu paraisse flou passent en pleine qualité, quatre au plus (les plus
  grandes) ; « Pleine qualité » l'impose partout.
- **Double-clic** : la source seule, en pleine qualité, sans reconnexion ; Échap pour revenir.
- **Plein écran** (bouton ou F11, Échap pour sortir) : sans barre de titre, le pointeur disparaît
  après trois secondes d'immobilité, pour un écran de régie.
- Chaque vignette montre l'état (pastille verte, orange ou rouge), le nom et le PC de la source,
  un vumètre stéréo, et au survol : résolution, cadence, débit reçu, aperçu ou pleine qualité.
- Disposition, sources, réglages par vignette, volume et position de la fenêtre sont retenus dans
  `%APPDATA%\FluxOMT\multiviewer.ini`.

La mosaïque est dessinée par un moteur à part (`src/mvrender.cpp`), sur son propre fil : une
chaîne d'échange Direct3D à bascule avec Direct2D par-dessus, une image par rafraîchissement de
l'écran et seulement quand quelque chose a changé. Les images passent du récepteur à l'écran par
échange de tampons, sans copie et sans passer par le fil de l'interface : un menu ouvert, un
redimensionnement ou un changement de disposition n'arrêtent pas la vidéo. Les récepteurs sont
fermés en arrière-plan (changer de disposition ne fige pas la fenêtre).

Mesures, 16 sources 720p à 60 images/s en 4 × 4 : les 960 images reçues par seconde sont toutes
affichées, 9 ms au plus entre deux affichages, 25 % d'un cœur, 670 Mo. libomt réserve environ
40 Mo par source 720p reçue en aperçu, 100 Mo par source 1080p (davantage pour une source plus
grande). Les vignettes hors de la disposition choisie ne reçoivent rien ; fenêtre réduite, rien
n'est dessiné et tout repasse en aperçu.

## Interface

Aucune bibliothèque d'interface : la fenêtre est en Win32 pur, le dessin en Direct2D, le texte en
DirectWrite. Tous les contrôles sont dessinés par `src/ui.cpp` en suivant les règles d'interface
d'Apple pour macOS (groupes de lignes arrondis, menus déroulants, interrupteurs, curseurs, barre
de titre à trois pastilles), en clair comme en sombre selon le réglage de Windows. Une seule
police : SF Pro si elle est installée sur le PC, sinon Inter, embarquée dans l'exécutable.
`src/access.cpp` expose chaque contrôle aux lecteurs d'écran (Microsoft Active Accessibility).

Seules les zones qui changent sont redessinées (un vumètre qui bouge ne redessine que lui).

## Compiler

Prérequis : Visual Studio 2022 ou plus récent, avec la charge « Développement Desktop en C++ »
(qui comprend le Windows SDK), et CMake.

```powershell
.\build.ps1
```

`.\build.ps1 -Installer` produit en plus l'installateur `build\installer\FluxOMT-Setup-x.y.z.exe`
(Inno Setup 6 requis ; script `installer\FluxOMT.iss`).

Publier une version : changer le numéro dans `project(FluxOMT VERSION x.y.z ...)` de
`CMakeLists.txt` (c'est le seul endroit), commiter, puis

```powershell
.\build.ps1 -Installer
git tag vx.y.z ; git push origin main vx.y.z
gh release create vx.y.z build\installer\FluxOMT-Setup-x.y.z.exe --title "FluxOMT x.y.z" --notes "..."
```

Les applications installées comparent leur numéro à l'étiquette de la dernière version publiée
(`vx.y.z`) et prennent dans ses fichiers celui nommé `FluxOMT-Setup-….exe`.

Le dossier `dist\` obtenu contient tout ce qu'il faut copier : `FluxOMT.exe` et
`FluxOMTMultiviewer.exe` (autonomes, sans runtime à installer), `libomt.dll`, `libvmx.dll`, `obs-plugin\omtplugin.dll` et
les textes de licence.

L'exécutable est compilé avec Control Flow Guard, la protection de pile et la compatibilité CET ;
il ne charge de DLL que depuis `System32` ou, pour les bibliothèques OMT, par leur chemin complet.

Outils de test, non livrés et non compilés par défaut :

```powershell
cmake --build build --config Release --target omtprobe omtgen motion camtest avsync
```

- `omtprobe.exe auto 20` : récepteur en ligne de commande ; mesure cadence, régularité des
  horodatages, nombre d'images réellement différentes, niveaux audio ; avec `avsync`, mesure
  l'écart réel entre l'image et le son (« lip-sync »).
- `avsync.exe 30` : mire de synchronisation, un flash blanc et un bip à 3150 Hz toutes les 2 s.
  `avsync.exe calibrate` mesure le retard propre de la carte son (écrit dans
  `avsync-calibration.txt`), à comparer à l'écart mesuré par `omtprobe`.
- `omtgen.exe 16 1280 720 60` : publie 16 sources OMT de test (mire animée et son), pour charger
  le multiviewer ou tester coupures et reprises.
- Variable d'environnement `FLUXOMT_MV_LOG=fichier` : le multiviewer y écrit chaque seconde le
  nombre d'affichages, d'images chargées et le plus long intervalle entre deux affichages.
- `camtest.exe "nom"` : ouvre un périphérique vidéo et indique format et cadence, ou l'étape en
  échec ; `camtest.exe "nom" 5 --formats` liste les modes de la caméra.
- `motion.exe 15` : fenêtre animée pour charger capture et encodage.
- `tools\cpu.ps1` : charge réelle (compteurs de cycles) ; `tools\a11y.ps1` : ce que voit un
  lecteur d'écran ; `tools\shot.ps1` et `tools\edge.ps1` : captures de la fenêtre.

## Licences

- `third_party/omt` : bibliothèques officielles Open Media Transport (libomt, libvmx) et plugin
  OBS, licence MIT ; elles embarquent le runtime .NET (licence MIT). Provenance et empreintes dans
  `third_party/omt/README.md`.
- `third_party/inter` : police Inter, SIL Open Font License 1.1.
