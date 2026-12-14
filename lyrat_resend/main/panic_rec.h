// Panic record of the headset firmware (goal u1-panic/001, docs/PANIC.md).
//
// The panic handler is wrapped (-Wl,--wrap=esp_panic_handler): before the usual print and restart it saves the cause,
// the registers, the backtrace and the task in RTC slow memory. That memory survives the software reset, the start of
// the updater in factory and the next start of this firmware, which reports the record through the control UART
// (PANIC_REC log lines and the console command "panic") before it touches sound or Bluetooth.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PANIC_REC_BT_MAX    16
#define PANIC_REC_LINES     5
#define PANIC_REC_LINE_MAX  160

// Steps of app_main, saved with a panic: where the start was even when the stack is broken.
typedef enum {
    PANIC_STAGE_EARLY = 0,
    PANIC_STAGE_NVS,
    PANIC_STAGE_CTL,
    PANIC_STAGE_REPORT,
    PANIC_STAGE_DSP,
    PANIC_STAGE_AUDIO,
    PANIC_STAGE_BT,
    PANIC_STAGE_OTA,
    PANIC_STAGE_TASKS,
    PANIC_STAGE_RUN,
    PANIC_STAGE_COUNT
} panic_stage_t;

enum { PANIC_REC_EMPTY = 0, PANIC_REC_NEW = 1, PANIC_REC_REPORTED = 2 };

void panic_rec_boot(void);                  // first thing in app_main: counts the start, checks the record
void panic_rec_stage(panic_stage_t stage);  // app_main: the step it starts now
bool panic_rec_pending(void);               // a valid record that was not reported yet
bool panic_rec_valid(void);                 // a valid record, reported or not
int panic_rec_format(char lines[PANIC_REC_LINES][PANIC_REC_LINE_MAX]);  // the record as text lines, 0 without one
void panic_rec_log(void);                   // the lines into the log (ESP_LOGE), each starts with "PANIC_REC"
void panic_rec_mark_reported(void);
void panic_rec_clear(void);
uint32_t panic_rec_boots(void);             // starts of the firmware since power-on
