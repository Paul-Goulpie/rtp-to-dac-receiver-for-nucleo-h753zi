# Architecture

*[English version](../en/architecture.md)*

## Chemin des données

```
 câble ─> ETH MAC ─DMA─> tampon RX ─> tâche eth_rx ───────────────> ring audio ─DMA─> DAC ─> PA4
          filtrage,      (SRAM D2)    lwIP, callback RTP,            (SRAM D2)         ^
          checksums                   jitter buffer                                    │ TRGO
                                           │                                           │
                                           └─ marge ─> PI ─> sigma-delta ─DMA─> TIM6 ARR
```

Le schéma montre le canal 1. Le canal 2 a son propre jitter buffer, sa boucle et son
ring, avec TIM7 et PA5 ; seule la réception est commune.

1. Le MAC filtre les adresses et vérifie les checksums ; son DMA range la trame.
2. L'interruption réveille `eth_rx`, la tâche la plus prioritaire.
3. La tâche prend le verrou de lwIP et exécute la pile elle-même
   (`LWIP_TCPIP_CORE_LOCKING_INPUT`) : ni boîte aux lettres, ni second changement
   de contexte. Le callback RTP lit la charge utile directement dans le tampon DMA.
4. Les échantillons sont écrits dans le ring à la position donnée par le
   timestamp RTP. Pertes, doublons et désordre ne demandent aucun traitement
   particulier.
   Les paquets [Opus](opus.md) sont d'abord copiés, puis décodés par une autre tâche.
5. Le DMA du DAC lit le ring en continu. Le CPU ne copie jamais vers le DAC.

## DMA et interruptions

| Flux | Requête | Transfert | Interruption |
|------|---------|-----------|--------------|
| DMA1 S0 | DAC1 ch1 | ring (16384 × 16 bits) → `DHR12L1` | erreurs seulement |
| DMA1 S1 | TIM6 update | périodes (24 × 16 bits) → `TIM6->ARR` | moitié/fin : **tick de 250 µs** |
| DMA1 S2 | DAC1 ch2 | ring du canal 2 → `DHR12L2` | erreurs seulement |
| DMA1 S3 | TIM7 update | périodes du canal 2 → `TIM7->ARR` | moitié/fin : **tick de 250 µs** |
| DMA2 S0 | USART3 RX | circulaire, 256 octets | moitié/fin + ligne UART au repos |
| DMA2 S1 | USART3 TX | ring de 2 Ko | fin de transfert |
| DMA ETH | - | 16 descripteurs RX et 8 TX | trame reçue |

Les flux S1 et S3 remplissent deux rôles. Ils donnent à leur timer une nouvelle
période à chaque échantillon, et leurs interruptions de moitié/fin servent de tick de
contrôle du canal, synchrone avec son horloge audio : pas de timer de tick séparé,
contrairement au prototype STM32F4.

Le ring contient des échantillons 16 bits en binaire décalé. Le registre du DAC
aligné à gauche garde les 12 bits de poids fort : aucune conversion à faire.

| Priorité | Interruption |
|----------|--------------|
| 1 | tick audio, au-dessus de la limite FreeRTOS : le noyau ne le retarde jamais |
| 5 | `configMAX_SYSCALL_INTERRUPT_PRIORITY` |
| 6 | Ethernet |
| 7 | TIM16, capture du quartz 32 kHz ; TIM5, réveil du décodage Opus |
| 8 | UART et son DMA |

| Tâche | Priorité | Rôle |
|-------|----------|------|
| `eth_rx` | 6 | réception, lwIP, jitter buffer |
| `tcpip` | 5 | temporisations lwIP (DHCP, ARP, IGMP, TCP) |
| `opus1`, `opus2` | 4, 3 ou 2 | [décodage Opus](opus.md), selon la trame : jusqu'à 5 ms, jusqu'à 20 ms, plus longue |
| `netmgr` | 2 | lecture du PHY toutes les 100 ms, LED, demandes de délai et temporisations PTP |
| `shell` | 1 | shell de debug |
| `web` | 1 | [interface web](web.md) : requêtes et réponses |

Les seules données partagées entre les tâches et les ticks audio sont les jitter
buffers. Les tâches masquent les deux ticks avec `BASEPRI` pendant quelques
microsecondes quand elles les utilisent.

## Deux canaux

Les deux flux peuvent venir d'émetteurs différents, donc d'horloges différentes : un
timer commun ne pourrait en suivre qu'une. Chaque canal a donc son timer, ses flux DMA,
son jitter buffer, sa boucle et ses compteurs. Une perte, une resync ou un arrêt sur un
canal ne touche pas l'autre.

**Sockets.** lwIP refuse deux sockets sur le même port, or les flux multicast utilisent
souvent tous le port 5004. Il y a un socket par port utilisé, et le callback RTP donne
le paquet à chaque canal dont l'adresse correspond.

**Alignement.** Sans [PTP](ptp.md), les canaux ne sont pas verrouillés l'un à l'autre. Avec le même flux sur
les deux, l'écart entre leurs latences est resté sous 1 µs sur la carte ; avec deux flux
du même PC, sous 4 µs. Cela convient à deux sorties mono ou à une stéréo ordinaire, mais
une perte ou une resync sur un canal n'est pas reproduite sur l'autre. Une paire stéréo
qui doit rester alignée à l'échantillon demande un seul flux à deux canaux, non géré ici.

## Horloges

HSI 64 MHz / 8 → PLL1 → CPU 480 MHz, AHB 240 MHz, APB 120 MHz, timers 240 MHz.

240 MHz / 48 kHz = **5000 exactement**, donc un pas de timer vaut 200 ppm. 480 MHz est le
maximum du composant. Il exige le niveau de tension 0 (boost) et 4 cycles d'attente en
flash.

| Compilation | CPU | Timers | Pas par échantillon | Usage |
|-------------|-----|--------|---------------------|-------|
| `make` | 480 MHz | 240 MHz | 5000 | révisions X et V |
| `make CPU_MHZ=384` | 384 MHz | 192 MHz | 4000 | révisions plus anciennes (Y), consommation réduite |
| `make CLOCK=hse` | 384 MHz | 192 MHz | 4000 | horloge de la ST-LINK, voir plus bas |

Sur une révision incapable d'atteindre 480 MHz, le firmware s'arrête au démarrage, LED
rouge allumée. Le HSI de la carte d'essai est trop rapide de 0,3 % : le CPU tourne en
réalité à 481,4 MHz.

### Aucune des deux sources n'est un quartz

Le PLL utilise par défaut l'oscillateur interne (HSI). `make CLOCK=hse` sélectionne
l'horloge de 8 MHz que la ST-LINK fournit sur la Nucleo, à 384 MHz seulement : trop
rapide de 1,7 %, elle porterait les 480 MHz à 488, hors spécification. Les deux s'écartent de
milliers de ppm et varient de centaines de ppm : une boucle de correction fondée sur
les seuls paquets ne peut pas suivre.

La référence est donc le quartz 32,768 kHz (LSE). TIM16 capture ses fronts avec
l'horloge qui pilote aussi TIM6 et TIM7. Toutes les 4 ms, le tick audio convertit la durée
mesurée en période pour 0 ppm. Les fenêtres se suivent sans trou, donc les erreurs
ne s'accumulent pas : il reste la variation pendant le retard de la mesure, soit
quelques microsecondes.

Mesures des deux sources sur 29 s, sur la carte d'essai, à température ambiante, par
rapport au LSE :

| Source | Erreur moyenne | Plage | Écart d'Allan, 4 ms / 125 ms / 1 s |
|--------|----------------|-------|------------------------------------|
| HSE (ST-LINK) | +16685 ppm | 15645 à 17923 | 128 / 136 / 141 ppm |
| HSI | +2555 ppm | 2019 à 2997 | 60 / 57 / 58 ppm |

Le HSI est environ deux fois plus stable et ne dépend pas de la ST-LINK, d'où ce
choix par défaut. Une fois corrigés, les deux donnent le même résultat audio (trois
essais de 30 s chacun).

La boucle ci-dessous ne voit plus que l'écart entre deux quartz. Tout le reste
utilise l'horloge brute : les dates de `log` et les délais FreeRTOS sont faux de
0,26 % (1,6 % avec le HSE). Sans LSE, la période nominale est utilisée et la boucle
ne peut pas s'accrocher sur cette carte.

## Récupération d'horloge

L'émetteur et le LSE diffèrent d'environ 100 ppm au plus, soit 4,8 échantillons par
seconde : sans correction, le buffer se vide ou déborde en quelques secondes.

**Mesure.** Pour chaque paquet dans l'ordre, la *marge* est le temps restant entre
son arrivée et la lecture de son premier échantillon. Elle est lue dans le compteur
du DMA, complété par celui du timer pour la fraction d'échantillon. Le prototype
mesurait le remplissage à cadence fixe et voyait la dent de scie due aux paquets.

**Régulation.** Filtre passe-bas (τ = 0,25 s), puis régulateur PI dont la sortie
est en ppm, bornée à ±300 ppm :

| Mode | KP (ppm/échantillon) | KI (ppm/échantillon/s) | Quand |
|------|------|------|------|
| acquisition | 40 | 19,2 | 8 s après une (re)synchronisation |
| suivi | 10 | 1,2 | ensuite |

Les deux sont à l'amortissement critique. Les gains du prototype (KP = 5,
KI = 0,05 toutes les 10 ms, τ = 1 s) sont à la limite de stabilité : avec 100 ppm
d'écart, une simulation linéaire donne une oscillation permanente de
±9,8 échantillons.

**Sigma-delta.** La période voulue (Q16) est accumulée et sa partie entière est
donnée au timer : ±1 pas à chaque échantillon. L'erreur de temps accumulée ne
dépasse jamais un pas de timer (4,2 ns).

## Trous et resynchronisation

Toutes les 250 µs, le tick finalise les échantillons sur le point d'être joués :

- échantillon manquant : décroissance exponentielle vers le milieu d'échelle
  (× 15/16 par échantillon) ;
- premiers échantillons après un trou : fondu d'entrée de 32 échantillons (0,7 ms)
  à partir de la valeur en décroissance.

Un échantillon qui arrive après le calcul de son remplacement est encore utilisé
s'il n'a pas été joué. La partie concernée est recalculée à partir des échantillons
reçus.

La base de temps n'est déplacée (« resync ») que dans ces cas :

| Raison | Condition |
|--------|-----------|
| `ssrc` | l'émetteur a redémarré |
| `ts-jump` | timestamp hors de la fenêtre |
| `late` | tous les paquets en retard depuis plus de 10 ms |
| `level` | marge filtrée à 64 échantillons de la cible, ou à la moitié de la cible si c'est plus, ou sous 2 échantillons |
| `config` | latence ou taille de paquet modifiée |
| `media` | le flux passe à l'[heure PTP](ptp.md), ou cette heure a été réglée de nouveau |

Une resync conserve l'intégrateur du PI, contrairement au prototype : il contient
l'écart de fréquence des quartz, qui n'a pas changé.

## Mémoire

| Mémoire | Contenu |
|---------|---------|
| ITCM | code du tick audio, sans défaut de cache |
| DTCM | variables, piles, tas FreeRTOS, mémoire lwIP : aucun état d'attente |
| SRAM D2 | tout ce que touche un DMA ; déclarée **non cachée** dans la MPU |
| SRAM AXI | tampons du serveur web (86 Ko sur 512), décodeurs, piles et paquets Opus (235 Ko), origine de chaque échantillon (96 Ko) ; cachée : jamais pour un DMA |

Aucune maintenance de cache n'est nécessaire. DMA1, DMA2 et le DMA Ethernet
n'accèdent pas à la DTCM : un tampon utilisé par l'un d'eux doit être déclaré avec
`DMA_SECTION`.

L'émission est copiée en SRAM D2. Elle ne concerne qu'ARP, DHCP, IGMP, ping
et l'interface web.

## Limites

- Deux flux, L16 mono ou [Opus](opus.md), 48 kHz. Le payload type est affiché, pas vérifié.
- Paquets L16 de 240 échantillons au plus (5 ms), latence de 4800 échantillons au plus
  (100 ms).
- 3 adresses multicast exactes dans le filtre du MAC, normalement IGMP et une par canal. Les
  autres (PTP) passent par sa table de hachage : quelques groupes étrangers peuvent donc
  atteindre lwIP, qui les écarte.
- Pas de fragments IP (donc pas de `ping` de plus de 1472 octets).
- La configuration n'est pas sauvegardée : valeurs par défaut dans
  `src/app_config.h`.
- Plusieurs récepteurs sur le même flux ne sont alignés en phase qu'avec le
  [PTP](ptp.md).
