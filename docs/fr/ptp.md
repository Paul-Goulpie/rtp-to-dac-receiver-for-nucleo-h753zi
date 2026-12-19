# Synchronisation PTP (optionnelle)

*[English version](../en/ptp.md)*

Par défaut, la carte retrouve l'horloge de chaque émetteur à partir de ses paquets, sans
heure commune. Si l'émetteur est synchronisé par PTP, comme en AES67, la carte peut suivre
cette même heure. L'intérêt : **la latence est identique sur tous les récepteurs**, qui
restent alignés entre eux, tout comme les deux canaux.

| | Horloge retrouvée (par défaut) | PTP |
|-|--------------------------------|-----|
| Nécessite | rien | un maître PTP, et des timestamps qui suivent son heure |
| Latence comptée depuis | l'arrivée des paquets | le timestamp de chaque échantillon |
| Plusieurs récepteurs | même vitesse, décalage inconnu | alignés |

## Activer et désactiver

| | Activer | Désactiver |
|-|---------|------------|
| shell | `ptp on` | `ptp off` |
| page web | carte « Synchronisation PTP » | idem |
| au démarrage | `make PTP_START=1 flash` | par défaut |
| dans le firmware | par défaut | `make PTP=0` |

Le PTP est désactivé au démarrage. L'activer ou le désactiver n'interrompt pas le son : un
canal garde son horloge retrouvée tant que le PTP n'est pas accroché, et y revient quand
le maître disparaît. Quand le PTP prend la main, un canal glisse vers sa nouvelle position
si elle est à moins de 8 échantillons (0,17 ms) ; sinon il y saute une fois, avec un bref
trou.

Autres commandes : `ptp` (état et mesures), `ptp domain <0-127>` et
`ptp [1|2] offset <timestamp>`.

## Ce qui est pris en charge

- IEEE 1588-2008 (PTPv2) sur UDP/IPv4 en multicast, mesure de délai de bout en bout,
  maîtres « one-step » et « two-step », tous les domaines. Cela couvre le profil par
  défaut et l'AES67.
- La carte est toujours esclave. Elle choisit le meilleur maître annoncé.
- Non pris en charge : la mesure de délai « peer-to-peer », PTPv1 (Dante sans son mode
  AES67), le PTP directement sur Ethernet (AVB).

## Conditions pour qu'un canal l'utilise

1. **Des timestamps qui suivent l'heure PTP.** Ils doivent être le nombre d'échantillons
   depuis l'origine du temps PTP, modulo 2^32, comme l'exige l'AES67. Si la description
   SDP du flux contient `a=mediaclk:direct=<n>` avec `n` différent de 0, saisir
   `ptp [1|2] offset <n>`.
2. **Une latence suffisante.** Elle part du timestamp : elle doit donc couvrir la durée du
   paquet, le délai de l'émetteur et du réseau, et 0,13 ms dans la carte. La carte ne
   l'augmente pas d'elle-même, car cela romprait l'alignement : avec des paquets de 1 ms,
   régler `audio latency 2000` ou plus. Mettre la même valeur sur tous les récepteurs.

Un canal qui ne les remplit pas joue sur son horloge retrouvée. La raison est donnée par
`ptp` et sur la page web : timestamps sans rapport avec l'heure PTP, ou latence trop
courte et de combien. La vérification continue pendant la lecture.

## Émettre avec GStreamer

`rtpL16pay` fait partir ses timestamps d'une valeur aléatoire : avec les commandes du
README, c'est l'horloge retrouvée qui sert. `gst-launch-1.0` ne peut pas faire mieux, car le
décalage des timestamps dépend de l'heure de départ. `tools/gst_ptp.py` le calcule et émet une
tonalité de test (il lui faut GStreamer pour Python : `python3-gi` et
`gir1.2-gstreamer-1.0` sous Debian et Ubuntu).

1. Un maître PTP, par exemple sur le PC avec `linuxptp` :
   `sudo ptp4l -i <interface du PC> -S -m`
2. Sur la carte : `rtp multicast 239.1.2.3 5004`, puis `ptp on`
3. L'émetteur :

```bash
# le maître tourne sur ce PC
tools/gst_ptp.py 239.1.2.3 --iface <interface du PC> --clock realtime
# le maître est ailleurs, domaine 0
tools/gst_ptp.py 239.1.2.3 --iface <interface du PC> --clock 0
```

`ptp` doit alors afficher `on the ptp time`. Pour des paquets de 1 ms, ajouter
`--packet 48` et régler `audio latency 2000` ou plus sur la carte.

Dans un autre pipeline, il faut les trois mêmes choses : choisir l'horloge et l'heure de
départ, en déduire `timestamp-offset`, et mettre `processing-deadline=0` sur `udpsink`. Par
défaut, celui-ci retarde un flux en direct de 20 ms, et la carte juge alors les paquets trop
en retard.

Testé sur la carte avec la première commande et le maître de `tests/board/ptp_test.py` :
paquets de 250 µs à 1 ms de latence et paquets de 1 ms à 3 ms, rien de perdu ni de masqué en
12 s. Non testés : `ptp4l`, un maître sur une autre machine, d'autres sources que la
tonalité de test.

### Cartes et PC derrière un switch

Un switch à IGMP snooping oublie un abonné après quelques minutes sans rapport. La carte répète les siens chaque
minute : aucun routeur ni « querier » IGMP n'est nécessaire.

Certains switchs à IGMP snooping ne comprennent que l'IGMPv2, utilisé par les cartes, et ignorent les rapports IGMPv3
de Linux. Le PC ne reçoit alors plus le multicast d'un groupe dès qu'une carte le rejoint : s'il est maître PTP, les
demandes de délai ne lui parviennent pas et la carte reste en `acquiring`. Les scripts de test envoient eux-mêmes le
rapport IGMPv2. Pour d'autres programmes (`ptp4l`, réception GStreamer), avant de les lancer :

```bash
sudo sysctl net.ipv4.conf.<interface du PC>.force_igmp_version=2
```

## Fonctionnement

```
 Sync, Delay_Resp ─> dates du MAC ─> ptp_core ─ vitesse, sauts ─> compteur de temps du MAC <─ étalonnage LSE
                                                                        │
 timestamp RTP + latence ──────────────> erreur de phase ─> PI ─> sigma-delta sur le timer
                         position du DMA ─────┘
```

**Heure.** Le MAC Ethernet date les messages PTP avec son propre compteur. Celui-ci tourne sur
l'horloge du CPU, qui varie de plusieurs dizaines de ppm : il est donc corrigé toutes les
4 ms par rapport au quartz 32 kHz, comme l'audio. L'asservissement PTP ne corrige que le
quartz.

**Accrochage.** Deux messages Sync séparés d'au moins 1 s donnent la vitesse, puis l'heure
est réglée, puis réglée de nouveau quand le délai du trajet est connu. L'accrochage prend
environ 5 s avec un Sync par seconde. Ensuite, un régulateur PI maintient l'écart, les mesures
aberrantes isolées sont ignorées, et le délai du trajet est la médiane des 8 dernières
mesures. Un écart de plus de 1 ms relance l'accrochage.

**Audio.** À chaque paquet, la carte compare l'échantillon en cours de lecture avec celui
que demande l'heure PTP. La différence remplace la marge d'arrivée dans la boucle
existante ; le reste (ring, DMA, masquage) ne change pas. Le délai entre le DMA et la
sortie du DAC, deux échantillons, est compté ; il a été vérifié en lisant le registre du
DAC.

**Perte du maître.** Après 3 s sans Sync (ou 4 intervalles, si c'est plus long), les canaux
reviennent à l'horloge retrouvée, de là où ils sont, sans saut.

## Résultats sur carte

`sudo tests/board/ptp_test.py <adresse> --iface <interface du PC>`, voir
[Tests](tests.md). CPU à 480 MHz, deux flux, le PC étant à la fois maître et émetteur :

| | Paquets de 250 µs, latence 1 ms | Paquets de 1 ms, latence 5 ms |
|-|---------------------------------|-------------------------------|
| Écart avec le maître, moyen / pire | 4 / 11 µs | 5 / 11 µs |
| Erreur audio par rapport à l'heure PTP, pire | 1,8 µs | 1,4 µs |
| Entre les deux canaux, pire | 0,1 µs | 0,1 µs |
| Perdus, en retard ou masqués | 0 | 0 |
| Charge CPU, PTP désactivé / activé | 8,5 / 8,7 % | 2,8 / 2,9 % |

Ces valeurs sont calculées par le firmware. L'écart avec le maître reflète surtout la gigue
du PC, dont les dates sont prises par logiciel.

**Non vérifiés :** la précision avec un maître matériel, de vrais équipements AES67, un
réseau avec switchs, et l'alignement de deux cartes (il faut une seconde carte et un
oscilloscope).
