// The microphone path toward the phone (plan u1-audio-fix goal 003), plain C so the PC builds it too (ulgainhost.dll,
// tools/bench/ulgain.py is the same algorithm in Python and the parity test compares the two).
//
// Two stages in the chain of mic_rx_task (main.c):
//  - ul_gain_pre, at the start (where the one-pole HPF 80 Hz was): an optional test source in place of the microphone
//    (ul_test_db, never saved), then a 2nd-order Butterworth high-pass (ul_hpf_hz, 0 = off) in fixed point: removes DC,
//    the 0-20 Hz rumble and breath pops of the ICS-43434 (a quarter of the pause noise and 3.4 dB of the speech frames of
//    the call 20261214-221015 were below 60 Hz) and the 48 Hz hum by 13 dB at 100 Hz.
//  - ul_gain_post, at the end (where the fixed x mic_gain with a hard clip was): the gain toward the phone. The call AGC
//    of goal 113 (call_agc.c, a second instance: the talker level over speech frames to ul_target_db, gain held in
//    pauses and noise, -12 .. ul_max_db) with its one-frame look-ahead peak guard, scaled so that no sample goes above
//    ul_lim_db: nothing sent clips, by construction. ul_agc off: the fixed gain ul_gain_db through the same guard.
//    The output is one frame (15 ms) late.
// The settings are plain fields; ul_gain_apply puts changed ones in effect in the audio task (no reset of the level
// unless the gain mode or the starting gain changed).
#pragma once

#include <stdint.h>

#include "call_agc.h"

#define UL_GAIN_MAX_FRAME   CALL_AGC_MAX_FRAME
#define UL_AGC_GUARD_DBFS   (-0.915f)       // CALL_AGC_LIMIT (29491) in dBFS: the guard of the AGC before the scale

typedef struct {
    float hpf_hz;       // 0 = off, else 20..400
    int   agc_on;       // 1: AGC, 0: fixed gain_db
    float target_db;    // active speech level sent, dBFS
    float gain_db;      // the fixed gain, and the AGC's gain at start/reset
    float max_db;       // highest AGC gain
    float min_db;       // lowest AGC gain
    float lim_db;       // ceiling of every sample sent, dBFS (<= -1)
    float test_db;      // 0 = off, else the level of the test source in place of the microphone, dBFS
} ul_gain_cfg_t;

typedef struct {
    ul_gain_cfg_t cfg;      // in effect
    // high-pass, Q30 coefficients, Q12 state
    float   hpf_used;
    int32_t b0, b1, b2, a1, a2;
    int64_t x1, x2, y1, y2;
    // gain
    call_agc_t agc;
    float   k;              // scale after the AGC: lim / guard
    // test source
    uint32_t lcg, t;
    int32_t amp_q15;
    // stats since ul_gain_stats_take
    uint32_t st_frames, st_speech, st_lim, st_clips;
    float    st_in_p, st_out_p, st_speech_out_p;
    int32_t  st_in_pk, st_out_pk;
    uint32_t clips;         // samples at the int16 rail after the scale, since init (must stay 0)
} ul_gain_t;

typedef struct {
    uint32_t frames, speech_frames, lim_frames, clips;
    float in_db, out_db, speech_out_db;     // mean power over the frames (speech_out: AGC speech frames), dBFS
    int32_t in_pk, out_pk;
    float gain_db, level_db, floor_db;      // the AGC: gain in use (with the scale), talker and floor at its input
} ul_gain_stats_t;

void ul_gain_defaults(ul_gain_cfg_t *c);
void ul_gain_init(ul_gain_t *u, const ul_gain_cfg_t *c);
// New settings; a change of agc_on or gain_db restarts the AGC at gain_db, the others keep its state.
void ul_gain_apply(ul_gain_t *u, const ul_gain_cfg_t *c);

void ul_gain_pre(ul_gain_t *u, int16_t *buf, int n);    // test source + high-pass, in place
void ul_gain_post(ul_gain_t *u, int16_t *buf, int n);   // gain + guard, in place, one frame late
void ul_gain_new_stream(ul_gain_t *u);                  // the frame held from an old stream is not sent

void ul_gain_stats_take(ul_gain_t *u, ul_gain_stats_t *s);  // and restarts the window

// Q30 coefficients of the high-pass for fc (Hz) at 16 kHz; fc <= 0: pass-through (b0 = 1).
void ul_gain_hpf_coefs(float fc, int32_t q[5]);
