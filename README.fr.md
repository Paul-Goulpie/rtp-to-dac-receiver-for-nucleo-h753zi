# Récepteur RTP vers DAC pour NUCLEO-H753ZI

*[English version](README.md)*

Restitue deux flux audio RTP indépendants (L16 ou Opus, 48 kHz, mono) sur les deux canaux du
DAC 12 bits interne d'un STM32H753, avec 1 ms de latence en L16. Le PTP n'est pas nécessaire : la dérive
d'horloge entre chaque émetteur et le récepteur est mesurée et compensée localement.

- Deux canaux, chacun avec son flux, son horloge d'échantillonnage et ses réglages
- Unicast ou **multicast** (IGMPv2), au choix à l'exécution
- L16, ou **[Opus](docs/fr/opus.md)** en trames de 2,5 à 60 ms, avec masquage des pertes et redondance
- Horloge d'échantillonnage ajustée par un **sigma-delta sur la période du timer,
  à chaque échantillon, par DMA** : ni rééchantillonnage, ni interruption par
  échantillon
- Horloge de la carte mesurée par rapport au quartz 32 kHz : ni l'oscillateur
  interne ni l'horloge de la ST-LINK ne sont assez précis
- CPU à 480 MHz (`make CPU_MHZ=384` pour les puces de révision Y)
- Réception zéro copie, du tampon DMA Ethernet au ring audio
- Shell de debug sur le port série de la ST-LINK (115200 bauds)
- **Page web** avec état, oscilloscope et réglages
- **Esclave PTP optionnel**, activable à l'exécution, pour aligner plusieurs récepteurs
  (timestamps AES67)
- FreeRTOS, lwIP, registres CMSIS. Ni projet CubeMX, ni HAL
- Makefile simple, OpenOCD et GDB

> **État.** Testé sur une NUCLEO-H753ZI (révision V) avec un émetteur GStreamer et
> avec la [carte émettrice](docs/fr/tests.md#deux-cartes), à travers un switch : 1,00 ms sur les deux
> canaux en L16, 4,7 ms en Opus, aucun paquet perdu, environ 9 % de CPU avec deux flux L16. Les signaux analogiques n'ont pas été mesurés.
> Détails et résultats : [Tests](docs/fr/tests.md).

## Démarrage rapide

Prérequis : `arm-none-eabi-gcc`, `make`, `openocd`, GDB, et `picocom` ou
`minicom`. Le sous-module STM32CubeH7 occupe environ 1,3 Go.

```bash
make submodules     # récupère les dépendances (seulement les imbriquées utiles)
make                # build/rtp-dac.elf, .bin, .hex
make flash          # programme et lance
make monitor        # shell de debug, PORT=/dev/ttyACM0 par défaut
make debug          # programme, puis s'arrête dans main() sous GDB
```

Câblage : câble Ethernet, câble USB sur le connecteur ST-LINK, et sorties audio avec
la masse :

| Canal | Broche | Connecteur | Flux par défaut |
|-------|--------|------------|-----------------|
| 1 | **PA4** | CN7 broche 17, D24 | unicast, port 5004 |
| 2 | **PA5** | CN7 broche 10, D13 | unicast, port 5006 |

Les signaux sont centrés sur 1,65 V : ajouter un condensateur série (10 µF) et une
entrée d'amplificateur. Le DAC ne peut piloter ni casque ni haut-parleur.

## Envoyer un flux

L'adresse est obtenue par DHCP (169.254.x.x sans serveur) ; `status` l'affiche.
Avec GStreamer, en paquets de 250 µs :

```bash
gst-launch-1.0 audiotestsrc is-live=true freq=440 samplesperbuffer=12 ! \
  audio/x-raw,format=S16BE,rate=48000,channels=1 ! \
  rtpL16pay pt=96 min-ptime=250000 max-ptime=250000 ! \
  udpsink host=<adresse de la carte> port=5004
```

En multicast, taper `rtp multicast 239.1.2.3 5004` dans le shell et émettre vers :

```bash
  udpsink host=239.1.2.3 port=5004 auto-multicast=true ttl-mc=1 \
    multicast-iface=<interface du PC>
```

`multicast-iface` est l'interface réseau du PC située du côté de la carte
(`ip -br addr`). Sans elle, le multicast suit la route par défaut : sur un PC qui a
aussi du Wi-Fi, le flux peut partir en Wi-Fi et ne jamais atteindre la carte. Pour
vérifier : `ip route get 239.1.2.3`.

Pour le second canal, mettre son numéro en premier : `rtp 2 multicast 239.1.2.4 5004`.
Les deux canaux peuvent utiliser le même port, et même jouer le même flux.

Pour démarrer directement en multicast : `make GROUP=239.1.2.3 GROUP2=239.1.2.4 flash`
(ports 5004 et 5006).

## Interface web

Ouvrir `http://<adresse de la carte>/` pour suivre les deux canaux et changer leurs
réglages. Il n'y a pas de mot de passe : à utiliser sur un réseau de confiance, sinon
compiler sans elle (`make WEB=0`). Détails : [Interface web](docs/fr/web.md).

## PTP (optionnel)

`ptp on` dans le shell, ou la page web, fait suivre un maître PTP à la carte. Un flux dont
les timestamps suivent la même heure est alors joué à « timestamp + latence », à l'identique
sur tous les récepteurs. Les autres flux gardent leur horloge retrouvée. `make PTP=0`
compile sans lui. Pour émettre un tel flux avec GStreamer : `tools/gst_ptp.py`. Détails : [Synchronisation PTP](docs/fr/ptp.md).

## À propos de la milliseconde

La latence est comptée de la capture d'un échantillon à sa sortie sur le DAC,
hors transit réseau :

    latence = durée du paquet + marge d'arrivée + registre du DAC (1 échantillon)

| Paquets | Marge contre la gigue       | Latence |
|---------|-----------------------------|---------|
| 125 µs  | 854 µs                      | 1 ms    |
| 250 µs  | 729 µs                      | 1 ms    |
| 500 µs  | 479 µs                      | 1 ms    |
| 1 ms    | 250 µs (minimum imposé)     | 1,27 ms |

Avec des paquets de 1 ms, la milliseconde est impossible : le premier échantillon
d'un paquet a déjà 1 ms quand il est émis. Utiliser des paquets de 250 µs. Si la
gigue de l'émetteur ou du réseau dépasse la marge, augmenter la latence :
`audio latency 2000`.

En Opus, le minimum est de 4,7 ms : voir [Flux Opus](docs/fr/opus.md).

## Documentation

| | Français | English |
|-|----------|---------|
| Conception : chemin des données, DMA, récupération d'horloge, mémoire | [architecture](docs/fr/architecture.md) | [architecture](docs/en/architecture.md) |
| Commandes du shell, comment les lire | [shell](docs/fr/shell.md) | [shell](docs/en/shell.md) |
| Interface web, API HTTP, effet sur l'audio | [web](docs/fr/web.md) | [web](docs/en/web.md) |
| Flux Opus : usage, latence, pertes, limites | [opus](docs/fr/opus.md) | [opus](docs/en/opus.md) |
| Synchronisation PTP : usage, conditions, résultats | [ptp](docs/fr/ptp.md) | [ptp](docs/en/ptp.md) |
| Tests, premier démarrage, débogage | [tests](docs/fr/tests.md) | [testing](docs/en/testing.md) |

## Organisation

    src/audio    jitter buffer (C portable), pilote DAC/timer/DMA, analyse RTP, décodage Opus
    src/net      pilote Ethernet, liaison lwIP, session RTP
    src/shell    console UART, commandes
    src/web      serveur web, API et page
    src/ptp      esclave PTP (cœur portable), compteur de temps du MAC
    src/bsp      horloges, MPU, journal d'événements, profilage, rapport de faute
    config       configuration de FreeRTOS et lwIP
    tests        simulation sur PC, test de bout en bout sous Renode, tests sur une et deux cartes
    tools        émetteur GStreamer avec timestamps PTP
    third_party  sous-modules git

Dépendances (sous-modules) : STM32CubeH7 v1.13.1 (seulement les en-têtes du
composant et le démarrage), FreeRTOS-Kernel V11.3.3, lwIP 2.2.1, Opus 1.6.1, embedded-cli
v0.1.4.
