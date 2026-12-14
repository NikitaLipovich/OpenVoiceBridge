// Glue of the microphone path toward the phone (plan u1-audio-fix goal 003). See ul_gain_ctl.h and ul_gain.h.
#include "ul_gain_ctl.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "tune_params.h"
#include "ul_gain.h"

#define UL_LOG_FRAMES   200     // 3 s of 15 ms frames

static const char *TAG = "UL";

// The console task writes s_cfg and bumps s_gen; mic_rx_task copies it and applies it at the next frame.
static ul_gain_cfg_t s_cfg;
static volatile uint32_t s_gen;
static volatile int s_on = 1;
static volatile int s_reset_req;

// Owned by mic_rx_task.
static ul_gain_t s_ul;
static uint32_t s_seen;
static int s_was_on;
static uint32_t s_frames;
static ul_gain_stats_t s_log;       // the window of the log line

// "ula": its own window, taken from mic_rx_task's frames under a tiny protocol: the task adds, the console reads
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static ul_gain_stats_t s_win;
static int s_win_have;

#define APPLY_F(fn, field)                                  \
    static float fn(float v)                                \
    {                                                       \
        s_cfg.field = v;                                    \
        s_gen++;                                            \
        return v;                                           \
    }
APPLY_F(apply_hpf, hpf_hz)
APPLY_F(apply_target, target_db)
APPLY_F(apply_gain, gain_db)
APPLY_F(apply_max, max_db)
APPLY_F(apply_min, min_db)
APPLY_F(apply_lim, lim_db)
APPLY_F(apply_test, test_db)

static float apply_agc(float v)
{
    s_cfg.agc_on = v != 0.0f;
    s_gen++;
    return (float)s_cfg.agc_on;
}

static float apply_on(float v)
{
    s_on = v != 0.0f;
    return (float)s_on;
}

void ul_gain_start(void)
{
    ul_gain_cfg_t d;
    ul_gain_defaults(&d);
    s_cfg = d;
    ul_gain_init(&s_ul, &s_cfg);
    // Registered after the state exists: tp_register applies the saved value at once.
    tp_register(&(tp_def_t){.name = "ul_on", .type = TP_BOOL, .min = 0, .max = 1, .step = 1, .def = 1,
                            .apply = apply_on});
    tp_register(&(tp_def_t){.name = "ul_hpf_hz", .type = TP_FLOAT, .min = 0, .max = 400, .step = 10,
                            .def = d.hpf_hz, .apply = apply_hpf});
    tp_register(&(tp_def_t){.name = "ul_agc", .type = TP_BOOL, .min = 0, .max = 1, .step = 1, .def = (float)d.agc_on,
                            .apply = apply_agc});
    tp_register(&(tp_def_t){.name = "ul_target_db", .type = TP_FLOAT, .min = -30, .max = -12, .step = 0.5f,
                            .def = d.target_db, .apply = apply_target});
    tp_register(&(tp_def_t){.name = "ul_gain_db", .type = TP_FLOAT, .min = -12, .max = 30, .step = 0.5f,
                            .def = d.gain_db, .apply = apply_gain});
    tp_register(&(tp_def_t){.name = "ul_max_db", .type = TP_FLOAT, .min = 0, .max = 30, .step = 1,
                            .def = d.max_db, .apply = apply_max});
    tp_register(&(tp_def_t){.name = "ul_min_db", .type = TP_FLOAT, .min = -30, .max = 0, .step = 1,
                            .def = d.min_db, .apply = apply_min});
    tp_register(&(tp_def_t){.name = "ul_lim_db", .type = TP_FLOAT, .min = -12, .max = -1, .step = 0.5f,
                            .def = d.lim_db, .apply = apply_lim});
    tp_register(&(tp_def_t){.name = "ul_test_db", .type = TP_FLOAT, .min = -60, .max = 0, .step = 1, .def = 0,
                            .flags = TP_NOSAVE, .apply = apply_test});
    ul_gain_init(&s_ul, &s_cfg);        // the saved values from the start, the AGC at the saved ul_gain_db
    s_seen = s_gen;
    s_was_on = s_on;
    ESP_LOGI(TAG, "uplink path on=%d hpf=%.0f agc=%d target=%.1f gain=%.1f max=%.0f min=%.0f lim=%.1f", s_on,
             (double)s_cfg.hpf_hz, s_cfg.agc_on, (double)s_cfg.target_db, (double)s_cfg.gain_db, (double)s_cfg.max_db,
             (double)s_cfg.min_db, (double)s_cfg.lim_db);
}

bool ul_gain_run_pre(int16_t *buf, size_t n)
{
    if (!s_on) {
        s_was_on = 0;
        return false;
    }
    uint32_t gen = s_gen;
    if (!s_was_on || s_reset_req) {         // back on, or "ula reset": a fresh start at ul_gain_db
        s_reset_req = 0;
        s_seen = gen;
        ul_gain_cfg_t c = s_cfg;
        ul_gain_init(&s_ul, &c);
    } else if (gen != s_seen) {
        s_seen = gen;
        ul_gain_cfg_t c = s_cfg;
        ul_gain_apply(&s_ul, &c);
    }
    s_was_on = 1;
    ul_gain_pre(&s_ul, buf, (int)n);
    return true;
}

static void add_window(ul_gain_stats_t *w, const ul_gain_stats_t *s, int *have)
{
    // power means over the frames of both, peaks max, counts summed, the AGC state of the newer
    if (!*have || !w->frames) {
        *w = *s;
        *have = 1;
        return;
    }
    float a = (float)w->frames, b = (float)s->frames, t = a + b;
    w->in_db = 10.0f * log10f((a * powf(10.0f, w->in_db / 10.0f) + b * powf(10.0f, s->in_db / 10.0f)) / t);
    w->out_db = 10.0f * log10f((a * powf(10.0f, w->out_db / 10.0f) + b * powf(10.0f, s->out_db / 10.0f)) / t);
    float sa = (float)w->speech_frames, sb = (float)s->speech_frames;
    if (sa + sb > 0) {
        float pa = sa > 0 ? powf(10.0f, w->speech_out_db / 10.0f) : 0, pb = sb > 0 ? powf(10.0f, s->speech_out_db / 10.0f) : 0;
        w->speech_out_db = 10.0f * log10f((sa * pa + sb * pb) / (sa + sb));
    }
    w->frames += s->frames;
    w->speech_frames += s->speech_frames;
    w->lim_frames += s->lim_frames;
    w->clips += s->clips;
    if (s->in_pk > w->in_pk) w->in_pk = s->in_pk;
    if (s->out_pk > w->out_pk) w->out_pk = s->out_pk;
    w->gain_db = s->gain_db;
    w->level_db = s->level_db;
    w->floor_db = s->floor_db;
}

bool ul_gain_run_post(int16_t *buf, size_t n)
{
    if (!s_on) return false;
    ul_gain_post(&s_ul, buf, (int)n);
    if (++s_frames % UL_LOG_FRAMES == 0) {
        ul_gain_stats_take(&s_ul, &s_log);
        ESP_LOGI(TAG, "UL in=%.1f out=%.1f sp=%.1f pk=%d/%d g=%.1f lvl=%.1f fl=%.1f spf=%u lim=%u clips=%u total_clips=%u%s",
                 (double)s_log.in_db, (double)s_log.out_db, (double)s_log.speech_out_db, (int)s_log.in_pk,
                 (int)s_log.out_pk, (double)s_log.gain_db, (double)s_log.level_db, (double)s_log.floor_db,
                 (unsigned)s_log.speech_frames, (unsigned)s_log.lim_frames, (unsigned)s_log.clips,
                 (unsigned)s_ul.clips, s_ul.cfg.test_db < 0.0f ? " test" : "");
        portENTER_CRITICAL(&s_mux);
        add_window(&s_win, &s_log, &s_win_have);
        portEXIT_CRITICAL(&s_mux);
    }
    return true;
}

bool ul_gain_cmd(const char *args, char *out, size_t cap)
{
    while (*args == ' ') args++;
    if (strncmp(args, "reset", 5) == 0) {
        s_reset_req = 1;
        snprintf(out, cap, "ula reset: the AGC starts again at ul_gain_db=%.1f", (double)s_cfg.gain_db);
        return true;
    }
    if (*args && strcmp(args, "?") != 0) {
        snprintf(out, cap, "ula: unknown '%s' (ula [?|reset])", args);
        return false;
    }
    ul_gain_stats_t w;
    int have;
    portENTER_CRITICAL(&s_mux);
    w = s_win;
    have = s_win_have;
    s_win_have = 0;
    memset(&s_win, 0, sizeof(s_win));
    portEXIT_CRITICAL(&s_mux);
    if (!have) {
        snprintf(out, cap, "ula on=%d frames=0 (a window closes every %d frames) total_clips=%u", s_on, UL_LOG_FRAMES,
                 (unsigned)s_ul.clips);
        return true;
    }
    snprintf(out, cap,
             "ula on=%d frames=%u in_db=%.1f out_db=%.1f speech_out_db=%.1f in_pk=%d out_pk=%d gain_db=%.1f level_db=%.1f "
             "floor_db=%.1f speech_frames=%u lim_frames=%u clips=%u total_clips=%u test=%d",
             s_on, (unsigned)w.frames, (double)w.in_db, (double)w.out_db, (double)w.speech_out_db, (int)w.in_pk,
             (int)w.out_pk, (double)w.gain_db, (double)w.level_db, (double)w.floor_db, (unsigned)w.speech_frames,
             (unsigned)w.lim_frames, (unsigned)w.clips, (unsigned)s_ul.clips, s_ul.cfg.test_db < 0.0f ? 1 : 0);
    return true;
}
