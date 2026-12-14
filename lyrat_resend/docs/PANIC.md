# Panic record of the U1 headset firmware (goal u1-panic/001)

U1 has no console wire and no core dump (the 4 MB partition table is full). So the firmware keeps a record of its last
panic in RTC slow memory and reports it at its next start through the control UART (C1) and U3.

## How it works

- `main/panic_rec.c` wraps the panic handler (`-Wl,--wrap=esp_panic_handler` in `main/CMakeLists.txt`). Every panic
  (CPU exception, `abort()`, `assert`, `ESP_ERROR_CHECK`, interrupt watchdog, cache error, stack guard) goes through it
  before the usual print on UART0 and the restart. The wrapper is in IRAM, calls only ROM/IRAM code and seals the record
  with a CRC-32 after each of three phases (registers, backtrace, strings).
- The record lives in `s_panic_keep` (`.rtc_noinit`, RTC slow memory). It survives the software reset, the start of the
  updater in factory and the next start of the firmware. The first 32 bytes of `s_panic_keep` are a gap: the updater's
  start loads its own `.rtc.force_slow` into 0x50000000..0x5000001F. `panic_report.py rtc-check` compares the two ELFs.
- At each start `app_main` counts the start (`boots`), then starts the control UART task **before** DSP, sound and
  Bluetooth. Until the start is complete that task runs only the command `panic` (other commands answer
  `init: starting, only panic now`, OTA frames are dropped). With a record not yet reported the start logs it as five
  lines and waits until U3 has a listener on the PC and the log ring has left (`ulog` shows `on=1 pending=0`), or
  `panic ack`, at most 12 s; then the record is marked `reported` and the start goes on.
- `app_main` marks its steps (`stage`): early, nvs, ctl, report, dsp, audio, bt, ota, tasks, run.

## The lines

```
PANIC_REC 1/5 id=<start> kind=<fault|abort|iwdt|twdt|debug> pseudo=<0|1> cause=<EXCCAUSE> pc=0x.. excvaddr=0x.. core=<n> task=<name>
PANIC_REC 2/5 id=<start> a0=0x.. sp=0x.. ps=0x.. stage=<step> uptime_ms=<n> boots=<n> panics=<n> state=<new|reported>
PANIC_REC 3/5 id=<start> depth=<n> end=<ok|corrupted|continues> bt=<pc>,<pc>,...      (frames 0-7, hex)
PANIC_REC 4/5 id=<start> elf=<16 hex of the ELF SHA-256> bt=<pc>,...                (frames 8-15, or -)
PANIC_REC 5/5 id=<start> crc=<hex> why=<abort details or exception reason, rest of the line>
```

`id` is the start of the firmware that panicked. A new panic overwrites the record (`panics` counts them since
power-on). The backtrace PCs are already moved back to the call instruction (`esp_cpu_process_stack_pc`).

## Console commands (UART0 and `s3_uart.py cmd`)

- `panic` — the record (the five lines) or `PANIC_REC none boots=N`.
- `panic ack` — mark it delivered; ends the wait at the start.
- `panic clear` — erase it.
- `panic test` — `abort()` on purpose: a real panic to check the record end to end (no reply comes back).

## On the PC

```
python lyrat_resend/tools/bench/panic_report.py fetch --start --seconds 40   # udplog + "app" to U1 in its updater
python lyrat_resend/tools/bench/panic_report.py cmd                          # "panic" of the running firmware
python lyrat_resend/tools/bench/panic_report.py decode goals_harness/bench_runs/udplog/<stamp>/udplog.log
python lyrat_resend/tools/bench/panic_report.py rtc-check
```

The report (cause, registers, pc and caller, backtrace as file:line via `xtensa-esp32-elf-addr2line -pfiaC` against
`build_u1/lyrat_resend.elf`) goes to stdout and `goals_harness/bench_runs/panic/<stamp>/`. A warning tells when the ELF
is not the firmware that panicked (`elf=`). Test: `run_tests.py --check-file lyrat_resend/tools/tests/panic_report_check.json --only panic_report`.
