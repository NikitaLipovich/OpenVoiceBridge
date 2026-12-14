// The microphone path toward the phone (plan u1-audio-fix goal 003). See ul_gain.h.
//
// tools/bench/ulgain.py mirrors every line of this file (fixed point exactly, float32 in the same order); the parity
// test (run_tests.py --only ul_gain) runs both on the same buffers. Change the two together.
#include "ul_gain.h"

#include <math.h>
#include <string.h>

#define RATE_HZ     16000.0
#define FS_F        32768.0f

// Test source: uniform noise (RMS -4.77 dBFS before the level), bursts of 200 ms every 350 ms with 2 ms ramps, the
// bursts at 0, -6, -3, -9 dB in turn: a talker that changes level, for the bench without a call.
#define T_PERIOD    5600u
#define T_ON        3200u
#define T_RAMP      32u
#define T_RMS_DB    4.7712
static const int32_t T_LVL_Q15[4] = {32768, 16423, 23198, 11627};

static int16_t sat16(int64_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static int32_t q30(double c) { return (int32_t)floor(c * 1073741824.0 + 0.5); }

void ul_gain_hpf_coefs(float fc, int32_t q[5])
{
    if (!(fc > 0.0f)) {
        q[0] = 1 << 30;
        q[1] = q[2] = q[3] = q[4] = 0;
        return;
    }
    double f = fc < 20.0f ? 20.0 : fc > 400.0f ? 400.0 : (double)fc;
    double k = tan(3.14159265358979323846 * f / RATE_HZ), r2 = 1.4142135623730951;
    double norm = 1.0 / (1.0 + r2 * k + k * k);
    q[0] = q30(norm);
    q[1] = q30(-2.0 * norm);
    q[2] = q30(norm);
    q[3] = q30(2.0 * (k * k - 1.0) * norm);
    q[4] = q30((1.0 - r2 * k + k * k) * norm);
}

void ul_gain_defaults(ul_gain_cfg_t *c)
{
    c->hpf_hz = 100.0f;
    c->agc_on = 1;
    c->target_db = -22.5f;
    c->gain_db = 10.0f;
    c->max_db = 18.0f;
    c->min_db = -12.0f;
    c->lim_db = -2.0f;
    c->test_db = 0.0f;
}

static float lin_f(double db) { return (float)pow(10.0, db / 20.0); }

// The AGC's settings from cfg: everything it does is before the scale k, so its levels and gains are shifted by k.
static void agc_settings(ul_gain_t *u, int restart)
{
    const ul_gain_cfg_t *c = &u->cfg;
    double lim = c->lim_db > -1.0f ? -1.0 : (double)c->lim_db;
    double kdb = lim - (double)UL_AGC_GUARD_DBFS;
    u->k = lin_f(kdb);
    double g0 = (double)c->gain_db - kdb;
    u->agc.target_db = (float)((double)c->target_db - kdb);
    if (c->agc_on) {
        u->agc.gain_min = lin_f((double)c->min_db - kdb);
        u->agc.gain_max = lin_f((double)c->max_db - kdb);
    } else {
        u->agc.gain_min = u->agc.gain_max = lin_f(g0);
    }
    u->agc.init_gain = lin_f(g0);
    if (restart) call_agc_reset(&u->agc);
}

static void test_level(ul_gain_t *u)
{
    double a = 32768.0 * pow(10.0, ((double)u->cfg.test_db + T_RMS_DB) / 20.0);
    u->amp_q15 = a > 2000000000.0 ? 2000000000 : (int32_t)floor(a + 0.5);
}

void ul_gain_init(ul_gain_t *u, const ul_gain_cfg_t *c)
{
    memset(u, 0, sizeof(*u));
    u->cfg = *c;
    int32_t q[5];
    ul_gain_hpf_coefs(c->hpf_hz, q);
    u->b0 = q[0]; u->b1 = q[1]; u->b2 = q[2]; u->a1 = q[3]; u->a2 = q[4];
    u->hpf_used = c->hpf_hz;
    call_agc_init(&u->agc, 1.0f);
    agc_settings(u, 1);
    u->lcg = 12345u;
    test_level(u);
}

void ul_gain_apply(ul_gain_t *u, const ul_gain_cfg_t *c)
{
    ul_gain_cfg_t old = u->cfg;
    u->cfg = *c;
    if (c->hpf_hz != old.hpf_hz) {
        int32_t q[5];
        ul_gain_hpf_coefs(c->hpf_hz, q);
        u->b0 = q[0]; u->b1 = q[1]; u->b2 = q[2]; u->a1 = q[3]; u->a2 = q[4];
        if (!(c->hpf_hz > 0.0f)) u->x1 = u->x2 = u->y1 = u->y2 = 0;
        u->hpf_used = c->hpf_hz;
    }
    if (c->agc_on != old.agc_on || c->gain_db != old.gain_db || c->target_db != old.target_db ||
        c->max_db != old.max_db || c->min_db != old.min_db || c->lim_db != old.lim_db) {
        agc_settings(u, c->agc_on != old.agc_on || c->gain_db != old.gain_db);
    }
    if (c->test_db != old.test_db) test_level(u);
}

static void test_fill(ul_gain_t *u, int16_t *buf, int n)
{
    for (int i = 0; i < n; i++, u->t++) {
        u->lcg = u->lcg * 1664525u + 1013904223u;
        int64_t v = (int64_t)(u->lcg >> 16) - 32768;
        uint32_t pos = u->t % T_PERIOD, burst = (u->t / T_PERIOD) % 4u;
        int64_t s = (v * u->amp_q15) >> 15;
        s = (s * T_LVL_Q15[burst]) >> 15;
        if (pos >= T_ON) s = 0;
        else if (pos < T_RAMP) s = (s * (int64_t)pos) >> 5;
        else if (pos >= T_ON - T_RAMP) s = (s * (int64_t)(T_ON - pos)) >> 5;
        buf[i] = sat16(s);
    }
}

void ul_gain_pre(ul_gain_t *u, int16_t *buf, int n)
{
    if (u->cfg.test_db < 0.0f) test_fill(u, buf, n);
    if (!(u->hpf_used > 0.0f)) return;
    int64_t b0 = u->b0, b1 = u->b1, b2 = u->b2, a1 = u->a1, a2 = u->a2;
    int64_t x1 = u->x1, x2 = u->x2, y1 = u->y1, y2 = u->y2;
    for (int i = 0; i < n; i++) {
        int64_t xq = (int64_t)buf[i] * 4096;
        int64_t acc = b0 * xq + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        int64_t yq = (acc + ((int64_t)1 << 29)) >> 30;
        x2 = x1; x1 = xq;
        y2 = y1; y1 = yq;
        buf[i] = sat16((yq + 2048) >> 12);
    }
    u->x1 = x1; u->x2 = x2; u->y1 = y1; u->y2 = y2;
}

static void frame_stats(const int16_t *x, int n, float *p, int32_t *pk)
{
    float e = 0.0f;
    int32_t m = 0;
    for (int i = 0; i < n; i++) {
        int32_t v = x[i] < 0 ? -(int32_t)x[i] : x[i];
        if (v > m) m = v;
        float f = (float)x[i] / FS_F;
        e += f * f;
    }
    *p = e / (float)n;
    *pk = m;
}

void ul_gain_post(ul_gain_t *u, int16_t *buf, int n)
{
    if (n <= 0) return;
    if (n > UL_GAIN_MAX_FRAME) n = UL_GAIN_MAX_FRAME;
    float p;
    int32_t pk;
    frame_stats(buf, n, &p, &pk);
    u->st_in_p += p;
    if (pk > u->st_in_pk) u->st_in_pk = pk;

    int out_speech = u->agc.have_delay && u->agc.last_speech;    // the frame about to leave was judged last call
    uint32_t lf = u->agc.lim_frames;
    call_agc_process(&u->agc, buf, buf, n);
    if (u->agc.lim_frames != lf) u->st_lim++;
    float k = u->k;
    for (int i = 0; i < n; i++) {
        int32_t s = (int32_t)lrintf(k * (float)buf[i]);
        if (s > 32766) { s = 32766; u->clips++; u->st_clips++; }
        if (s < -32766) { s = -32766; u->clips++; u->st_clips++; }
        buf[i] = (int16_t)s;
    }

    frame_stats(buf, n, &p, &pk);
    u->st_out_p += p;
    if (pk > u->st_out_pk) u->st_out_pk = pk;
    if (out_speech) {
        u->st_speech++;
        u->st_speech_out_p += p;
    }
    u->st_frames++;
}

void ul_gain_new_stream(ul_gain_t *u) { call_agc_drop_delay(&u->agc); }

static float p_db(float p) { return 10.0f * log10f(p > 1e-12f ? p : 1e-12f); }

void ul_gain_stats_take(ul_gain_t *u, ul_gain_stats_t *s)
{
    float nf = u->st_frames ? (float)u->st_frames : 1.0f;
    s->frames = u->st_frames;
    s->speech_frames = u->st_speech;
    s->lim_frames = u->st_lim;
    s->clips = u->st_clips;
    s->in_db = p_db(u->st_in_p / nf);
    s->out_db = p_db(u->st_out_p / nf);
    s->speech_out_db = u->st_speech ? p_db(u->st_speech_out_p / (float)u->st_speech) : -120.0f;
    s->in_pk = u->st_in_pk;
    s->out_pk = u->st_out_pk;
    s->gain_db = call_agc_gain_db(&u->agc) + 20.0f * log10f(u->k);
    s->level_db = call_agc_level_db(&u->agc);
    s->floor_db = call_agc_floor_db(&u->agc);
    u->st_frames = u->st_speech = u->st_lim = u->st_clips = 0;
    u->st_in_p = u->st_out_p = u->st_speech_out_p = 0.0f;
    u->st_in_pk = u->st_out_pk = 0;
}
