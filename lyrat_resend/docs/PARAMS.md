# Tuning parameters of the headset (registry, NVS, hp_tune)

Plan u1-audio-fix goal 002. Every knob of the sound on U1 is one entry of a registry: name, type, range, step,
built-in default and the function that applies a value. The console command `p` reads and changes them over the
control channel (`s3_uart.py cmd "p ..."`), `p save` keeps them in NVS across reboots, `hp_tune.py` turns them with keys
and loads the defaults of the PC calibration (`calib.json`).

Code: `main/tune_params.c/.h` (plain C, the PC builds it: `tools/ota_test/build_tune.cmd` → `tunehost.dll`),
`main/tune_params_nvs.c/.h` (the NVS store, namespace `tune`, one 4-byte float blob per name), glue in `main.c`
(`tune_params_start()`, the command `p`, the old commands). Tests: `run_tests.py --only tune_params`.

## Commands

| Command | Answer |
|---|---|
| `p list [FROM]` | `params n=N from=F[ next=K]` then one line per parameter from index F, as many as fit one reply (1023 bytes); `next=K` when more follow |
| `p get NAME` | the line of NAME |
| `p set NAME VALUE` | applies VALUE (a number; `on`/`off` for switches), clamped to the range, int/switch rounded; answers the line. Not saved |
| `p save` | `p save ok saved=S erased=E`: stores every value that differs from its default, erases the others (so a later firmware default reaches an untouched knob); `TP_NOSAVE` never stored |
| `p defaults` | every built-in default applied now; the store stays until the next `p save` |
| `p reset` | every built-in default applied and every saved value erased |

A bad request (unknown name, no number, unknown sub-command) answers with status 1 and the reason.
The line of a parameter: `NAME=VALUE def=D min=A max=B step=S t=f|i|b[ nosave][ saved]` (`saved`: the store holds a value).
The boot log has `TUNE params=N saved=S`.

## Parameters now

| Name | Type | Range | Default | Old command (unchanged) | Note |
|---|---|---|---|---|---|
| `vol_db` | float | −60 … 0 dB, step 0.5 | 0 | `vol N` (0..100 %: `vol_db = 20·log10(N/100)`, 0 = −60 = silence) | digital scale before the PCM5102A (U1 only) |
| `hw_db` | int | 0 … 40 dB | 0 (`U1_MIC_GAIN_DB_DEFAULT`, was 18; goal 003) | `hw N` | digital gain of the MEMS samples (U1 only) |
| `agc` | switch | 0/1 | 1 | `agc on\|off` | call AGC toward the headphones (goal 113) |
| `mute` | switch, nosave | 0/1 | 0 | `mute on\|off\|toggle`, key | a boot always starts with the mic on |
| `ul_on` | switch | 0/1 | 1 | — | mic path of goal 003 (`main/ul_gain.c`); 0 = old HPF 80 Hz + `mic_gain` x N with a clip |
| `ul_hpf_hz` | float | 0 … 400 Hz, step 10 | 100 | — | 2nd-order high-pass of the mic (0 = off): DC, rumble, 48 Hz −13 dB |
| `ul_agc` | switch | 0/1 | 1 | — | AGC toward the phone (a second `call_agc.c`); 0 = fixed `ul_gain_db` |
| `ul_target_db` | float | −30 … −12 dBFS, step 0.5 | −22.5 | — | speech level sent (window −20…−24 of goal 003) |
| `ul_gain_db` | float | −12 … 30 dB, step 0.5 | 10 | — | starting AGC gain / the fixed gain |
| `ul_max_db` / `ul_min_db` | float | 0 … 30 / −30 … 0 dB | 18 / −12 | — | AGC range |
| `ul_lim_db` | float | −12 … −1 dBFS, step 0.5 | −2 | — | ceiling of every sample sent (look-ahead guard: nothing clips) |
| `ul_test_db` | float, nosave | −60 … 0 dBFS | 0 (off) | — | test source in place of the mic (noise bursts at 0/−6/−3/−9 dB) for the bench without a call |

The old commands answer as before (`volume = N`, `hw_gain = N dB`, `agc=...`, `mute=...`) and go through the registry,
so `p list` always shows what is in use.

### Echo and howl (goal 004, `main/echo_howl.c`, `echo_howl_ctl.c`; command `eca`)

On the mic frames after the high-pass of goal 003, before the gate/noise suppression and the gain toward the phone:
an echo canceller with the signal given to the DAC as its reference (partitioned-block frequency-domain filter, two
paths and a double-talk hold), a broadband residual-echo gain and a howl detector with up to 4 notches. `eca` prints
ERLE, leak, two-path/double-talk counts, reference re-syncs, howls and notches (`f/depth`), the time per frame
(`us_avg`, `us_max`, `cpu_pct` of a 15 ms frame) and the energy per 7.5 ms partition of the filter (`fgE=`: where the
echo sits, to set `ec_delay_ms`), `deg=` the CPU degradation level; `eca reset` clears the filter, the notches and the level.
CPU budget: half a frame (7.5 ms, mean of 64 frames, or 3 frames in a row over 15 ms); over it the stage steps down by
itself - AEC partitions halved three times, then the AEC bypassed, then everything bypassed (log `EC over budget`) -
and stays there until `eca reset` or an `ec_*` change. The same step down when the idle task of core 1 has not run for
400 ms (the core is full, whoever eats it; `starved=` in `eca`): the task watchdog would panic at 5 s.

| Name | Type | Range | Default | What |
|---|---|---|---|---|
| `ec_on` | switch | 0/1 | 0 | echo canceller + residual echo stage (off: no headphone->MEMS echo on the call record, ERL >= 31 dB; ~3 ms a frame) |
| `ec_delay_ms` | float | 0 … 150 ms | see `calib/echo_howl.json` | reference write → echo at the mic, minus a lead; the filter covers this + `ec_parts` × 7.5 ms |
| `ec_parts` | int | 1 … 8 | 4 | filter length in 7.5 ms partitions |
| `ec_res_db` | float | 0 … 30 dB | 6 | deepest residual-echo attenuation, 0 off |
| `ec_howl` | switch | 0/1 | 1 | howl detector + notches |
| `ec_howl_db` | float | 6 … 40 dB | 24 | deepest notch (start 18 dB, +6 dB per further detection) |
| `ec_howl_th` | float | 6 … 30 dB | 15 | a peak this far over the 300–3500 Hz mean is a candidate (plus 15 dB over every peak one F0 away, 120 ms steady) |

PC: `tools/dsp/echo_offline.py CALL_DIR [--mic up|sent] [--set delay_ms=35 ...]` (names: aec_on delay_ms parts res_db howl_on howl_db howl_th_db) runs the same C file
(`echohost.dll`, `tools/ota_test/build_echo.cmd`) over a call record; tests `run_tests.py --only echo_howl`.

### Headphone path (goal 005, `main/hp_path.c`, `hp_path_ctl.c`; command `hpa`)

The call audio toward the headphones after the call AGC: spike repair, DC block, optional low-pass, the volume `vol_db`
with a ramp (applied here, not in `u1_audio_write`), a look-ahead peak limiter at the ceiling of the amplifier profile,
fades at stream start/stop and a gate that sends exact zeros in pauses (the PCM5102A mutes its output after 1024 zero
frames). `hpa` prints the settings and counters (peak, limiter samples, smallest gain, clamps, spikes, gated frames);
`hpa nhpt|tda1308` picks the profile (= `p set hp_amp 0|1`, `p save` to keep it); `hpa clear` zeroes the counters.

| Name | Type | Range | Default | What |
|---|---|---|---|---|
| `hp_on` | switch | 0/1 | 1 | the path; 0 = as before goal 005 (volume as a plain scale in `u1_audio_write`) |
| `hp_amp` | int | 0 nhpt, 1 tda1308 | 0 | amplifier profile (which ceiling) |
| `hp_ceil_nhpt` | float | −30 … 0 dBFS | −16 | max output peak with the N-HPT source follower (3 % THD at −15 dBFS into 16 Ω, −10 into 32 Ω) |
| `hp_ceil_tda` | float | −30 … 0 dBFS | −7 | max output peak with the TDA1308 module (≈1.5 V peak from 4.1 V at unity module gain) |
| `hp_dc_hz` | float | 0 … 200 Hz | 30 | DC block corner, 0 off |
| `hp_lpf_hz` | float | 0, 1000 … 7500 Hz | 0 | low-pass corner, 0 off |
| `hp_ramp_ms` | float | 1 … 500 ms | 20 | time constant of the volume ramp |
| `hp_fade_ms` | float | 0 … 50 ms | 5 | fade at stream start/stop and gate open/close |
| `hp_rel_ms` | float | 10 … 1000 ms | 80 | limiter release |
| `hp_dck` | switch | 0/1 | 1 | spike repair |
| `hp_gate_db` | float | −90 … −30 dBFS | −60 | gate opens above this frame peak of the input; −90 off |
| `hp_gate_ms` | float | 20 … 3000 ms | 300 | gate hold before it closes |
| `hp_apll` | switch | 0/1 | 0 | I2S clock from the APLL (exact BCLK for the DAC's PLL) instead of PLL_F160M; changes live |

PC: `tools/dsp/hp_offline.py IN.wav --out OUT.wav --vol-db V --amp nhpt|tda1308` runs the same C over a recording;
tests `run_tests.py --only hp_path`.

## Registering a parameter (goals 003–005)

Each DSP module keeps its state in its own file (`main/ul_gain.c`, `main/echo_howl.c`, `main/hp_path.c`, R11) and
registers its knobs from its start function, which `app_main` calls after `tune_params_start()` and before the tasks:

```c
#include "tune_params.h"

static volatile float s_hpf_hz;
static float apply_hpf_hz(float v) { s_hpf_hz = v; return v; }   // runs in the console task: keep it short

void ul_gain_start(void)
{
    tp_register(&(tp_def_t){.name = "ul_hpf_hz", .type = TP_FLOAT, .min = 20, .max = 300, .step = 10,
                            .def = 80, .apply = apply_hpf_hz});
}
```

Rules: name ≤ 15 chars of `a-z 0-9 _` (it is the NVS key), unique, prefix per module (`ul_`, `ec_`, `hp_`); `apply`
puts the value in effect and returns what is in use (it may clamp further); the audio task reads the module's variable
(volatile, or a word written at once); `read` only when something else changes the value (a key). At most `TP_MAX` (48)
parameters. `tp_register` applies the saved value if there is one, else the default — so register after the module's
state exists. A switch is `TP_BOOL` with min 0, max 1.

## hp_tune.py and the calibration

`tools/bench/hp_tune.py` (keys live; `list`, `get`, `set`, `save`, `defaults calib.json [--save]` as commands):
`+`/`-` volume ±0.5 dB, `]`/`[` ±3 dB, `0` volume 0 dB; up/down (`j`/`k`) pick a parameter, right/left (`.`/`,`) one step
of it, space flips a switch or brings a number back to its default; `a` AGC, `m` mute, `l` list, `i` AGC state, `s` save
on the board, `d` load `--calib`, `q` prints what differs from the defaults. A lost answer is asked again with the same
seq (the board answers from its copy and does not run it twice).

`calib.json` (written by the PC calibration of goals 003–005): `{"params": {"vol_db": -6, "hw_db": 18, ...}}` or the
same names at the top level; non-number keys are ignored, names the board does not have are listed and skipped.
`hp_tune.py defaults calib.json --save` applies and saves them.

Calibrations in `tools/bench/calib/`: `ul_gain.json` (003), `echo_howl.json` (004), `hp_path.json` (005) and
`u1_defaults.json` = all three + `vol_db 0`, `agc 1`: every saved knob at the firmware default (goal 006 checked that
`p list` equals it). `hp_tune.py --calib calib/u1_defaults.json`, key `d`, brings the board back to them; as the
defaults equal the firmware's, `p save` after it leaves the store empty.

## Mic path toward the phone (goal 003)

`main/ul_gain.c` (plain C) + `main/ul_gain_ctl.c` (knobs, log line `UL in=.. out=.. sp=.. pk=in/out g=.. lvl=.. fl=..
spf=.. lim=.. clips=..` every 3 s, command `ula [reset]`). PC: `tools/bench/ulgain.py` mirrors it sample for sample
(`python ulgain.py <wav> [--hw DB] [--set ul_target_db=-22] [--msbc]`), DLL `tools/ota_test/build_ulgain.cmd`, tests
`run_tests.py --only ul_gain`. Calibration: `tools/bench/calib/ul_gain.json` (`hp_tune.py defaults ... --save`).
