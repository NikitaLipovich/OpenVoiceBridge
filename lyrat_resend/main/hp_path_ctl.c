// Glue of the headphone path on U1, see hp_path_ctl.h (plan u1-audio-fix goal 005).
#include "hp_path_ctl.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "hp_path.h"
#include "tune_params.h"
#include "u1_audio.h"

static hp_cfg_t s_cfg;
static hp_state_t s_st;
static int16_t s_mono[256];
static int s_tp_amp = -1;
static volatile bool s_clear_req;
static volatile int s_ch;           // 0 both slots, 1 left only, 2 right only (005 #001: which ear clicks)

static const char *amp_name(int a) { return a == HP_AMP_TDA1308 ? "tda1308" : "nhpt"; }

// Appliers run in the console task; the audio task reads s_cfg per frame (words written at once).
static float ap_on(float v)
{
    s_cfg.on = v != 0.0f;
    u1_audio_vol_in_path(s_cfg.on);
    return s_cfg.on;
}
static float ap_amp(float v) { s_cfg.amp = (int)v == HP_AMP_TDA1308 ? HP_AMP_TDA1308 : HP_AMP_NHPT; return (float)s_cfg.amp; }
static float ap_ceil_n(float v) { s_cfg.ceil_db[HP_AMP_NHPT] = v; return v; }
static float ap_ceil_t(float v) { s_cfg.ceil_db[HP_AMP_TDA1308] = v; return v; }
static float ap_dc(float v) { s_cfg.dc_hz = v; return v; }
static float ap_lpf(float v)
{
    if (v > 0.0f && v < 1000.0f) v = 1000.0f;   // 0 = off; below 1 kHz it would cut speech
    s_cfg.lpf_hz = v;
    return v;
}
static float ap_ramp(float v) { s_cfg.ramp_ms = v; return v; }
static float ap_fade(float v) { s_cfg.fade_ms = v; return v; }
static float ap_rel(float v) { s_cfg.rel_ms = v; return v; }
static float ap_dck(float v) { s_cfg.dck = v != 0.0f; return s_cfg.dck; }
static float ap_gate_db(float v) { s_cfg.gate_db = v; return v; }
static float ap_gate_ms(float v) { s_cfg.gate_ms = v; return v; }
static float ap_ch(float v) { s_ch = (int)v; return (float)s_ch; }
static float ap_apll(float v) { return u1_audio_set_apll(v != 0.0f) ? 1.0f : 0.0f; }

void hp_path_start(void)
{
    hp_cfg_t d;
    hp_default_cfg(&d);
    s_cfg = d;
    hp_reset(&s_st);
    hp_stats_clear(&s_st);
    tp_register(&(tp_def_t){.name = "hp_on", .type = TP_BOOL, .min = 0, .max = 1, .step = 1, .def = d.on,
                            .apply = ap_on});
    s_tp_amp = tp_register(&(tp_def_t){.name = "hp_amp", .type = TP_INT, .min = 0, .max = 1, .step = 1,
                                       .def = (float)d.amp, .apply = ap_amp});
    tp_register(&(tp_def_t){.name = "hp_ceil_nhpt", .type = TP_FLOAT, .min = -30, .max = 0, .step = 0.5f,
                            .def = d.ceil_db[HP_AMP_NHPT], .apply = ap_ceil_n});
    tp_register(&(tp_def_t){.name = "hp_ceil_tda", .type = TP_FLOAT, .min = -30, .max = 0, .step = 0.5f,
                            .def = d.ceil_db[HP_AMP_TDA1308], .apply = ap_ceil_t});
    tp_register(&(tp_def_t){.name = "hp_dc_hz", .type = TP_FLOAT, .min = 0, .max = 200, .step = 5, .def = d.dc_hz,
                            .apply = ap_dc});
    tp_register(&(tp_def_t){.name = "hp_lpf_hz", .type = TP_FLOAT, .min = 0, .max = 7500, .step = 250,
                            .def = d.lpf_hz, .apply = ap_lpf});
    tp_register(&(tp_def_t){.name = "hp_ramp_ms", .type = TP_FLOAT, .min = 1, .max = 500, .step = 5,
                            .def = d.ramp_ms, .apply = ap_ramp});
    tp_register(&(tp_def_t){.name = "hp_fade_ms", .type = TP_FLOAT, .min = 0, .max = 50, .step = 1,
                            .def = d.fade_ms, .apply = ap_fade});
    tp_register(&(tp_def_t){.name = "hp_rel_ms", .type = TP_FLOAT, .min = 10, .max = 1000, .step = 10,
                            .def = d.rel_ms, .apply = ap_rel});
    tp_register(&(tp_def_t){.name = "hp_dck", .type = TP_BOOL, .min = 0, .max = 1, .step = 1, .def = d.dck,
                            .apply = ap_dck});
    tp_register(&(tp_def_t){.name = "hp_gate_db", .type = TP_FLOAT, .min = HP_GATE_OFF, .max = -30, .step = 1,
                            .def = d.gate_db, .apply = ap_gate_db});
    tp_register(&(tp_def_t){.name = "hp_gate_ms", .type = TP_FLOAT, .min = 20, .max = 3000, .step = 20,
                            .def = d.gate_ms, .apply = ap_gate_ms});
    // Incident 001: I2S clock source (0 PLL_F160M as before, 1 APLL); switched live for an A/B by ear,
    // nosave (005 #003): a reset always brings the old clock back
    tp_register(&(tp_def_t){.name = "hp_apll", .type = TP_BOOL, .min = 0, .max = 1, .step = 1, .def = 0,
                            .flags = TP_NOSAVE, .apply = ap_apll});
    // Incident 001: the sound in one slot only, the other zeros (does a click follow the signal or stay in one ear)
    tp_register(&(tp_def_t){.name = "hp_ch", .type = TP_INT, .min = 0, .max = 2, .step = 1, .def = 0,
                            .flags = TP_NOSAVE, .apply = ap_ch});
}

void hp_path_run(const int16_t *mono, int16_t *stereo, size_t n, bool first, size_t real)
{
    if (s_clear_req) {
        s_clear_req = false;
        hp_stats_clear(&s_st);
    }
    const int16_t *src = mono;
    if (s_cfg.on && n <= sizeof(s_mono) / sizeof(s_mono[0])) {
        hp_process(&s_st, &s_cfg, mono, s_mono, n, u1_audio_vol_db(), first, real);
        src = s_mono;
    }
    int ch = s_ch;
    for (size_t i = 0; i < n; i++) {
        stereo[i * 2] = ch == 2 ? 0 : src[i];
        stereo[i * 2 + 1] = ch == 1 ? 0 : src[i];
    }
}

bool hp_path_cmd(const char *args, char *out, size_t cap)
{
    char w[16] = {0};
    sscanf(args ? args : "", "%15s", w);
    if (strcmp(w, "nhpt") == 0 || strcmp(w, "tda1308") == 0) {
        tp_set(s_tp_amp, strcmp(w, "nhpt") == 0 ? (float)HP_AMP_NHPT : (float)HP_AMP_TDA1308);
    } else if (strcmp(w, "clear") == 0) {
        s_clear_req = true;
    } else if (w[0]) {
        snprintf(out, cap, "hpa: use hpa [nhpt|tda1308|clear]");
        return false;
    }
    float ceil = s_cfg.ceil_db[s_cfg.amp == HP_AMP_TDA1308 ? HP_AMP_TDA1308 : HP_AMP_NHPT];
    snprintf(out, cap,
             "hpa amp=%s ceil=%.1f on=%d vol=%.1f dc=%.0f lpf=%.0f ramp=%.0f fade=%.0f rel=%.0f dck=%d gate=%.0f/%.0f apll=%d ch=%d"
             " | frames=%lu starts=%lu tails=%lu peak=%.1f lim=%lu gr_min=%.1f clamps=%lu spikes=%lu gated=%lu",
             amp_name(s_cfg.amp), (double)ceil, s_cfg.on, (double)u1_audio_vol_db(), (double)s_cfg.dc_hz,
             (double)s_cfg.lpf_hz, (double)s_cfg.ramp_ms, (double)s_cfg.fade_ms, (double)s_cfg.rel_ms, s_cfg.dck,
             (double)s_cfg.gate_db, (double)s_cfg.gate_ms, (int)tp_value(tp_find("hp_apll")), s_ch,
             (unsigned long)s_st.frames, (unsigned long)s_st.starts, (unsigned long)s_st.tails,
             (double)(20.0f * log10f(s_st.peak_out + 1e-9f)), (unsigned long)s_st.lim_samples,
             (double)(20.0f * log10f(s_st.min_gr)), (unsigned long)s_st.clamps, (unsigned long)s_st.spikes,
             (unsigned long)s_st.gated);
    return true;
}
