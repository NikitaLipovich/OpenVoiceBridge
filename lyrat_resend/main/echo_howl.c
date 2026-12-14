// Echo and howl control of the microphone path of U1 (plan u1-audio-fix goal 004). See echo_howl.h.
// Plain C: the PC builds this file as it is (echohost.dll).
#include "echo_howl.h"

#include <math.h>
#include <string.h>

#ifdef ESP_PLATFORM
// On the board the FFT is esp-dsp's (assembler for the ESP32, table shared with spectral_ns.c, 512 points) on an
// interleaved buffer in internal RAM; the PC keeps the plain radix-2 below. Same transform, float rounding apart.
#include "dsps_fft2r.h"
#include "esp_attr.h"
static DRAM_ATTR float s_cx[2 * EH_HN] __attribute__((aligned(16)));
#endif

#define PI_F            3.14159265358979f
#define MIN_LEAK        0.005f
#define SPEC_AVG        ((float)EH_B / EH_FS)           // per-bin power smoothing of the leak estimate
#define BETA0           (2.0f * EH_B / EH_FS)
#define BETA_MAX        (0.5f * EH_B / EH_FS)

void eh_defaults(eh_cfg_t *c)
{
    c->aec_on = 1;
    c->delay_ms = 0.0f;
    c->parts = 4;
    c->res_db = 6.0f;
    c->howl_on = 1;
    c->howl_db = 24.0f;
    c->howl_th_db = 15.0f;
}

static void clamp_cfg(eh_cfg_t *c)
{
    if (c->parts < 1) c->parts = 1;
    if (c->parts > EH_PMAX) c->parts = EH_PMAX;
    if (c->delay_ms < 0.0f) c->delay_ms = 0.0f;
    if (c->delay_ms > EH_DELAY_MAX_MS) c->delay_ms = EH_DELAY_MAX_MS;
    if (c->res_db < 0.0f) c->res_db = 0.0f;
    if (c->howl_db < 0.0f) c->howl_db = 0.0f;
}

// ---------------------------------------------------------------------------------------------------------------------
// FFT: complex radix-2 in place, n a power of two <= EH_HN. Forward scaled by 1/n (the Speex convention, so the
// thresholds of the step-size control keep their meaning), inverse not scaled.

static void fft(const echo_howl_t *h, float *re, float *im, int n, int inv)
{
#ifdef ESP_PLATFORM
    (void)h;
    float sg = inv ? -1.0f : 1.0f;      // inverse (unscaled) = conj(FFT(conj(x)))
    for (int i = 0; i < n; i++) { s_cx[2 * i] = re[i]; s_cx[2 * i + 1] = sg * im[i]; }
    dsps_fft2r_fc32(s_cx, n);
    dsps_bit_rev_fc32(s_cx, n);
    float sc = inv ? 1.0f : 1.0f / (float)n;
    for (int i = 0; i < n; i++) { re[i] = sc * s_cx[2 * i]; im[i] = sg * sc * s_cx[2 * i + 1]; }
    return;
#endif
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        int half = len >> 1, step = EH_HN / len;
        for (int i = 0; i < n; i += len) {
            for (int k = 0; k < half; k++) {
                float wr = h->cosT[k * step];
                float wi = inv ? h->sinT[k * step] : -h->sinT[k * step];
                int a = i + k, b = a + half;
                float tr = re[b] * wr - im[b] * wi;
                float ti = re[b] * wi + im[b] * wr;
                re[b] = re[a] - tr; im[b] = im[a] - ti;
                re[a] += tr;        im[a] += ti;
            }
        }
    }
    if (!inv) {
        float s = 1.0f / (float)n;
        for (int i = 0; i < n; i++) { re[i] *= s; im[i] *= s; }
    }
}

// Two real signals a, b (length EH_N) in one complex FFT -> their half spectra (EH_K bins).
static void fft2_real(echo_howl_t *h, const float *a, const float *b, float *Ar, float *Ai, float *Br, float *Bi)
{
    float *re = h->fr, *im = h->fi;
    for (int i = 0; i < EH_N; i++) { re[i] = a[i]; im[i] = b ? b[i] : 0.0f; }
    fft(h, re, im, EH_N, 0);
    for (int k = 0; k < EH_K; k++) {
        int m = (EH_N - k) & (EH_N - 1);
        float zr = re[k], zi = im[k], cr = re[m], ci = -im[m];     // Z_k and conj(Z_{N-k})
        Ar[k] = 0.5f * (zr + cr);
        Ai[k] = 0.5f * (zi + ci);
        if (Br) {
            Br[k] = 0.5f * (zi - ci);
            Bi[k] = -0.5f * (zr - cr);
        }
    }
}

// Inverse of two Hermitian half spectra at once -> real a, b (length EH_N) in h->fr, h->fi.
static void ifft2_real(echo_howl_t *h, const float *Ar, const float *Ai, const float *Br, const float *Bi)
{
    float *re = h->fr, *im = h->fi;
    for (int k = 0; k < EH_K; k++) {
        float br = Br ? Br[k] : 0.0f, bi = Bi ? Bi[k] : 0.0f;
        re[k] = Ar[k] - bi;         // A + jB
        im[k] = Ai[k] + br;
        if (k > 0 && k < EH_N / 2) {
            int m = EH_N - k;       // conj(A) + j conj(B)
            re[m] = Ar[k] + bi;
            im[m] = -Ai[k] + br;
        }
    }
    fft(h, re, im, EH_N, 1);
}

// ---------------------------------------------------------------------------------------------------------------------

void eh_notch_coefs(float f, float depth_db, float q, float c[5])
{
    float A = powf(10.0f, -depth_db / 40.0f);
    float w0 = 2.0f * PI_F * f / EH_FS;
    float cw = cosf(w0), alpha = sinf(w0) / (2.0f * q);
    float a0 = 1.0f + alpha / A;
    c[0] = (1.0f + alpha * A) / a0;
    c[1] = (-2.0f * cw) / a0;
    c[2] = (1.0f - alpha * A) / a0;
    c[3] = (-2.0f * cw) / a0;
    c[4] = (1.0f - alpha / A) / a0;
}

void eh_reset_aec(echo_howl_t *h)
{
    memset(h->xt, 0, sizeof(h->xt));
    memset(h->Xr, 0, sizeof(h->Xr));
    memset(h->Xi, 0, sizeof(h->Xi));
    memset(h->Wr, 0, sizeof(h->Wr));
    memset(h->Wi, 0, sizeof(h->Wi));
    memset(h->Fr, 0, sizeof(h->Fr));
    memset(h->Fi, 0, sizeof(h->Fi));
    h->Davg1 = h->Davg2 = h->Dvar1 = h->Dvar2 = 0.0f;
    h->g_echo = 0.0f;
    h->nfloor = 0.0f;
    h->dt_run = 0;
    memset(h->pw, 0, sizeof(h->pw));
    memset(h->Eh, 0, sizeof(h->Eh));
    memset(h->Yh, 0, sizeof(h->Yh));
    h->xpos = 0;
    h->cpart = 0;
    h->Pey = 1.0f;
    h->Pyy = 1.0f;
    h->leak = 1.0f;
    h->adapted = 0;
    h->sum_adapt = 0.0f;
    h->res_g = 1.0f;
    h->erle_db = 0.0f;
}

void eh_init(echo_howl_t *h, const eh_cfg_t *c)
{
    memset(h, 0, sizeof(*h));
    h->cfg = *c;
    clamp_cfg(&h->cfg);
    for (int k = 0; k < EH_HN / 2; k++) {
        h->cosT[k] = cosf(2.0f * PI_F * (float)k / EH_HN);
        h->sinT[k] = sinf(2.0f * PI_F * (float)k / EH_HN);
    }
    for (int i = 0; i < EH_HN; i++) h->hann[i] = 0.5f - 0.5f * cosf(2.0f * PI_F * (float)i / EH_HN);
#ifdef ESP_PLATFORM
    dsps_fft2r_init_fc32(NULL, EH_HN);      // a no-op when spectral_ns.c did it first (its table is 512 too)
#endif
    eh_reset_aec(h);
    h->cand_bin = -1;
}

void eh_apply(echo_howl_t *h, const eh_cfg_t *c)
{
    eh_cfg_t n = *c;
    clamp_cfg(&n);
    int reset = n.aec_on != h->cfg.aec_on || n.parts != h->cfg.parts;
    int resync = n.delay_ms != h->cfg.delay_ms;
    if (!n.howl_on && h->cfg.howl_on) {
        memset(h->notch, 0, sizeof(h->notch));
        h->cand_run = 0;
    }
    h->cfg = n;
    if (reset) eh_reset_aec(h);
    if (resync) h->synced = 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// Reference timeline

void eh_ref_write(echo_howl_t *h, const int16_t *x, int n)
{
    uint32_t w = h->wr;
    for (int i = 0; i < n; i++) h->ring[(w + (uint32_t)i) & (EH_RING - 1)] = x[i];
    h->wr = w + (uint32_t)n;
}

int eh_ref_take(echo_howl_t *h, int16_t *ref, int n, int ahead)
{
    uint32_t wr = h->wr;
    if (wr == h->wr_seen) {
        if (h->idle < EH_IDLE_FRAMES) h->idle++;
    } else {
        h->idle = 0;
    }
    h->wr_seen = wr;
    if (h->idle >= EH_IDLE_FRAMES) {
        memset(ref, 0, (size_t)n * sizeof(int16_t));
        h->synced = 0;
        return 0;
    }
    if (ahead < 0) ahead = 0;
    if (ahead > n) ahead = n;
    uint32_t wpos = wr + (uint32_t)ahead;         // where the headphone side would be now
    uint32_t L = (uint32_t)(h->cfg.delay_ms * (EH_FS / 1000.0f) + 0.5f);
    uint32_t want = wpos - L - (uint32_t)n;       // first sample of this frame's reference
    if (!h->synced) {
        h->rd = want;
        h->synced = 1;
        h->st.resyncs++;
    } else {
        int32_t off = (int32_t)(h->rd - want);
        if (off < h->st.off_min) h->st.off_min = off;
        if (off > h->st.off_max) h->st.off_max = off;
        if (off > EH_SYNC_TOL || off < -EH_SYNC_TOL) {
            h->rd = want;
            h->st.resyncs++;
        }
    }
    for (int i = 0; i < n; i++) {
        uint32_t p = h->rd + (uint32_t)i;
        int32_t back = (int32_t)(wr - p);         // samples between it and the write point
        if (back <= 0 || back > EH_RING) {
            ref[i] = 0;
            h->st.underruns++;
        } else {
            ref[i] = h->ring[p & (EH_RING - 1)];
        }
    }
    h->rd += (uint32_t)n;
    return 1;
}

// ---------------------------------------------------------------------------------------------------------------------
// AEC on one block of EH_B samples. d: mic in, output out; r: reference.

static void adjust_prop(const echo_howl_t *h, int P, float *prop)
{
    float max_sum = 1.0f, prop_sum = 1.0f;
    for (int p = 0; p < P; p++) {
        float t = 1.0f;
        for (int k = 0; k < EH_K; k++) t += h->Wr[p][k] * h->Wr[p][k] + h->Wi[p][k] * h->Wi[p][k];
        prop[p] = sqrtf(t);
        if (prop[p] > max_sum) max_sum = prop[p];
    }
    for (int p = 0; p < P; p++) {
        prop[p] += 0.1f * max_sum;
        prop_sum += prop[p];
    }
    for (int p = 0; p < P; p++) prop[p] = 0.99f * prop[p] / prop_sum;
}

static void aec_block(echo_howl_t *h, float *d, const float *r)
{
    const int P = h->cfg.parts;
    float *e = h->se, *yz = h->sy;              // zero-padded error and echo estimate
    float *Er = h->Er, *Ei = h->Ei, *Yr = h->Yr, *Yi = h->Yi, *Rf = h->Rf, *Yf = h->Yf, *mu = h->mu;

    // 1. reference spectrum of the last EH_N samples, newest partition
    memmove(h->xt, h->xt + EH_B, (EH_N - EH_B) * sizeof(float));
    memcpy(h->xt + EH_N - EH_B, r, EH_B * sizeof(float));
    h->xpos = (h->xpos + EH_PMAX - 1) % EH_PMAX;
    fft2_real(h, h->xt, NULL, h->Xr[h->xpos], h->Xi[h->xpos], NULL, NULL);

    // 2. echo estimates of both filters: the last EH_B samples of IFFT(sum W_p X_p), one inverse FFT for the two
    float *Fyr = h->gr, *Fyi = h->gi;
    for (int k = 0; k < EH_K; k++) { Yr[k] = 0.0f; Yi[k] = 0.0f; Fyr[k] = 0.0f; Fyi[k] = 0.0f; }
    for (int p = 0; p < P; p++) {
        int x = (h->xpos + p) % EH_PMAX;
        const float *xr = h->Xr[x], *xi = h->Xi[x], *wr = h->Wr[p], *wi = h->Wi[p], *fr = h->Fr[p], *fi = h->Fi[p];
        for (int k = 0; k < EH_K; k++) {
            Yr[k] += wr[k] * xr[k] - wi[k] * xi[k];
            Yi[k] += wr[k] * xi[k] + wi[k] * xr[k];
            Fyr[k] += fr[k] * xr[k] - fi[k] * xi[k];
            Fyi[k] += fr[k] * xi[k] + fi[k] * xr[k];
        }
    }
    ifft2_real(h, Yr, Yi, Fyr, Fyi);    // h->fr: background, h->fi: foreground

    // 3. errors and block powers
    float Sdd = 0, See = 0, Syy = 0, Sxx = 0, Sey = 0, Sff = 0, Dbf = 0, Sfy = 0;
    float *ef = h->bf;                  // foreground error (the output)
    for (int i = 0; i < EH_N - EH_B; i++) { e[i] = 0.0f; yz[i] = 0.0f; }
    for (int i = 0; i < EH_B; i++) {
        float y = h->fr[EH_N - EH_B + i], yf = h->fi[EH_N - EH_B + i];
        float ee = d[i] - y, eff = d[i] - yf;
        e[EH_N - EH_B + i] = ee;
        yz[EH_N - EH_B + i] = y;
        ef[i] = eff;
        Sdd += d[i] * d[i];
        See += ee * ee;
        Syy += y * y;
        Sxx += r[i] * r[i];
        Sey += ee * y;
        Sff += eff * eff;
        Sfy += yf * yf;
        Dbf += (eff - ee) * (eff - ee);
    }

    // two-path logic (Speex mdf.c): is the background significantly better (take it) or worse (give it back)?
    h->Davg1 = 0.6f * h->Davg1 + 0.4f * (Sff - See);
    h->Davg2 = 0.85f * h->Davg2 + 0.15f * (Sff - See);
    h->Dvar1 = 0.36f * h->Dvar1 + 0.16f * Sff * Dbf;
    h->Dvar2 = 0.7225f * h->Dvar2 + 0.0225f * Sff * Dbf;
    float dd = Sff - See;
    int take = dd * fabsf(dd) > Sff * Dbf || h->Davg1 * fabsf(h->Davg1) > 0.5f * h->Dvar1 ||
               h->Davg2 * fabsf(h->Davg2) > 0.25f * h->Dvar2;
    if (take) {
        memcpy(h->Fr, h->Wr, sizeof(h->Fr));
        memcpy(h->Fi, h->Wi, sizeof(h->Fi));
        h->Davg1 = h->Davg2 = h->Dvar1 = h->Dvar2 = 0.0f;
        for (int i = 0; i < EH_B; i++) {    // cross-fade to the new filter's output over the block
            float a = (float)(i + 1) / EH_B;
            ef[i] = (1.0f - a) * ef[i] + a * e[EH_N - EH_B + i];
        }
        Sff = 0.0f;
        for (int i = 0; i < EH_B; i++) Sff += ef[i] * ef[i];
        Sfy = Syy;
        h->st.fg_updates++;
    } else if (-dd * fabsf(dd) > 4.0f * Sff * Dbf || -h->Davg1 * fabsf(h->Davg1) > 4.0f * h->Dvar1 ||
               -h->Davg2 * fabsf(h->Davg2) > 4.0f * h->Dvar2) {
        memcpy(h->Wr, h->Fr, sizeof(h->Wr));
        memcpy(h->Wi, h->Fi, sizeof(h->Wi));
        for (int i = 0; i < EH_B; i++) {    // adapt from the foreground's error from now on
            e[EH_N - EH_B + i] = ef[i];
            yz[EH_N - EH_B + i] = d[i] - ef[i];
        }
        See = Sff;
        Syy = Sfy;
        Sey = 0.0f;
        for (int i = 0; i < EH_B; i++) Sey += ef[i] * (d[i] - ef[i]);
        h->Davg1 = h->Davg2 = h->Dvar1 = h->Dvar2 = 0.0f;
        h->st.bg_resets++;
    }

    // divergence guard: an output louder than the input is not let out; a background clearly louder is halved
    int pass = Sff > Sdd;
    if (See > 4.0f * Sdd + EH_B * 100.0f) {
        for (int p = 0; p < P; p++)
            for (int k = 0; k < EH_K; k++) { h->Wr[p][k] *= 0.5f; h->Wi[p][k] *= 0.5f; }
        h->st.diverged++;
        if (++h->div_run >= 20) {      // 150 ms of it: start over
            eh_reset_aec(h);
            h->div_run = 0;
            h->st.resets++;
            for (int i = 0; i < EH_B; i++) d[i] = pass ? d[i] : ef[i];
            return;
        }
    } else {
        h->div_run = 0;
    }

    // double talk: more at the mic than the far end's echo and the noise explain
    if (h->nfloor <= 0.0f || Sdd < h->nfloor) h->nfloor = Sdd;
    else h->nfloor *= 1.002f;
    int far = Sxx > EH_B * 1000.0f;
    int dt = 0;
    if (h->adapted && far) {
        dt = Sdd > EH_DT_K * Sxx * h->g_echo + EH_DT_N * h->nfloor + EH_B * 100.0f;
        if (dt && ++h->dt_run > EH_DT_ESCAPE) dt = 0;
        if (!dt) h->dt_run = 0;
    }
    if (dt) h->st.dt_blocks++;
    else if (far) h->g_echo += 0.05f * (Sfy / Sxx - h->g_echo);

    // 4. spectra of the error and the echo estimate (one FFT)
    fft2_real(h, e, yz, Er, Ei, Yr, Yi);
    const float ss = 0.35f / (float)P;
    float Pey = 0.0f, Pyy = 0.0f;
    const float *xr0 = h->Xr[h->xpos], *xi0 = h->Xi[h->xpos];
    for (int k = 0; k < EH_K; k++) {
        float xf = xr0[k] * xr0[k] + xi0[k] * xi0[k];
        h->pw[k] = (1.0f - ss) * h->pw[k] + 1.0f + ss * xf;
        Rf[k] = Er[k] * Er[k] + Ei[k] * Ei[k];
        Yf[k] = Yr[k] * Yr[k] + Yi[k] * Yi[k];
        float eh = Rf[k] - h->Eh[k], yh = Yf[k] - h->Yh[k];
        Pey += eh * yh;
        Pyy += yh * yh;
        h->Eh[k] = (1.0f - SPEC_AVG) * h->Eh[k] + SPEC_AVG * Rf[k];
        h->Yh[k] = (1.0f - SPEC_AVG) * h->Yh[k] + SPEC_AVG * Yf[k];
    }

    // 5. leak of the echo into the error (linear regression of the power spectra), recursive
    Pyy = sqrtf(Pyy);
    Pey = Pyy > 0.0f ? Pey / Pyy : 0.0f;
    float See1 = See + 1.0f;
    float t = BETA0 * Syy;
    if (t > BETA_MAX * See1) t = BETA_MAX * See1;
    float alpha = t / See1;
    if (dt) alpha = 0.0f;
    h->Pey = (1.0f - alpha) * h->Pey + alpha * Pey;
    h->Pyy = (1.0f - alpha) * h->Pyy + alpha * Pyy;
    if (h->Pyy < 1.0f) h->Pyy = 1.0f;
    if (h->Pey < MIN_LEAK * h->Pyy) h->Pey = MIN_LEAK * h->Pyy;
    if (h->Pey > h->Pyy) h->Pey = h->Pyy;
    h->leak = h->Pey / h->Pyy;

    float RER = (0.0001f * Sxx + 3.0f * h->leak * Syy) / See1;
    float lo = Sey * Sey / (1.0f + See * Syy);
    if (RER < lo) RER = lo;
    if (RER > 0.5f) RER = 0.5f;

    if (!h->adapted && h->sum_adapt > (float)P && h->leak * Syy > 0.03f * Syy) h->adapted = 1;

    // 6. step per bin and the update, shared among the partitions by their energy
    if (dt) {
        for (int k = 0; k < EH_K; k++) mu[k] = 0.0f;
    } else if (h->adapted) {
        for (int k = 0; k < EH_K; k++) {
            float rr = h->leak * Yf[k], ee = Rf[k] + 1.0f;
            if (rr > 0.5f * ee) rr = 0.5f * ee;
            rr = 0.7f * rr + 0.3f * RER * ee;
            mu[k] = rr / (ee * (h->pw[k] + 10.0f));
        }
    } else {
        float rate = 0.0f;
        if (Sxx > EH_B * 1000.0f) {
            float tt = 0.25f * Sxx;
            if (tt > 0.25f * See) tt = 0.25f * See;
            rate = tt / See1;
        }
        for (int k = 0; k < EH_K; k++) mu[k] = rate / (h->pw[k] + 10.0f);
        h->sum_adapt += rate;
    }
    float prop[EH_PMAX];
    adjust_prop(h, P, prop);
    for (int p = 0; p < P; p++) {
        int x = (h->xpos + p) % EH_PMAX;
        const float *xr = h->Xr[x], *xi = h->Xi[x];
        float *wr = h->Wr[p], *wi = h->Wi[p];
        for (int k = 0; k < EH_K; k++) {
            float g = prop[p] * mu[k];
            wr[k] += g * (xr[k] * Er[k] + xi[k] * Ei[k]);
            wi[k] += g * (xr[k] * Ei[k] - xi[k] * Er[k]);
        }
    }
    // gradient constraint, two partitions per block in turn: taps EH_B .. EH_N-1 back to zero
    {
        int a = h->cpart % P, b = (h->cpart + 1) % P;
        int two = P > 1;
        ifft2_real(h, h->Wr[a], h->Wi[a], two ? h->Wr[b] : NULL, two ? h->Wi[b] : NULL);
        float *ta = h->gr, *tb = h->gi;
        for (int i = 0; i < EH_N; i++) {
            ta[i] = i < EH_B ? h->fr[i] : 0.0f;
            tb[i] = i < EH_B ? h->fi[i] : 0.0f;
        }
        if (two) fft2_real(h, ta, tb, h->Wr[a], h->Wi[a], h->Wr[b], h->Wi[b]);
        else fft2_real(h, ta, NULL, h->Wr[a], h->Wi[a], NULL, NULL);
        h->cpart = (h->cpart + 2) % P;
    }

    // 7. stats and the residual echo gain
    if (Sxx > EH_B * 1000.0f) {
        h->st.sum_d += Sdd;
        h->st.sum_e += pass ? Sdd : Sff;
        h->st.sum_y += Syy;
        h->st.ref_blocks++;
        float er = 10.0f * log10f((Sdd + 1.0f) / ((pass ? Sdd : Sff) + 1.0f));
        h->erle_db += 0.02f * (er - h->erle_db);
    }
    float g0 = h->res_g, g1 = 1.0f;
    if (h->adapted && h->cfg.res_db > 0.0f) {
        float gmin = powf(10.0f, -h->cfg.res_db / 20.0f);
        float out = pass ? Sdd : Sff;
        g1 = 1.0f - 2.0f * h->leak * Sfy / (out + 1.0f);
        if (g1 < gmin) g1 = gmin;
        if (g1 > 1.0f) g1 = 1.0f;
    }
    if (g1 > g0) g1 = g0 + 0.3f * (g1 - g0);    // attack at once, release over a few blocks
    h->res_g = g1;
    for (int i = 0; i < EH_B; i++) {
        float g = g0 + (g1 - g0) * (float)(i + 1) / EH_B;
        float v = pass ? d[i] : ef[i];
        d[i] = v * g;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Howl detector and notches

static void notch_set(eh_notch_t *q)
{
    float c[5];
    eh_notch_coefs(q->f, q->depth, EH_NOTCH_Q, c);
    q->b0 = c[0]; q->b1 = c[1]; q->b2 = c[2]; q->a1 = c[3]; q->a2 = c[4];
}

static void howl_hit(echo_howl_t *h, float f)
{
    eh_notch_t *q = NULL;
    for (int i = 0; i < EH_NOTCH_MAX; i++) {
        eh_notch_t *c = &h->notch[i];
        if (c->on && fabsf(c->f - f) < f / EH_NOTCH_Q) { q = c; break; }
    }
    h->st.howls++;
    h->st.last_howl_hz = f;
    if (q) {
        float t = (q->depth > q->target ? q->depth : q->target) + EH_NOTCH_STEP_DB;
        q->target = t < h->cfg.howl_db ? t : h->cfg.howl_db;
        q->idle_s = 0.0f;
        return;
    }
    for (int i = 0; i < EH_NOTCH_MAX; i++) {
        eh_notch_t *c = &h->notch[i];
        if (!c->on) { q = c; break; }
        if (!q || c->depth < q->depth) q = c;
    }
    memset(q, 0, sizeof(*q));
    q->on = 1;
    q->f = f;
    q->target = EH_NOTCH_START_DB < h->cfg.howl_db ? EH_NOTCH_START_DB : h->cfg.howl_db;
    q->depth = 0.0f;
}

static void howl_detect(echo_howl_t *h, const int16_t *buf, int n)
{
    memmove(h->hb, h->hb + n, (EH_HN - n) * sizeof(float));
    for (int i = 0; i < n; i++) h->hb[EH_HN - n + i] = (float)buf[i];
    float *re = h->fr, *im = h->fi, *P = h->gr;
    for (int i = 0; i < EH_HN; i++) { re[i] = h->hb[i] * h->hann[i]; im[i] = 0.0f; }
    fft(h, re, im, EH_HN, 1);       // the unscaled direction (same power for a real input): a sine of amplitude A
                                    // peaks at (A * EH_HN / 4)^2
    for (int k = 0; k < EH_HK; k++) P[k] = re[k] * re[k] + im[k] * im[k];

    const int kl = (int)(EH_HOWL_F_LO * EH_HN / EH_FS), kh = (int)(EH_HOWL_F_HI * EH_HN / EH_FS);
    int kmax = kl;
    float mean = 0.0f;
    for (int k = kl; k <= kh; k++) {
        mean += P[k];
        if (P[k] > P[kmax]) kmax = k;
    }
    mean /= (float)(kh - kl + 1);
    float pk = P[kmax];
    const float full = (32768.0f * EH_HN / 4.0f) * (32768.0f * EH_HN / 4.0f);
    int cand = 0;
    if (kmax > kl && kmax < kh && pk > full * powf(10.0f, EH_HOWL_MIN_DBFS / 10.0f) &&
        pk > mean * powf(10.0f, h->cfg.howl_th_db / 10.0f)) {
        float nb = 0.0f;        // the highest peak one F0 (93..400 Hz) away
        int d0 = 3, d1 = (int)(400.0f * EH_HN / EH_FS);
        for (int d = d0; d <= d1; d++) {
            if (kmax - d >= 1 && P[kmax - d] > nb) nb = P[kmax - d];
            if (kmax + d < EH_HK && P[kmax + d] > nb) nb = P[kmax + d];
        }
        cand = pk > nb * powf(10.0f, EH_PNPR_DB / 10.0f);
    }
    if (!cand) {
        h->cand_run = 0;
        h->cand_bin = -1;
        return;
    }
    if (h->cand_bin >= 0 && kmax - h->cand_bin <= 1 && h->cand_bin - kmax <= 1) h->cand_run++;
    else h->cand_run = 1;
    h->cand_bin = kmax;
    if (h->cand_run < EH_HOWL_FRAMES) return;
    h->cand_run = 0;
    float a = logf(P[kmax - 1] + 1.0f), b = logf(pk + 1.0f), c = logf(P[kmax + 1] + 1.0f);
    float den = a - 2.0f * b + c, delta = den < 0.0f ? 0.5f * (a - c) / den : 0.0f;
    if (delta > 0.5f) delta = 0.5f;
    if (delta < -0.5f) delta = -0.5f;
    howl_hit(h, ((float)kmax + delta) * EH_FS / EH_HN);
}

static void notches_run(echo_howl_t *h, int16_t *buf, int n)
{
    float dt = (float)n / EH_FS;
    for (int i = 0; i < EH_NOTCH_MAX; i++) {
        eh_notch_t *q = &h->notch[i];
        if (!q->on) continue;
        q->idle_s += dt;
        if (q->idle_s > EH_NOTCH_HOLD_S) q->target = 0.0f;
        float was = q->depth;
        if (q->depth < q->target) q->depth = q->target;
        else if (q->depth > q->target) {
            q->depth -= EH_NOTCH_REL_DB_S * dt;
            if (q->depth < q->target) q->depth = q->target;
        }
        if (q->depth <= 0.0f && q->target <= 0.0f) { q->on = 0; continue; }
        if (q->depth != was) notch_set(q);
        for (int j = 0; j < n; j++) {
            float x = (float)buf[j];
            float y = q->b0 * x + q->z1;
            q->z1 = q->b1 * x - q->a1 * y + q->z2;
            q->z2 = q->b2 * x - q->a2 * y;
            if (y > 32767.0f) y = 32767.0f;
            if (y < -32768.0f) y = -32768.0f;
            buf[j] = (int16_t)lrintf(y);
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------

void eh_process(echo_howl_t *h, int16_t *buf, const int16_t *ref, int have_ref, int n)
{
    if (n <= 0 || n > EH_MAX_FRAME || n % EH_B) return;
    h->st.frames++;
    if (h->cfg.aec_on && ref && have_ref) {
        float *d = h->bd, *r = h->br;
        for (int b = 0; b < n; b += EH_B) {
            for (int i = 0; i < EH_B; i++) { d[i] = (float)buf[b + i]; r[i] = (float)ref[b + i]; }
            aec_block(h, d, r);
            h->st.blocks++;
            for (int i = 0; i < EH_B; i++) {
                float v = d[i];
                if (v > 32767.0f) v = 32767.0f;
                if (v < -32768.0f) v = -32768.0f;
                buf[b + i] = (int16_t)lrintf(v);
            }
        }
    } else if (h->cfg.aec_on && h->res_g < 1.0f) {
        h->res_g = 1.0f;    // headphones idle: nothing to suppress
    }
    if (h->cfg.howl_on) {
        howl_detect(h, buf, n);
        notches_run(h, buf, n);
    }
}

float eh_erle_db(const echo_howl_t *h) { return h->erle_db; }

int eh_notches(const echo_howl_t *h, float *f, float *depth, int max)
{
    int c = 0;
    for (int i = 0; i < EH_NOTCH_MAX && c < max; i++) {
        if (!h->notch[i].on) continue;
        if (f) f[c] = h->notch[i].f;
        if (depth) depth[c] = h->notch[i].depth;
        c++;
    }
    return c;
}
