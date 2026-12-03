# Bibliothèques Open Media Transport

Binaires officiels, non modifiés, tirés de la publication **v1.0.0.19** du projet Open Media
Transport : <https://github.com/openmediatransport/libomtnet/releases/tag/v1.0.0.19>
(archive `OpenMediaTransport.Binaries.Release.v1.0.0.19.zip`, dossiers `Libraries/Winx64` et
`omtplugin/Winx64`). Licence MIT : voir `LICENSE.txt`.

| Fichier | Rôle | SHA-256 |
|---|---|---|
| `libomt.dll` | protocole OMT (API C) | `673b1d33222295f1c9190c54cefc89d5e322301702532e2c8fe78a16e8aa28da` |
| `libomt.lib` | bibliothèque d'import | `a0e9d488d4d96323983e9d83f9ca40c06b0d7d84e5d501b80bf19091249ed802` |
| `libomt.h` | en-tête C | `71530e127f05413252c25881ea061e4dee1d8b09dce2d251e4b04a571b303a66` |
| `libvmx.dll` | codec vidéo VMX | `effd2eb33a85689da940ab6744cf8931448445144c5d7991ac50908800af19be` |
| `obs-plugin/omtplugin.dll` | plugin OMT pour OBS Studio | `e21dc8dcc4a3273e1f00c4abbd7e7f0b03d1561cec3779f5c08445327c4dedf1` |

`libomt.dll` et `omtplugin.dll` sont compilés avec .NET NativeAOT et embarquent donc le runtime
.NET (licence MIT, voir `THIRD-PARTY-NOTICES.txt`).

Les empreintes de `omtplugin.dll` et `libvmx.dll` sont reprises à la compilation
(`plugin_hashes.h`) : l'installateur du plugin OBS refuse de copier des fichiers qui diffèrent.
