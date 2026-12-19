# Opus streams

*[Version française](../fr/opus.md)*

Each channel plays either L16, the default, or Opus (RFC 7587), with frames of 2.5, 5, 10, 20, 40 or
60 ms. Opus divides the bit rate by 5 to 20, at the cost of latency: keep L16 for 1 ms.

| | Command |
|-|---------|
| shell | `audio [1\|2] codec opus`, `audio [1\|2] codec l16` |
| web page | codec list on the card of the channel |
| at power-up | `make CODEC1=opus CODEC2=opus flash` |
| removed from the firmware | `make OPUS=0` |

**The codec is selected by hand**, as the payload type is not checked: with the wrong one, a channel plays
noise or nothing. Turn the volume down before trying. The frame length is found in the packets and may change at any time.

## Sending with GStreamer

```bash
gst-launch-1.0 audiotestsrc is-live=true freq=440 samplesperbuffer=120 ! \
  audio/x-raw,format=S16LE,rate=48000,channels=1 ! \
  opusenc frame-size=2.5 audio-type=restricted-lowdelay bitrate=96000 ! \
  rtpopuspay pt=97 ! udpsink host=<board address> port=5004 processing-deadline=0
```

A PC jitters by more than the default margin: set `audio latency 7000` on the board for this stream. With the minimum, 7 % of
the packets came too late in our test; with 7 ms, none.

For another frame length, change `frame-size` and use `samplesperbuffer` = 48 × the length in ms.
For [PTP](ptp.md) timestamps: `tools/gst_ptp.py 239.1.2.3 --iface <PC interface> --clock realtime --opus 2.5`.

## Latency

    latency = frame + arrival margin + decoding reserve + DAC register (1 sample)

With the default margin of 250 µs, the board raises the latency by itself to the minimum below. The encoder
adds its own lookahead: 2.5 ms in `restricted-lowdelay`, 6.5 ms otherwise.

| Frame | Decoding reserve | Minimum latency | CPU, two mono streams |
|-------|------------------|-----------------|-----------------------|
| 2.5 ms | 1.9 ms | 4.7 ms | 16.5 % |
| 5 ms | 2.2 ms | 7.4 ms | 10.9 % |
| 10 ms | 2.6 ms | 12.9 ms | 8.4 % |
| 20 ms | 3.5 ms | 23.8 ms | 7.3 % |
| 40 ms | 5.3 ms | 45.6 ms | 7.1 % |
| 60 ms | 7.1 ms | 67.4 ms | 7.1 % |

The reserve covers the worst case: both channels decoding or hiding a loss at the same time. It is given for
480 MHz, and is longer at 384 MHz. On the PTP time, the latency is **not** raised: set it yourself,
above this minimum plus the delay of the sender. Two frames and 5 ms more worked with `gst_ptp.py`.

## Lost packets

A packet can arrive until the last moment its replacement can be computed. Then the decoder hides it, for
100 ms at most, followed by silence. These samples count as `concealed`.

If the sender adds redundancy (`inband-fec=true packet-loss-percentage=10`, voice modes, frames of 10 ms or more),
the lost packet is rebuilt from the next one. That one must already be there: the latency must exceed two
frames. Otherwise the packet is hidden as usual.

| Counter (`stats`, web page) | Meaning |
|-----------------------------|---------|
| `decoded` | packets decoded |
| `hidden`, `fec` | packets replaced; among them, rebuilt from the next one |
| `too late` | arrived after their replacement, or twice |
| `errors` | refused by the decoder |
| `overflow` | no room left for a packet |

## How it works

The arrival of a packet feeds the [clock recovery](architecture.md#clock-recovery) exactly as in L16, in `eth_rx`. The
payload is then copied, and one task for each channel decodes it and writes the samples in the ring at the position
given by the timestamp.

When a packet is missing, the task sleeps until the last moment, on a TIM5 compare interrupt, precise to
1 µs. The tasks have a lower priority than the reception, and the channel with the shortest frames goes first: its
deadline is closer.

The decoder is libopus 1.6.1, in fixed point. Its state, the waiting packets and its stacks (24 KB for each task)
take 235 KB of AXI SRAM.

## Measured on the board

`tests/board/opus_test.py <address>`, both channels, 2 ms of margin, 10 s for each case:

- the six lengths without loss: nothing lost or concealed, latency within 0.15 ms of the formula;
- the six lengths with 3 % loss: every missing packet replaced, no resync;
- mixed lengths (60 and 2.5 ms), stereo streams up to 256 kbit/s (21 % CPU in 2.5 ms);
- voice with 10 % loss and redundancy: 33 packets rebuilt out of 41;
- damaged packets: 3287 refused by the decoder, the board goes on.

With PTP timestamps, 2.5 ms frames at 10 ms and 20 ms frames at 60 ms: 2 minutes, nothing concealed, worst
error 6 µs, 12.8 % CPU.

**Not checked:** the sound quality by ear, and other senders than GStreamer and libopus.

## Limits

- A packet must fit in one Ethernet frame, 1460 bytes of Opus: up to 190 kbit/s with 60 ms frames.
- The outputs are mono: the two channels of a stereo stream are mixed.
- Pauses of the sender (DTX) longer than 100 ms are taken for the end of the stream, which then starts again.
