# Testing and debugging

*[Version française](../fr/tests.md)*

## Host simulation: `make test`

Runs the portable audio core with two independent clocks, jitter, losses,
reordering, network stalls and sender restarts. It checks latency from capture to
output, the estimated ppm, concealment and the absence of clicks. Takes about one
second.

## Emulated board: `make emu RENODE=<path>`

Runs the real `.elf` in [Renode](https://renode.io) (tested with 1.17.1). An
emulated sender, 100 ppm faster than the board, streams in multicast over the
emulated Ethernet; the DAC output is recorded and analysed. Takes about 30 s.

Renode has no DAC, and its DMA has neither circular mode nor half-transfer
interrupt: `tests/renode/AudioModel.cs` provides these models. Clocks, caches and real
timing are not covered: the values printed by `prof` there are meaningless.

## Results on a board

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

| Stage | Average | Maximum |
|-------|---------|---------|
| interrupt to task | 1.4 µs | 3.7 µs |
| lwIP input | 4.8 µs | 14.4 µs |
| audio tick (every 250 µs) | 1.8 µs | 2.1 µs |

Also checked: DHCP, ping, multicast filtering, the codes sent to the DAC with the
test tone (read through SWD), flashing and GDB.

**Not checked:** the analog signal on PA4 (level, noise, distortion), a network with
switches and other traffic, runs longer than one minute, another board.

## Power-up checklist

1. `make flash`, then `make monitor`: the banner proves clocks and UART.
2. `audio tone 1000`: 1 kHz on PA4, about 2.9 V peak to peak around 1.65 V.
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
