# PTP synchronization (optional)

*[Version française](../fr/ptp.md)*

By default the board recovers the clock of each sender from its packets, and needs no
common time. If the sender is synchronized by PTP, as with AES67, the board can follow the
same time instead. The gain: **the latency is the same on every receiver**, and they stay
aligned with each other, as do the two channels.

| | Recovered clock (default) | PTP |
|-|---------------------------|-----|
| Needs | nothing | a PTP master, and timestamps that follow its time |
| Latency counted from | the arrival of the packets | the timestamp of each sample |
| Several receivers | same speed, unknown offset | aligned |

## Turning it on and off

| | On | Off |
|-|----|-----|
| shell | `ptp on` | `ptp off` |
| web page | "PTP synchronization" card | same |
| at power-up | `make PTP_START=1 flash` | default |
| in the firmware | default | `make PTP=0` |

It is off at power-up. Turning it on or off does not interrupt the sound: a channel keeps its
recovered clock until PTP is locked, and goes back to it when the master disappears.
When PTP takes over, a channel slides to its new position if it is within 8 samples
(0.17 ms); otherwise it jumps there once, with a short gap.

Other commands: `ptp` (state and measurements), `ptp domain <0-127>`, and
`ptp [1|2] offset <timestamp>`.

## What is supported

- IEEE 1588-2008 (PTPv2) over UDP/IPv4 multicast, end-to-end delay mechanism, one-step and
  two-step masters, any domain. This covers the default profile and AES67.
- The board is always a slave. It chooses the best master announced.
- Not supported: peer-to-peer delay, PTPv1 (Dante without its AES67 mode), PTP
  directly over Ethernet (AVB).

## Conditions for a channel to use it

1. **Timestamps that follow the PTP time.** They must be the number of samples since the PTP
   epoch, modulo 2^32, as AES67 requires. If the SDP description of the stream contains
   `a=mediaclk:direct=<n>` with `n` different from 0, enter `ptp [1|2] offset <n>`.
2. **Enough latency.** It starts at the timestamp, so it must cover the packet duration,
   the delay of the sender and the network, and 0.13 ms in the board. The board does not
   raise it by itself, since that would break the alignment: with 1 ms packets, set
   `audio latency 2000` or more. Use the same value on all the receivers.

A channel that does not meet them plays on its recovered clock. The reason is shown by
`ptp` and on the web page: timestamps unrelated to the PTP time, or latency too short and by how
much. The check goes on while the stream plays.

## Sending with GStreamer

`rtpL16pay` starts its timestamps at a random value: with the commands of the README, the
recovered clock is used. `gst-launch-1.0` cannot do better, because the timestamp offset depends
on the start time. `tools/gst_ptp.py` computes it and sends a test tone (it needs
the GStreamer Python bindings, `python3-gi` and `gir1.2-gstreamer-1.0` on Debian and Ubuntu).

1. A PTP master, for example on the PC with `linuxptp`: `sudo ptp4l -i <PC interface> -S -m`
2. On the board: `rtp multicast 239.1.2.3 5004`, then `ptp on`
3. The sender:

```bash
# the master runs on this PC
tools/gst_ptp.py 239.1.2.3 --iface <PC interface> --clock realtime
# the master is elsewhere, domain 0
tools/gst_ptp.py 239.1.2.3 --iface <PC interface> --clock 0
```

`ptp` must then show `on the ptp time`. For packets of 1 ms, add `--packet 48` and set
`audio latency 2000` or more on the board.

In your own pipeline, do the same three things: choose the clock and the base time, derive
`timestamp-offset` from it, and set `processing-deadline=0` on `udpsink`. By default this sink
delays a live stream by 20 ms, and the board then finds the packets too late.

Tested on the board with the first command, and the master of `tests/board/ptp_test.py`: 250 µs packets
at 1 ms of latency and 1 ms packets at 3 ms, nothing lost or concealed in 12 s. Not tested: `ptp4l`,
a master on another machine, other sources than the test tone.

### Boards and PC behind a switch

A switch with IGMP snooping forgets a member after a few minutes without report. The board repeats its own every
minute, so no IGMP querier is needed.

Some switches with IGMP snooping only understand IGMPv2, used by the boards, and ignore the IGMPv3 reports of Linux.
The PC then no longer receives the multicast of a group as soon as a board joins it: as a PTP master, it misses
the delay requests and the board stays in `acquiring`. The test scripts send the IGMPv2 report themselves.
For other programs (`ptp4l`, GStreamer reception), before starting them:

```bash
sudo sysctl net.ipv4.conf.<PC interface>.force_igmp_version=2
```

## How it works

```
 Sync, Delay_Resp ─> MAC timestamps ─> ptp_core ─ rate, steps ─> MAC time counter <─ LSE calibration
                                                                        │
 RTP timestamp + latency ──────────────> phase error ─> PI ─> sigma-delta on the timer
                         DMA position ────────┘
```

**Time.** The Ethernet MAC dates the PTP messages with its own counter. That counter runs from the
CPU clock, which wanders by tens of ppm, so it is corrected every 4 ms against the 32 kHz
crystal, like the audio. The PTP servo only corrects the crystal.

**Acquisition.** Two Sync messages at least 1 s apart give the rate, then the time is set, then
set again once the path delay is known. Locking takes about 5 s with one Sync per second.
Afterwards, a PI controller holds the offset, isolated outliers are ignored, and the
path delay is the median of the last 8 measurements. An offset over 1 ms restarts the acquisition.

**Audio.** For each packet, the board compares the sample being played with the one the PTP time
asks for. The difference replaces the arrival margin in the existing loop; the rest (ring,
DMA, concealment) does not change. The delay between the DMA and the DAC output, two samples, is
included; it was checked by reading the DAC register.

**Loss of the master.** After 3 s without Sync (or 4 intervals, if longer), the channels go
back to the recovered clock from where they are, without a jump.

## Results on a board

`sudo tests/board/ptp_test.py <address> --iface <PC interface>`, see
[Testing](testing.md). CPU at 480 MHz, two streams, the PC being both master and sender:

| | 250 µs packets, latency 1 ms | 1 ms packets, latency 5 ms |
|-|------------------------------|----------------------------|
| Offset from the master, mean / worst | 4 / 11 µs | 5 / 11 µs |
| Audio error against the PTP time, worst | 1.8 µs | 1.4 µs |
| Between the two channels, worst | 0.1 µs | 0.1 µs |
| Lost, late or concealed | 0 | 0 |
| CPU load, PTP off / on | 8.5 / 8.7 % | 2.8 / 2.9 % |

These values are computed by the firmware. The offset from the master mostly shows the jitter of the PC, whose
timestamps are made by software.

**Not checked:** the accuracy with a hardware master, real AES67 equipment, a network with
switches, and the alignment of two boards (it needs a second board and an oscilloscope).
