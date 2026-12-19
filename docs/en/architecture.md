# Architecture

*[Version française](../fr/architecture.md)*

## Data path

```
 wire ─> ETH MAC ─DMA─> RX buffer ─> eth_rx task ─────────────────> audio ring ─DMA─> DAC ─> PA4
         filter,        (D2 SRAM)    lwIP, RTP callback,            (D2 SRAM)         ^
         checksums                   jitter buffer                                    │ TRGO
                                          │                                           │
                                          └─ margin ─> PI ─> sigma-delta ─DMA─> TIM6 ARR
```

The diagram shows channel 1. Channel 2 has its own jitter buffer, loop and ring, with
TIM7 and PA5; only the reception is shared.

1. The MAC filters addresses and checks the checksums, its DMA stores the frame.
2. The interrupt wakes `eth_rx`, the highest priority task.
3. The task takes the lwIP core lock and runs the stack itself
   (`LWIP_TCPIP_CORE_LOCKING_INPUT`): no mailbox, no second context switch. The
   RTP callback reads the payload directly in the DMA buffer.
4. Samples are written in the ring at the position given by the RTP timestamp.
   Losses, duplicates and reordering need no special handling.
   [Opus](opus.md) packets are copied first, then decoded by another task.
5. The DAC DMA reads the ring continuously. The CPU never copies to the DAC.

## DMA and interrupts

| Stream | Request | Transfer | Interrupt |
|--------|---------|----------|-----------|
| DMA1 S0 | DAC1 ch1 | ring (16384 × 16 bits) → `DHR12L1` | errors only |
| DMA1 S1 | TIM6 update | periods (24 × 16 bits) → `TIM6->ARR` | half/full: **250 µs tick** |
| DMA1 S2 | DAC1 ch2 | ring of channel 2 → `DHR12L2` | errors only |
| DMA1 S3 | TIM7 update | periods of channel 2 → `TIM7->ARR` | half/full: **250 µs tick** |
| DMA2 S0 | USART3 RX | circular, 256 bytes | half/full + UART idle line |
| DMA2 S1 | USART3 TX | 2 KB ring | end of transfer |
| ETH DMA | - | 16 RX and 8 TX descriptors | received frame |

Streams S1 and S3 do two jobs. They give their timer a new period for every sample,
and their half/full interrupts are the control tick of the channel, synchronous with
its sample clock: no separate tick timer, unlike the STM32F4 prototype.

The ring holds 16-bit offset binary samples. The left-aligned DAC register keeps
the 12 most significant bits, so no conversion is needed.

| Priority | Interrupt |
|----------|-----------|
| 1 | audio tick, above the FreeRTOS limit: the kernel never delays it |
| 5 | `configMAX_SYSCALL_INTERRUPT_PRIORITY` |
| 6 | Ethernet |
| 7 | TIM16, capture of the 32 kHz crystal; TIM5, Opus wake-up |
| 8 | UART and its DMA |

| Task | Priority | Role |
|------|----------|------|
| `eth_rx` | 6 | reception, lwIP, jitter buffer |
| `tcpip` | 5 | lwIP timers (DHCP, ARP, IGMP, TCP) |
| `opus1`, `opus2` | 4, 3 or 2 | [Opus decoding](opus.md), by frame length: up to 5 ms, up to 20 ms, longer |
| `netmgr` | 2 | PHY polling every 100 ms, LEDs, PTP delay requests and timeouts |
| `shell` | 1 | debug shell |
| `web` | 1 | [web interface](web.md): requests and responses |

The only data shared between the tasks and the audio ticks are the jitter buffers.
Tasks mask both ticks with `BASEPRI` for a few microseconds while they use them.

## Two channels

The two streams may come from different senders, so from different clocks: a common
timer could only follow one of them. Each channel therefore has its own timer, DMA
streams, jitter buffer, loop and counters. A loss, a resync or a stop on one channel
does not touch the other.

**Sockets.** lwIP refuses two sockets on the same port, yet multicast streams often
all use 5004. There is one socket for each port in use, and the RTP callback gives the
packet to every channel whose address matches.

**Alignment.** Without [PTP](ptp.md), the channels are not locked to each other. With the same stream on
both, the difference between their latencies stayed within 1 µs on the board; with two
streams from the same PC, within 4 µs. That is fine for two mono outputs or ordinary
stereo, but a loss or a resync on one channel is not mirrored on the other. A stereo
pair that must stay sample-exact needs a single two-channel stream, not supported here.

## Clocks

HSI 64 MHz / 8 → PLL1 → CPU 480 MHz, AHB 240 MHz, APB 120 MHz, timers 240 MHz.

240 MHz / 48 kHz = **5000 exactly**, so one timer step is 200 ppm. 480 MHz is the maximum
of the chip. It needs voltage scale 0 (boost) and 4 flash wait states.

| Build | CPU | Timers | Ticks per sample | Use |
|-------|-----|--------|------------------|-----|
| `make` | 480 MHz | 240 MHz | 5000 | silicon revisions X and V |
| `make CPU_MHZ=384` | 384 MHz | 192 MHz | 4000 | older revisions (Y), lower consumption |
| `make CLOCK=hse` | 384 MHz | 192 MHz | 4000 | ST-LINK clock, see below |

On a revision that cannot run at 480 MHz, the firmware stops at startup with the red LED
on. The HSI of the test board is 0.3 % fast, so the CPU really runs at 481.4 MHz.

### Neither source is a crystal

The PLL runs from the internal oscillator (HSI) by default. `make CLOCK=hse` selects
the 8 MHz clock that the ST-LINK provides on the Nucleo, at 384 MHz only: being 1.7 %
fast, it would bring 480 MHz to 488, out of specification. Both are thousands of ppm
off and wander by hundreds of ppm: a correction loop based on the packets alone
cannot follow that.

The 32.768 kHz crystal (LSE) is therefore the reference. TIM16 captures its edges
with the clock that also drives TIM6 and TIM7. Every 4 ms the audio tick turns the measured
length into the period for 0 ppm. Windows follow each other without gap, so the
errors do not accumulate: what remains is the wander during the delay of the
measurement, a few microseconds.

Both sources measured over 29 s on the test board, at room temperature, against the
LSE:

| Source | Mean error | Range | Allan deviation, 4 ms / 125 ms / 1 s |
|--------|-----------|-------|--------------------------------------|
| HSE (ST-LINK) | +16685 ppm | 15645 to 17923 | 128 / 136 / 141 ppm |
| HSI | +2555 ppm | 2019 to 2997 | 60 / 57 / 58 ppm |

The HSI is about twice as stable and does not depend on the ST-LINK, hence the
default. Once corrected, both give the same audio result (three 30 s runs each).

The loop below then only sees crystal against crystal. Everything else runs on the
raw clock: `log` timestamps and FreeRTOS delays are 0.26 % off (1.6 % with HSE).
Without LSE, the nominal period is used and the loop cannot lock on this board.

## Clock recovery

The sender and the LSE differ by up to about 100 ppm, i.e. 4.8 samples per second:
without correction, the buffer empties or overflows within seconds.

**Measurement.** For each packet in sequence, the *margin* is the time left
between its arrival and the playback of its first sample. It is read from the DMA
counter, plus the timer counter for the fraction of a sample. The prototype
measured the buffer level at a fixed rate instead, and saw the sawtooth due to the
packets.

**Control.** Low-pass filter (τ = 0.25 s), then a PI controller with output in
ppm, limited to ±300 ppm:

| Mode | KP (ppm/sample) | KI (ppm/sample/s) | When |
|------|------|------|------|
| acquisition | 40 | 19.2 | 8 s after a (re)synchronization |
| tracking | 10 | 1.2 | afterwards |

Both are critically damped. The prototype gains (KP = 5, KI = 0.05 every 10 ms,
τ = 1 s) are at the stability limit: with 100 ppm of offset, a linear simulation
gives a permanent oscillation of ±9.8 samples.

**Sigma-delta.** The wanted period (Q16) is accumulated and its integer part is
given to the timer: ±1 tick for each sample. The accumulated time error never
exceeds one timer tick (4.2 ns).

## Holes and resynchronization

Every 250 µs, the tick finalizes the samples about to be played:

- missing sample: exponential decay to mid-scale (× 15/16 per sample);
- first samples after a hole: 32-sample fade-in (0.7 ms) from the decaying value.

A sample arriving after its replacement was computed is still used if it has not
been played. The affected part is computed again from the received samples.

The time base is moved ("resync") only when:

| Reason | Condition |
|--------|-----------|
| `ssrc` | the sender restarted |
| `ts-jump` | timestamp outside of the window |
| `late` | all packets late for more than 10 ms |
| `level` | filtered margin away from the target by 64 samples, or half the target if more, or below 2 samples |
| `config` | latency or packet size changed |
| `media` | the stream moves to the [PTP time](ptp.md), or that time was set again |

A resync keeps the integrator of the PI, unlike the prototype: it holds the
frequency offset of the crystals, which has not changed.

## Memory

| Memory | Content |
|--------|---------|
| ITCM | audio tick code, no cache miss |
| DTCM | variables, stacks, FreeRTOS heap, lwIP memory: no wait state |
| D2 SRAM | everything a DMA touches; declared **not cacheable** in the MPU |
| AXI SRAM | web server buffers (86 KB of 512), Opus decoders, stacks and packets (235 KB), origin of each sample (96 KB); cached: never for a DMA |

Cache maintenance is never needed. DMA1, DMA2 and the Ethernet DMA cannot access
DTCM: a buffer used by one of them must be declared with `DMA_SECTION`.

Transmission is copied to D2 SRAM. It only concerns ARP, DHCP, IGMP, ping and the web interface.

## Limits

- Two streams, L16 mono or [Opus](opus.md), 48 kHz. The payload type is displayed, not checked.
- L16 packets up to 240 samples (5 ms), latency up to 4800 samples (100 ms).
- 3 exact multicast addresses in the MAC filter, normally IGMP and one for each channel. The others
  (PTP) go through its hash table, so a few foreign groups may reach lwIP, which drops them.
- No IP fragments (so no `ping` larger than 1472 bytes).
- The configuration is not saved: defaults are in `src/app_config.h`.
- Several receivers on the same stream are only phase-aligned with [PTP](ptp.md).
