// Glue of the headphone path (plan u1-audio-fix goal 005, hp_path.h) on U1: its knobs in the registry of goal 002
// (hp_* names, docs/PARAMS.md), the console command "hpa", and the call from i2s_tx_task.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Registers the hp_* parameters (after tune_params_start, before the tasks) and takes the volume from u1_audio.
void hp_path_start(void);

// One frame of the call audio toward the headphones: mono in (after the call AGC), stereo out for aud_write. first:
// the first frame after silence; real: real samples in mono (n unless the stream stopped in this frame). With hp_on
// off the samples are copied and u1_audio applies the volume as before.
void hp_path_run(const int16_t *mono, int16_t *stereo, size_t n, bool first, size_t real);

// "hpa" (status), "hpa nhpt|tda1308" (amplifier profile, not saved until "p save"), "hpa clear" (statistics). Writes
// the reply into out; false for a bad request.
bool hp_path_cmd(const char *args, char *out, size_t cap);
