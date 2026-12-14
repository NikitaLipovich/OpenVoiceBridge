"""PSRAM start guard of U1 (plan u1-stand-fix, goal 003; docs/PSRAM_GUARD.md).

A start that crashed inside the PSRAM init makes the next starts run without PSRAM. These checks keep the pieces the
guard needs: the IDF options that let the start go on without PSRAM, the link wrap of the PSRAM init (only with them),
the RTC state inside the panic record's fixed object, the confirm at the top of app_main, the console tests.
"""
import re
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
FW = HERE.parent.parent                     # lyrat_resend
MAIN = FW / "main"


def read(path):
    return path.read_text(encoding="utf-8")


def strip_comments(text):
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.S)


def block(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i)]


class GuardConfig(unittest.TestCase):
    def test_u1_defaults_let_the_start_go_on_without_psram(self):
        conf = read(FW / "sdkconfig.defaults.u1")
        self.assertRegex(conf, r"(?m)^CONFIG_SPIRAM_IGNORE_NOTFOUND=y$")
        # IGNORE_NOTFOUND depends on !ALLOW_BSS_SEG_EXTERNAL_MEMORY; sdkconfig.defaults turns that on for the LyraT.
        self.assertRegex(conf, r"(?m)^CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=n$")
        self.assertNotRegex(conf, r"(?m)^CONFIG_SPIRAM_BOOT_INIT=n$", "the start keeps the IDF order and timing")
        self.assertNotRegex(read(FW / "sdkconfig.defaults"), r"(?m)^CONFIG_SPIRAM_IGNORE_NOTFOUND=y$",
                            "the LyraT build stays as it was")

    def test_wrap_only_with_ignore_notfound(self):
        cm = read(MAIN / "CMakeLists.txt")
        hook = block(cm, "if(CONFIG_SPIRAM AND CONFIG_SPIRAM_IGNORE_NOTFOUND)", "endif()")
        self.assertIn('"-Wl,--wrap=esp_psram_impl_enable"', hook)
        self.assertIn('"psram_guard.c"', cm)
        guard_h = read(MAIN / "psram_guard.h")
        self.assertIn("#if CONFIG_SPIRAM && CONFIG_SPIRAM_IGNORE_NOTFOUND", guard_h)


class GuardCode(unittest.TestCase):
    def setUp(self):
        self.c = strip_comments(read(MAIN / "psram_guard.c"))

    def test_wrapper_marks_before_the_real_init(self):
        w = block(self.c, "esp_err_t IRAM_ATTR __wrap_esp_psram_impl_enable(void)", "\n}\n")
        self.assertLess(w.index("g->state = PSRAM_GUARD_TRYING;"), w.index("__real_esp_psram_impl_enable()"))
        self.assertLess(w.index("g_seal(g);", w.index("PSRAM_GUARD_TRYING;")), w.index("__real_esp_psram_impl_enable()"))
        # the skip leaves the bus alone: it returns before the real init
        skip = w.index("if (g->state == PSRAM_GUARD_SKIP) {")
        self.assertLess(skip, w.index("__real_esp_psram_impl_enable()"))
        self.assertIn("return ESP_ERR_INVALID_STATE;", w[skip:w.index("__real_esp_psram_impl_enable()")])
        # a TRYING left by the previous start is judged once per start
        self.assertIn("if (s_calls++ == 0) {", w)

    def test_rtc_state_checked_and_sealed(self):
        get = block(self.c, "static IRAM_ATTR volatile psram_guard_rtc_t *g_get(void)", "\n}\n")
        self.assertIn("g->magic != GUARD_MAGIC", get)
        self.assertIn("g->check != g_sum(g)", get)

    def test_rtc_field_in_the_fixed_object(self):
        rec = read(MAIN / "panic_rec.c")
        keep = block(rec, "typedef struct {\n    uint8_t updater_gap[UPDATER_RTC_GAP];", "} rtc_keep_t;")
        self.assertIn("psram_guard_rtc_t psram;", keep)
        self.assertIn("IRAM_ATTR panic_rec_psram_slot(void)", rec)


class GuardUse(unittest.TestCase):
    def test_confirm_right_after_panic_rec_boot(self):
        main = strip_comments(read(MAIN / "main.c"))
        am = block(main, "void app_main(void)", "\n}\n")
        self.assertLess(am.index("panic_rec_boot();"), am.index("psram_guard_confirm();"))
        self.assertLess(am.index("psram_guard_confirm();"), am.index("lyrat_log_init("),
                        "the log ring is sized by psram_present() after the confirm")
        self.assertIn("psram_guard_log();", am)

    def test_console_command(self):
        main = strip_comments(read(MAIN / "main.c"))
        self.assertIn('strcmp(cmd, "psram") == 0', main)
        pc = block(main, "static void psram_cmd(const char *line)", "\n}\n")
        self.assertIn("psram_guard_arm(sub)", pc)
        self.assertIn("reboot_later();", pc)
        guard = strip_comments(read(MAIN / "psram_guard.c"))
        for word in ('"fail"', '"crash"', '"retry"'):
            self.assertIn(word, guard)


if __name__ == "__main__":
    unittest.main()
