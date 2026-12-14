// PC side of the headphone path (plan u1-audio-fix goal 005): the firmware's main/hp_path.c behind a flat API for
// ctypes, used by tools/tests/test_hp_path.py and tools/dsp/hp_offline.py.
#include "hp_path.h"

#define EXPORT __declspec(dllexport)

static hp_cfg_t s_cfg;
static hp_state_t s_st;

EXPORT void hph_init(void)
{
    hp_default_cfg(&s_cfg);
    hp_reset(&s_st);
    hp_stats_clear(&s_st);
}

EXPORT void hph_cfg(int on, int amp, float ceil_nhpt, float ceil_tda, float dc_hz, float lpf_hz, float ramp_ms,
                    float fade_ms, float rel_ms, int dck)
{
    s_cfg.on = on != 0;
    s_cfg.amp = amp;
    s_cfg.ceil_db[HP_AMP_NHPT] = ceil_nhpt;
    s_cfg.ceil_db[HP_AMP_TDA1308] = ceil_tda;
    s_cfg.dc_hz = dc_hz;
    s_cfg.lpf_hz = lpf_hz;
    s_cfg.ramp_ms = ramp_ms;
    s_cfg.fade_ms = fade_ms;
    s_cfg.rel_ms = rel_ms;
    s_cfg.dck = dck != 0;
}

EXPORT void hph_gate(float gate_db, float gate_ms)
{
    s_cfg.gate_db = gate_db;
    s_cfg.gate_ms = gate_ms;
}

// cfg_out: on, amp, ceil_nhpt, ceil_tda, dc_hz, lpf_hz, ramp_ms, fade_ms, rel_ms, dck, gate_db, gate_ms
EXPORT void hph_get_cfg(float *o)
{
    o[0] = s_cfg.on; o[1] = (float)s_cfg.amp; o[2] = s_cfg.ceil_db[0]; o[3] = s_cfg.ceil_db[1]; o[4] = s_cfg.dc_hz;
    o[5] = s_cfg.lpf_hz; o[6] = s_cfg.ramp_ms; o[7] = s_cfg.fade_ms; o[8] = s_cfg.rel_ms; o[9] = s_cfg.dck;
    o[10] = s_cfg.gate_db; o[11] = s_cfg.gate_ms;
}

EXPORT void hph_process(const short *in, short *out, int n, float vol_db, int first, int real)
{
    hp_process(&s_st, &s_cfg, in, out, (size_t)n, vol_db, first != 0, (size_t)real);
}

// u: frames, lim_samples, clamps, spikes, starts, tails, gated; f: peak_out, min_gr
EXPORT void hph_stats(unsigned *u, float *f)
{
    u[0] = s_st.frames; u[1] = s_st.lim_samples; u[2] = s_st.clamps; u[3] = s_st.spikes; u[4] = s_st.starts;
    u[5] = s_st.tails; u[6] = s_st.gated;
    f[0] = s_st.peak_out; f[1] = s_st.min_gr;
}

EXPORT int hph_delay(void) { return HP_LA + 1; }
