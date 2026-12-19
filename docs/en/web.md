# Web interface

*[Version française](../fr/web.md)*

Open `http://<board address>/`. The address is the one shown by `status` in the shell.
The page is in French or English depending on the browser; `?lang=en` or `?lang=fr`
forces it. `make WEB=0` builds the firmware without it, and without TCP.

| Part | Content |
|------|---------|
| one card for each channel | state, sender, latency, margin, losses; stream, codec, latency, volume and test tone settings |
| signal | oscilloscope view of what is sent to the DAC, concealed samples in red |
| PTP | [synchronization](ptp.md) state, master, offset; on/off and domain |
| board | execution times, Ethernet counters, counter reset |

Settings take effect at once and are lost at reset, as in the shell. The board address
and `reboot` are only available in the shell.

> **There is no password.** Anyone who can reach the board can change its settings.
> Use it on a trusted network, or build with `WEB=0`. Pages of other sites cannot send
> settings through your browser: the board requires a header they cannot add.

## API

| Request | Effect |
|---------|--------|
| `GET /api/state` | everything the page displays, in JSON |
| `GET /api/scope?ch=1&n=4096` | next `n` samples (4096 at most): 16-bit little endian, then one byte for each, 1 if concealed |
| `POST /api/rtp` | `ch`, `mode` (`off`, `unicast`, `multicast`), `group`, `port` |
| `POST /api/audio` | `ch`, and any of `codec` (`l16`, `opus`), `volume` (%), `latency` (µs), `margin` (µs), `tone` (Hz, 0: off) |
| `POST /api/ptp` | any of `on` (0, 1), `domain`, and `ts_offset` with `ch` |
| `POST /api/stats/reset` | clear the counters |

`POST` parameters are form encoded and need an `X-RTP-DAC` header. A refused setting
returns status 400 and `{"error":"..."}`.

```bash
curl -H 'X-RTP-DAC: 1' -d 'ch=2&mode=multicast&group=239.1.2.4&port=5004' http://<board>/api/rtp
```

## Effect on the audio

RTP packets and TCP share lwIP and its lock, so the time spent with this lock held is
what matters. It is kept short:

- lwIP callbacks only copy the received bytes and queue data that is ready;
- requests are parsed, and JSON written, by the `web` task (priority 1), without the lock;
- responses are sent without intermediate copy, at most two segments at a time;
- 6 connections. A further one replaces the one unused for the longest time;
- TCP never keeps a receive DMA buffer, and has its own segment pool.

The `httpd` of lwIP was not used because it prepares its responses with the lock held.

Measured with `tests/board/web_test.py`, CPU at 480 MHz, two streams, 30 s for each line. The test also
timestamps the packets as they leave the PC, to tell its own delays from the board ones:

| Packets | Requests | CPU | Worst delay added after the PC | Longest lwIP input |
|---------|----------|-----|-------------------------------|--------------------|
| 250 µs | none | 8.5 % | 4 to 23 µs | 13 µs |
| 250 µs | one page open | 8.8 % | 5 µs, once 211 µs | 46 µs |
| 250 µs | 240 per second, 780 kB/s | 15.5 % | 90 µs | 54 µs |
| 1 ms | none | 2.6 % | 2 to 16 µs | 12 µs |
| 1 ms | one page open | 2.9 % | 22 µs | 42 µs |
| 1 ms | 240 per second, 770 kB/s | 9.5 % | 39 µs | 52 µs |

The latency does not change, no packet was lost and the audio tick stays below 3 µs.
No sample was concealed with 250 µs packets. With 1 ms packets, 4 to 57 samples were, in
every run, with and without requests: each time, the PC had sent packets later than the
250 µs of margin. In other runs it was up to 2.9 ms late.

Beyond 6 simultaneous connections that are all busy, new ones are refused; a page open
in a browser counts for one or two.
