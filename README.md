# FluxOMT

Émetteur **Open Media Transport** pour Windows : capture un écran et un mix audio, et les publie
sur le réseau local comme source OMT (vMix, OBS avec le plugin OMT, etc.).

Un exécutable natif de 300 Ko (C++ / Win32 / Direct3D 11), sans installation ni runtime.

## Fonctions

- **Vidéo** : écran au choix, résolution native ou 2160p / 1440p / 1080p / 720p,
  60 · 59,94 · 50 · 30 · 29,97 · 25 · 24 images/s, curseur affiché ou masqué.
- **Débit** : quatre paliers (alignés sur ceux d'OMT) ou une valeur libre en Mb/s.
- **Audio** : mixeur à quatre pistes — deux sorties du PC (capture en boucle de n'importe quel
  périphérique de lecture) et deux entrées (micros, cartes son). Chaque piste a son périphérique,
  son fader (−48 à +12 dB), son mute et son vumètre. Le mix part en 48 kHz stéréo flottant,
  protégé par un limiteur à −1 dBFS.
- Les périphériques « Par défaut » suivent le choix de Windows ; un périphérique débranché est
  repris automatiquement à son retour.
- `FluxOMT.exe --start` démarre le flux au lancement. `--show-in-capture` laisse la fenêtre de
  l'application visible dans l'image (elle en est exclue par défaut pendant la diffusion).

## Comment c'est fait

| Étape | Choix | Pourquoi |
|---|---|---|
| Capture | DXGI Desktop Duplication | l'image reste sur le GPU, aucun coût quand l'écran ne change pas |
| Conversion | un seul shader : BGRA → UYVY 4:2:2 BT.709, mise à l'échelle, rotation, curseur | zéro conversion de couleur sur le processeur, lecture de 2 octets/pixel au lieu de 4 |
| Encodage | codec VMX appelé directement, sur son propre thread, depuis la mémoire GPU mappée | vrai réglage du débit, aucune copie, la cadence de capture ne dépend jamais de l'encodeur |
| Image fixe | la dernière image compressée est renvoyée telle quelle, après quelques passes d'affinage | qualité maximale et charge quasi nulle sur un bureau immobile |
| Cadence | horloge rationnelle exacte (60000/1001…), timers haute résolution, MMCSS, priorité GPU | pas de dérive, pas de rafales après un blocage |
| Audio | WASAPI + rééchantillonneur sinc 32 points asservi à l'horloge du flux | chaque carte son a son quartz : on corrige la dérive sans jamais couper ni répéter d'échantillons |

Sans récepteur connecté, rien n'est rendu ni encodé.

## Compiler

Prérequis : Visual Studio 2022 (C++), CMake.

```powershell
.\build.ps1
```

Le résultat est dans `dist\` : `FluxOMT.exe`, `libomt.dll`, `libvmx.dll` (les trois fichiers vont ensemble).

`tools\omtprobe.cpp` est un récepteur en ligne de commande qui mesure le flux (cadence,
régularité des horodatages, niveaux audio) : `build\Release\omtprobe.exe auto 20`.

## Licences

`third_party/omt` contient les bibliothèques officielles Open Media Transport (libomt, libvmx),
sous licence MIT — voir `third_party/omt/LICENSE.txt`.
