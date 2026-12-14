// Glue of the echo and howl control (plan u1-audio-fix goal 004). See echo_howl_ctl.h and echo_howl.h.
#include "echo_howl_ctl.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "echo_howl.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "esp_freertos_hooks.h"
#include "tune_params.h"

#define EC_LOG_FRAMES   400     // 6 s of 15 ms frames

static const char *TAG = "EC";

static echo_howl_t *s_eh;           // NULL: no memory, the stage is off
static int s_in_psram;
// The console task writes s_cfg and bumps s_gen; mic_rx_task applies it at the next frame.
static eh_cfg_t s_cfg;
static volatile uint32_t s_gen;
static uint32_t s_seen;
static volatile int s_reset_req;
// The reference ring is shared by the two audio tasks: both hold s_mux while they touch it (a copy of 240 samples).
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_last_write_us;
static int16_t s_ref[EH_MAX_FRAME];
static int16_t s_mono[EH_MAX_FRAME];
// time per frame, since the last "eca" and since start
static volatile uint32_t s_t_sum, s_t_max, s_t_n, s_t_max_all;
// budget guard (owned by mic_rx_task; read by the console)
static volatile int s_deg;
static uint32_t s_win_sum, s_win_n;
static int s_hard_run;
static volatile uint32_t s_deg_events;
static volatile int64_t s_idle1_us;     // last time the idle task of core 1 ran
static int64_t s_starve_deg_us;         // last step down for starvation
static volatile uint32_t s_starve_events;

static bool idle1_hook(void)
{
    s_idle1_us = esp_timer_get_time();
    return true;
}

// The settings in effect at degradation level d (from what the registry asks for).
static eh_cfg_t degraded(const eh_cfg_t *want, int d)
{
    eh_cfg_t c = *want;
    for (int i = 0; i < d && i < 3; i++) c.parts = c.parts > 1 ? c.parts / 2 : 1;
    if (d >= 4) c.aec_on = 0;
    if (d >= 5) c.howl_on = 0;
    return c;
}

#define APPLY_F(fn, field)          \
    static float fn(float v)        \
    {                               \
        s_cfg.field = v;            \
        s_gen++;                    \
        return v;                   \
    }
#define APPLY_I(fn, field)          \
    static float fn(float v)        \
    {                               \
        s_cfg.field = (int)v;       \
        s_gen++;                    \
        return (float)s_cfg.field;  \
    }
APPLY_I(apply_on, aec_on)
APPLY_F(apply_delay, delay_ms)
APPLY_I(apply_parts, parts)
APPLY_F(apply_res, res_db)
APPLY_I(apply_howl, howl_on)
APPLY_F(apply_howl_db, howl_db)
APPLY_F(apply_howl_th, howl_th_db)

void echo_howl_start(void)
{
    eh_cfg_t d;
    eh_defaults(&d);
    d.delay_ms = EC_DELAY_MS_DEFAULT;
    d.parts = EC_PARTS_DEFAULT;
    d.aec_on = EC_AEC_DEFAULT;
    s_cfg = d;
    // PSRAM first: the internal RAM is what Bluetooth and the DMA buffers live on (goal u1-panic/002)
    s_eh = heap_caps_malloc(sizeof(echo_howl_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_in_psram = s_eh != NULL;
    if (!s_eh && heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >
                     sizeof(echo_howl_t) + EC_RAM_MARGIN)
        s_eh = heap_caps_malloc(sizeof(echo_howl_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    tp_register(&(tp_def_t){.name = "ec_on", .type = TP_BOOL, .min = 0, .max = 1, .step = 1, .def = (float)d.aec_on,
                            .apply = apply_on});
    tp_register(&(tp_def_t){.name = "ec_delay_ms", .type = TP_FLOAT, .min = 0, .max = EH_DELAY_MAX_MS, .step = 1,
                            .def = d.delay_ms, .apply = apply_delay});
    tp_register(&(tp_def_t){.name = "ec_parts", .type = TP_INT, .min = 1, .max = EH_PMAX, .step = 1,
                            .def = (float)d.parts, .apply = apply_parts});
    tp_register(&(tp_def_t){.name = "ec_res_db", .type = TP_FLOAT, .min = 0, .max = 30, .step = 1, .def = d.res_db,
                            .apply = apply_res});
    tp_register(&(tp_def_t){.name = "ec_howl", .type = TP_BOOL, .min = 0, .max = 1, .step = 1,
                            .def = (float)d.howl_on, .apply = apply_howl});
    tp_register(&(tp_def_t){.name = "ec_howl_db", .type = TP_FLOAT, .min = 6, .max = 40, .step = 2, .def = d.howl_db,
                            .apply = apply_howl_db});
    tp_register(&(tp_def_t){.name = "ec_howl_th", .type = TP_FLOAT, .min = 6, .max = 30, .step = 1,
                            .def = d.howl_th_db, .apply = apply_howl_th});
    if (!s_eh) {
        ESP_LOGW(TAG, "echo/howl: no PSRAM and too little internal RAM for %u bytes, the stage is off",
                 (unsigned)sizeof(echo_howl_t));
        return;
    }
    eh_cfg_t c = s_cfg;
    eh_init(s_eh, &c);
    s_seen = s_gen;
    esp_register_freertos_idle_hook_for_cpu(idle1_hook, 1);
    ESP_LOGI(TAG, "echo/howl %u bytes in %s: aec=%d delay=%.0f ms parts=%d res=%.0f dB howl=%d depth=%.0f th=%.0f",
             (unsigned)sizeof(echo_howl_t), s_in_psram ? "PSRAM" : "internal RAM", c.aec_on, (double)c.delay_ms,
             c.parts, (double)c.res_db, c.howl_on, (double)c.howl_db, (double)c.howl_th_db);
}

void echo_howl_ref_stereo(const int16_t *stereo, size_t n)
{
    if (!s_eh || n > EH_MAX_FRAME) return;
    for (size_t i = 0; i < n; i++) s_mono[i] = stereo[i * 2];
    portENTER_CRITICAL(&s_mux);
    eh_ref_write(s_eh, s_mono, (int)n);
    s_last_write_us = esp_timer_get_time();
    portEXIT_CRITICAL(&s_mux);
}

void echo_howl_run(int16_t *buf, size_t n)
{
    static uint32_t frames;
    if (!s_eh || n > EH_MAX_FRAME || n % EH_B) return;
    int64_t t0 = esp_timer_get_time();
    uint32_t gen = s_gen;
    if (s_reset_req) {
        s_reset_req = 0;
        s_seen = gen;
        s_deg = 0;
        s_win_sum = s_win_n = 0;
        s_hard_run = 0;
        eh_cfg_t c = s_cfg;
        portENTER_CRITICAL(&s_mux);
        uint32_t wr = s_eh->wr;
        portEXIT_CRITICAL(&s_mux);
        eh_init(s_eh, &c);          // the ring restarts empty; the writer continues from wr
        s_eh->wr = s_eh->wr_seen = wr;
    } else if (gen != s_seen) {
        s_seen = gen;
        s_deg = 0;              // a new setting: a new try at full strength
        s_win_sum = s_win_n = 0;
        s_hard_run = 0;
        eh_cfg_t c = s_cfg;
        eh_apply(s_eh, &c);
    }
    if (s_deg >= EC_DEG_MAX) return;    // bypassed: nothing to take or process
    portENTER_CRITICAL(&s_mux);
    int64_t since = t0 - s_last_write_us;
    int ahead = since > 0 ? (int)(since * EH_FS / 1000000) : 0;
    int have = eh_ref_take(s_eh, s_ref, (int)n, ahead);
    portEXIT_CRITICAL(&s_mux);
    eh_process(s_eh, buf, s_ref, have, (int)n);
    uint32_t dt = (uint32_t)(esp_timer_get_time() - t0);
    s_t_sum += dt;
    s_t_n++;
    if (dt > s_t_max) s_t_max = dt;
    if (dt > s_t_max_all) s_t_max_all = dt;
    // budget guard
    s_win_sum += dt;
    s_win_n++;
    s_hard_run = dt > 2 * EC_BUDGET_US ? s_hard_run + 1 : 0;
    int over = s_hard_run >= EC_BUDGET_HARD || (s_win_n >= EC_BUDGET_WIN && s_win_sum / s_win_n > EC_BUDGET_US);
    int64_t idle = s_idle1_us;
    if (idle && t0 - idle > EC_STARVE_US && t0 - s_starve_deg_us > EC_STARVE_US) {
        over = 1;
        s_starve_deg_us = t0;
        s_starve_events++;
        ESP_LOGW(TAG, "EC core 1 idle starved %u ms", (unsigned)((t0 - idle) / 1000));
    }
    if (s_win_n >= EC_BUDGET_WIN) s_win_sum = s_win_n = 0;
    if (over && s_deg < EC_DEG_MAX) {
        s_deg++;
        s_deg_events++;
        s_hard_run = 0;
        s_win_sum = s_win_n = 0;
        eh_cfg_t want = s_cfg, c = degraded(&want, s_deg);
        eh_apply(s_eh, &c);
        ESP_LOGW(TAG, "EC over budget (frame %u us, budget %d us): level %d -> parts=%d aec=%d howl=%d", (unsigned)dt,
                 EC_BUDGET_US, s_deg, c.parts, s_deg >= EC_DEG_MAX ? 0 : c.aec_on, s_deg >= EC_DEG_MAX ? 0 : c.howl_on);
    }
    if (++frames % EC_LOG_FRAMES == 0) {
        const eh_stats_t *st = &s_eh->st;
        ESP_LOGI(TAG, "EC deg=%d erle=%.1f leak=%.3f res_g=%.2f adapted=%d fg=%u bgr=%u dt=%u div=%u rst=%u sync=%u under=%u "
                      "howls=%u notches=%d us_max=%u",
                 s_deg, (double)eh_erle_db(s_eh), (double)s_eh->leak, (double)s_eh->res_g, s_eh->adapted,
                 (unsigned)st->fg_updates, (unsigned)st->bg_resets, (unsigned)st->dt_blocks, (unsigned)st->diverged,
                 (unsigned)st->resets, (unsigned)st->resyncs, (unsigned)st->underruns, (unsigned)st->howls,
                 eh_notches(s_eh, NULL, NULL, EH_NOTCH_MAX), (unsigned)s_t_max_all);
    }
}

bool echo_howl_cmd(const char *args, char *out, size_t cap)
{
    while (*args == ' ') args++;
    if (!s_eh) {
        snprintf(out, cap, "eca: off, no memory for %u bytes", (unsigned)sizeof(echo_howl_t));
        return true;
    }
    if (strncmp(args, "reset", 5) == 0) {
        s_reset_req = 1;
        snprintf(out, cap, "eca reset: filter and notches cleared at the next frame");
        return true;
    }
    if (*args && strcmp(args, "?") != 0) {
        snprintf(out, cap, "eca: unknown '%s' (eca [?|reset])", args);
        return false;
    }
    uint32_t sum = s_t_sum, n = s_t_n, mx = s_t_max;
    s_t_sum = 0;
    s_t_n = 0;
    s_t_max = 0;
    const eh_stats_t *st = &s_eh->st;
    float f[EH_NOTCH_MAX], dp[EH_NOTCH_MAX];
    int k = eh_notches(s_eh, f, dp, EH_NOTCH_MAX);
    int w = snprintf(out, cap,
                     "eca aec=%d delay_ms=%.0f parts=%d res_db=%.0f howl=%d frames=%u blocks=%u erle_db=%.1f leak=%.3f "
                     "res_g=%.2f adapted=%d fg_updates=%u bg_resets=%u dt_blocks=%u diverged=%u resets=%u resyncs=%u "
                     "underruns=%u howls=%u last_howl_hz=%.0f us_avg=%u us_max=%u us_max_all=%u cpu_pct=%.1f mem=%u %s "
                     "deg=%d deg_events=%u starved=%u off=%d..%d notches=%d",
                     s_eh->cfg.aec_on, (double)s_eh->cfg.delay_ms, s_eh->cfg.parts, (double)s_eh->cfg.res_db,
                     s_eh->cfg.howl_on, (unsigned)st->frames, (unsigned)st->blocks, (double)eh_erle_db(s_eh),
                     (double)s_eh->leak, (double)s_eh->res_g, s_eh->adapted, (unsigned)st->fg_updates,
                     (unsigned)st->bg_resets, (unsigned)st->dt_blocks, (unsigned)st->diverged, (unsigned)st->resets,
                     (unsigned)st->resyncs, (unsigned)st->underruns, (unsigned)st->howls, (double)st->last_howl_hz,
                     (unsigned)(n ? sum / n : 0), (unsigned)mx, (unsigned)s_t_max_all,
                     n ? (double)sum / n / 15000.0 * 100.0 : 0.0, (unsigned)sizeof(echo_howl_t),
                     s_in_psram ? "psram" : "internal", s_deg, (unsigned)s_deg_events, (unsigned)s_starve_events,
                     (int)st->off_min, (int)st->off_max, k);
    s_eh->st.off_min = s_eh->st.off_max = 0;     // racy with the audio task: a look only
    for (int i = 0; i < k && w > 0 && (size_t)w < cap; i++)
        w += snprintf(out + w, cap - (size_t)w, " %.0f/%.0f", (double)f[i], (double)dp[i]);
    // where the echo sits: energy of each 7.5 ms partition of the foreground filter, dB (read racy, for a look only)
    if (w > 0 && (size_t)w < cap) w += snprintf(out + w, cap - (size_t)w, " fgE");
    for (int p = 0; p < s_eh->cfg.parts && w > 0 && (size_t)w < cap; p++) {
        float e = 1e-12f;
        for (int j = 0; j < EH_K; j++) e += s_eh->Fr[p][j] * s_eh->Fr[p][j] + s_eh->Fi[p][j] * s_eh->Fi[p][j];
        w += snprintf(out + w, cap - (size_t)w, "%c%.0f", p ? ',' : '=', (double)(10.0f * log10f(e)));
    }
    return true;
}
