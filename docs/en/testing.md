# Testing and debugging

*[Version française](../fr/tests.md)*

## Host simulation: `make test`

Runs the portable audio core with two independent clocks, jitter, losses,
reordering, network stalls and sender restarts. It checks latency from capture to
output, the estimated ppm, concealment and the absence of clicks. Takes about one
second.

It also checks the `scope` drawing and the HTTP parser, the latter with 200,000
damaged requests.

The PTP slave is tested alone, against simulated masters: lock time, accuracy with jitter and
outliers, choice of the master, losses, 300,000 damaged messages. The audio core is also run on a
shared clock, where the latency must be exact.

## Emulated board: `make emu RENODE=<path>`

Runs the real `.elf` in [Renode](https://renode.io) (tested with 1.17.1). Two
emulated senders, 100 ppm faster and 60 ppm slower than the board, stream in multicast
on two groups and the same port; both DAC outputs are recorded and analysed. Takes
about two minutes.

Renode has no DAC, and its DMA has neither circular mode nor half-transfer
interrupt: `tests/renode/AudioModel.cs` provides these models. Clocks, caches and real
timing are not covered: the values printed by `prof` there are meaningless.

## Web interface: `tests/board/web_test.py <address> --iface <PC interface>`

Runs on a real board: settings, refused values, broken or abandoned requests, too many
connections, then the effect of the requests on two streams. Takes about three minutes
and puts the stream settings back. Results: [Web interface](web.md).

## PTP: `sudo tests/board/ptp_test.py <address> --iface <PC interface>`

The PC acts as a PTP master and sends two streams whose timestamps follow its time. Checks locking, alignment, loss and
return of the master, time changes, unsuitable streams. Takes about two minutes and puts the settings back.
Root is only used to open ports 319 and 320. `--packet 12 --latency 1000` tests 250 µs packets. Results: [PTP](ptp.md).

## Opus: `tests/board/opus_test.py <address>`

Sends Opus streams made by libopus (`libopus0`) on the PC: the six frame lengths, with and without loss, stereo, voice with
redundancy, damaged packets. Takes about five minutes and puts the settings back. The decoder is also simulated by
`make test`, with reordering, frame length changes and 20,000 damaged packets. Results: [Opus](opus.md).

## Two boards

`tests/board/two_boards_test.py <receiver address> <sender address>` checks this receiver with the sender of the
`emetteur-audio-adc-rtp-stm32f4` project on a second board. The PC only drives both through their web API. The sender
plays its test tones, so nothing has to be wired. L16 and Opus; `--only l16` or `--only opus` for one of them.
Seven minutes with `--seconds 8`. The settings are put back.

To program one of several boards: `make flash STLINK=<serial number>`, from `ls /dev/serial/by-id`.

Two NUCLEO-H753ZI through a switch, two L16 streams, 20 s for each line (40 s with PTP). Nothing lost, late or concealed:

| Packets | Clock | Latency | Lowest margin | CPU, receiver / sender |
|---------|-------|---------|---------------|------------------------|
| 125 µs | recovered | 1.00 ms | 774 of 855 µs | 17.1 / 15.4 % |
| 250 µs | recovered | 1.00 ms | 692 of 729 µs | 9.1 / 9.2 % |
| 500 µs | recovered | 1.25 ms | 660 of 729 µs | 5.1 / 6.2 % |
| 1 ms | recovered | 1.75 ms | 692 of 729 µs | 3.2 / 4.6 % |
| 250 µs | PTP, sender as master | 1.00 ms | 634 of 671 µs | 9.3 / 9.3 % |

Two Opus streams, 96 kbit/s, complexity 5, recovered clock, 8 s for each line. Nothing lost, late or concealed either, nor with
mixed lengths, from 24 to 510 kbit/s, next to an L16 stream, or on the PTP time:

| Frames | Latency | Lowest margin | CPU, receiver / sender |
|--------|---------|---------------|------------------------|
| 2.5 ms | 4.7 ms | 2.10 of 2.16 ms | 17.3 / 33.6 % |
| 5 ms | 7.4 ms | 2.33 of 2.40 ms | 11.5 / 24.4 % |
| 10 ms | 12.9 ms | 2.74 of 2.85 ms | 8.5 / 20.2 % |
| 20 ms | 23.8 ms | 3.63 of 3.75 ms | 6.8 / 17.7 % |
| 40 ms | 45.6 ms | 5.42 of 5.54 ms | 6.6 / 17.7 % |
| 60 ms | 67.4 ms | 7.26 of 7.37 ms | 6.5 / 17.6 % |

On the PTP time: offset 0.6 µs, path delay 11.5 µs, audio error 0.3 µs at most. The SNR of the samples received is 86 to
89 dB. A run of 12 minutes with 250 µs packets on the PTP time
(2.8 million packets for each channel) lost and concealed nothing. These figures are digital, from the sender's tone to the samples given to the DAC.

## Results on a board

The tables of streams below were measured at 384 MHz, the execution times at both clocks.
At 480 MHz, two streams give the same latency: see [Web interface](web.md).

NUCLEO-H753ZI revision V, GStreamer sender on a PC, direct 100 Mbit/s link:

| Stream | Latency | Jitter | Lost / late / concealed |
|--------|---------|--------|-------------------------|
| unicast, 250 µs | 1.00 ms | 2 µs | 0 / 0 / 0 |
| multicast, 250 µs, 40 s | 1.00 ms | 5 µs | 0 / 0 / 0 |
| multicast, 125 µs | 1.00 ms | 1 µs | 0 / 0 / 0 |
| multicast, 1 ms | 1.26 ms | 18 µs | 0 / 0 / 0 |
| multicast, 250 µs, 1 % loss | 1.00 ms | - | 378 / 0 / 4536 (= 378 × 12) |

The latency is the one computed by the firmware, network transit excluded. The
lowest margin seen was 323 µs out of 729. Clock correction: -23 ppm, ±1.5.

These runs used the ST-LINK clock (`CLOCK=hse`). The multicast 250 µs case was run
again for 30 s with the internal oscillator, now the default: 1.00 ms, 0 / 0 / 0.

### Two streams

Internal oscillator, one GStreamer process for each stream:

| Channel 1 / channel 2 | Latency | Lost | Concealed samples |
|-----------------------|---------|------|-------------------|
| two groups, port 5004, 250 µs, 40 s | 1.00 / 1.00 ms | 0 / 0 | 0 / 1 |
| same, 1 % loss on channel 2 only, 15 s | 1.00 / 1.00 ms | 0 / 616 | 0 / 7392 (= 616 × 12) |
| same stream on both, 20 s | 1.00 / 1.00 ms | 0 / 0 | 0 / 0 |
| unicast 5004 (125 µs) / 5006 (1 ms), 15 s | 1.00 / 1.27 ms | 0 / 0 | 0 / 6 |

Stopping either sender or channel does not disturb the other. CPU load: about 10 %
with 8000 packets per second.

The few concealed samples without loss come from packets that arrive late. In the first
run, the margin fell to 2 µs on channel 2 but stayed above 354 µs on channel 1, through
the same path in the board: the delay most likely comes from the sending PC.

### Execution times

| Stage | 384 MHz, average | 480 MHz, average | 480 MHz, maximum |
|-------|------------------|------------------|------------------|
| interrupt to task | 1.4 µs | 1.5 µs | 22.3 µs |
| lwIP input | 4.9 µs | 4.1 µs | 12.4 µs |
| RTP and jitter buffer | 3.7 µs | 3.1 µs | 5.4 µs |
| audio tick (every 250 µs, for each channel) | 1.7 µs | 1.4 µs | 1.9 µs |
| CPU load | 9.9 % | 8.5 % | - |

Two streams, 250 µs packets, no web request. The gain is probably below the clock ratio (1.25)
where the time goes to peripherals and D2 SRAM, which run at half the CPU clock or less.

Also checked: DHCP, ping, multicast filtering, the codes sent to the DAC with the
test tone (read through SWD), flashing and GDB.

**Not checked:** the analog signals on PA4 and PA5 (level, noise, distortion,
crosstalk), two senders with different clocks (only in Renode), a network with heavy
traffic.

## Power-up checklist

1. `make flash`, then `make monitor`: the banner proves clocks and UART.
2. `audio tone 1000` (PA4), then `audio 2 tone 1000` (PA5): 1 kHz, about 2.9 V peak to peak around 1.65 V.
   A frequency counter gives 1000 Hz within the crystal tolerance.
3. `log`: `board clock measured`, `ethernet ready`, `link up`, then `address`. A failure at step 1 of the
   Ethernet initialization means that the PHY does not provide its 50 MHz clock.
4. Start a stream, then `status` and `watch`: `clock locked` after 8 s, stable ppm.
5. `prof`: the audio tick must stay far below 250 µs.
6. Add losses on the sender with `identity drop-probability=0.01` before
   `udpsink`: `lost` and `concealed` increase, without resync.

## Debugging

`make debug` programs the board and stops in `main()`. `make attach` connects to
the running firmware. GDB starts OpenOCD through a pipe and stops it on exit; its
output goes to `build/openocd.log`. `info threads` lists the FreeRTOS tasks.

While the CPU is halted, the DMA keeps playing the ring: a buzz is expected.

For another GDB client, `make openocd` opens a server on port 3333.

After a fault or a failed assertion, the reason is printed on the UART. Find the
line with `arm-none-eabi-addr2line -e build/rtp-dac.elf <pc>`.
