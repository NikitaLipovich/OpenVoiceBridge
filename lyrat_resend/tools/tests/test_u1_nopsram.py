"""U1 with and without PSRAM (goal u1-panic/002, plan u1-usb-diag goal 003).

u1-panic built U1 without PSRAM after a PSRAM fault on the bench; off the bench the module's PSRAM works, so U1 builds
with it again. The build without PSRAM (CONFIG_SPIRAM=n) must still fit in internal RAM: these checks keep the pieces
that make it fit and the guard that keeps esp-sr from writing through NULL when RAM is short.
"""
import re
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
FW = HERE.parent.parent                     # lyrat_resend
MAIN = FW / "main"

# Measured on the bench U1 (HEAP lines of main.c, build without PSRAM, 2026-12-14).
FREE_IDLE_WITH_HANDLE = 11492     # free heap at rest, web2 running
FREE_AFTER_RELEASE = 53244        # free heap after "ns sns" released the WebRTC handle


def read(path):
    return path.read_text(encoding="utf-8")


def block(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i)]


def strip_comments(text):
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.S)


def define(src, name):
    return int(re.search(r"^#define %s\s+(\d+)" % name, src, flags=re.M).group(1))


class U1Config(unittest.TestCase):
    def test_defaults_keep_psram(self):
        # Plan u1-usb-diag: the module's PSRAM works off the bench, so U1 builds with it again (sdkconfig.defaults.esp32).
        conf = read(FW / "sdkconfig.defaults.u1")
        self.assertNotRegex(conf, r"(?m)^CONFIG_SPIRAM=n$")
        self.assertRegex(read(FW / "sdkconfig.defaults.esp32"), r"(?m)^CONFIG_SPIRAM=y$")
        self.assertRegex(conf, r"(?m)^CONFIG_BT_BLE_ENABLED=n$")
        self.assertNotRegex(conf, r"(?m)^CONFIG_BT_A2DP_ENABLE=n$", "msbc_codec.c links the SBC code of A2DP")

    def test_cmake_adds_them_for_u1_only(self):
        cm = read(FW / "CMakeLists.txt")
        hook = block(cm, 'if(DEFINED LYRAT_BOARD AND LYRAT_BOARD STREQUAL "u1")', "endif()")
        self.assertIn('set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.u1")', hook)
        self.assertLess(cm.index(hook), cm.index("include($ENV{IDF_PATH}/tools/cmake/project.cmake)"))

    def test_psram_switches_see_sdkconfig(self):
        # "#if CONFIG_SPIRAM" without sdkconfig.h is silently 0: the PSRAM build would shrink too.
        for name in ("lyrat_dbglog.c", "psram_guard.h"):
            src = strip_comments(read(MAIN / name))
            self.assertIn("CONFIG_SPIRAM", src, name)
            self.assertIn('#include "sdkconfig.h"', src, name)
            self.assertLess(src.index('#include "sdkconfig.h"'), src.index("CONFIG_SPIRAM"), name)

    def test_ram_trims_follow_the_psram_at_run_time(self):
        # Plan u1-stand-fix goal 003: a build with PSRAM may start without it (psram_guard.h), so the trims of the
        # build without PSRAM are chosen at run time by psram_present().
        for name in ("voice_ns.c", "u1_audio.c", "lyrat_dbglog.c"):
            src = strip_comments(read(MAIN / name))
            self.assertIn('#include "psram_guard.h"', src, name)
            self.assertIn("psram_present()", src, name)
        self.assertRegex(strip_comments(read(MAIN / "u1_audio.c")), r"dma_desc_num = psram_present\(\) \? 8 : 6;")


class LazyNoiseHandle(unittest.TestCase):
    def setUp(self):
        self.src = read(MAIN / "voice_ns.c")
        self.code = strip_comments(self.src)

    def test_lazy_only_without_psram(self):
        self.assertRegex(self.code, r"#define VNS_LAZY \(!psram_present\(\)\)")
        self.assertNotIn("#if VNS_LAZY", self.code, "VNS_LAZY is a run-time value now")

    def test_create_checks_free_ram_first(self):
        # ns_pro_create() wrote through NULL when RAM was short (StoreProhibited in WebRtcNs_set_policy_core).
        body = block(self.code, "static ns_handle_t web_create(int mode)", "\n}\n")
        self.assertLess(body.index("heap_caps_get_free_size"), body.index("ns_pro_create("))
        self.assertIn("return NULL;", body[:body.index("ns_pro_create(")])
        self.assertEqual(self.code.count("ns_pro_create("), 1, "every handle goes through web_create()")

    def test_reserve_fits_the_bench_numbers(self):
        need = define(self.src, "NS_PRO_BYTES") + define(self.src, "NS_PRO_RESERVE")
        self.assertLessEqual(need, FREE_AFTER_RELEASE, "after ns off/sns a WebRTC mode must come back")
        self.assertGreater(need, FREE_IDLE_WITH_HANDLE, "a second handle next to the running one must be refused")

    def test_request_waits_for_a_pending_switch(self):
        req = block(self.code, "void voice_ns_request(int mode)", "\n}\n")
        self.assertIn("s_req != s_cur", req)
        self.assertLess(req.index("s_req != s_cur"), req.index("web_create(mode)"))
        self.assertIn("mode_available(mode)", req)

    def test_mic_task_frees_the_old_handle_on_switch(self):
        frame = block(self.code, "void voice_ns_frame(int16_t *samples, size_t n)", "\n}\n")
        sw = frame[frame.index("if (switching)"):]
        self.assertLess(sw.index("s_cur = req;"), sw.index("ns_destroy(s_web[old])"))
        self.assertIn("s_web[old] = NULL;", sw)


class RamTrims(unittest.TestCase):
    def test_i2s_frame_buffers_match_the_frame(self):
        main = read(MAIN / "main.c")
        audio = read(MAIN / "u1_audio.c")
        self.assertEqual(define(audio, "U1_MAX_FRAMES"), define(main, "SAMPLES_PER_FRAME"))
        for call in re.findall(r"aud_(?:read|write)\(stereo_buf, (\w+)\)", main):
            self.assertIn(call, ("SAMPLES_PER_FRAME", "n"))

    def test_ble_memory_released_before_controller_init(self):
        bt = block(strip_comments(read(MAIN / "main.c")), "static esp_err_t bt_init(void)", "\n}\n")
        self.assertLess(bt.index("esp_bt_controller_mem_release(ESP_BT_MODE_BLE)"),
                        bt.index("esp_bt_controller_init("))


if __name__ == "__main__":
    unittest.main()
