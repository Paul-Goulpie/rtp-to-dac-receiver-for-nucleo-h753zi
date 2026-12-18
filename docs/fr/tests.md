# Tests et débogage

*[English version](../en/testing.md)*

## Simulation sur PC : `make test`

Exécute le cœur audio portable avec deux horloges indépendantes, gigue, pertes,
désordre, blocages du réseau et redémarrages de l'émetteur. Vérifie la latence de
la capture à la sortie, le ppm estimé, le masquage et l'absence de clics. Dure
environ une seconde.

## Carte émulée : `make emu RENODE=<chemin>`

Exécute le vrai `.elf` dans [Renode](https://renode.io) (testé avec la 1.17.1). Un
émetteur émulé, plus rapide de 100 ppm que la carte, diffuse en multicast sur
l'Ethernet émulé ; la sortie du DAC est enregistrée et analysée. Dure environ 30 s.

Renode n'a pas de DAC, et son DMA n'a ni mode circulaire ni interruption de
mi-transfert : `tests/renode/AudioModel.cs` fournit ces modèles. Les horloges, les
caches et les temps réels ne sont pas couverts : les valeurs de `prof` n'y ont aucun
sens.

## Résultats sur carte

NUCLEO-H753ZI révision V, émetteur GStreamer sur PC, liaison directe à 100 Mbit/s :

| Flux | Latence | Gigue | Perdus / en retard / masqués |
|------|---------|-------|------------------------------|
| unicast, 250 µs | 1,00 ms | 2 µs | 0 / 0 / 0 |
| multicast, 250 µs, 40 s | 1,00 ms | 5 µs | 0 / 0 / 0 |
| multicast, 125 µs | 1,00 ms | 1 µs | 0 / 0 / 0 |
| multicast, 1 ms | 1,26 ms | 18 µs | 0 / 0 / 0 |
| multicast, 250 µs, 1 % de pertes | 1,00 ms | - | 378 / 0 / 4536 (= 378 × 12) |

La latence est celle calculée par le firmware, hors transit réseau. La plus petite
marge observée est de 323 µs sur 729. Correction d'horloge : -23 ppm, ±1,5.

Ces essais utilisaient l'horloge de la ST-LINK (`CLOCK=hse`). Le cas multicast 250 µs
a été refait pendant 30 s avec l'oscillateur interne, désormais par défaut : 1,00 ms,
0 / 0 / 0.

| Étape | Moyenne | Maximum |
|-------|---------|---------|
| interruption vers tâche | 1,4 µs | 3,7 µs |
| entrée lwIP | 4,8 µs | 14,4 µs |
| tick audio (toutes les 250 µs) | 1,8 µs | 2,1 µs |

Vérifiés aussi : DHCP, ping, filtrage multicast, codes envoyés au DAC avec la
tonalité de test (lus par SWD), programmation et GDB.

**Non vérifiés :** le signal analogique sur PA4 (niveau, bruit, distorsion), un
réseau avec switchs et autre trafic, des durées de plus d'une minute, une autre
carte.

## Vérifications au démarrage

1. `make flash`, puis `make monitor` : la bannière valide les horloges et l'UART.
2. `audio tone 1000` : 1 kHz sur PA4, environ 2,9 V crête à crête autour de 1,65 V.
   Un fréquencemètre donne 1000 Hz, à la tolérance du quartz près.
3. `log` : `board clock measured`, `ethernet ready`, `link up`, puis `address`. Un échec à l'étape 1 de
   l'initialisation Ethernet signifie que le PHY ne fournit pas son horloge 50 MHz.
4. Lancer un flux, puis `status` et `watch` : `clock locked` après 8 s, ppm stable.
5. `prof` : le tick audio doit rester très en dessous de 250 µs.
6. Ajouter des pertes côté émetteur avec `identity drop-probability=0.01` avant
   `udpsink` : `lost` et `concealed` augmentent, sans resync.

## Débogage

`make debug` programme la carte et s'arrête dans `main()`. `make attach` se connecte
au firmware en cours d'exécution. GDB lance OpenOCD par un tube et l'arrête en
quittant ; sa sortie va dans `build/openocd.log`. `info threads` liste les tâches
FreeRTOS.

Pendant l'arrêt du CPU, le DMA continue de jouer le ring : un bourdonnement est
normal.

Pour un autre client GDB, `make openocd` ouvre un serveur sur le port 3333.

Après une faute ou une assertion, la raison est affichée sur l'UART. Retrouver la
ligne avec `arm-none-eabi-addr2line -e build/rtp-dac.elf <pc>`.
