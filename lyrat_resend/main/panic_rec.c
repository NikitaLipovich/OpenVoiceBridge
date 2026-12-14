// Panic record of the headset firmware, panic_rec.h and docs/PANIC.md.
//
// The wrapper runs inside the panic handler: the other core is stopped, the heap and the stack of the task may be broken
// (the port handler has turned the flash cache back on: IDF's own esp_panic_handler is in flash here). So it uses no
// library call that may lock or allocate, writes RTC slow memory and static buffers only, and seals the record with its
// CRC after each of three phases (registers, backtrace, strings): a fault in a later phase enters the handler again,
// which then restarts at once, and the record of the earlier phase stays valid. Phase 4 sends the record at once as log
// frames on the control UART (UART1, GPIO14 to U3), driving the UART through the HAL without the driver: it reaches the
// PC even when the panic comes before app_main or before the control UART task runs. The next start reports it again.
//
// RTC slow memory: the updater in factory loads its own .rtc.force_slow into 0x50000000..0x5000001F at each of its
// starts and keeps .rtc_slow_reserved at 0x50001FE8; this record must lie between (tools/bench/panic_report.py rtc-check
// compares the two ELFs).
#include "panic_rec.h"
#include "psram_guard.h"

#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_cpu_utils.h"
#include "esp_debug_helpers.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_private/panic_internal.h"
#include "esp_rom_crc.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "ctl_frame.h"
#include "dbg_log.h"
#include "hal/clk_tree_ll.h"
#include "hal/gpio_ll.h"
#include "hal/uart_ll.h"
#include "soc/gpio_sig_map.h"
#include "soc/uart_struct.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "xtensa_context.h"

#define REC_MAGIC     0x31434E50u     // "PNC1"
#define REC_VERSION   1u
#define BOOT_MAGIC    0x544F4F42u     // "BOOT"
#define TASK_CHARS    16
#define WHY_CHARS     96

typedef struct {
    uint32_t magic;
    uint32_t version_size;            // version << 16 | sizeof
    uint32_t state;                   // PANIC_REC_NEW / PANIC_REC_REPORTED
    uint32_t boot_no;                 // the start of the firmware that panicked (panic_rec_boots then)
    uint32_t panics;                  // panics recorded since power-on
    uint32_t uptime_ms;
    uint32_t stage;                   // panic_stage_t
    uint32_t core;
    uint32_t kind;                    // panic_exception_t, ABORT for abort()/assert
    uint32_t pseudo;                  // the cause is a pseudo cause (watchdog, cache error, stack guard)
    uint32_t cause, pc, excvaddr, ps, a0, sp;
    uint32_t depth;                   // frames in bt
    uint32_t end;                     // 0 the stack ended, 1 corrupted, 2 continues beyond bt
    uint32_t bt[PANIC_REC_BT_MAX];
    uint8_t elf[8];                   // ELF SHA-256 of the firmware that panicked
    char task[TASK_CHARS];
    char why[WHY_CHARS];              // abort details or the reason of the exception
    uint32_t crc;                     // CRC-32 of all the above
} panic_rec_t;

typedef struct {
    uint32_t magic;
    uint32_t boots;
    uint32_t check;                   // ~(boots ^ magic)
} boot_count_t;

// One object, so its layout is fixed: .rtc_noinit starts at 0x50000000, where the updater's start loads its own
// .rtc.force_slow (0x20 bytes); the gap takes that hit whatever the linker puts first.
#define UPDATER_RTC_GAP 32
typedef struct {
    uint8_t updater_gap[UPDATER_RTC_GAP];
    boot_count_t boot;
    panic_rec_t rec;
    psram_guard_rtc_t psram;          // the PSRAM start guard (psram_guard.c, plan u1-stand-fix goal 003)
} rtc_keep_t;
RTC_NOINIT_ATTR rtc_keep_t s_panic_keep;    // not static: panic_report.py rtc-check finds it in the ELF
#define s_panic_rec  (s_panic_keep.rec)
#define s_boot_count (s_panic_keep.boot)

// Before app_main too: the guard wraps the PSRAM init of the IDF start-up.
volatile psram_guard_rtc_t *IRAM_ATTR panic_rec_psram_slot(void) { return &s_panic_keep.psram; }
static DRAM_ATTR volatile uint32_t s_stage;
static DRAM_ATTR uint8_t s_elf[8];
static DRAM_ATTR uint32_t s_boot_no;
static DRAM_ATTR char s_check_why[WHY_CHARS];     // the failed ESP_ERROR_CHECK, set just before its abort()

static const char *TAG = "panic";
static const char *const s_stage_names[PANIC_STAGE_COUNT] = {
    "early", "nvs", "ctl", "report", "dsp", "audio", "bt", "ota", "tasks", "run",
};
static const char *const s_kind_names[] = {"debug", "iwdt", "twdt", "abort", "fault"};
static const char *const s_state_names[] = {"empty", "new", "reported"};

static IRAM_ATTR uint32_t rec_crc(void)
{
    return esp_rom_crc32_le(0, (const uint8_t *)&s_panic_rec, offsetof(panic_rec_t, crc));
}

static bool boots_ok(void)
{
    return s_boot_count.magic == BOOT_MAGIC && s_boot_count.check == ~(s_boot_count.boots ^ BOOT_MAGIC);
}

static IRAM_ATTR bool rec_ok(void)
{
    return s_panic_rec.magic == REC_MAGIC && s_panic_rec.version_size == (REC_VERSION << 16 | sizeof(panic_rec_t)) &&
           s_panic_rec.crc == rec_crc();
}

static IRAM_ATTR void rec_seal(void) { s_panic_rec.crc = rec_crc(); }

// Printable ASCII only; no library call: the string may sit in flash and the cache may be off (phase 3).
static IRAM_ATTR void copy_text(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (src) {
        for (; i + 1 < cap && src[i]; i++) dst[i] = (src[i] >= 0x20 && src[i] < 0x7F) ? src[i] : ' ';
    }
    dst[i] = '\0';
}

static IRAM_ATTR void panic_rec_save(const panic_info_t *info)
{
    uint32_t panics = rec_ok() ? s_panic_rec.panics : 0;
    const XtExcFrame *f = (const XtExcFrame *)info->frame;

    // Phase 1: who and where.
    volatile uint32_t *w = (volatile uint32_t *)&s_panic_rec;
    for (size_t i = 0; i < sizeof(panic_rec_t) / 4; i++) w[i] = 0;
    s_panic_rec.magic = REC_MAGIC;
    s_panic_rec.version_size = REC_VERSION << 16 | sizeof(panic_rec_t);
    s_panic_rec.state = PANIC_REC_NEW;
    s_panic_rec.boot_no = s_boot_no;
    s_panic_rec.panics = panics + 1;
    s_panic_rec.uptime_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_panic_rec.stage = s_stage;
    s_panic_rec.core = (uint32_t)info->core;
    s_panic_rec.kind = g_panic_abort ? PANIC_EXCEPTION_ABORT : (uint32_t)info->exception;
    s_panic_rec.pseudo = info->pseudo_excause;
    for (int i = 0; i < 8; i++) s_panic_rec.elf[i] = s_elf[i];
    if (f) {
        s_panic_rec.cause = f->exccause;
        s_panic_rec.pc = f->pc;
        s_panic_rec.excvaddr = f->excvaddr;
        s_panic_rec.ps = f->ps;
        s_panic_rec.a0 = f->a0;
        s_panic_rec.sp = f->a1;
    } else {
        s_panic_rec.pc = (uint32_t)info->addr;
    }
    rec_seal();

    // Phase 2: the backtrace, the same walk as esp_backtrace_print_from_frame.
    if (f) {
        esp_backtrace_frame_t fr = {.pc = f->pc, .sp = f->a1, .next_pc = f->a0, .exc_frame = f};
        uint32_t n = 0;
        s_panic_rec.bt[n++] = esp_cpu_process_stack_pc(fr.pc);
        bool corrupted = !(esp_stack_ptr_is_sane(fr.sp) &&
                           (esp_ptr_executable((void *)esp_cpu_process_stack_pc(fr.pc)) ||
                            f->exccause == EXCCAUSE_INSTR_PROHIBITED));
        while (n < PANIC_REC_BT_MAX && fr.next_pc != 0 && !corrupted) {
            if (!esp_backtrace_get_next_frame(&fr)) corrupted = true;
            s_panic_rec.bt[n++] = esp_cpu_process_stack_pc(fr.pc);
        }
        s_panic_rec.depth = n;
        s_panic_rec.end = corrupted ? 1 : (fr.next_pc != 0 ? 2 : 0);
        rec_seal();
    }

    // Phase 3: the strings.
    TaskHandle_t task = xTaskGetCurrentTaskHandleForCore(info->core);
    copy_text(s_panic_rec.task, TASK_CHARS, task ? pcTaskGetName(task) : "-");
    rec_seal();
    copy_text(s_panic_rec.why, WHY_CHARS, g_panic_abort ? (s_check_why[0] ? s_check_why : g_panic_abort_details)
                                                        : info->reason);
    rec_seal();
    if (!s_boot_no) {
        // Before app_main (panic_rec_boot did not run): the ELF SHA from the app description in flash.
        const esp_app_desc_t *desc = esp_app_get_description();
        for (int i = 0; i < 8; i++) s_panic_rec.elf[i] = desc->app_elf_sha256[i];
        rec_seal();
    }
}

// ESP_ERROR_CHECK prints its code and place only on UART0: keep them for the record (-Wl,--wrap=_esp_error_check_failed).
extern void __real__esp_error_check_failed(esp_err_t rc, const char *file, int line, const char *function,
                                           const char *expression) __attribute__((noreturn));
void __wrap__esp_error_check_failed(esp_err_t rc, const char *file, int line, const char *function,
                                    const char *expression) __attribute__((noreturn));
void __wrap__esp_error_check_failed(esp_err_t rc, const char *file, int line, const char *function,
                                    const char *expression)
{
    const char *base = file ? strrchr(file, '/') : NULL;
    snprintf(s_check_why, sizeof(s_check_why), "ESP_ERROR_CHECK 0x%x %s %s:%d %s", (unsigned)rc, esp_err_to_name(rc),
             base ? base + 1 : (file ? file : "?"), line, expression ? expression : "?");
    __real__esp_error_check_failed(rc, file, line, function, expression);
}

extern void __real_esp_panic_handler(panic_info_t *info);
static void panic_rec_send_c1(void);

void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
    panic_rec_save(info);
    panic_rec_send_c1();
    __real_esp_panic_handler(info);   // the usual print on UART0 and the restart
}

void panic_rec_boot(void)
{
    if (!boots_ok()) {
        s_boot_count.magic = BOOT_MAGIC;
        s_boot_count.boots = 0;
    }
    s_boot_count.boots++;
    s_boot_count.check = ~(s_boot_count.boots ^ BOOT_MAGIC);
    s_boot_no = s_boot_count.boots;
    const esp_app_desc_t *desc = esp_app_get_description();
    memcpy(s_elf, desc->app_elf_sha256, sizeof(s_elf));
    if (!rec_ok()) memset(&s_panic_rec, 0, sizeof(s_panic_rec));    // garbage of a power-on
}

void panic_rec_stage(panic_stage_t stage) { s_stage = (uint32_t)stage; }
bool panic_rec_valid(void) { return rec_ok(); }
bool panic_rec_pending(void) { return rec_ok() && s_panic_rec.state == PANIC_REC_NEW; }
uint32_t panic_rec_boots(void) { return boots_ok() ? s_boot_count.boots : 0; }

void panic_rec_mark_reported(void)
{
    if (!rec_ok()) return;
    s_panic_rec.state = PANIC_REC_REPORTED;
    rec_seal();
}

void panic_rec_clear(void) { memset(&s_panic_rec, 0, sizeof(s_panic_rec)); }

// --- text, without printf: the same code makes the lines in the panic handler and for the command ----------------------

typedef struct {
    char *p;
    size_t cap, len;
} tb_t;

static void tb_s(tb_t *t, const char *str)
{
    while (str && *str && t->len + 1 < t->cap) t->p[t->len++] = *str++;
    t->p[t->len] = '\0';
}

static void tb_hex(tb_t *t, uint32_t v, int digits)
{
    char b[9];
    for (int i = digits - 1; i >= 0; i--, v >>= 4) b[i] = "0123456789abcdef"[v & 15];
    b[digits] = '\0';
    tb_s(t, b);
}

static void tb_dec(tb_t *t, uint32_t v)
{
    char b[11];
    int i = 10;
    b[i] = '\0';
    do {
        b[--i] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    tb_s(t, b + i);
}

static void tb_bt(tb_t *t, const uint32_t *bt, uint32_t from, uint32_t to)
{
    if (from >= to) tb_s(t, "-");
    for (uint32_t i = from; i < to; i++) {
        if (i > from) tb_s(t, ",");
        tb_hex(t, bt[i], 8);
    }
}

static const char *const s_ends[] = {"ok", "corrupted", "continues"};

// The five lines of docs/PANIC.md; tools/tests/test_panic_report.py reads the keys from here.
static int rec_lines(const panic_rec_t *r, uint32_t boots, char lines[PANIC_REC_LINES][PANIC_REC_LINE_MAX])
{
    uint32_t depth = r->depth <= PANIC_REC_BT_MAX ? r->depth : PANIC_REC_BT_MAX;
    tb_t t;
    for (int n = 0; n < PANIC_REC_LINES; n++) {
        t = (tb_t){lines[n], PANIC_REC_LINE_MAX, 0};
        tb_s(&t, "PANIC_REC ");
        tb_dec(&t, (uint32_t)n + 1);
        tb_s(&t, "/5 id=");
        tb_dec(&t, r->boot_no);
        switch (n) {
        case 0:
            tb_s(&t, " kind=");
            tb_s(&t, r->kind < 5 ? s_kind_names[r->kind] : "?");
            tb_s(&t, " pseudo=");
            tb_dec(&t, r->pseudo);
            tb_s(&t, " cause=");
            tb_dec(&t, r->cause);
            tb_s(&t, " pc=0x");
            tb_hex(&t, r->pc, 8);
            tb_s(&t, " excvaddr=0x");
            tb_hex(&t, r->excvaddr, 8);
            tb_s(&t, " core=");
            tb_dec(&t, r->core);
            tb_s(&t, " task=");
            tb_s(&t, r->task[0] ? r->task : "-");
            break;
        case 1:
            tb_s(&t, " a0=0x");
            tb_hex(&t, r->a0, 8);
            tb_s(&t, " sp=0x");
            tb_hex(&t, r->sp, 8);
            tb_s(&t, " ps=0x");
            tb_hex(&t, r->ps, 8);
            tb_s(&t, " stage=");
            tb_s(&t, r->stage < PANIC_STAGE_COUNT ? s_stage_names[r->stage] : "?");
            tb_s(&t, " uptime_ms=");
            tb_dec(&t, r->uptime_ms);
            tb_s(&t, " boots=");
            tb_dec(&t, boots);
            tb_s(&t, " panics=");
            tb_dec(&t, r->panics);
            tb_s(&t, " state=");
            tb_s(&t, r->state <= PANIC_REC_REPORTED ? s_state_names[r->state] : "?");
            break;
        case 2:
            tb_s(&t, " depth=");
            tb_dec(&t, depth);
            tb_s(&t, " end=");
            tb_s(&t, r->end < 3 ? s_ends[r->end] : "?");
            tb_s(&t, " bt=");
            tb_bt(&t, r->bt, 0, depth < 8 ? depth : 8);
            break;
        case 3:
            tb_s(&t, " elf=");
            for (int i = 0; i < 8; i++) tb_hex(&t, r->elf[i], 2);
            tb_s(&t, " bt=");
            tb_bt(&t, r->bt, 8, depth);
            break;
        default:
            tb_s(&t, " crc=");
            tb_hex(&t, r->crc, 8);
            tb_s(&t, " why=");
            tb_s(&t, r->why[0] ? r->why : "-");
            break;
        }
    }
    return PANIC_REC_LINES;
}

int panic_rec_format(char lines[PANIC_REC_LINES][PANIC_REC_LINE_MAX])
{
    if (!rec_ok()) return 0;
    return rec_lines(&s_panic_rec, boots_ok() ? s_boot_count.boots : 0, lines);
}

// --- phase 4: the record onto the control UART from inside the panic handler ---------------------------------------

#define PN_UART       1
#define PN_PIN_TX     14            // CTL_PIN_TX of main.c (U1 and the LyraT alike): C1 to U3
#define PN_BAUD       CTL_BAUD_DEFAULT
#define PN_COPIES     2             // the five lines twice: a bit error on the line costs one copy of one line

static char s_pn_lines[PANIC_REC_LINES][PANIC_REC_LINE_MAX];
static uint8_t s_pn_payload[DBG_REC_HDR + PANIC_REC_LINE_MAX + 24];
static uint8_t s_pn_frame[CTL_HEADER_BYTES + sizeof(s_pn_payload) + CTL_CRC_BYTES];

static void pn_put(uint8_t *p, uint32_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static void pn_uart_write(const uint8_t *data, size_t len)
{
    uart_dev_t *hw = &UART1;
    uint32_t spins = 0;
    while (len) {
        uint32_t room = uart_ll_get_txfifo_len(hw);
        if (!room) {
            if (++spins > 200000) return;       // ~2 s: the UART is not moving, give up
            esp_rom_delay_us(10);
            continue;
        }
        uint32_t now = len < room ? (uint32_t)len : room;
        uart_ll_write_txfifo(hw, data, now);
        data += now;
        len -= now;
    }
}

static void pn_uart_setup(void)
{
    uart_dev_t *hw = &UART1;
    if (!(DPORT_READ_PERI_REG(DPORT_PERIP_CLK_EN_REG) & DPORT_UART1_CLK_EN)) {
        // Before the driver ever ran (a panic before app_main): clock on, out of reset.
        DPORT_SET_PERI_REG_MASK(DPORT_PERIP_CLK_EN_REG, DPORT_UART1_CLK_EN);
        DPORT_SET_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG, DPORT_UART1_RST);
        DPORT_CLEAR_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG, DPORT_UART1_RST);
    }
    uint32_t apb = clk_ll_apb_load_freq_hz();
    if (apb < 10000000 || apb > 80000000) apb = 80000000;
    uart_ll_set_sclk(hw, (soc_module_clk_t)UART_SCLK_APB);
    uart_ll_set_baudrate(hw, PN_BAUD, apb);
    uart_ll_set_data_bit_num(hw, UART_DATA_8_BITS);
    uart_ll_set_parity(hw, UART_PARITY_DISABLE);
    uart_ll_set_stop_bits(hw, UART_STOP_BITS_1);
    uart_ll_set_hw_flow_ctrl(hw, UART_HW_FLOWCTRL_DISABLE, 0);
    uart_ll_txfifo_rst(hw);
    esp_rom_gpio_pad_select_gpio(PN_PIN_TX);
    gpio_ll_output_enable(&GPIO, PN_PIN_TX);
    esp_rom_gpio_connect_out_signal(PN_PIN_TX, U1TXD_OUT_IDX, false, false);
    esp_rom_delay_us(200);                      // an idle line before the first start bit
}

// One CTL_T_LOG frame per line, records as dbg_rec_encode() writes them: board, level, boot, seq, t_ms, lost, len, text.
static void panic_rec_send_c1(void)
{
    rec_lines(&s_panic_rec, boots_ok() ? s_boot_count.boots : 0, s_pn_lines);   // 0: before the first app_main
    pn_uart_setup();
    uint16_t boot = (uint16_t)(0xB000u | (s_panic_rec.boot_no & 0x0FFFu));     // its own boot id in udplog
    uint32_t seq = 0;
    for (int copy = 0; copy < PN_COPIES; copy++) {
        for (int n = 0; n < PANIC_REC_LINES; n++, seq++) {
            static const char prefix[] = "E (0) panic: ";
            size_t len = 0;
            uint8_t *text = s_pn_payload + DBG_REC_HDR;
            for (const char *c = prefix; *c; c++) text[len++] = (uint8_t)*c;
            for (const char *c = s_pn_lines[n]; *c && len < PANIC_REC_LINE_MAX; c++) text[len++] = (uint8_t)*c;
            s_pn_payload[0] = DBG_BOARD_LYRAT;
            s_pn_payload[1] = DBG_LVL_E;
            pn_put(s_pn_payload + 2, boot, 2);
            pn_put(s_pn_payload + 4, seq, 4);
            pn_put(s_pn_payload + 8, s_panic_rec.uptime_ms, 4);
            pn_put(s_pn_payload + 12, 0, 4);
            pn_put(s_pn_payload + 16, (uint32_t)len, 2);
            size_t bytes = ctl_frame_build(s_pn_frame, CTL_T_LOG, 0, s_pn_payload, DBG_REC_HDR + len);
            pn_uart_write(s_pn_frame, bytes);
        }
        esp_rom_delay_us(30000);
    }
    for (int i = 0; i < 20000 && !uart_ll_is_tx_idle(&UART1); i++) esp_rom_delay_us(10);
}

void panic_rec_log(void)
{
    char lines[PANIC_REC_LINES][PANIC_REC_LINE_MAX];
    int n = panic_rec_format(lines);
    for (int i = 0; i < n; i++) ESP_LOGE(TAG, "%s", lines[i]);
}
