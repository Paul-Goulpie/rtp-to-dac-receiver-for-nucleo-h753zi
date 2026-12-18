# Interface web

*[English version](../en/web.md)*

Ouvrir `http://<adresse de la carte>/`. L'adresse est celle affichée par `status` dans le
shell. La page est en français ou en anglais selon le navigateur ; `?lang=fr` ou
`?lang=en` impose la langue. `make WEB=0` compile le firmware sans elle, et sans TCP.

| Partie | Contenu |
|--------|---------|
| une carte par canal | état, émetteur, latence, marge, pertes ; réglages du flux, de la latence, du volume et de la tonalité de test |
| signal | oscilloscope du signal envoyé au DAC, échantillons masqués en rouge |
| carte | temps d'exécution, compteurs Ethernet, remise à zéro |

Les réglages s'appliquent aussitôt et sont perdus au reset, comme dans le shell.
L'adresse de la carte et `reboot` ne sont accessibles que dans le shell.

> **Il n'y a pas de mot de passe.** Quiconque peut joindre la carte peut changer ses
> réglages. À utiliser sur un réseau de confiance, sinon compiler avec `WEB=0`. Les pages
> d'autres sites ne peuvent pas envoyer de réglages par votre navigateur : la carte exige
> un en-tête qu'elles ne peuvent pas ajouter.

## API

| Requête | Effet |
|---------|-------|
| `GET /api/state` | tout ce que la page affiche, en JSON |
| `GET /api/scope?ch=1&n=4096` | les `n` prochains échantillons (4096 au plus) : 16 bits little endian, puis un octet pour chacun, 1 s'il est masqué |
| `POST /api/rtp` | `ch`, `mode` (`off`, `unicast`, `multicast`), `group`, `port` |
| `POST /api/audio` | `ch`, et au choix `volume` (%), `latency` (µs), `margin` (µs), `tone` (Hz, 0 : arrêt) |
| `POST /api/stats/reset` | remet les compteurs à zéro |

Les paramètres des `POST` sont encodés comme un formulaire et demandent un en-tête
`X-RTP-DAC`. Un réglage refusé renvoie le statut 400 et `{"error":"..."}`.

```bash
curl -H 'X-RTP-DAC: 1' -d 'ch=2&mode=multicast&group=239.1.2.4&port=5004' http://<carte>/api/rtp
```

## Effet sur l'audio

Les paquets RTP et TCP partagent lwIP et son verrou : c'est donc le temps passé à tenir ce
verrou qui compte. Il est gardé court :

- les callbacks lwIP ne font que copier les octets reçus et mettre en file des données
  déjà prêtes ;
- l'analyse des requêtes et l'écriture du JSON sont faites par la tâche `web`
  (priorité 1), sans le verrou ;
- les réponses partent sans copie intermédiaire, deux segments au plus à la fois ;
- 6 connexions. Une de plus remplace celle qui est inutilisée depuis le plus longtemps ;
- TCP ne garde jamais un tampon DMA de réception et a sa propre réserve de segments.

Le `httpd` de lwIP n'a pas été retenu, car il prépare ses réponses en tenant le verrou.

Mesures avec `tests/board/web_test.py`, deux flux, 30 s par ligne. Le test date aussi les
paquets à leur départ du PC, pour séparer ses propres retards de ceux de la carte :

| Paquets | Requêtes | CPU | Pire retard ajouté après le PC | Entrée lwIP la plus longue |
|---------|----------|-----|--------------------------------|----------------------------|
| 250 µs | aucune | 10 % | 1 à 25 µs, une fois 120 µs | 19 µs |
| 250 µs | une page ouverte | 10,5 % | 6 µs | 56 µs |
| 250 µs | 240 par seconde, 770 ko/s | 19 % | 22 µs | 63 µs |
| 1 ms | aucune | 3 % | 4 à 49 µs | 15 µs |
| 1 ms | une page ouverte | 3,5 % | 11 µs | 54 µs |
| 1 ms | 240 par seconde, 770 ko/s | 12 % | 12 µs | 59 µs |

La latence ne change pas, aucun paquet n'a été perdu et le tick audio reste sous 3 µs.
Les essais où le PC a émis avec plus de 900 µs de retard sont exclus de la colonne des
retards, car la carte ne mesure pas les paquets arrivés trop tard.

Des échantillons masqués sont apparus dans plusieurs essais, avec et sans requêtes : à
chaque fois, le PC avait émis des paquets plus tard que la marge ne le permet (jusqu'à
2,9 ms).
