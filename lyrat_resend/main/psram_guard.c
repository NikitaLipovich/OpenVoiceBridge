// PSRAM start guard, see psram_guard.h and docs/PSRAM_GUARD.md.
#include "soc/gpio_reg.h"
#include "soc/soc.h"
#include "psram_guard.h"

#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"

#if PSRAM_GUARD

#define GUARD_MAGIC 0x44524750u     // "PGRD"

#include <stdlib.h>

static const DRAM_ATTR char TAG[] = "psram_guard";

// This start only (DRAM: written before app_main by the wrapper, which runs in the IDF start-up).
static DRAM_ATTR uint32_t s_calls;      // calls of esp_psram_impl_enable (the IDF makes a second after an error)
static DRAM_ATTR uint32_t s_errors;     // of them returned an error
static DRAM_ATTR bool s_skipped;        // left the PSRAM alone: a start crashed inside the init
static DRAM_ATTR bool s_test_fail;      // "psram fail" test
static DRAM_ATTR psram_path_t s_path = PSRAM_PATH_OFF;

static IRAM_ATTR uint32_t g_sum(volatile psram_guard_rtc_t *g)
{
    return ~(g->magic ^ g->state ^ g->inject ^ g->crashes ^ g->skips);
}

static IRAM_ATTR void g_seal(volatile psram_guard_rtc_t *g) { g->check = g_sum(g); }

// Garbage after power-on or EN (RTC memory lost): start from a clean state.
static IRAM_ATTR volatile psram_guard_rtc_t *g_get(void)
{
    volatile psram_guard_rtc_t *g = panic_rec_psram_slot();
    if (g->magic != GUARD_MAGIC || g->check != g_sum(g) || g->state > PSRAM_GUARD_SKIP || g->inject > PSRAM_INJECT_CRASH) {
        g->magic = GUARD_MAGIC;
        g->state = PSRAM_GUARD_IDLE;
        g->inject = PSRAM_INJECT_NONE;
        g->crashes = 0;
        g->skips = 0;
        g_seal(g);
    }
    return g;
}

// esp_psram_impl_enable is in a private header of esp_psram (esp32/esp_psram_impl_quad.c).
esp_err_t __real_esp_psram_impl_enable(void);
esp_err_t __wrap_esp_psram_impl_enable(void);

// Called by the IDF start-up (mspi_init, and again from esp_psram_init after an error), before app_main.
esp_err_t IRAM_ATTR __wrap_esp_psram_impl_enable(void)
{
    volatile psram_guard_rtc_t *g = g_get();
    if (s_calls++ == 0) {
        // First call of this start: a start that left TRYING behind never got from the init to app_main.
        if (g->state == PSRAM_GUARD_TRYING) {
            g->crashes++;
            g->state = PSRAM_GUARD_SKIP;
        }
        if (g->inject == PSRAM_INJECT_FAIL) s_test_fail = true;     // cleared by psram_guard_confirm
        if (g->state == PSRAM_GUARD_SKIP && !s_test_fail) g->skips++;
        g_seal(g);
    }
    if (s_test_fail) {
        ESP_DRAM_LOGW(TAG, "test: the PSRAM init returns an error, the bus is not touched");
        s_errors++;
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (g->state == PSRAM_GUARD_SKIP) {
        s_skipped = true;
        ESP_DRAM_LOGE(TAG, "a start crashed inside the PSRAM init (%u so far): starting without PSRAM",
                      (unsigned)g->crashes);
        return ESP_ERR_INVALID_STATE;
    }
    bool crash = g->inject == PSRAM_INJECT_CRASH;
    g->inject = PSRAM_INJECT_NONE;
    g->state = PSRAM_GUARD_TRYING;
    g_seal(g);
    esp_err_t r = __real_esp_psram_impl_enable();
    if (r != ESP_OK) {
        // The code came back, so the flash still reads: no crash, the IDF may try once more.
        s_errors++;
        g->state = PSRAM_GUARD_IDLE;
        g_seal(g);
        return r;
    }
    if (crash) {
        ESP_DRAM_LOGE(TAG, "test: abort right after the PSRAM init, as the bench did");
        abort();
    }
    return r;   // TRYING until app_main confirms
}

void psram_guard_confirm(void)
{
    volatile psram_guard_rtc_t *g = g_get();
    if (s_calls == 0) s_path = PSRAM_PATH_OFF;
    else if (s_test_fail) s_path = PSRAM_PATH_TEST_FAIL;
    else if (s_skipped) s_path = PSRAM_PATH_SKIP_CRASH;
    else if (psram_present()) s_path = s_errors ? PSRAM_PATH_RETRY : PSRAM_PATH_NORMAL;
    else s_path = PSRAM_PATH_INIT_ERROR;
    if (g->state == PSRAM_GUARD_TRYING) g->state = PSRAM_GUARD_IDLE;
    if (s_test_fail) g->inject = PSRAM_INJECT_NONE;
    g_seal(g);
}

psram_path_t psram_guard_path(void) { return s_path; }

static const char *state_name(uint32_t s)
{
    return s == PSRAM_GUARD_IDLE ? "idle" : s == PSRAM_GUARD_TRYING ? "trying" : s == PSRAM_GUARD_SKIP ? "skip" : "?";
}

static const char *inject_name(uint32_t i)
{
    return i == PSRAM_INJECT_NONE ? "none" : i == PSRAM_INJECT_FAIL ? "fail" : i == PSRAM_INJECT_CRASH ? "crash" : "?";
}

int psram_guard_format(char *buf, size_t cap)
{
    volatile psram_guard_rtc_t *g = g_get();
    return snprintf(buf, cap, "PSRAM guard: path=%s psram=%s size=%u attempts=%u errors=%u state=%s crashes=%u "
                    "skips=%u next_test=%s", psram_guard_path_name(s_path), psram_present() ? "yes" : "no",
                    (unsigned)(psram_present() ? esp_psram_get_size() : 0), (unsigned)s_calls, (unsigned)s_errors,
                    state_name(g->state), (unsigned)g->crashes, (unsigned)g->skips, inject_name(g->inject));
}

bool psram_guard_arm(const char *what)
{
    volatile psram_guard_rtc_t *g = g_get();
    if (strcmp(what, "fail") == 0) g->inject = PSRAM_INJECT_FAIL;
    else if (strcmp(what, "crash") == 0) g->inject = PSRAM_INJECT_CRASH;
    else if (strcmp(what, "retry") == 0) {
        g->inject = PSRAM_INJECT_NONE;
        if (g->state == PSRAM_GUARD_SKIP) g->state = PSRAM_GUARD_IDLE;
    } else return false;
    g_seal(g);
    return true;
}

#else  // !PSRAM_GUARD

void psram_guard_confirm(void) {}
psram_path_t psram_guard_path(void) { return PSRAM_PATH_OFF; }
bool psram_guard_arm(const char *what) { (void)what; return false; }

int psram_guard_format(char *buf, size_t cap)
{
    return snprintf(buf, cap, "PSRAM guard: off psram=%s", psram_present() ? "yes" : "no");
}

#endif  // PSRAM_GUARD

const char *psram_guard_path_name(psram_path_t p)
{
    static const char *const names[] = {"off", "normal", "retry", "init-error", "skip-after-crash", "test-fail"};
    return (unsigned)p < sizeof(names) / sizeof(names[0]) ? names[p] : "?";
}

void psram_guard_log(void)
{
    char line[240];
    int n = psram_guard_format(line, sizeof(line));
    // MTDI (GPIO12) latched high = VDD_SDIO 1.8 V: the usual cause of a failed PSRAM init on a WROVER (bench 2026-12-14).
    if (psram_guard_path() != PSRAM_PATH_NORMAL && psram_guard_path() != PSRAM_PATH_OFF && n > 0 && n < (int)sizeof(line)
        && (REG_READ(GPIO_STRAP_REG) & BIT(5))) {
        snprintf(line + n, sizeof(line) - n, " strap=GPIO12-HIGH(1.8V: check P12)");
    }
    if (psram_guard_path() == PSRAM_PATH_NORMAL || psram_guard_path() == PSRAM_PATH_OFF) ESP_LOGI("MAIN", "%s", line);
    else ESP_LOGW("MAIN", "%s", line);
}
