# Shell de debug

*[English version](../en/shell.md)*

USART3 par le port USB de la ST-LINK, 115200 8N1 : `make monitor`. Tab complète,
les flèches parcourent l'historique, `help <commande>` donne le détail.

| Commande | Effet |
|----------|-------|
| `status` | réseau, flux, latence et horloge |
| `stats` / `stats reset` | compteurs de chaque étape, d'Ethernet au DAC |
| `watch [ms]` / `watch off` | une ligne par période, Ctrl-C arrête |
| `scope [1\|2]` / `scope [1\|2] once` | vue oscilloscope, en direct / une seule image |
| `log` / `log on` / `log off` | 64 derniers événements / affichage en direct |
| `prof` | temps d'exécution de chaque étape |
| `tasks` | charge CPU depuis l'appel précédent, piles libres |
| `rtp [1\|2] unicast [port]` | écoute sur l'adresse de la carte |
| `rtp [1\|2] multicast <groupe> [port]` | rejoint un groupe (IGMPv2) |
| `rtp [1\|2] off` | arrête l'écoute |
| `net dhcp` | adresse automatique |
| `net static <ip> [masque] [passerelle]` | adresse fixe |
| `audio [1\|2] codec l16\|opus` | ce qu'utilise l'émetteur, voir [Opus](opus.md) |
| `audio [1\|2] latency <us> [marge min us]` | de 250 à 100000 µs, marge de 50000 au plus |
| `audio [1\|2] volume <0-100>` | 87 % par défaut, voir plus bas |
| `audio [1\|2] tone <Hz>` / `... tone off` | signal de test, sans réseau |
| `ptp` / `ptp on` / `ptp off` | [esclave PTP](ptp.md) : état / marche / arrêt |
| `ptp domain <0-127>` | domaine PTP, 0 par défaut |
| `ptp [1\|2] offset <timestamp>` | valeur `mediaclk:direct=` du flux |
| `reboot` | redémarre |

**Canaux.** `[1|2]` est le numéro de canal, facultatif : 1 pour PA4, 2 pour PA5. Sans
lui, les réglages visent le canal 1, tandis que `rtp` et `audio` seuls affichent les
deux. Exemple : `rtp 2 multicast 239.1.2.4 5004`.

Ports par défaut : 5004 pour le canal 1, 5006 pour le canal 2. Les réglages sont perdus
au redémarrage.

Au-delà de 87 %, la sortie bufferisée du DAC s'approche à moins de 0,2 V de ses
alimentations et distord les signaux à pleine échelle.

## Suivre un échantillon : `stats`

```
1 ethernet  rx 324124, errors 0, starved 0, irq 324124 | tx 0, dropped 0
--- channel 1, PA4
2 udp       datagrams 162062, other destination 0, not rtp 0
3 rtp       packets 162062, bad size 0, lost 0, reordered 0, late 0
4 buffer    samples 1944744, margin 35.0 [17.0..37.7], resyncs 0 (last: start)
            |##########..............| # audio  ~ concealed  . empty
5 dac       concealed 0 samples in 0 gaps, tick overruns 0, clock -26.19 ppm
--- channel 2, PA5
...
```

Les lignes 2 à 5 sont répétées pour chaque canal. La première ligne qui n'avance plus indique où le flux est bloqué.

| Symptôme | Cause probable |
|----------|----------------|
| `ethernet rx` ne bouge pas | câble, switch, groupe non transmis (IGMP snooping) |
| `rx` augmente, pas `datagrams` | mauvais port ou mauvaise adresse |
| `not rtp` ou `bad size` augmente | autre protocole, paquets L16 de plus de 5 ms, ou mauvais codec |
| `lost` augmente | pertes dans le réseau |
| `late` augmente, ou marge minimale proche de 0 | gigue supérieure à la marge : augmenter la latence |
| `starved` augmente | `eth_rx` ne s'exécute pas assez souvent |

`margin` est en échantillons (1 échantillon = 20,8 µs). La jauge montre les
96 prochains échantillons à jouer, 4 par caractère.

## Vue en direct : `watch`

Une ligne par période pour chaque canal qui n'est pas arrêté : canal, paquets par seconde, latence, marge avec ses extrêmes sur
la période, gigue (RFC 3550), correction d'horloge (`*` une fois en mode suivi),
puis les incréments des compteurs d'erreur et la jauge du buffer.

Pour choisir la latence : laisser tourner `watch` quelques minutes, regarder la
marge minimale, et réduire `audio latency` de la part qui ne sert jamais.

## Oscilloscope : `scope`

Dessine les échantillons tels qu'envoyés au DAC : après volume et masquage, tonalité
de test comprise. Capture sur la carte, flux de 440 Hz avec 3 % de paquets supprimés :

```
channel 1: 440.0 Hz, peak 69.6 %, rms 47.5 % of full scale, after volume (87 %)
+100 % .         .         .         .         .         .         .

       .   ⣀⡤⣄   .         .      ⣠⡤⣄.         .         ⣠⢤⣀       .
          ⣴⠋ ⢸⡆                 ⢀⡼⠃ ⠈⢳⡀                ⢀⡞⠁ ⠙⣦
       . ⣰⠃   ⢻⡀ .         .    ⣼⠁   ⠈⢷⡀       .      ⢀⡟ .  ⠘⣧     .
        ⢰⡏     ⢳⡀              ⣸⠃     ⠘⣧              ⡼⠁     ⠹⡆             ⢀
       ⢀⡾       ⠻⣆         .  ⢠⡏     . ⠘⡆      .     ⢸⠃  .    ⢹⡀   .        ⣾
       ⣸⠃        ⠘⢧           ⡾         ⢻⡀          ⢠⡏        ⠈⣧           ⢰⠇
   0 % ⠏---------+⠘⣧-------+-⢰⠃------+--⠈⣇-----+----⣼⠁---+-----⢸⡆--+-------⡟-
                   ⠘⡆       ⢠⡟           ⢹⡄        ⢰⠇           ⢻⡀        ⣼⠁
       .         .  ⢻⡀     .⣼⠁       .    ⢳    .  ⢀⡟     .      ⠈⣧ .     ⢰⠇
                    ⠈⣧     ⢰⠇             ⠘⣇      ⣼⠁             ⠹⡆     ⢀⡞
       .         .   ⠹⡆   ⢠⡏         .     ⠸⣆  . ⣰⠃      .        ⢻⡄    ⡼⠁
                      ⢻⡀ ⣠⠟                 ⠹⣆  ⣰⠋                 ⢻⣄ ⢀⡾⠁
       .         .    ⠈⠙⠚⠁ .         .       ⠈⠓⠚⠁        .         .⠙⠓⠋

-100 % .         .         .         .         .         .         .
conceal      ~~~
1.00 ms/div (auto) | 1/2 channel, +/- zoom, a auto, space hold, q quit
```

L'image commence sur un front montant, donc un signal périodique reste immobile. `~`
signale les échantillons masqués. L'échelle verticale et la base de temps sont
automatiques.

| Touche | Effet |
|--------|-------|
| `1` / `2` | canal |
| `+` / `-` | zoom, de 0,05 à 5 ms par division |
| `a` | base de temps automatique |
| espace | fige / reprend |
| `q` ou Ctrl-C | quitte |

- Chaque image vient d'une capture de 85 ms, à environ 5 images par seconde.
- La fréquence n'est donnée que pour un signal périodique. Des trous peuvent la
  masquer.
- Il faut 80 colonnes, 21 lignes et un terminal UTF-8. Sinon, `scope ascii` dessine
  avec des `*`.
- Les événements en direct s'affichent à la sortie.

## LED

| LED | Signification |
|-----|---------------|
| verte LD1 | flux en lecture |
| jaune LD2 | lien Ethernet actif |
| rouge LD3 | échantillons masqués dans les 100 dernières ms. Fixe, sans activité : erreur fatale, décrite sur l'UART |
