# Control channel through the ESP32-S3-ETH

Commands from the PC reach the LyraT over the network (Wi-Fi by default) and a UART, and a failure of the S3 does not reach the call. The LyraT's
own console on UART0 stays as it was.

```
PC -- UDP 5006 --> S3 -- UART1, 115200 8N1 --> LyraT (UART1)
```

| LyraT | S3 | Direction |
|---|---|---|
| GPIO14, TX | GPIO2, RX | LyraT to S3 |
| GPIO13, RX | GPIO1, TX | S3 to LyraT |

The wiring and its rules: `S3_TAP.md`.

## Frame

Code: `main/ctl_frame.h`, used by both firmwares. Little endian.

| Offset | Field |
|---|---|
| 0 | `A5 5A` |
| 2 | type: 1 command, 2 reply, 3 heartbeat, 4 heartbeat ack, 5 log, 6 OTA request, 7 OTA reply (5-7: `OTA.md`), 8 mode, 9 mode ack (reserved for R21: `PLATFORM_OTA.md`), 10 sent audio (goal 112, below) |
| 3 | u16 seq |
| 5 | u16 payload length, at most 1024 |
| 7 | xor of bytes 2 to 6 |
| 8 | payload |
| end | u16 CRC16-CCITT (poly 0x1021, init 0xFFFF) of bytes 2 up to the end of the payload |

A reply carries the seq of its command and the payload is a status byte (0 ok, 1 unknown command, 2 not valid text) followed
by the text the command prints. The header has its own check, so noise cannot announce a long frame and swallow what follows.
A frame that stops arriving is dropped after 200 ms: at 9600 baud the driver hands over bytes per 120, about 125 ms apart.

Commands are the ones of the console, and run under the same mutex, one at a time. Their output goes into the reply instead
of the console. Peer addresses are left out of the reply, since it leaves the board over the network. A command repeated with
the same seq is not run again: the LyraT answers from its copy of the last reply. Without this a repeat after a lost reply
would flip a toggle such as `hpf` back.

The LyraT sends a heartbeat every second, payload: u32 uptime in seconds, u8 flags (bit 0 SLC, bit 1 SCO, bit 2 mic muted since goal 111), u8 tone. The ack of the S3 carries u8 log on, u8 log level since goal 090 (empty before): whether the LyraT sends its log, see `OTA.md`.

## Who drives GPIO1

The line has no series resistors and the LyraT's GPIO13 has a 4.7 kOhm pull-down. GPIO1 of the S3 is an output only while the
LyraT is proven alive: it goes on with the first valid frame and back to an input 5 s after the last one. So an S3 that restarts
or stops leaves the line low at the LyraT, which reads as one break and is counted; it does not raise interrupts continuously.
`pins_ok` reads the registers and allows only this pin to be an output, and only in that state.

An unpowered LyraT with a live S3 can see its pin driven for up to 5 s. The rule that the S3 stays on while the LyraT is on
is unchanged; for a permanent build add 100 to 220 ohm in each signal line.

## Requests on UDP 5006

The answer goes to the source port of the request.

| Request | Meaning | Answer |
|---|---|---|
| `UC <seq> <command>` | One console command | `UR <seq> <status>\n<text>`; status 3 `no_tx` with the TX off; a seq that is no number up to 65535: `UR 0 2\nbad request` |
| `UQ` | S3 counters of the channel, no stream starts | JSON |
| `UT 0\|1\|A` | TX off, on, following the LyraT | `UT <mode>`, mode 2 is `A` |
| `UB <baud>` | Baud rate of the S3's end, 1200 to 921600 | `UB <baud>`, the old one when refused |
| `UW <hex>` | Raw bytes to the LyraT, for tests | `UW <n>`, -1 with the TX off |
| `UX <boot>` | Restart of the S3 in 0.5 s, only when `<boot>` is its boot id (goal 093) | `UX <boot> 1`; `UX <boot> 0` for another boot id: a repeat after the restart does nothing |
| `UP [<qdbm>]` | Wi-Fi transmit power cap in 0.25 dBm, 8..84, until the next start; without a value only read (goal 093) | `UP <cap now> <esp_err>`; -1 in a build without Wi-Fi. The `stat` line shows it as `txp=` |
| `U1RST [<ms>]` | Reset of U1 (variant D): its EN low for `<ms>` (200 by default, 20..2000) through U3 GPIO21 (wire EN1, R10). GPIO0 of U1 is left alone, so U1 starts its app as usual (u1-audio-fix 007) | `U1RST <ms> 0` pulsing; 1 a pulse is running; 2 bad value |
| `U1BOOT` | U1 into its ROM download mode: U3 GPIO47 (wire B01, R11, U1 GPIO0) low, EN pulse 200 ms, GPIO0 held 100 ms more. For a future ROM flasher only; U1 stays in the loader until `U1RST` | `U1BOOT 200 0\|1` |

The PC repeats a `UC` on a timeout with the same seq. There is no authentication: anything in the local network can send these,
the same as for the streams.

Console commands of the LyraT that belong to this channel: `ustat` (its counters), `ubaud N` (baud of its end, for the line
check), `ugarb N` (noise toward the S3, for a test).

Without USB (goal 093): `reboot [1]` restarts the LyraT 1 s after its reply (the S3 has no wire to its EN, R13), refused
during SCO unless `1`; a repeat of the command within that second is answered from the copy, so it never restarts twice.
`unpair` removes every bond of the stack and the board's own peer list (what `fw.py erase-bonds` over USB did to the nvs
partition), refused during SCO; the phone keeps its side (`phone.py forget`). `s` over this channel shows the peers by
their last two bytes only, as the PC's logs keep them; the full addresses stay on the USB console. The caller's number of
a `CLIP` is not printed at all any more: every log line also goes over the network.

Radio power and supply (goal 098): `bpow` reads the BR/EDR transmit power (`bredr tx power min=N max=N err=E build=A..B`, levels 0 = -12 dBm ... 4 = 0 dBm, 5 = +3, 6 = +6, 7 = +9 dBm); `bpow N` sets one level 0..7, `bpow 8` the build's default (4..5 unless a `bredr_*` variant). Whether an open link follows a level set at run time is not proven (goal 098 #001): to compare levels, build them (`fw.py --variant mac_b1+bredr_p9`); the boot line `BREDR tx power` shows what the controller took. `bod` prints the supply watch: the chip's brownout detector at about 2.80 V with its reset off, `bod on=1 level=7 trips=N last_ms=T` counts the dips since the start (a step, not a voltage). Both lines are also in `s`.

Two modes (goal 102, `DUAL_MODE.md`): `mode` shows `mode=phone|pc src=nvs|build phone=..:aa:bb pc=..:cc:dd link=<role>`; `mode phone|pc` switches (`mode pc saved, was phone[, dropping the link to phone]`, `mode pc unchanged`), refused during SCO (`mode refused: SCO active, 'mode pc 1' forces`); `mode forget phone|pc` empties a slot. The mode is kept in NVS; every switch and refusal is also a log line `mode cmd: ...`. `s3_uart.py mode [phone|pc] [--force]` wraps it (exit 1 on a refusal). `unpair` also empties both slots.

Noise suppression of the microphone: `ns off|sns|web0|web1|web2` switches the mode with the channel open, the reply is `ns = <mode>`, status 1 for a name that does not exist. It takes effect on the next frame, with a fade of 5 ms on both sides. `status` shows `ns=<asked> applied=<running> switches=<count>` and the time of a frame. `nscal` makes `sns` take a new noise profile. `cpu` prints the load of every task since its last call. Anyone in the local network can send these, as all commands here. How to compare the modes by ear: `VOICE_CHECK.md`.

## Remote reset of U1 (u1-audio-fix 007)

U3 (`s3_eth_bridge`, build `--hw d`) holds GPIO21 (EN1 to U1 EN through R10) and GPIO47 (B01 to U1 GPIO0 through R11) as
inputs without pulls at all times, and pulls one low only during a `U1RST` / `U1BOOT` pulse (open drain: the output latch
is set to 0 before the pin becomes an output, it never drives high). So the EN button of U1 and its own start are not
disturbed, and a restart or an update of U3 releases both lines (at reset every S3 pin is an input). GPIO47 is in the 1.8 V
domain of the N16R16VA: it may only ever pull low. `UQ` counts the pulses (`u1rst`, `u1boot`) and shows the level of both
lines (`u1_en`, `u1_io0`; 1 at rest).

When to use it: U1 hangs and answers nothing (`UC` gets `no_tx`: no frame from U1 for 5 s), e.g. a console task starved.
`s3_uart.py cmd u1reset [--ms N] [--wait S]` sends `U1RST`, then waits until U1 sends heartbeats again with an uptime
that started after the pulse (JSON: `code`, `alive`, `s`, `u1rst`; exit 0 only when U1 came back). `api_check.py` does the
same by itself when U1 is silent for more than `--autoreset-after` s (10) and prints the row `U1 auto reset`; `--no-autoreset`
turns it off. A reset of U1 drops a call: never during one. `cmd u1boot` is not for normal use.

## Sent audio (goal 112)

`senttap on [S]` (default 600 s, at most 3600; `off`; no word shows the counters) makes the LyraT copy every mSBC frame it
hands to Bluetooth into a ring of 64 frames; its UART task packs them into frames of type 10, 8 to 16 frames each
(about 7.9 KB/s of the 11.5 KB/s of 115200 baud) and polls every 10 ms while it is on, so a command waits behind one
batch at most (about 80 ms). The audio callback never writes the UART: a full ring drops the frame and counts it. Payload:
u32 index of the first frame (frames encoded since start), u16 mSBC channels opened, u8 frames, u8 flags (bit 0 mic
muted, bit 1 SCO), u32 drops so far, then 57-byte frames (no H2 header). The S3 forwards each to the PC of the stream
(TAP lease) on UDP 5009 behind a header: `S3`, version 1, stream 2, u32 sequence, u32 mic frame counter at arrival,
u16 boot id, u16 length. `UQ` counts them: `sent_rx`, `sent_udp`, `sent_fail`. `call_check.py` turns it on for the
call and writes `_sent.wav` (`tools/bench/sent_tap.py`, decoder `tools/bench/msbc.py`).

## Tools

- `tools/bench/s3_uart.py`: `query`, `cmd "tone 1"`, `tx 0|1|A`, `power [QDBM]`, `restart` (the S3), `reboot` (the LyraT),
  `cmd u1reset` / `cmd u1boot` (hardware reset of U1 through U3, above; `Channel.u1_reset()`),
  `linecheck` (both directions at 9600, GPIO1 stays an input until the LyraT was read; the one check that needs the LyraT's
  USB console: it checks the line the network console rides on).
- `tools/bench/console.py`: the LyraT's (or the S3's) console over the network for every bench tool, `NetWatch`.
- `tools/bench/round.py uart`: the full check. `round.py audio --uart-load 10`: the audio stage with commands running.

Goal 100 (experiment levers, defaults unchanged): the LyraT command `esco PKT LAT RTX` replaces the eSCO answer to the
phone's next request (HCI packet mask, max latency ms, retransmission effort), `esco 0` answers as the stack does
(default); every link prints `ESCO up st link tesco wesco rx tx air asked=PKT/LAT/RTX`. On the ESP32 controller 2-EV3
always settles Wesco 2, EV3 gives Tesco 6/Wesco 4 and more uplink losses.
The host AFH channel map (`afh`) of goal 100/106 was removed in goal 109: it did not help. The S3 control word `UO S` (`s3_uart.Channel.wifi_off`)
stops the S3 Wi-Fi 0.3 s later for S seconds (1..300) and starts it again by itself; with no IP S + 90 s after the
command the S3 restarts. On batteries one `UO` of 15 coincided with both boards losing power (goal 100 #001).
