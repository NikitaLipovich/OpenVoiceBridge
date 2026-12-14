// Glue of the echo and howl control (plan u1-audio-fix goal 004, echo_howl.h) on the board: its knobs in the registry
// of goal 002 (ec_* names, docs/PARAMS.md), the reference from i2s_tx_task, the stage in mic_rx_task, the time it
// takes, a log line and the command "eca".
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Reference write -> echo at the mic minus a lead; the filter covers this + ec_parts x 7.5 ms. The TX DMA queue holds
// 3..4 frames of 15 ms in a call (CALL_START_BYTES), so the echo comes 30..60 ms after the write.
#define EC_DELAY_MS_DEFAULT     20.0f
#define EC_PARTS_DEFAULT        8
#define EC_RAM_MARGIN           (48 * 1024)     // internal RAM left for the rest when there is no PSRAM
// CPU budget: the stage may take half of a 15 ms frame (2x margin for Bluetooth, the headphone side and the rest of
// the chain on the same core). Over it - the mean of EC_BUDGET_WIN frames above EC_BUDGET_US, or EC_BUDGET_HARD
// frames in a row above 2 x EC_BUDGET_US - the stage steps down one level and never back by itself:
//   1..3: half the AEC partitions each step (8 -> 4 -> 2 -> 1), 4: AEC bypassed (howl only), 5: everything bypassed.
// "eca reset" or any ec_* change starts from level 0 again. The level is in "eca" (deg=) and the EC log line.
#define EC_BUDGET_US            7500
#define EC_BUDGET_WIN           64
#define EC_BUDGET_HARD          3
#define EC_DEG_MAX              5

// Allocates the state (PSRAM, else internal RAM if EC_RAM_MARGIN stays free) and registers the ec_* parameters (after tune_params_start, before
// the tasks). Without memory the stage stays off and "eca" says so.
void echo_howl_start(void);

// i2s_tx_task: the stereo frame just handed to the DAC (left channel taken), n frames.
void echo_howl_ref_stereo(const int16_t *stereo, size_t n);

// mic_rx_task, after the high-pass and before the gate/noise suppression: AEC, residual echo, howl notches in place.
// Logs "EC ..." every EC_LOG_FRAMES frames.
void echo_howl_run(int16_t *buf, size_t n);

// "eca": state (ERLE, leak, two-path and double-talk counts, reference sync, howls and notches, time per frame, memory),
// "eca reset" clears the filter and the notches. Writes the reply into out; false for a bad request.
bool echo_howl_cmd(const char *args, char *out, size_t cap);
