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

1. Le MAC filtre les adresses et vérifie les checksums ; son DMA range la trame.
2. L'interruption réveille `eth_rx`, la tâche la plus prioritaire.
3. La tâche prend le verrou de lwIP et exécute la pile elle-même
   (`LWIP_TCPIP_CORE_LOCKING_INPUT`) : ni boîte aux lettres, ni second changement
   de contexte. Le callback RTP lit la charge utile directement dans le tampon DMA.
4. Les échantillons sont écrits dans le ring à la position donnée par le
   timestamp RTP. Pertes, doublons et désordre ne demandent aucun traitement
   particulier.
5. Le DMA du DAC lit le ring en continu. Le CPU ne copie jamais vers le DAC.

## DMA et interruptions

| Flux | Requête | Transfert | Interruption |
|------|---------|-----------|--------------|
| DMA1 S0 | DAC1 ch1 | ring (1024 × 16 bits) → `DHR12L1` | erreurs seulement |
| DMA1 S1 | TIM6 update | périodes (24 × 16 bits) → `TIM6->ARR` | moitié/fin : **tick de 250 µs** |
| DMA2 S0 | USART3 RX | circulaire, 256 octets | moitié/fin + ligne UART au repos |
| DMA2 S1 | USART3 TX | ring de 2 Ko | fin de transfert |
| DMA ETH | - | 16 descripteurs RX et 8 TX | trame reçue |

Le flux S1 remplit deux rôles. Il donne au timer une nouvelle période à chaque
échantillon, et ses interruptions de moitié/fin servent de tick de contrôle,
synchrone avec l'horloge audio : le tick du prototype STM32F4 (TIM7) n'est plus
nécessaire.

Le ring contient des échantillons 16 bits en binaire décalé. Le registre du DAC
aligné à gauche garde les 12 bits de poids fort : aucune conversion à faire.

| Priorité | Interruption |
|----------|--------------|
| 1 | tick audio, au-dessus de la limite FreeRTOS : le noyau ne le retarde jamais |
| 5 | `configMAX_SYSCALL_INTERRUPT_PRIORITY` |
| 6 | Ethernet |
| 7 | TIM16, capture du quartz 32 kHz |
| 8 | UART et son DMA |

| Tâche | Priorité | Rôle |
|-------|----------|------|
| `eth_rx` | 6 | réception, lwIP, jitter buffer |
| `tcpip` | 5 | temporisations lwIP (DHCP, ARP, IGMP) |
| `netmgr` | 2 | lecture du PHY toutes les 100 ms, LED |
| `shell` | 1 | shell de debug |

La seule donnée partagée entre les tâches et le tick audio est le jitter buffer.
Les tâches masquent le tick avec `BASEPRI` pendant quelques microsecondes quand
elles l'utilisent.

## Horloges

HSI 64 MHz / 8 → PLL1 → CPU 384 MHz, AHB 192 MHz, APB 96 MHz, timers 192 MHz.

192 MHz / 48 kHz = **4000 exactement**, donc un pas de timer vaut 250 ppm. 384 MHz
ne demande que le niveau de tension 1 et fonctionne donc sur toutes les révisions
du composant (480 MHz exige la révision V).

### Aucune des deux sources n'est un quartz

Le PLL utilise par défaut l'oscillateur interne (HSI). `make CLOCK=hse` sélectionne
l'horloge de 8 MHz que la ST-LINK fournit sur la Nucleo. Les deux s'écartent de
milliers de ppm et varient de centaines de ppm : une boucle de correction fondée sur
les seuls paquets ne peut pas suivre.

La référence est donc le quartz 32,768 kHz (LSE). TIM16 capture ses fronts avec
l'horloge qui pilote aussi TIM6. Toutes les 4 ms, le tick audio convertit la durée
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
dépasse jamais un pas de timer (5,2 ns).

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
| `level` | marge filtrée à 64 échantillons de la cible, ou sous 2 échantillons |
| `config` | latence ou taille de paquet modifiée |

Une resync conserve l'intégrateur du PI, contrairement au prototype : il contient
l'écart de fréquence des quartz, qui n'a pas changé.

## Mémoire

| Mémoire | Contenu |
|---------|---------|
| ITCM | code du tick audio, sans défaut de cache |
| DTCM | variables, piles, tas FreeRTOS, mémoire lwIP : aucun état d'attente |
| SRAM D2 | tout ce que touche un DMA ; déclarée **non cachée** dans la MPU |
| SRAM AXI | inutilisée (512 Ko) |

Aucune maintenance de cache n'est nécessaire. DMA1, DMA2 et le DMA Ethernet
n'accèdent pas à la DTCM : un tampon utilisé par l'un d'eux doit être déclaré avec
`DMA_SECTION`.

L'émission est copiée en SRAM D2. Elle ne concerne qu'ARP, DHCP, IGMP et ping.

## Limites

- L16 mono 48 kHz uniquement. Le payload type est affiché, pas vérifié.
- Paquets de 240 échantillons au plus (5 ms), latence de 400 échantillons au plus
  (8,3 ms).
- 3 adresses multicast dans le filtre du MAC, dont une utilisée par IGMP.
- Pas de fragments IP (donc pas de `ping` de plus de 1472 octets).
- La configuration n'est pas sauvegardée : valeurs par défaut dans
  `src/app_config.h`.
- Plusieurs récepteurs sur le même flux ne sont pas alignés en phase : cela demande
  PTP.
