// Glue of the microphone path toward the phone (plan u1-audio-fix goal 003, ul_gain.h) on the board: its knobs in the
// registry of goal 002 (ul_* names, docs/PARAMS.md), the calls from mic_rx_task, a log line and the command "ula".
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Registers the ul_* parameters (after tune_params_start, before the tasks).
void ul_gain_start(void);

// mic_rx_task, at the start of the chain: with ul_on, settings changed since the last frame go into effect, then the
// test source and the high-pass run on buf and it returns true (the old HPF is skipped); false with ul_on off.
bool ul_gain_run_pre(int16_t *buf, size_t n);

// mic_rx_task, after the noise suppression: with ul_on the gain and the guard (one frame late) and true (the old
// x mic_gain is skipped); false with ul_on off. Logs "UL ..." every UL_LOG_FRAMES frames.
bool ul_gain_run_post(int16_t *buf, size_t n);

// "ula" (state since the last "ula": levels in/out, gain, talker and floor, guard frames, clips), "ula reset" (the AGC
// starts again at ul_gain_db). Writes the reply into out; false for a bad request.
bool ul_gain_cmd(const char *args, char *out, size_t cap);
