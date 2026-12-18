# Debug shell

*[Version française](../fr/shell.md)*

USART3 through the ST-LINK USB port, 115200 8N1: `make monitor`. Tab completes,
arrows browse the history, `help <command>` gives details.

| Command | Effect |
|---------|--------|
| `status` | network, stream, latency and clock |
| `stats` / `stats reset` | counters of each stage, from Ethernet to the DAC |
| `watch [ms]` / `watch off` | one line per period, Ctrl-C stops |
| `scope` / `scope once` | oscilloscope view, live / one picture |
| `log` / `log on` / `log off` | last 64 events / live display |
| `prof` | execution time of each stage |
| `tasks` | CPU load since the previous call, free stacks |
| `rtp unicast [port]` | listen on the board address |
| `rtp multicast <group> [port]` | join a group (IGMPv2) |
| `rtp off` | stop listening |
| `net dhcp` | automatic address |
| `net static <ip> [mask] [gateway]` | fixed address |
| `audio latency <us> [min margin us]` | 250 to 8000 µs |
| `audio volume <0-100>` | 87 % by default, see below |
| `audio tone <Hz>` / `audio tone off` | test signal, without network |
| `reboot` | restart |

Default port: 5004. Settings are lost at reset.

Above 87 %, the buffered DAC output gets within 0.2 V of its supplies and
distorts on full-scale signals.

## Following a sample: `stats`

```
1 ethernet  rx 3335, errors 0, starved 0, irq 3335 | tx 3, dropped 0
2 udp       datagrams 3335, other destination 0, not rtp 0
3 rtp       packets 3335, bad size 0, lost 0, reordered 0, late 0
4 buffer    samples 40020, margin 37.3 [34.2..39.4], resyncs 0 (last: start)
            |##########+.............| # audio  ~ concealed  . empty
5 dac       concealed 0 samples in 0 gaps, tick overruns 0, clock 107.03 ppm
```

The first line that stops counting shows where the stream is blocked.

| Symptom | Likely cause |
|---------|--------------|
| `ethernet rx` does not move | cable, switch, group not forwarded (IGMP snooping) |
| `rx` increases, `datagrams` does not | wrong port or address |
| `not rtp` or `bad size` increases | other protocol, or packets over 5 ms |
| `lost` increases | losses in the network |
| `late` increases, or the lowest margin is close to 0 | jitter above the margin: raise the latency |
| `starved` increases | `eth_rx` does not run often enough |

`margin` is in samples (1 sample = 20.8 µs). The gauge shows the next 96 samples
to be played, 4 per character.

## Live view: `watch`

One line per period: packets per second, latency, margin with its extrema over the
period, jitter (RFC 3550), clock correction (`*` once in tracking mode), then the
increments of the error counters and the buffer gauge.

To choose the latency: run `watch` for a few minutes, look at the lowest margin,
and reduce `audio latency` by the part that is never used.

## Oscilloscope: `scope`

Draws the samples as sent to the DAC: after volume and concealment, test tone
included. Capture from the board, 440 Hz stream with 3 % of the packets dropped:

```
440.0 Hz, peak 69.6 %, rms 47.5 % of full scale, after volume (87 %)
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
1.00 ms/div (auto) | +/- zoom, a auto, space hold, q quit
```

The picture starts on a rising edge, so a periodic signal stands still. `~` marks
the concealed samples. The vertical scale and the time base are automatic.

| Key | Effect |
|-----|--------|
| `+` / `-` | zoom, from 0.05 to 5 ms per division |
| `a` | automatic time base |
| space | freeze / resume |
| `q` or Ctrl-C | quit |

- Each picture comes from an 85 ms capture, about 5 pictures per second.
- A frequency is only given for a periodic signal. Gaps may hide it.
- The window needs 80 columns, 21 lines and a UTF-8 terminal. Otherwise use
  `scope ascii`, drawn with `*`.
- Live events are displayed on exit.

## LEDs

| LED | Meaning |
|-----|---------|
| green LD1 | stream playing |
| yellow LD2 | Ethernet link up |
| red LD3 | samples concealed in the last 100 ms. Steady, without activity: fatal error, described on the UART |
