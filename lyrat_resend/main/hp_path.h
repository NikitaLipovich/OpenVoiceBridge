// Headphone path of U1 (plan u1-audio-fix goal 005): the call audio toward the headphones after the call AGC, before
// the DAC. Plain C, the PC builds it too (tools/ota_test/build_hp.cmd -> hphost.dll, tools/tests/test_hp_path.py).
//
// Per sample, in this order:
//   1. spike repair (declicker): a single sample that jumps away from both neighbours by more than HP_DCK_JUMP and by
//      more than HP_DCK_K times the recent peak step, while the neighbours agree, is replaced by their mean (one sample
//      of delay for the look-ahead; the mean step keeps loud high tones, 0 A 0 -A, from looking like spikes);
//   2. DC block: first-order high-pass at dc_hz (0 = off);
//   3. optional low-pass (second-order Butterworth) at lpf_hz (0 = off);
//   4. volume: the target gain (the registry's vol_db) is reached by a one-pole ramp of time constant ramp_ms, so a
//      volume step never makes a step in the signal; a new stream starts from silence and fades in over fade_ms;
//   5. peak limiter at the amplifier's ceiling (profile hpa nhpt|tda1308): a look-ahead of HP_LA samples lets the gain
//      come down before a peak arrives (no flat top on the first cycle), release rel_ms; a last clamp at the ceiling
//      makes sure the output peak never exceeds it (the analog stage after the DAC is not driven into clipping);
//   6. a stream that stops in the middle of a frame fades out over fade_ms before its last real sample;
//   7. gate: when the input's frame peak stays under gate_db for gate_ms (the phone's comfort noise in a pause, about
//      -78 dBFS in the call of 2026-12-14), the output fades to exact zeros, so the PCM5102A's zero-data detection
//      mutes its output and the noise of the analog stage after it is not heard between phrases; it opens at once
//      (fade_ms) on the first frame above gate_db. gate_db <= HP_GATE_OFF switches it off.
// The volume is applied here, not in u1_audio_write (u1_audio_vol_in_path), so the limiter sees what reaches the DAC.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HP_FS           16000.0f
#define HP_AMP_NHPT     0       // temporary discrete source follower (AO3401A), goal 508 N-HPT
#define HP_AMP_TDA1308  1
#define HP_LA           24      // limiter look-ahead, samples (1.5 ms); the path delays the sound by HP_LA + 1
#define HP_DCK_JUMP     0.30f   // fraction of full scale; the call record's largest step between samples was 0.22
#define HP_DCK_K        4.0f
#define HP_GATE_OFF     (-90.0f)

typedef struct {
    bool  on;               // false: the path is bypassed (u1_audio applies the volume as before goal 005)
    int   amp;              // HP_AMP_*
    float ceil_db[2];       // max output peak per amplifier, dBFS of the DAC
    float dc_hz, lpf_hz;    // 0 = off
    float ramp_ms, fade_ms, rel_ms;
    bool  dck;              // spike repair
    float gate_db, gate_ms; // gate: open level (input frame peak, dBFS), hold before closing
} hp_cfg_t;

typedef struct {
    // filter and gain state
    float dc_x1, dc_y1;
    float lp_z1, lp_z2, lp_b0, lp_b1, lp_b2, lp_a1, lp_a2, lp_hz;   // biquad (TDF-II), lp_hz: coefficients made for
    float g;                // current volume gain (linear)
    float fade;             // stream fade-in 0..1
    float gl;               // limiter gain (linear)
    float la_y[HP_LA], la_g[HP_LA];   // look-ahead: samples after the volume and their wanted gains
    int   la_i;
    float d1, d2;           // spike repair: the two previous input samples (d1 is the one still held back)
    int   primed;           // samples seen in this stream (repair starts after 16)
    float sl;               // peak |step| between samples, decaying over about 2 ms
    float gg;               // gate gain 0..1
    long  gate_hold;        // samples left before the gate closes
    // statistics since the last hp_stats_clear
    uint32_t frames, lim_samples, clamps, spikes, starts, tails, gated;   // gated: frames with the gate shut
    float peak_out;         // linear, full scale = 1
    float min_gr;           // smallest limiter gain (linear)
} hp_state_t;

void hp_default_cfg(hp_cfg_t *c);
void hp_reset(hp_state_t *s);           // silence: the next frame starts a stream (fade in from 0)
void hp_stats_clear(hp_state_t *s);
float hp_ceil_lin(const hp_cfg_t *c);   // the active amplifier's ceiling, linear

// One frame: in (mono, n samples) -> out (mono). vol_db: the target volume (<= 0). first: the first frame of a stream
// (after silence). real: how many samples of in are real sound (n normally; fewer when the stream stopped inside this
// frame, the rest being zeros) - the sound fades to 0 before that point. in and out may be the same buffer.
void hp_process(hp_state_t *s, const hp_cfg_t *c, const int16_t *in, int16_t *out, size_t n, float vol_db, bool first,
                size_t real);
