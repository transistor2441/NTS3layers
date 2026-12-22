# NTS-3 Layers

Plugin instrument pour MPC autonome (MPC OS 3.10.1 ou plus) qui transforme le Korg NTS-3 kaoss pad en contrôleur MIDI à 4 couches. Le NTS-3 envoie les mêmes CC quel que soit le FX choisi ; le plugin les renvoie avec d'autres numéros selon la couche active, par son propre port MIDI. Il ne fait aucun son.

**État : prototype.** Vérifié sur MPC Live III (journaux du 22/12/2026) : port de sortie, écoute directe du NTS-3, conversion X / Y / Depth / Touch / Mute, changement de couche par FX on/off, lecture du programme du NTS-3 (15 ms), Freeze commandé par le plugin, CC envoyé quand un FX figé est libéré. À confirmer : l'appui long avec les quatre FX figés (1.3).

## CC

| Couche | X (12) | Y (13) | Depth (14) | Touch (102) | Mute (15) |
|---|---|---|---|---|---|
| FX1 | 20 | 21 | 22 | 23 | 24 |
| FX2 | 40 | 41 | 42 | 43 | 44 |
| FX3 | 52 | 53 | 54 | 55 | 56 |
| FX4 | 85 | 86 | 87 | 88 | 89 |

Entre parenthèses : le CC reçu du NTS-3. Les numéros et canaux de sortie se règlent sur les pages FX1 à FX4.

## Changer de couche

Un simple appui sur FX1 à FX4 n'envoie rien en MIDI (vérifié). Les gestes suivis :

- **appui long sur FXn, puis relâcher** : un FX figé (Freeze) se libère et envoie son CC (105, 109, 113, 117). Le plugin garde donc les quatre FX figés (leurs LED clignotent) ; celui qui se libère désigne la couche, puis il est figé de nouveau ;
- FXn puis clic sur la molette (on/off : CC 106, 110, 114, 118) ;
- FXn puis rotation de la molette (type d'effet : CC 80 à 83) ;
- `Layer` à l'écran ou avec un Q-Link.

`Switch By` vaut `FX Btn` par défaut. `Program` et `Both` acceptent aussi les Program Change (programmes 1, 2, 3, 4 → FX1 à FX4, puis le cycle recommence).

Le plugin modifie l'état Freeze du programme en cours sur le NTS-3 et le relit toutes les 2 secondes (SysEx 10H). Il libère les FX quand on le retire. Rien n'est enregistré tant que le programme n'est pas sauvegardé sur l'appareil.

## Utilisation

1. Brancher le NTS-3 en USB et charger le plugin sur une piste. Il cherche le NTS-3 toutes les secondes et l'écoute directement par ALSA : ni l'entrée ni le Monitor de la piste n'interviennent. `NTS-3 In` affiche `Direct`. Sinon, il se rabat sur le MIDI de la piste (`Track`).
2. Preferences > MIDI/Sync : activer Control pour « NTS-3 Layers », désactiver Control et Track pour le NTS-3.
3. Pour MIDI Learn, régler `Send` sur le seul contrôle à apprendre, puis revenir à All.

`Last CC In`, `Last PC In` et `FX CC In` montrent les derniers messages reçus. `Log` écrit tout dans `Content/nts3-log.txt`, dans le dossier du plugin (le fichier repart de zéro à chaque activation).

## Compiler

Ce dépôt se clone dans `plugins/NTS3layers` du [MPC Plugin SDK](https://github.com/inmusic-software/mpc-plugin-builder-sdk).

    python3 tools/build.py plugins/NTS3layers

Sortie : `plugins/NTS3layers/build/transistor2441 - VST - NTS-3 Layers/`, à copier dans `VST2 Plugins/` sur le disque de la MPC.
