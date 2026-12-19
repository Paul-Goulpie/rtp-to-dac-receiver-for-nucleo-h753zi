# Debug shell

*[Version française](../fr/shell.md)*

USART3 through the ST-LINK USB port, 115200 8N1: `make monitor`. Tab completes,
arrows browse the history, `help <command>` gives details.

| Command | Effect |
|---------|--------|
| `status` | network, stream, latency and clock |
| `stats` / `stats reset` | counters of each stage, from Ethernet to the DAC |
| `watch [ms]` / `watch off` | one line per period, Ctrl-C stops |
| `scope [1\|2]` / `scope [1\|2] once` | oscilloscope view, live / one picture |
| `log` / `log on` / `log off` | last 64 events / live display |
| `prof` | execution time of each stage |
| `tasks` | CPU load since the previous call, free stacks |
| `rtp [1\|2] unicast [port]` | listen on the board address |
| `rtp [1\|2] multicast <group> [port]` | join a group (IGMPv2) |
| `rtp [1\|2] off` | stop listening |
| `net dhcp` | automatic address |
| `net static <ip> [mask] [gateway]` | fixed address |
| `audio [1\|2] codec l16\|opus` | what the sender uses, see [Opus](opus.md) |
| `audio [1\|2] latency <us> [min margin us]` | 250 to 100000 µs, margin up to 50000 |
| `audio [1\|2] volume <0-100>` | 87 % by default, see below |
| `audio [1\|2] tone <Hz>` / `... tone off` | test signal, without network |
| `ptp` / `ptp on` / `ptp off` | [PTP slave](ptp.md): state / start / stop |
| `ptp domain <0-127>` | PTP domain, 0 by default |
| `ptp [1\|2] offset <timestamp>` | `mediaclk:direct=` value of the stream |
| `reboot` | restart |

**Channels.** `[1|2]` is the optional channel number, 1 for PA4 and 2 for PA5. Without
it, settings apply to channel 1, while `rtp` and `audio` alone show both. Example:
`rtp 2 multicast 239.1.2.4 5004`.

Default ports: 5004 for channel 1, 5006 for channel 2. Settings are lost at reset.

Above 87 %, the buffered DAC output gets within 0.2 V of its supplies and
distorts on full-scale signals.

## Following a sample: `stats`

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

The lines 2 to 5 are repeated for each channel. The first line that stops counting shows where the stream is blocked.

| Symptom | Likely cause |
|---------|--------------|
| `ethernet rx` does not move | cable, switch, group not forwarded (IGMP snooping) |
| `rx` increases, `datagrams` does not | wrong port or address |
| `not rtp` or `bad size` increases | other protocol, L16 packets over 5 ms, or wrong codec |
| `lost` increases | losses in the network |
| `late` increases, or the lowest margin is close to 0 | jitter above the margin: raise the latency |
| `starved` increases | `eth_rx` does not run often enough |

`margin` is in samples (1 sample = 20.8 µs). The gauge shows the next 96 samples
to be played, 4 per character.

## Live view: `watch`

One line per period for each channel that is not off: channel, packets per second, latency, margin with its extrema over the
period, jitter (RFC 3550), clock correction (`*` once in tracking mode), then the
increments of the error counters and the buffer gauge.

To choose the latency: run `watch` for a few minutes, look at the lowest margin,
and reduce `audio latency` by the part that is never used.

## Oscilloscope: `scope`

Draws the samples as sent to the DAC: after volume and concealment, test tone
included. Capture from the board, 440 Hz stream with 3 % of the packets dropped:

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

The picture starts on a rising edge, so a periodic signal stands still. `~` marks
the concealed samples. The vertical scale and the time base are automatic.

| Key | Effect |
|-----|--------|
| `1` / `2` | channel |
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
