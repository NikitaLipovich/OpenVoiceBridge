// Headphone path of U1, see hp_path.h (plan u1-audio-fix goal 005).
#include "hp_path.h"

#include <math.h>
#include <string.h>

#define HP_PI   3.14159265f
#define HP_D    (HP_LA + 1)     // samples from an input to its output

void hp_default_cfg(hp_cfg_t *c)
{
    // Defaults: goal 005 REPORT / sandbox/out/calib.json. N-HPT: the model of the AO3401A source follower reaches 3 %
    // THD at -15 dBFS into 16 Ohm and at -10 dBFS into 32 Ohm, so -16 dBFS keeps either load clean. TDA1308 from
    // VA = 4.1 V: about 1.5 V peak into 32 Ohm at unity module gain, -6 dBFS, less a dB of margin.
    memset(c, 0, sizeof(*c));
    c->on = true;
    c->amp = HP_AMP_NHPT;
    c->ceil_db[HP_AMP_NHPT] = -16.0f;
    c->ceil_db[HP_AMP_TDA1308] = -7.0f;
    c->dc_hz = 30.0f;
    c->lpf_hz = 0.0f;
    c->ramp_ms = 20.0f;
    c->fade_ms = 5.0f;
    c->rel_ms = 80.0f;
    c->dck = true;
    c->gate_db = -60.0f;
    c->gate_ms = 300.0f;
}

void hp_stats_clear(hp_state_t *s)
{
    s->frames = s->lim_samples = s->clamps = s->spikes = s->starts = s->tails = s->gated = 0;
    s->peak_out = 0.0f;
    s->min_gr = 1.0f;
}

void hp_reset(hp_state_t *s)
{
    // Statistics and the low-pass coefficients survive a new stream
    float b0 = s->lp_b0, b1 = s->lp_b1, b2 = s->lp_b2, a1 = s->lp_a1, a2 = s->lp_a2, hz = s->lp_hz;
    uint32_t fr = s->frames, ls = s->lim_samples, cl = s->clamps, sp = s->spikes, st = s->starts, ta = s->tails;
    uint32_t ga = s->gated;
    float pk = s->peak_out, mg = s->min_gr;
    memset(s, 0, sizeof(*s));
    s->lp_b0 = b0; s->lp_b1 = b1; s->lp_b2 = b2; s->lp_a1 = a1; s->lp_a2 = a2; s->lp_hz = hz;
    s->frames = fr; s->lim_samples = ls; s->clamps = cl; s->spikes = sp; s->starts = st; s->tails = ta; s->gated = ga;
    s->peak_out = pk; s->min_gr = mg;
    s->g = -1.0f;           // the first frame takes the volume at once
    s->gl = 1.0f;
    for (int i = 0; i < HP_LA; i++) s->la_g[i] = 1.0f;
}

float hp_ceil_lin(const hp_cfg_t *c)
{
    int a = (c->amp == HP_AMP_TDA1308) ? HP_AMP_TDA1308 : HP_AMP_NHPT;
    float db = c->ceil_db[a];
    if (db > 0.0f) db = 0.0f;
    return powf(10.0f, db / 20.0f);
}

static void lp_design(hp_state_t *s, float hz)
{
    // RBJ low-pass, Q = 1/sqrt(2)
    if (hz > 0.45f * HP_FS) hz = 0.45f * HP_FS;
    float w = 2.0f * HP_PI * hz / HP_FS, cw = cosf(w), al = sinf(w) / (2.0f * 0.70710678f);
    float a0 = 1.0f + al;
    s->lp_b0 = (1.0f - cw) * 0.5f / a0;
    s->lp_b1 = (1.0f - cw) / a0;
    s->lp_b2 = s->lp_b0;
    s->lp_a1 = -2.0f * cw / a0;
    s->lp_a2 = (1.0f - al) / a0;
    s->lp_hz = hz;
}

static float tc(float ms)       // one-pole coefficient for a time constant in ms
{
    if (!(ms > 0.0f)) return 1.0f;
    return 1.0f - expf(-1000.0f / (ms * HP_FS));
}

void hp_process(hp_state_t *s, const hp_cfg_t *c, const int16_t *in, int16_t *out, size_t n, float vol_db, bool first,
                size_t real)
{
    if (first) {
        hp_reset(s);
        s->starts++;
    }
    s->frames++;
    float target = vol_db <= -60.0f ? 0.0f : powf(10.0f, (vol_db > 0.0f ? 0.0f : vol_db) / 20.0f);
    if (s->g < 0.0f) s->g = target;
    float thr = hp_ceil_lin(c);
    float a_dc = c->dc_hz > 0.0f ? expf(-2.0f * HP_PI * c->dc_hz / HP_FS) : 0.0f;
    bool lp = c->lpf_hz > 0.0f;
    if (lp && s->lp_hz != c->lpf_hz) {
        lp_design(s, c->lpf_hz);
        s->lp_hz = c->lpf_hz;
    }
    float cv = tc(c->ramp_ms), cr = tc(c->rel_ms), ca = 1.0f - expf(-8.0f / (float)HP_LA);
    int fade_n = (int)(c->fade_ms * HP_FS / 1000.0f + 0.5f);
    float fstep = fade_n > 0 ? 1.0f / (float)fade_n : 1.0f;
    // The stream stops at input sample real-1, i.e. at output sample real-1+HP_D (clipped to this frame): the output
    // fades to 0 over fade_n samples ending there, and stays 0 after it.
    long end = (real < n) ? (long)real - 1 + HP_D : -1;
    if (end >= (long)n) end = (long)n - 1;
    if (real < n) s->tails++;
    // 7. gate decision for this frame from the input's peak
    bool gate = c->gate_db > HP_GATE_OFF;
    float gtarget = 1.0f;
    if (gate) {
        int pk = 0;
        for (size_t i = 0; i < n; i++) {
            int a = in[i] < 0 ? -in[i] : in[i];
            if (a > pk) pk = a;
        }
        float lv = (float)pk * (1.0f / 32768.0f), go = powf(10.0f, c->gate_db / 20.0f);
        if (lv > go || (s->gate_hold > 0 && lv > 0.5f * go)) s->gate_hold = (long)(c->gate_ms * HP_FS / 1000.0f);
        else s->gate_hold -= (long)n;
        if (s->gate_hold <= 0) {
            s->gate_hold = 0;
            gtarget = 0.0f;
        }
        if (gtarget == 0.0f && s->gg == 0.0f) s->gated++;
    }
    float gstep = fade_n > 0 ? 1.0f / (float)fade_n : 1.0f;

    for (size_t i = 0; i < n; i++) {
        float x = (float)in[i] * (1.0f / 32768.0f);

        // 1. spike repair on the held-back sample d1, with x as its right neighbour
        float v = s->d1;
        if (c->dck && s->primed >= 16) {
            float l = v - s->d2, r = v - x;
            float lim = HP_DCK_K * s->sl > HP_DCK_JUMP ? HP_DCK_K * s->sl : HP_DCK_JUMP;
            if (fabsf(l) > lim && fabsf(r) > lim && l * r > 0.0f && fabsf(x - s->d2) < 0.5f * HP_DCK_JUMP) {
                v = 0.5f * (s->d2 + x);
                s->spikes++;
            }
        }
        float st = fabsf(v - s->d2);
        s->sl = st > s->sl ? st : s->sl * 0.97f;
        s->d2 = v;
        s->d1 = x;
        if (s->primed < 16) s->primed++;

        // 2. DC block
        if (c->dc_hz > 0.0f) {
            float y = v - s->dc_x1 + a_dc * s->dc_y1;
            s->dc_x1 = v;
            s->dc_y1 = y;
            v = y;
        }
        // 3. low-pass
        if (lp) {
            float y = s->lp_b0 * v + s->lp_z1;
            s->lp_z1 = s->lp_b1 * v - s->lp_a1 * y + s->lp_z2;
            s->lp_z2 = s->lp_b2 * v - s->lp_a2 * y;
            v = y;
        }
        // 4. volume ramp and the fade-in of a new stream
        s->g += (target - s->g) * cv;
        v *= s->g;
        if (s->fade < 1.0f) {
            v *= s->fade;
            s->fade += fstep;
            if (s->fade > 1.0f) s->fade = 1.0f;
        }
        // 5. look-ahead limiter: the gain falls to the smallest wanted gain of the next HP_LA samples
        float av = fabsf(v);
        float want = av > thr ? thr / av : 1.0f;
        int k = s->la_i;
        float y = s->la_y[k];           // the oldest sample leaves now
        s->la_y[k] = v;
        s->la_g[k] = want;
        s->la_i = (k + 1) % HP_LA;
        float m = 1.0f;
        for (int j = 0; j < HP_LA; j++) {
            if (s->la_g[j] < m) m = s->la_g[j];
        }
        s->gl += (m - s->gl) * (m < s->gl ? ca : cr);
        y *= s->gl;
        if (s->gl < 0.999f) s->lim_samples++;
        if (s->gl < s->min_gr) s->min_gr = s->gl;
        if (fabsf(y) > thr) {
            if (fabsf(y) > thr * 1.01f) s->clamps++;     // counted when the look-ahead missed by more than 0.1 dB
            y = y > 0.0f ? thr : -thr;
        }

        // 6. fade-out of a stream that stopped in this frame
        if (end >= 0) {
            long left = end - (long)i;      // samples until the last real output
            if (left < 0) y = 0.0f;
            else if (left < fade_n) y *= (float)left / (float)fade_n;
        }

        if (gate) {
            if (s->gg < gtarget) { s->gg += gstep; if (s->gg > 1.0f) s->gg = 1.0f; }
            else if (s->gg > gtarget) { s->gg -= gstep; if (s->gg < 0.0f) s->gg = 0.0f; }
            y = s->gg > 0.0f ? y * s->gg : 0.0f;
        }

        float ay = fabsf(y);
        if (ay > s->peak_out) s->peak_out = ay;
        float q = y * 32768.0f;
        q += q >= 0.0f ? 0.5f : -0.5f;
        if (q > 32767.0f) q = 32767.0f;
        if (q < -32768.0f) q = -32768.0f;
        out[i] = (int16_t)q;
    }
}
