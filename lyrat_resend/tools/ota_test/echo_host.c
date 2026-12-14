// PC side of the echo and howl control (plan u1-audio-fix goal 004): the firmware's main/echo_howl.c on whole signals,
// for tools/dsp/echo_offline.py and tools/tests/test_echo_howl.py.
#include <stdlib.h>
#include <string.h>
#include "echo_howl.h"

#define EXPORT __declspec(dllexport)

// cfg[7]: aec_on delay_ms parts res_db howl_on howl_db howl_th_db
static void cfg_from(eh_cfg_t *c, const float *v)
{
    c->aec_on = v[0] != 0.0f;
    c->delay_ms = v[1];
    c->parts = (int)v[2];
    c->res_db = v[3];
    c->howl_on = v[4] != 0.0f;
    c->howl_db = v[5];
    c->howl_th_db = v[6];
}

EXPORT int host_eh_size(void) { return (int)sizeof(echo_howl_t); }

EXPORT void host_eh_defaults(float *v)
{
    eh_cfg_t c;
    eh_defaults(&c);
    v[0] = (float)c.aec_on; v[1] = c.delay_ms; v[2] = (float)c.parts; v[3] = c.res_db;
    v[4] = (float)c.howl_on; v[5] = c.howl_db; v[6] = c.howl_th_db;
}

EXPORT void host_eh_init(echo_howl_t *h, const float *v)
{
    eh_cfg_t c;
    cfg_from(&c, v);
    eh_init(h, &c);
}

EXPORT void host_eh_apply(echo_howl_t *h, const float *v)
{
    eh_cfg_t c;
    cfg_from(&c, v);
    eh_apply(h, &c);
}

// count samples in frames of n. ref: the headphone signal on the same timeline as mic (NULL: none). write[f] != 0:
// the headphone side wrote frame f (NULL: every frame) - a stalled side writes nothing. Per frame out:
// fs[f*5 + 0..4] = erle_db, leak, res_g, active notches, have_ref.
EXPORT void host_eh_run(echo_howl_t *h, const int16_t *mic, const int16_t *ref, const unsigned char *write, int16_t *out,
                        int count, int n, float *fs)
{
    int16_t rb[EH_MAX_FRAME];
    for (int f = 0; (f + 1) * n <= count; f++) {
        int have = 0;
        if (ref) {
            if (!write || write[f]) eh_ref_write(h, ref + f * n, n);
            have = eh_ref_take(h, rb, n, 0);
        }
        memcpy(out + f * n, mic + f * n, (size_t)n * sizeof(int16_t));
        eh_process(h, out + f * n, ref ? rb : NULL, have, n);
        if (fs) {
            fs[f * 5 + 0] = eh_erle_db(h);
            fs[f * 5 + 1] = h->leak;
            fs[f * 5 + 2] = h->res_g;
            fs[f * 5 + 3] = (float)eh_notches(h, NULL, NULL, EH_NOTCH_MAX);
            fs[f * 5 + 4] = (float)have;
        }
    }
}

// u[8] = frames blocks resyncs underruns diverged resets howls adapted; d[4] = sum_d sum_e sum_y last_howl_hz
EXPORT void host_eh_stats(const echo_howl_t *h, unsigned *u, double *d)
{
    u[0] = h->st.frames; u[1] = h->st.blocks; u[2] = h->st.resyncs; u[3] = h->st.underruns;
    u[4] = h->st.diverged; u[5] = h->st.resets; u[6] = h->st.howls; u[7] = (unsigned)h->adapted;
    d[0] = h->st.sum_d; d[1] = h->st.sum_e; d[2] = h->st.sum_y; d[3] = h->st.last_howl_hz;
}

EXPORT int host_eh_notches(const echo_howl_t *h, float *f, float *depth)
{
    return eh_notches(h, f, depth, EH_NOTCH_MAX);
}

EXPORT void host_eh_notch_coefs(float f, float depth, float q, float *c) { eh_notch_coefs(f, depth, q, c); }
