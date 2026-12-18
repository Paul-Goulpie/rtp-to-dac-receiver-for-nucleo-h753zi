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
interrupt: `tests/renode/AudioModel.cs` provides these models.

## What remains to be checked on a board

Emulation does not cover clocks, caches, electrical levels or real timing. The
values printed by `prof` in Renode are meaningless. First power-up:

1. `make flash`, then `make monitor`: the banner proves clocks and UART.
2. `audio tone 1000`: 1 kHz on PA4, about 2.9 V peak to peak around 1.65 V.
   A frequency counter gives 1000 Hz within the crystal tolerance.
3. `log`: `ethernet ready`, `link up`, then `address`. A failure at step 1 of the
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
