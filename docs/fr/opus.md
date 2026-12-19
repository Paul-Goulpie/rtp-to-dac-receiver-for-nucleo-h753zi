# Flux Opus

*[English version](../en/opus.md)*

Chaque canal joue soit du L16, par défaut, soit de l'Opus (RFC 7587), en trames de 2,5, 5, 10, 20, 40 ou
60 ms. L'Opus divise le débit par 5 à 20, au prix de la latence : garder le L16 pour la milliseconde.

| | Commande |
|-|----------|
| shell | `audio [1\|2] codec opus`, `audio [1\|2] codec l16` |
| page web | liste « codec » de la carte du canal |
| au démarrage | `make CODEC1=opus CODEC2=opus flash` |
| absent du firmware | `make OPUS=0` |

**Le codec se choisit à la main**, car le payload type n'est pas vérifié : avec le mauvais, un canal joue du bruit
ou rien. Baisser le volume avant d'essayer. La durée des trames est lue dans les paquets et peut changer à tout moment.

## Émettre avec GStreamer

```bash
gst-launch-1.0 audiotestsrc is-live=true freq=440 samplesperbuffer=120 ! \
  audio/x-raw,format=S16LE,rate=48000,channels=1 ! \
  opusenc frame-size=2.5 audio-type=restricted-lowdelay bitrate=96000 ! \
  rtpopuspay pt=97 ! udpsink host=<adresse de la carte> port=5004 processing-deadline=0
```

La gigue d'un PC dépasse la marge par défaut : régler `audio latency 7000` sur la carte pour ce flux. Au minimum, 7 % des
paquets arrivaient trop tard dans notre essai ; à 7 ms, aucun.

Pour une autre durée, changer `frame-size` et mettre `samplesperbuffer` = 48 × la durée en ms.
Pour des timestamps [PTP](ptp.md) : `tools/gst_ptp.py 239.1.2.3 --iface <interface du PC> --clock realtime --opus 2.5`.

## Latence

    latence = trame + marge d'arrivée + réserve de décodage + registre du DAC (1 échantillon)

Avec la marge par défaut de 250 µs, la carte monte d'elle-même la latence au minimum ci-dessous. L'encodeur
ajoute sa propre anticipation : 2,5 ms en `restricted-lowdelay`, 6,5 ms sinon.

| Trame | Réserve de décodage | Latence minimale | CPU, deux flux mono |
|-------|---------------------|------------------|---------------------|
| 2,5 ms | 1,9 ms | 4,7 ms | 16,5 % |
| 5 ms | 2,2 ms | 7,4 ms | 10,9 % |
| 10 ms | 2,6 ms | 12,9 ms | 8,4 % |
| 20 ms | 3,5 ms | 23,8 ms | 7,3 % |
| 40 ms | 5,3 ms | 45,6 ms | 7,1 % |
| 60 ms | 7,1 ms | 67,4 ms | 7,1 % |

La réserve couvre le pire cas : les deux canaux qui décodent ou masquent une perte en même temps. Elle est donnée à
480 MHz, et elle est plus longue à 384 MHz. Sur l'heure PTP, la latence n'est **pas** augmentée : la régler soi-même,
au-dessus de ce minimum plus le délai de l'émetteur. Deux trames et 5 ms de plus ont convenu avec `gst_ptp.py`.

## Paquets perdus

Un paquet peut arriver jusqu'au dernier moment où son remplacement est encore calculable. Le décodeur le masque
ensuite, pendant 100 ms au plus, puis c'est le silence. Ces échantillons comptent comme `concealed`.

Si l'émetteur ajoute de la redondance (`inband-fec=true packet-loss-percentage=10`, modes voix, trames de 10 ms ou
plus), le paquet perdu est reconstruit à partir du suivant. Celui-ci doit être déjà là : la latence doit dépasser deux
trames. Sinon, le paquet est masqué comme d'habitude.

| Compteur (`stats`, page web) | Signification |
|------------------------------|---------------|
| `decoded` | paquets décodés |
| `hidden`, `fec` | paquets remplacés ; parmi eux, reconstruits à partir du suivant |
| `too late` | arrivés après leur remplacement, ou en double |
| `errors` | refusés par le décodeur |
| `overflow` | plus de place pour un paquet |

## Fonctionnement

L'arrivée d'un paquet alimente la [récupération d'horloge](architecture.md#récupération-dhorloge) exactement comme en L16,
dans `eth_rx`. La charge utile est ensuite copiée ; une tâche par canal la décode et écrit les échantillons dans le ring,
à la position donnée par le timestamp.

Quand un paquet manque, la tâche dort jusqu'au dernier moment, réveillée par une comparaison de TIM5, précise à
1 µs. Les tâches sont moins prioritaires que la réception, et le canal aux trames les plus courtes passe en premier : son
échéance est plus proche.

Le décodeur est libopus 1.6.1, en calcul entier. Son état, les paquets en attente et ses piles (24 Ko par tâche)
occupent 235 Ko de SRAM AXI.

## Mesures sur la carte

`tests/board/opus_test.py <adresse>`, deux canaux, 2 ms de marge, 10 s par cas :

- les six durées sans perte : rien de perdu ni de masqué, latence à 0,15 ms près de la formule ;
- les six durées avec 3 % de pertes : chaque paquet manquant est remplacé, aucune resync ;
- durées mélangées (60 et 2,5 ms), flux stéréo jusqu'à 256 kbit/s (21 % de CPU en 2,5 ms) ;
- voix avec 10 % de pertes et redondance : 33 paquets reconstruits sur 41 ;
- paquets abîmés : 3287 refusés par le décodeur, la carte continue.

Avec des timestamps PTP, trames de 2,5 ms à 10 ms et de 20 ms à 60 ms : 2 minutes, rien de masqué, erreur maximale
de 6 µs, 12,8 % de CPU.

**Non vérifiés :** la qualité sonore à l'oreille, et d'autres émetteurs que GStreamer et libopus.

## Limites

- Un paquet doit tenir dans une trame Ethernet, soit 1460 octets d'Opus : 190 kbit/s au plus en trames de 60 ms.
- Les sorties sont mono : les deux canaux d'un flux stéréo sont mélangés.
- Les pauses de l'émetteur (DTX) de plus de 100 ms sont prises pour la fin du flux, qui redémarre ensuite.
