# Tests et débogage

*[English version](../en/testing.md)*

## Simulation sur PC : `make test`

Exécute le cœur audio portable avec deux horloges indépendantes, gigue, pertes,
désordre, blocages du réseau et redémarrages de l'émetteur. Vérifie la latence de
la capture à la sortie, le ppm estimé, le masquage et l'absence de clics. Dure
environ une seconde.

Vérifie aussi le tracé de `scope` et l'analyse des requêtes HTTP, cette dernière avec
200 000 requêtes abîmées.

L'esclave PTP est testé seul, face à des maîtres simulés : temps d'accrochage, précision
avec gigue et mesures aberrantes, choix du maître, pertes, 300 000 messages abîmés. Le cœur
audio est aussi exécuté sur une horloge partagée, où la latence doit être exacte.

## Carte émulée : `make emu RENODE=<chemin>`

Exécute le vrai `.elf` dans [Renode](https://renode.io) (testé avec la 1.17.1). Deux
émetteurs émulés, plus rapide de 100 ppm et plus lent de 60 ppm que la carte, diffusent
en multicast sur deux groupes et le même port ; les deux sorties du DAC sont
enregistrées et analysées. Dure environ deux minutes.

Renode n'a pas de DAC, et son DMA n'a ni mode circulaire ni interruption de
mi-transfert : `tests/renode/AudioModel.cs` fournit ces modèles. Les horloges, les
caches et les temps réels ne sont pas couverts : les valeurs de `prof` n'y ont aucun
sens.

## Interface web : `tests/board/web_test.py <adresse> --iface <interface du PC>`

S'exécute sur une vraie carte : réglages, valeurs refusées, requêtes cassées ou
abandonnées, connexions trop nombreuses, puis effet des requêtes sur deux flux. Dure
environ trois minutes et remet les réglages des flux. Résultats : [Interface web](web.md).

## PTP : `sudo tests/board/ptp_test.py <adresse> --iface <interface du PC>`

Le PC joue le rôle de maître PTP et émet deux flux dont les timestamps suivent son heure.
Vérifie l'accrochage, l'alignement, la perte et le retour du maître, les changements d'heure
et les flux inadaptés. Dure environ deux minutes et remet les réglages. Les droits root ne
servent qu'à ouvrir les ports 319 et 320. `--packet 12 --latency 1000` teste des paquets de
250 µs. Résultats : [PTP](ptp.md).

## Résultats sur carte

Les tableaux de flux ci-dessous ont été mesurés à 384 MHz, les temps d'exécution aux deux
fréquences. À 480 MHz, deux flux donnent la même latence : voir [Interface web](web.md).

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

### Deux flux

Oscillateur interne, un processus GStreamer par flux :

| Canal 1 / canal 2 | Latence | Perdus | Échantillons masqués |
|-------------------|---------|--------|----------------------|
| deux groupes, port 5004, 250 µs, 40 s | 1,00 / 1,00 ms | 0 / 0 | 0 / 1 |
| idem, 1 % de pertes sur le canal 2 seul, 15 s | 1,00 / 1,00 ms | 0 / 616 | 0 / 7392 (= 616 × 12) |
| même flux sur les deux, 20 s | 1,00 / 1,00 ms | 0 / 0 | 0 / 0 |
| unicast 5004 (125 µs) / 5006 (1 ms), 15 s | 1,00 / 1,27 ms | 0 / 0 | 0 / 6 |

Arrêter un émetteur ou un canal ne perturbe pas l'autre. Charge CPU : environ 10 % avec
8000 paquets par seconde.

Les quelques échantillons masqués sans perte viennent de paquets arrivés en retard. Dans
le premier essai, la marge est tombée à 2 µs sur le canal 2 mais est restée au-dessus de
354 µs sur le canal 1, par le même chemin dans la carte : le retard vient très
probablement du PC émetteur.

### Temps d'exécution

| Étape | 384 MHz, moyenne | 480 MHz, moyenne | 480 MHz, maximum |
|-------|------------------|------------------|------------------|
| interruption vers tâche | 1,4 µs | 1,5 µs | 22,3 µs |
| entrée lwIP | 4,9 µs | 4,1 µs | 12,4 µs |
| RTP et jitter buffer | 3,7 µs | 3,1 µs | 5,4 µs |
| tick audio (toutes les 250 µs, pour chaque canal) | 1,7 µs | 1,4 µs | 1,9 µs |
| charge CPU | 9,9 % | 8,5 % | - |

Deux flux, paquets de 250 µs, aucune requête web. Le gain est sans doute inférieur au rapport des
horloges (1,25) là où le temps est passé dans les périphériques et la SRAM D2, qui tournent
à la moitié de l'horloge du CPU au plus.

Vérifiés aussi : DHCP, ping, filtrage multicast, codes envoyés au DAC avec la
tonalité de test (lus par SWD), programmation et GDB.

**Non vérifiés :** les signaux analogiques sur PA4 et PA5 (niveau, bruit, distorsion,
diaphonie), deux émetteurs d'horloges différentes (seulement dans Renode), un réseau avec switchs et autre trafic, des durées de plus d'une minute, une autre
carte.

## Vérifications au démarrage

1. `make flash`, puis `make monitor` : la bannière valide les horloges et l'UART.
2. `audio tone 1000` (PA4), puis `audio 2 tone 1000` (PA5) : 1 kHz, environ 2,9 V crête à crête autour de 1,65 V.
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
