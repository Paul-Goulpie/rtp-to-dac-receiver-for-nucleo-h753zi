# RTP to DAC receiver for NUCLEO-H753ZI

*[Version française](README.fr.md)*

Plays two independent RTP audio streams (L16 or Opus, 48 kHz, mono) on the two channels of
the internal 12-bit DAC of an STM32H753, with 1 ms of latency in L16. No PTP is needed: the
clock drift between each sender and the receiver is measured and compensated locally.

- Two channels, each with its own stream, sample clock and settings
- Unicast or **multicast** (IGMPv2), selected at run time
- L16, or **[Opus](docs/en/opus.md)** with frames of 2.5 to 60 ms, loss concealment and redundancy
- Sample clock adjusted by a **sigma-delta on the timer period, at every sample,
  by DMA**: no resampling, no interrupt per sample
- Board clock measured against the 32 kHz crystal: neither the internal
  oscillator nor the ST-LINK clock is accurate enough
- CPU at 480 MHz (`make CPU_MHZ=384` for silicon revision Y)
- Zero-copy reception, from the Ethernet DMA buffer to the audio ring
- Debug shell on the ST-LINK serial port (115200 baud)
- **Web page** with state, oscilloscope and settings
- **Optional PTP slave**, on or off at run time, to align several receivers (AES67 timestamps)
- FreeRTOS, lwIP, CMSIS registers. No CubeMX project, no HAL
- Plain Makefile, OpenOCD and GDB

> **Status.** Tested on a NUCLEO-H753ZI (silicon revision V) with a GStreamer
> sender and with the [sender board](docs/en/testing.md#two-boards), through a switch: 1.00 ms on
> both channels in L16, 4.7 ms in Opus, no packet lost, about 9 % CPU with two L16 streams. The analog signals have not been measured.
> Details and results: [Testing](docs/en/testing.md).

## Quick start

Requirements: `arm-none-eabi-gcc`, `make`, `openocd`, GDB, and `picocom` or
`minicom`. The STM32CubeH7 submodule takes about 1.3 GB.

```bash
make submodules     # fetch the dependencies (only the nested ones in use)
make                # build/rtp-dac.elf, .bin, .hex
make flash          # program and run
make monitor        # debug shell, PORT=/dev/ttyACM0 by default
make debug          # flash, then stop in main() under GDB
```

Wiring: Ethernet cable, USB cable on the ST-LINK connector, and the audio outputs
with ground:

| Channel | Pin | Connector | Default stream |
|---------|-----|-----------|----------------|
| 1 | **PA4** | CN7 pin 17, D24 | unicast, port 5004 |
| 2 | **PA5** | CN7 pin 10, D13 | unicast, port 5006 |

The signals are centred on 1.65 V: add a series capacitor (10 µF) and an amplifier
input. The DAC cannot drive headphones or a loudspeaker.

## Send a stream

The address is obtained by DHCP (169.254.x.x without a server); `status` shows
it. With GStreamer, packets of 250 µs:

```bash
gst-launch-1.0 audiotestsrc is-live=true freq=440 samplesperbuffer=12 ! \
  audio/x-raw,format=S16BE,rate=48000,channels=1 ! \
  rtpL16pay pt=96 min-ptime=250000 max-ptime=250000 ! \
  udpsink host=<board address> port=5004
```

In multicast, type `rtp multicast 239.1.2.3 5004` in the shell and send to:

```bash
  udpsink host=239.1.2.3 port=5004 auto-multicast=true ttl-mc=1 \
    multicast-iface=<PC interface>
```

`multicast-iface` is the PC network interface on the board's side (`ip -br addr`).
Without it, multicast follows the default route: on a PC that also has Wi-Fi, the
stream may leave through the Wi-Fi and never reach the board. To check:
`ip route get 239.1.2.3`.

For the second channel, put its number first: `rtp 2 multicast 239.1.2.4 5004`. Both
channels may use the same port, or even play the same stream.

To start in multicast at boot: `make GROUP=239.1.2.3 GROUP2=239.1.2.4 flash` (ports
5004 and 5006).

## Web interface

Open `http://<board address>/` to follow both channels and change their settings. There is
no password: use it on a trusted network, or build without it (`make WEB=0`).
Details: [Web interface](docs/en/web.md).

## PTP (optional)

`ptp on` in the shell, or the web page, makes the board follow a PTP master. A stream whose
timestamps follow the same time then plays at timestamp + latency, the same on all the receivers.
Other streams keep their recovered clock. `make PTP=0` builds without it.
To send such a stream with GStreamer: `tools/gst_ptp.py`.
Details: [PTP synchronization](docs/en/ptp.md).

## About the 1 ms

Latency is counted from the capture of a sample to its output on the DAC,
network transit excluded:

    latency = packet duration + arrival margin + DAC register (1 sample)

| Packets | Margin left against jitter | Latency |
|---------|----------------------------|---------|
| 125 µs  | 854 µs                     | 1 ms    |
| 250 µs  | 729 µs                     | 1 ms    |
| 500 µs  | 479 µs                     | 1 ms    |
| 1 ms    | 250 µs (enforced minimum)  | 1.27 ms |

With 1 ms packets, 1 ms is impossible: the first sample of a packet is already
1 ms old when it is sent. Use 250 µs packets. If the sender or the network
jitters more than the margin, raise the latency: `audio latency 2000`.

With Opus, the minimum is 4.7 ms: see [Opus streams](docs/en/opus.md).

## Documentation

| | English | Français |
|-|---------|----------|
| Design: data path, DMA, clock recovery, memory | [architecture](docs/en/architecture.md) | [architecture](docs/fr/architecture.md) |
| Shell commands, how to read them | [shell](docs/en/shell.md) | [shell](docs/fr/shell.md) |
| Web interface, HTTP API, effect on the audio | [web](docs/en/web.md) | [web](docs/fr/web.md) |
| Opus streams: use, latency, losses, limits | [opus](docs/en/opus.md) | [opus](docs/fr/opus.md) |
| PTP synchronization: use, conditions, results | [ptp](docs/en/ptp.md) | [ptp](docs/fr/ptp.md) |
| Tests, first power-up, debugging | [testing](docs/en/testing.md) | [tests](docs/fr/tests.md) |

## Layout

    src/audio    jitter buffer (portable C), DAC/timer/DMA driver, RTP parser, Opus decoding
    src/net      Ethernet driver, lwIP glue, RTP session
    src/shell    UART console, commands
    src/web      web server, API and page
    src/ptp      PTP slave (portable core), MAC time counter
    src/bsp      clocks, MPU, event log, profiling, fault report
    config       FreeRTOS and lwIP configuration
    tests        host simulation, Renode end-to-end test, tests on one and two boards
    tools        GStreamer sender with PTP timestamps
    third_party  git submodules

Dependencies (submodules): STM32CubeH7 v1.13.1 (device headers and startup
only), FreeRTOS-Kernel V11.3.3, lwIP 2.2.1, Opus 1.6.1, embedded-cli v0.1.4.
