// PC side of the microphone path toward the phone (plan u1-audio-fix goal 003): the firmware's main/ul_gain.c on whole
// signals, for tools/bench/ulgain.py. The middle of the chain (main.c's LPF, NS) is the caller's: pre and post are
// separate calls.
#include <math.h>
#include <string.h>
#include "ul_gain.h"

#define EXPORT __declspec(dllexport)

EXPORT int host_ul_size(void) { return (int)sizeof(ul_gain_t); }

EXPORT void host_ul_init(ul_gain_t *u, const ul_gain_cfg_t *c) { ul_gain_init(u, c); }
EXPORT void host_ul_apply(ul_gain_t *u, const ul_gain_cfg_t *c) { ul_gain_apply(u, c); }
EXPORT void host_ul_defaults(ul_gain_cfg_t *c) { ul_gain_defaults(c); }
EXPORT void host_ul_hpf_coefs(float fc, int *q) { ul_gain_hpf_coefs(fc, (int32_t *)q); }

// count samples in whole frames of n, in place
EXPORT void host_ul_pre(ul_gain_t *u, int16_t *x, int count, int n)
{
    for (int f = 0; f * n + n <= count; f++) ul_gain_pre(u, x + f * n, n);
}

// per frame: gain in use at its end (dB, with the scale), speech flag of the frame judged, guard flag
EXPORT void host_ul_post(ul_gain_t *u, int16_t *x, int count, int n, float *gain_db, int *speech, int *lim)
{
    for (int f = 0; f * n + n <= count; f++) {
        uint32_t lf = u->agc.lim_frames;
        ul_gain_post(u, x + f * n, n);
        gain_db[f] = call_agc_gain_db(&u->agc) + 20.0f * log10f(u->k);
        speech[f] = u->agc.last_speech;
        lim[f] = u->agc.lim_frames != lf;
    }
}

EXPORT void host_ul_stats(ul_gain_t *u, ul_gain_stats_t *s) { ul_gain_stats_take(u, s); }
EXPORT unsigned host_ul_clips(const ul_gain_t *u) { return u->clips; }
