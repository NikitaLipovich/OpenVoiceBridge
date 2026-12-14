// Echo and howl control of the microphone path of U1 (plan u1-audio-fix goal 004). Plain C, no platform calls, so
// the PC builds the same file (tools/ota_test/build_echo.cmd -> echohost.dll, tools/dsp/echo_offline.py,
// tools/tests/test_echo_howl.py). The board glue (registry, lock, memory, timing) is echo_howl_u1.c.
//
// Three stages, in this order, on the microphone frames (mic_rx_task, after the high-pass of goal 003, before the
// gate/Wiener/noise suppression and the gain toward the phone):
//  1. AEC: a partitioned-block frequency-domain adaptive filter (MDF, overlap-save, blocks of EH_B = 7.5 ms, FFT
//     EH_N = 256, cfg.parts partitions = parts x 7.5 ms of echo path) with the headphone signal as the reference.
//     Step size per bin after Valin, "On adjusting the learning rate in frequency domain echo cancellation with
//     double-talk" (IEEE TASLP 2007, the Speex MDF): the leak of echo into the error is estimated by the correlation
//     of the error and echo-estimate power spectra, so the filter learns in echo-only time and holds in double talk.
//     Two paths (as Speex): the background filter adapts, the foreground filter makes the output and takes the
//     background's weights only when its error is significantly lower (and gives them back when the background got
//     significantly worse), so double talk cannot spoil what is let out. A block whose output would be louder than its
//     input is passed through; a background clearly louder than the input is halved (divergence guard).
//     Double talk (after the first convergence): a mic block louder than EH_DT_K x (ref power x the foreground's echo
//     gain) + EH_DT_N x the noise floor holds the adaptation and the leak estimate; held for EH_DT_ESCAPE blocks in a
//     row while the far end talks means the echo path itself grew (a headphone moved) and the test lets go.
//  2. Residual echo: a broadband gain down to -cfg.res_db while the remaining echo (leak x echo estimate) is a large
//     part of the output; near-end speech keeps it at 1.
//  3. Howl: every frame a 512-point spectrum (31 Hz bins) of the signal; a peak in 300..3500 Hz that stands
//     cfg.howl_th_db over the band mean, EH_PNPR_DB over every other peak within 70..400 Hz of it (a voice harmonic
//     always has neighbours one F0 away, a feedback tone does not), above EH_HOWL_MIN_DBFS, at the same frequency
//     (+-1 bin) for EH_HOWL_FRAMES frames (120 ms) is a howl: a notch (peaking cut, Q EH_NOTCH_Q) goes there at
//     -EH_NOTCH_START_DB, each further detection at it deepens it by EH_NOTCH_STEP_DB down to -cfg.howl_db; a notch
//     not hit again for EH_NOTCH_HOLD_S is released (depth back to 0 at EH_NOTCH_REL_DB_S). EH_NOTCH_MAX notches.
//
// The reference comes through a ring on the headphone side's timeline: eh_ref_write (the frames given to the DAC) and
// eh_ref_take (the mic side takes, for each mic frame, the reference that ended cfg.delay_ms before the write point;
// it advances with the mic's clock and is re-synced when the write point leaves +-EH_SYNC_TOL of that).
#pragma once

#include <stdint.h>

#define EH_FS               16000
#define EH_B                120         // block, samples (a mic frame of 240 is two blocks)
#define EH_N                256         // FFT size of the AEC
#define EH_K                (EH_N / 2 + 1)
#define EH_PMAX             8           // partitions at most: 60 ms of echo path
#define EH_RING             4096        // reference ring, samples (256 ms), power of two
#define EH_DELAY_MAX_MS     150.0f
#define EH_SYNC_TOL         720         // samples the write point may wander before a re-sync (3 frames of 240)
#define EH_IDLE_FRAMES      2           // mic frames without a reference write: the headphones are silent
#define EH_HN               512         // FFT size of the howl detector
#define EH_HK               (EH_HN / 2 + 1)
#define EH_MAX_FRAME        480         // a mic frame: a multiple of EH_B, at most this
#define EH_NOTCH_MAX        4
#define EH_NOTCH_Q          10.0f
#define EH_NOTCH_START_DB   18.0f
#define EH_NOTCH_STEP_DB    6.0f
#define EH_NOTCH_HOLD_S     20.0f
#define EH_NOTCH_REL_DB_S   3.0f
#define EH_HOWL_FRAMES      8
#define EH_DT_K             8.0f        // 9 dB over the expected echo
#define EH_DT_N             4.0f
#define EH_DT_ESCAPE        400         // 3 s
#define EH_HOWL_MIN_DBFS    (-50.0f)
#define EH_PNPR_DB          15.0f
#define EH_HOWL_F_LO        300.0f
#define EH_HOWL_F_HI        3500.0f

typedef struct {
    int   aec_on;       // 1: AEC + residual echo stage
    float delay_ms;     // reference write -> echo at the mic, minus a lead (the filter covers delay .. delay + parts*7.5)
    int   parts;        // 1..EH_PMAX
    float res_db;       // deepest residual-echo attenuation, 0 = off
    int   howl_on;      // 1: howl detector + notches
    float howl_db;      // deepest notch, dB
    float howl_th_db;   // peak over the 300..3500 Hz mean to be a candidate, dB
} eh_cfg_t;

typedef struct {
    int   on;
    float f;            // Hz
    float depth;        // dB in use (>= 0)
    float target;       // dB wanted
    float idle_s;       // seconds since the last detection at it
    float b0, b1, b2, a1, a2;
    float z1, z2;
} eh_notch_t;

typedef struct {
    uint32_t frames, blocks;        // processed
    uint32_t resyncs, underruns;    // reference timeline
    int32_t  off_min, off_max;      // where the mic side's reference was against the wanted place, samples (cleared by
                                    // the reader of the stats); |off| > EH_SYNC_TOL makes a re-sync
    uint32_t diverged, resets;      // AEC guard: blocks the background filter was halved, filter resets
    uint32_t fg_updates, bg_resets; // two-path: background copied to foreground, foreground back to background
    uint32_t dt_blocks;             // blocks the double-talk test held the adaptation
    uint32_t howls;                 // detections (new or deepening)
    float    last_howl_hz;
    double   sum_d, sum_e, sum_y;   // powers summed over blocks with a reference (for ERLE): in, out, echo estimate
    uint32_t ref_blocks;
} eh_stats_t;

typedef struct {
    eh_cfg_t cfg;
    // reference timeline
    int16_t  ring[EH_RING];
    uint32_t wr;                // samples written
    uint32_t rd;                // next sample the mic side takes
    uint32_t wr_seen;
    int      idle;
    int      synced;
    // AEC
    float xt[EH_N];             // last EH_N reference samples
    float Xr[EH_PMAX][EH_K], Xi[EH_PMAX][EH_K];     // reference spectra, newest at xpos
    float Wr[EH_PMAX][EH_K], Wi[EH_PMAX][EH_K];     // background filter: adapts every block
    float Fr[EH_PMAX][EH_K], Fi[EH_PMAX][EH_K];     // foreground filter: makes the output, a copy of the background
                                                    // taken when that is significantly better (Speex two-path)
    float Davg1, Davg2, Dvar1, Dvar2;
    float g_echo;               // power gain ref -> echo of the foreground (smoothed), for the double-talk test
    float nfloor;               // mic block power floor (slow minimum)
    int   dt_run;               // blocks in a row with the far end active that the double-talk test froze
    int   xpos;
    int   cpart;                // next partition to constrain
    float pw[EH_K];             // smoothed reference power per bin
    float Eh[EH_K], Yh[EH_K];   // smoothed error / echo power per bin
    float Pey, Pyy, leak;
    int   adapted;
    float sum_adapt;
    float res_g;                // residual echo gain in use
    float erle_db;              // smoothed, echo-only blocks
    // howl
    float hb[EH_HN];
    int   cand_bin, cand_run;
    eh_notch_t notch[EH_NOTCH_MAX];
    int   div_run;              // blocks in a row the guard halved the filter
    // scratch (kept here, not on the audio task's stack) and tables
    float fr[EH_HN], fi[EH_HN], gr[EH_HN], gi[EH_HN];
    float se[EH_N], sy[EH_N];
    float Er[EH_K], Ei[EH_K], Yr[EH_K], Yi[EH_K], Rf[EH_K], Yf[EH_K], mu[EH_K];
    float bd[EH_B], br[EH_B], bf[EH_B];
    float cosT[EH_HN / 2], sinT[EH_HN / 2];
    float hann[EH_HN];
    eh_stats_t st;
} echo_howl_t;

void eh_defaults(eh_cfg_t *c);
void eh_init(echo_howl_t *h, const eh_cfg_t *c);
// New settings: a change of aec_on or parts clears the filter, a change of delay_ms re-syncs the reference.
void eh_apply(echo_howl_t *h, const eh_cfg_t *c);
void eh_reset_aec(echo_howl_t *h);

// Headphone side: the samples given to the DAC, in order.
void eh_ref_write(echo_howl_t *h, const int16_t *x, int n);
// Mic side: the reference for the n samples just read. ahead: samples the headphone side has played since its last
// write (the board's estimate from the time of that write, 0..n; the PC passes 0). Returns 0 when the headphones are
// idle (ref filled with zeros), 1 otherwise.
int eh_ref_take(echo_howl_t *h, int16_t *ref, int n, int ahead);
// The three stages on a mic frame in place; ref from eh_ref_take (NULL or have_ref 0: no echo stages this frame).
// n a multiple of EH_B, at most EH_MAX_FRAME.
void eh_process(echo_howl_t *h, int16_t *buf, const int16_t *ref, int have_ref, int n);

float eh_erle_db(const echo_howl_t *h);         // smoothed over echo-only blocks
int   eh_notches(const echo_howl_t *h, float *f, float *depth, int max);  // active notches -> count
// RBJ peaking cut at f Hz, depth dB (>= 0), Q: coefficients b0 b1 b2 a1 a2 (a0 = 1).
void  eh_notch_coefs(float f, float depth_db, float q, float c[5]);
