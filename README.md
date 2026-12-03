# FluxOMT

Émetteur **Open Media Transport** pour Windows : publie un écran ou une caméra, avec un mix audio,
comme source OMT sur le réseau local, à recevoir dans vMix ou dans OBS.

## Fonctions

- **Source vidéo** : un écran, ou n'importe quel périphérique vidéo — webcam, carte d'acquisition,
  caméra virtuelle d'OBS (*OBS Virtual Camera*) ou de vMix (*vMix Video*).
- **Image** : résolution native ou 2160p / 1440p / 1080p / 720p (écrans),
  60 · 59,94 · 50 · 30 · 29,97 · 25 · 24 images/s, pointeur de souris affiché ou non.
- **Débit** : quatre paliers alignés sur ceux d'OMT, ou une valeur libre en Mb/s.
- **Audio** : mixeur à quatre pistes — deux sorties du PC (capture en boucle de n'importe quel
  périphérique de lecture) et deux entrées (micros, cartes son). Chaque piste a son périphérique,
  son niveau d'envoi (−48 à +12 dB), sa coupure et son vumètre. Le mix part en 48 kHz stéréo,
  protégé par un limiteur à −1 dBFS.
- Les périphériques « Par défaut » suivent le choix de Windows ; un périphérique débranché est
  repris automatiquement à son retour.
- L'application détecte OBS et propose d'y installer le plugin OMT en un clic.

Options de lancement : `--start` démarre le flux tout de suite ; `--show-in-capture` laisse la
fenêtre de FluxOMT visible dans l'image (elle en est exclue par défaut pendant la diffusion) ;
`--list-sources` affiche les identifiants des écrans et caméras.

## Recevoir le flux

Le flux apparaît sur le réseau sous le nom `NOM-DU-PC (Nom du flux)`. L'émetteur et le récepteur
doivent être sur le même réseau local ; un réseau filaire Gigabit ou plus rapide est conseillé
(le palier « Élevé » en 1080p60 représente environ 260 Mb/s). Au premier démarrage, autoriser
FluxOMT dans le pare-feu Windows s'il le demande.

### vMix (version 29 ou plus récente)

Rien à installer.

1. **Add Input**, puis l'onglet **NDI / OMT / Desktop Capture**.
2. Choisir la source dans la liste OMT, puis valider.

### OBS Studio (version 31 ou plus récente)

1. Installer le plugin OMT : dans FluxOMT, bouton **Recevoir dans OBS ou vMix…**, puis
   **Installer le plugin OMT pour OBS**. À la main, cela revient à copier `obs-plugin\omtplugin.dll`
   et `libvmx.dll` dans `C:\ProgramData\obs-studio\plugins\omtplugin\bin\64bit`.
2. Relancer OBS.
3. Dans **Sources**, cliquer sur **+**, ajouter une **OMT Source** et choisir la source.

Le PC qui reçoit n'a pas besoin de FluxOMT, seulement du plugin. Pour l'installer sur un autre PC,
y lancer FluxOMT une fois (il propose l'installation) ou copier les deux fichiers ci-dessus.

## Comment c'est fait

| Étape | Choix | Pourquoi |
|---|---|---|
| Capture d'écran | DXGI Desktop Duplication | l'image reste sur le GPU, aucun coût quand l'écran ne change pas |
| Conversion | un seul shader : BGRA → UYVY 4:2:2 BT.709, mise à l'échelle, rotation, pointeur | aucune conversion de couleur sur le processeur, lecture de 2 octets par pixel au lieu de 4 |
| Caméras | DirectShow, avec notre propre filtre de réception | seul DirectShow voit les caméras virtuelles ; les formats NV12, YUY2, UYVY, YV12, I420 vont à l'encodeur sans conversion |
| Encodage | codec VMX appelé directement, sur son propre thread | vrai réglage du débit, aucune copie, la cadence de capture ne dépend jamais de l'encodeur |
| Image fixe | la dernière image compressée est renvoyée telle quelle, après quelques passes d'affinage | qualité maximale et charge minimale sur un écran immobile |
| Cadence | horloge rationnelle exacte (60000/1001…), timers haute résolution, MMCSS, priorité GPU | pas de dérive, pas de rafales après un blocage |
| Audio | WASAPI, rééchantillonneur sinc 32 points asservi à l'horloge du flux | chaque carte son a son quartz : la dérive est corrigée sans couper ni répéter d'échantillons |
| Périphériques audio | ouverts et surveillés sur un thread à part | un périphérique lent à s'ouvrir (Bluetooth…) ne provoque aucun trou dans le mix |

Sans récepteur connecté, rien n'est rendu ni encodé.

Mesures sur un écran 5120×1440 à 60 images/s, palier « Élevé » (450 Mb/s), processeur 32 threads :
1,7 ms d'encodage par image ; environ 45 % d'un cœur quand toute l'image change à chaque trame,
5 % en direct sans récepteur, 2 % application simplement ouverte. Les compteurs habituels de Windows (Gestionnaire des tâches) sous-estiment
ces chiffres ; `tools\cpu.ps1` mesure avec les compteurs de cycles.

### Limites connues

- L'encodage étant fait par l'application, un récepteur en mode « aperçu » (*Preview*) reçoit
  l'image complète et non la vignette allégée, et la « qualité suggérée » par le récepteur est
  ignorée : c'est le débit choisi dans FluxOMT qui s'applique.
- Une caméra est envoyée à sa résolution propre (pas de mise à l'échelle).
- Une caméra déjà ouverte par une autre application ne peut pas être ouverte une seconde fois ;
  l'application l'indique en bas de la fenêtre.

## Interface

Aucune bibliothèque d'interface : la fenêtre est en Win32 pur, le dessin en Direct2D, le texte en
DirectWrite. Tous les contrôles sont dessinés par `src/ui.cpp` en suivant les règles d'interface
d'Apple pour macOS (groupes de lignes arrondis, menus déroulants, interrupteurs, curseurs, barre
de titre à trois pastilles), en clair comme en sombre selon le réglage de Windows. Une seule
police : SF Pro si elle est installée sur le PC, sinon Inter, embarquée dans l'exécutable.

Seules les zones qui changent sont redessinées (un vumètre qui bouge ne redessine que lui).

## Compiler

Prérequis : Visual Studio 2022 (C++) et CMake. Rien d'autre.

```powershell
.\build.ps1
```

Le dossier `dist\` obtenu (environ 15 Mo) contient tout ce qu'il faut copier : `FluxOMT.exe`
(autonome, sans runtime à installer), `libomt.dll`, `libvmx.dll` et `obs-plugin\omtplugin.dll`.

Outils de test, compilés avec le reste dans `build\Release` et non livrés :

- `omtprobe.exe auto 20` : récepteur en ligne de commande ; mesure cadence, régularité des
  horodatages, nombre d'images réellement différentes, niveaux audio.
- `camtest.exe "nom"` : ouvre un périphérique vidéo et indique format et cadence, ou l'étape en échec.
- `motion.exe 15` : fenêtre animée pour charger capture et encodage.
- `tools\cpu.ps1` : charge réelle (compteurs de cycles) ; `tools\shot.ps1` et `tools\edge.ps1` :
  captures de la fenêtre.

## Licences

- `third_party/omt` : bibliothèques officielles Open Media Transport (libomt, libvmx) et plugin
  OBS, licence MIT.
- `third_party/inter` : police Inter, SIL Open Font License 1.1.
