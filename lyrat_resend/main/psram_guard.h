// PSRAM start guard of the headset firmware (plan u1-stand-fix, goal 003; docs/PSRAM_GUARD.md).
//
// On the bench U1 crashed on every start right after the first command to the PSRAM (the flash then read 0xFF) and
// ended in the updater with "app bad". The guard wraps esp_psram_impl_enable (-Wl,--wrap): it marks "init in progress"
// in RTC slow memory before the IDF starts the PSRAM, and app_main confirms the start. A start that finds the mark of a
// start which never reached app_main leaves the PSRAM alone and runs without it (CONFIG_SPIRAM_IGNORE_NOTFOUND), until
// RTC memory is lost (power, EN) or "psram retry". The normal start is unchanged: same order, same timing.
//
// Built only with CONFIG_SPIRAM && CONFIG_SPIRAM_IGNORE_NOTFOUND (sdkconfig.defaults.u1); otherwise the functions below
// are stubs and psram_present() tells whether the PSRAM came up.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdkconfig.h"
#if CONFIG_SPIRAM
#include "esp_psram.h"
#endif

#if CONFIG_SPIRAM && CONFIG_SPIRAM_IGNORE_NOTFOUND
#define PSRAM_GUARD 1
#else
#define PSRAM_GUARD 0
#endif

// State kept in RTC slow memory (a field of the panic record's fixed object, panic_rec.c).
typedef struct {
    uint32_t magic;
    uint32_t state;         // PSRAM_GUARD_* below
    uint32_t inject;        // test of the next start: PSRAM_INJECT_*
    uint32_t crashes;       // starts that did not get from the PSRAM init to app_main, since RTC was lost
    uint32_t skips;         // starts without PSRAM because of such a crash
    uint32_t check;         // ~(magic ^ state ^ inject ^ crashes ^ skips)
} psram_guard_rtc_t;

enum {
    PSRAM_GUARD_IDLE = 0,   // no init attempt in flight
    PSRAM_GUARD_TRYING = 1, // the IDF is starting the PSRAM, or it did and app_main has not confirmed yet
    PSRAM_GUARD_SKIP = 2,   // a start crashed in between: starts leave the PSRAM alone
};

enum { PSRAM_INJECT_NONE = 0, PSRAM_INJECT_FAIL = 1, PSRAM_INJECT_CRASH = 2 };

// What happened at this start (for the log and the console).
typedef enum {
    PSRAM_PATH_OFF = 0,         // the guard is not built in
    PSRAM_PATH_NORMAL,          // first attempt OK
    PSRAM_PATH_RETRY,           // first attempt returned an error, the IDF's second one worked
    PSRAM_PATH_INIT_ERROR,      // both attempts returned an error: no PSRAM, the next start tries again
    PSRAM_PATH_SKIP_CRASH,      // a start crashed inside the init: this start left the PSRAM alone
    PSRAM_PATH_TEST_FAIL,       // "psram fail": the init was made to return an error, the bus not touched
} psram_path_t;

static inline bool psram_present(void)
{
#if CONFIG_SPIRAM
    return esp_psram_is_initialized();
#else
    return false;
#endif
}

volatile psram_guard_rtc_t *panic_rec_psram_slot(void);   // panic_rec.c: the RTC field

void psram_guard_confirm(void);         // first thing in app_main (after panic_rec_boot): the start got here
psram_path_t psram_guard_path(void);
const char *psram_guard_path_name(psram_path_t p);
void psram_guard_log(void);             // one "PSRAM guard:" line
int psram_guard_format(char *buf, size_t cap);   // the same text, for the console
// Console: "fail" / "crash" arm a test of the next start, "retry" lets the next start try the PSRAM again.
// Returns false on an unknown word or without the guard. The caller restarts.
bool psram_guard_arm(const char *what);
