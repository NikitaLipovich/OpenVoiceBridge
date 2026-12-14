# PSRAM start guard of U1

Plan u1-stand-fix, goal 003. Code: `main/psram_guard.c`, `main/psram_guard.h`; options: `sdkconfig.defaults.u1`.

## Why
On the bench U1 crashed on every start right after the first command to its PSRAM (the flash then read 0xFF, inside
the IDF's own PSRAM init), the updater marked the firmware bad and U1 stayed in the updater. Off the bench the module
works (34/34 starts), the cause is on the bench and not found yet. The guard makes such a fault cost one crash: the
starts after it run without PSRAM instead of crashing again.

## How
- `-Wl,--wrap=esp_psram_impl_enable`: the IDF start-up (`mspi_init`, and `esp_psram_init` once more after an error)
  calls the guard first. The guard writes `TRYING` into RTC slow memory (a field of the panic record's fixed object,
  `panic_rec.c`; `tools/bench/panic_report.py rtc-check` keeps it clear of the updater's RTC data), then runs the
  real init. `app_main` calls `psram_guard_confirm()` right after `panic_rec_boot()`: the state goes back to `idle`.
- A start that finds `TRYING` (the start before never got from the PSRAM init to app_main: crash, watchdog, reset)
  sets `skip`: this start and the next ones return an error from the init without touching the bus, and
  `CONFIG_SPIRAM_IGNORE_NOTFOUND` lets the start go on without PSRAM. `skip` lasts until RTC memory is lost (power off,
  EN) or the console command `psram retry`.
- An init that returns an error (the bus still works: the code came back) is tried once more by the IDF itself; the
  guard only counts it (path `retry` or `init-error`, the next start tries again).
- Normal starts are unchanged: the same order and timing as without the guard.
- Without PSRAM the firmware picks the RAM trims of the build without PSRAM at run time (`psram_present()`): one lazy
  WebRTC noise handle (`voice_ns.c`), 6 I2S DMA buffers (`u1_audio.c`), a 48-line log ring (`lyrat_dbglog.c`). `.bss`
  stays out of PSRAM (`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=n`, needed by IGNORE_NOTFOUND).

## Log and console
- Each start: `MAIN: PSRAM guard: path=<normal|retry|init-error|skip-after-crash|test-fail> psram=<yes|no> size=N
  attempts=N errors=N state=<idle|trying|skip> crashes=N skips=N next_test=<none|fail|crash>` (also to U3 through the
  log ring). Before app_main the guard prints `psram_guard: ...` on UART0 when it skips or tests.
- `psram` — the line above. `psram fail` — restart; that start's init returns an error without touching the bus.
  `psram crash` — restart; that start aborts right after the PSRAM init (as the bench did), the start after it runs
  without PSRAM. `psram retry` — restart and try the PSRAM again after a crash.
- Check over USB: `goals_harness/u1-stand-fix/003-firmware-hardening/sandbox/scripts/guard_path.py inject fail|crash`.

## On and off
On for U1 by `CONFIG_SPIRAM_IGNORE_NOTFOUND=y` + `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=n` in
`sdkconfig.defaults.u1`; the wrap and the guard code are built only with IGNORE_NOTFOUND (`main/CMakeLists.txt`). Off:
remove the two lines and regenerate `sdkconfig.u1`. The LyraT build does not have it.

## Not done (goal 003 DECISIONS)
- Deferred init from app_main (`SPIRAM_BOOT_HW_INIT=n`): it moves the switch of the flash pins to the GPIO matrix to a
  time when both cores and interrupts run from the flash cache; not covered by the IDF's CI. The guard gives the
  fallback without it.
- Reset of the flash (0xFF / 0x66+0x99) before the first PSRAM command: the cache sends 0xEB on every read
  (`USR_COMMAND=1`), the flash is not in continuous mode; the fault comes after the command, inside IDF code that runs
  from flash, so a recovery would need a fork of `esp_psram`. A bench experiment (u1-panic RESEARCH A1) if the bench
  still fails.
