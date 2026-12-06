# Bibliothèques Open Media Transport

Bibliothèques du projet Open Media Transport, version **v1.0.0.19**
(<https://github.com/openmediatransport/libomtnet/releases/tag/v1.0.0.19>). Licence MIT : voir `LICENSE.txt`.

- `libomt.lib`, `libvmx.dll` et `obs-plugin/omtplugin.dll` sont les binaires officiels, non
  modifiés (archive `OpenMediaTransport.Binaries.Release.v1.0.0.19.zip`, dossiers `Libraries/Winx64` et
  `omtplugin/Winx64`).
- `libomt.dll` est recompilé depuis les sources v1.0.0.19 avec quatre modifications :
  - le réglage `NetworkInterface` (choix de la carte réseau) : `libomt-network-interface/0001-NetworkInterface-setting.patch` ;
  - les statistiques vidéo d'un émetteur comptent les octets envoyés à tous les récepteurs ensemble (l'officielle
    ne donne que ceux du premier récepteur connecté) : `libomt-network-interface/0002-Total-bytes-sent.patch` ;
  - ces statistiques comptent aussi les récepteurs connectés et combien prennent l'aperçu seul (chaque récepteur
    ouvre une connexion vidéo et une connexion audio, que `omt_send_connections` compte séparément), et la part des
    octets envoyée à d'autres ordinateurs (celle envoyée sur le même PC ne passe pas par la carte réseau) :
    `libomt-network-interface/0003-Receivers-count.patch` ;
  - et le total des images non envoyées parce que la connexion d'un récepteur était encore pleine (le réseau, ou
    ce récepteur, ne suit pas) : `libomt-network-interface/0004-Send-drops.patch`.

  `libomt-network-interface/build-libomt.cmd` le reconstruit (git, SDK .NET 8, outils C++ de Visual Studio).
  Sans le réglage `NetworkInterface`, la bibliothèque se comporte comme l'officielle, statistiques mises à part.

| Fichier | Rôle | SHA-256 |
|---|---|---|
| `libomt.dll` | protocole OMT (API C), avec le réglage `NetworkInterface`, le total des octets envoyés, le nombre de récepteurs, le débit réseau et les images non envoyées | `57c1698be2255dd15f196b84c147e81eecb19a8f31017be8aa99ebd8f04ac453` |
| `libomt.lib` | bibliothèque d'import | `a0e9d488d4d96323983e9d83f9ca40c06b0d7d84e5d501b80bf19091249ed802` |
| `libomt.h` | en-tête C officiel, avec des commentaires sur les quatre modifications | — (fichier texte) |
| `libvmx.dll` | codec vidéo VMX | `effd2eb33a85689da940ab6744cf8931448445144c5d7991ac50908800af19be` |
| `obs-plugin/omtplugin.dll` | plugin OMT pour OBS Studio | `e21dc8dcc4a3273e1f00c4abbd7e7f0b03d1561cec3779f5c08445327c4dedf1` |

Réglage `NetworkInterface` (`omt_settings_set_string("NetworkInterface", "{GUID de la carte}")`, avant
toute autre fonction OMT) : un émetteur n'accepte les connexions que par cette carte (et en local), la
découverte n'annonce et ne cherche les sources que sur elle, et un récepteur se connecte aux adresses de
son réseau quand la source en a. Vide, ou carte absente : toutes les cartes, comme la version officielle.

`libomt.dll` et `omtplugin.dll` sont compilés avec .NET NativeAOT et embarquent donc le runtime
.NET (licence MIT, voir `THIRD-PARTY-NOTICES.txt`).

Les empreintes de `omtplugin.dll` et `libvmx.dll` sont reprises à la compilation
(`plugin_hashes.h`) : l'installateur du plugin OBS refuse de copier des fichiers qui diffèrent.
