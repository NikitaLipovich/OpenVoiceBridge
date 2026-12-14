# Bus capture by the ESP32-S3-ETH

The S3-ETH board listens to the I2S bus of the LyraT and sends both lines to the PC over the network: Wi-Fi by default,
the W5500 Ethernet in a build with `S3_NET_ETH=1` (the cable brought the PC's ground into the tap). The LyraT does not
depend on it: every S3 pin wired to the LyraT is an input, and a restart of the S3 does not reach the call.

## Wiring

| LyraT | ESP32-S3-ETH | Direction |
|---|---|---|
| J21 `SCLK`, GPIO5 | GPIO15 | LyraT to S3 |
| J21 `LRCK`, GPIO25 | GPIO16 | LyraT to S3 |
| J21 `DSDIN`, GPIO26 (to the headphones) | GPIO17 | LyraT to S3 |
| J21 `ASDOUT`, GPIO35 (from the mic) | GPIO18 | LyraT to S3 |
| J21 `GND` | GND | common |
| J19 `MTMS`, GPIO14 (the board prints `WTWS`) | GPIO2, RX | LyraT to S3 |
| J19 `MTCK`, GPIO13 (the board prints `WTCK`) | GPIO1, TX | S3 to LyraT |

`MCLK` and 3.3 V stay unconnected. DIP switches on the LyraT: 4 and 6 ON, the rest OFF, no card.

Rules of this wiring, there are no series resistors on the lines:

- GPIO15-18 and GPIO2 are bare inputs without pulls. GPIO1 too, except while the LyraT is proven alive, see `S3_UART.md`.
  The firmware reads this back from the registers (`pins_ok`) at boot and every 2 s.
- The S3 must not be powered off while the LyraT is on. A restart is fine.
- For a permanent build add 100 to 220 ohm in each signal line.

## Bus format

16 kHz, 16 bit, stereo, Philips, the LyraT is the master. `DSDIN` carries the same samples in both slots. `ASDOUT`
carries two different channels: the two ADC channels of the codec.

## Stream

No address of the PC is built in (the Wi-Fi network and its password come from the ignored `main/ota_secrets.h`). The PC
sends `TAP1 <call> <mic>` to UDP port 5006, by broadcast until it knows the board, and repeats it each second; `TAP1`
alone means `LR LR`, one slot word only or an unknown one is refused (`"ok":0`). With `BENCH_S3_ADDR` set the tools send
to that address only. The streams go to the sender, port 5004 for `DSDIN` and 5005 for `ASDOUT`, for 5 s
after the last request or until `TAP0`. `<call>` and `<mic>` pick the slots: `L`, `R`, `LR` or `M` (one channel, L + R
with saturation: U1 has its MEMS microphone in one slot and exact zeros in the other). One packet per 240 frames, PCM
without compression unless the request ends in `Z` (`TAP1 L M Z`, what the tools send since u1-audio-fix 001): then the
packet has version 2 and, after the same header, the lossless blocks of `s3_eth_bridge/main/s3_codec.h` (Rice coding per
packet; silence 1 byte, the U1 microphone about half, a call's down line about a twentieth). `tools/bench/s3_codec.py`
decodes them and `udp_record.TapRecorder` turns each into version 1 at arrival. An older S3 answers `"ok":0` to `M` or
`Z`, and the recorder asks again with `LR` and no `Z`. Header, little endian:

| Offset | Field |
|---|---|
| 0 | `S3`, version 1, stream (0 call, 1 mic) |
| 4 | u32 sequence, per stream |
| 8 | u32 frame of the first sample |
| 12 | u16 boot id, u8 channels, u8 frames / 8 |
| 16 | u32 I2S overflows, u32 send failures |

A sequence gap is a loss on the way to the PC. Growth of the overflow counter is a loss on the board. A new boot id is a
restart of the S3, and the recorder returns to broadcast by itself.

The packets of all three streams (call, mic, senttap on 5009) leave through one send task with a queue: when the Wi-Fi
driver has no free buffer (`sendto` ENOMEM) the packet is tried again every tick for up to 2 s, within 64 KiB waiting.
Only then is it counted in send failures. The stat line shows `txq=<peak bytes>/<budget> retry= full= old= errno=`, and
`UI` on port 5006 answers with the Wi-Fi link (channel, bandwidth, PHY modes, RSSI). Before u1-audio-fix 001 a busy
radio lost the packet at once: 40-60 % of the down line on a weak link.

## Tools

- `tools/bench/s3.py`: build, flash, console, restart; finds the port by USB VID.
- `tools/bench/udp_record.py --tap`: records `call.wav`, `mic.wav`, `tap.json`.
- `tools/bench/stream_check.py`: losses of down, up and senttap over N s without a call (U1 `tap test`), PASS under 2 %.
- `tools/bench/tap_check.py`: sample by sample comparison with the LyraT's own stream; mic liveness.
- `tools/bench/round.py tap`: the full check.
- `tools/tests/s3_sim.py`: this board on 127.0.0.1 for the PC tests (`tools/run_tests.py`, `docs/TESTS.md`).

## What can be proved about `ASDOUT` without playing sound

The ES8388 has no path from the DAC to the ADC and no test pattern, and the firmware tone replaces the mic after the
I2S read, so no known tone can be put on this line digitally. Two things are checked instead:

- The capture is exact: with the LyraT's DSP off, its own UDP stream of the same line is compared with the capture,
  sample by sample.
- The mic is alive: the level and spectrum of room sound change over time, unlike a stationary copy of the same
  recording, and the level follows the gain of the codec. This says nothing about quality. No SNR and no frequency
  response of the mic were measured here.
