"""stage_check.py (goal u1-stand-fix/002): the starts of U1 from its log and the PASS/FAIL of a stage of the return.

Runs on the PC alone. The log lines are built in the formats of the firmware (checked against main.c, updater_main.c,
voice_ns.c, lyrat_ota.c, panic_rec.c) and of the tools (udplog.py lines, serial_watch.py lines). The saved logs of the
goals u1-panic / u1-usb-diag are a dry run when they are there (skipped otherwise). "watch" runs end to end on a log
played back instead of udplog.py: no bench, no network.
"""
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parent.parent
BENCH = TOOLS / "bench"
LYRAT = TOOLS.parent
REPO = LYRAT.parent
G = REPO / "goals_harness"
sys.path.insert(0, str(BENCH))
import stage_check as sc  # noqa: E402

PSRAM_FREE = 4030320


class Log:
    """Lines as udplog.py writes them: 'HH:MM:SS.mmm <board> <board s> <level> (<ms>) <tag>: <text>'."""

    def __init__(self):
        self.lines, self.t = [], 0

    def add(self, text, board="lyrat"):
        self.t += 1
        self.lines.append("01:%02d:%02d.100 %-6s %9.3f %s" % (self.t // 60 % 60, self.t % 60, board, 0.031, text))

    def start(self, reason="POWERON", boots=1, psram=PSRAM_FREE, selftest=True, upd=True, con=False):
        if upd:
            code = {"POWERON": 1, "SW": 3, "PANIC": 4, "BROWNOUT": 9}.get(reason, 0)
            self.add("I (312) updater: BOOT reset_reason=%s code=%d mode=updater" % (reason, code))
            self.add("I (5366) updater: mode=updater app=call-ok-2026-11- app_elf=0123456789abcdef app_st=ok tries=0 "
                     "wifi=up ip=10.0.0.2 port=5007 left=5 heap=183140")
        if con:   # the same start on U1's UART0 console through U3 (stage 2 on)
            self.add("rst:0xc (SW_CPU_RESET),boot:0x13 (SPI_FAST_FLASH_BOOT)", board="u1con")
            self.add("I (357) esp_psram: Found 8MB PSRAM device", board="u1con")
            self.add("I (1416) MAIN: BOOT reset_reason=SW code=3 boots=%d panic_rec=0" % boots, board="u1con")
        self.add("I (1416) MAIN: BOOT reset_reason=SW code=3 boots=%d panic_rec=0" % boots)
        self.add("I (3237) VNS: ns=web2, psram free %d" % psram)
        if selftest:
            self.add("I (3756) ota: self-test: Bluetooth")
            self.add("I (4767) ota: self-test passed: image confirmed")
        return self

    def stage(self, power=3, sw=3):
        """The procedure of a stage from off: power on, power cycles, then software reboots."""
        for _ in range(1 + power):
            self.start("POWERON", boots=1)
        for i in range(sw):
            self.start("SW", boots=2 + i)
        return self


def run(lines, psram_min=sc.DEFAULT_PSRAM_MIN, **expect):
    res = sc.analyze_lines(lines, psram_min)
    return res, sc.verdict(res, **expect)


class FormatMatchesFirmware(unittest.TestCase):
    def src(self, rel):
        return (LYRAT / rel).read_text(encoding="utf-8")

    def test_boot_lines(self):
        self.assertIn('"BOOT reset_reason=%s code=%d boots=%" PRIu32 " panic_rec=%d"', self.src("main/main.c"))
        self.assertIn('"BOOT reset_reason=%s code=%d mode=updater"', self.src("updater/main/updater_main.c"))
        self.assertIn('"mode=updater app=%.16s app_elf=%s app_st=%s', self.src("updater/main/updater_main.c"))

    def test_reason_names_are_known(self):
        names = set(re.findall(r'return "(\w+)";', self.src("updater/main/updater_main.c").split(
            "reset_reason_name", 1)[1].split("}", 2)[0] + "}"))
        self.assertTrue({"POWERON", "EXT", "SW", "PANIC", "INT_WDT", "TASK_WDT", "WDT", "BROWNOUT", "UNKNOWN"} <= names)
        self.assertTrue(sc.BAD_REASONS <= names)

    def test_psram_selftest_panic_lines(self):
        self.assertIn('"ns=%s, psram free %u"', self.src("main/voice_ns.c"))
        ota = self.src("main/lyrat_ota.c")
        self.assertIn('"self-test passed: image confirmed"', ota)
        self.assertIn('"self-test failed: bt=%d', ota)
        self.assertIn('{"empty", "new", "reported"}', self.src("main/panic_rec.c"))

    def test_uart_fail_list_is_usb_boots(self):
        text = (BENCH / "usb_boots.py").read_text(encoding="utf-8")
        m = re.search(r'FAIL = re\.compile\((r".*?"\s*\n?\s*r".*?")\s*,\s*re\.I\)', text, re.S)
        self.assertIsNotNone(m)
        pattern = "".join(re.findall(r'r"(.*?)"', m.group(1)))
        self.assertEqual(pattern, sc.UART_FAIL_PATTERN)


class ParseLine(unittest.TestCase):
    def test_formats(self):
        self.assertEqual(sc.parse_line("04:36:14.657 lyrat     0.031 I (445) MAIN: BOOT x"),
                         ("04:36:14.657", "c1", "I (445) MAIN: BOOT x"))
        self.assertEqual(sc.parse_line("04:36:14.657 u1con     0.031 rst:0x1 (POWERON_RESET)")[1], "con")
        self.assertEqual(sc.parse_line("04:02:05.312 s3     9686.178 stat up=9686")[1], "other")
        self.assertEqual(sc.parse_line("   11.832 I (356) quad_psram: This chip is ESP32-D0WD"),
                         ("11.832", "con", "I (356) quad_psram: This chip is ESP32-D0WD"))
        self.assertEqual(sc.parse_line("PANIC_REC none boots=3")[1], "text")


class Verdicts(unittest.TestCase):
    def test_full_stage_passes(self):
        res, v = run(Log().stage().lines, expect_starts=7, expect_poweron=4, expect_sw=3)
        self.assertEqual(v["verdict"], "PASS", v["reasons"])
        self.assertEqual((v["good"], v["good_poweron"], v["good_sw"]), (7, 4, 3))
        self.assertEqual([s["boots"] for s in res["starts"]], [1, 1, 1, 1, 2, 3, 4])

    def test_too_few_power_cycles(self):
        _, v = run(Log().stage(power=1).lines, expect_starts=7, expect_poweron=4, expect_sw=3)
        self.assertEqual(v["verdict"], "FAIL")
        self.assertTrue(any("POWERON starts 2 < 4" in r for r in v["reasons"]), v["reasons"])

    def test_panic_reset_fails(self):
        log = Log().start("POWERON", 1)
        log.start("PANIC", 2)
        _, v = run(log.lines)
        self.assertEqual(v["verdict"], "FAIL")
        self.assertTrue(any("PANIC reset" in r for r in v["reasons"]))

    def test_brownout_and_wdt(self):
        for reason in ("BROWNOUT", "TASK_WDT", "INT_WDT", "UNKNOWN"):
            log = Log().start("POWERON", 1)
            log.add("I (312) updater: BOOT reset_reason=%s code=9 mode=updater" % reason)
            _, v = run(log.lines)
            self.assertEqual(v["verdict"], "FAIL", reason)

    def test_app_bad_fails_even_before_the_first_start(self):
        log = Log()
        log.add("I (5366) updater: mode=updater app=call-ok-2026-11- app_elf=0123 app_st=bad tries=3 wifi=up")
        log.start("POWERON", 1)
        _, v = run(log.lines)
        self.assertEqual(v["verdict"], "FAIL")
        self.assertTrue(v["reasons"][0].startswith("before the first start: app_st=bad"), v["reasons"])

    def test_new_panic_record_fails_reported_does_not(self):
        rec = ["E (525) panic: PANIC_REC 1/5 id=7 kind=abort pseudo=0 cause=0 pc=0x400dc44a excvaddr=0x0 core=1 "
               "task=main",
               "E (525) panic: PANIC_REC 2/5 id=7 a0=0x800d5b22 sp=0x3ffbc120 ps=0x00060530 stage=audio uptime_ms=812 "
               "boots=7 panics=3 state=%s"]
        for state, want in (("new", "FAIL"), ("reported", "PASS")):
            log = Log().start("POWERON", 1)
            log.add(rec[0])
            log.add(rec[1] % state)
            res, v = run(log.lines)
            self.assertEqual(v["verdict"], want, (state, v["reasons"]))
            self.assertEqual(res["panic_records"][0]["state"], state)
            self.assertFalse(any("crash line" in r for r in v["reasons"]))

    def test_psram_missing_fails_and_no_psram_build_passes(self):
        log = Log().start("POWERON", 1, psram=0)
        _, v = run(log.lines)
        self.assertEqual(v["verdict"], "FAIL")
        self.assertTrue(any("PSRAM missing" in r for r in v["reasons"]))
        _, v = run(log.lines, psram_min=0)
        self.assertEqual(v["verdict"], "PASS", v["reasons"])

    def test_hidden_start_by_boots(self):
        log = Log().start("POWERON", 1)
        log.start("SW", 2)
        log.start("SW", 5)
        _, v = run(log.lines)
        self.assertTrue(any("boots 2 -> 5: 2 firmware start(s) missing" in r for r in v["reasons"]), v["reasons"])
        log = Log().start("POWERON", 4)
        _, v = run(log.lines)
        self.assertTrue(any("boots=4 after POWERON" in r for r in v["reasons"]), v["reasons"])

    def test_start_without_selftest_before_the_next(self):
        log = Log().start("POWERON", 1, selftest=False)
        log.start("POWERON", 1)
        res, v = run(log.lines)
        self.assertEqual(res["starts"][0]["state"], "failed")
        self.assertTrue(any("no self-test passed before the next start" in r for r in v["reasons"]))

    def test_last_start_incomplete_is_not_good(self):
        log = Log().start("POWERON", 1)
        log.start("SW", 2, selftest=False)
        res, v = run(log.lines, expect_starts=2)
        self.assertEqual(res["starts"][1]["state"], "incomplete")
        self.assertEqual(v["verdict"], "FAIL")
        self.assertEqual(v["incomplete"], 1)

    def test_firmware_crash_before_app_main(self):
        # PSRAM fault of u1-panic: the firmware dies in its start, the next updater start says PANIC.
        log = Log()
        log.add("I (312) updater: BOOT reset_reason=POWERON code=1 mode=updater")
        log.add("W (12174) updater: new image in ota_0, starting it")
        log.add("I (312) updater: BOOT reset_reason=PANIC code=4 mode=updater")
        res, v = run(log.lines)
        self.assertEqual([s["state"] for s in res["starts"]], ["failed", "failed"])
        self.assertTrue(any("no firmware start before the next start" in r for r in v["reasons"]))

    def test_self_test_failed(self):
        log = Log().start("POWERON", 1, selftest=False)
        log.add("E (91000) ota: self-test failed: bt=0, no restart (not a new image)")
        _, v = run(log.lines)
        self.assertEqual(v["verdict"], "FAIL")

    def test_console_next_to_c1_is_not_counted_twice(self):
        log = Log().start("POWERON", 1, con=True)
        log.start("SW", 2, con=True)
        res, v = run(log.lines, expect_starts=2)
        self.assertEqual(v["verdict"], "PASS", v["reasons"])
        self.assertEqual(len(res["starts"]), 2)
        self.assertEqual(res["starts"][0]["psram_found_mb"], 8)

    def test_console_crash_counts(self):
        log = Log().start("POWERON", 1)
        log.add("Guru Meditation Error: Core  0 panic'ed (LoadProhibited)", board="u1con")
        log.add("rst:0x10 (RTCWDT_RTC_RESET),boot:0x13 (SPI_FAST_FLASH_BOOT)", board="u1con")
        _, v = run(log.lines)
        self.assertEqual(v["verdict"], "FAIL")
        self.assertTrue(any("Guru" in r for r in v["reasons"]))
        self.assertTrue(any("ROM banner: RTCWDT_RTC_RESET" in r for r in v["reasons"]))

    def test_serial_log_without_updater(self):
        lines = ["    0.787 rst:0x1 (POWERON_RESET),boot:0x13 (SPI_FAST_FLASH_BOOT)",
                 "   11.875 I (1375) esp_psram: Adding pool of 4063K of PSRAM memory to heap allocator",
                 "   12.902 I (1416) MAIN: BOOT reset_reason=POWERON code=1 boots=1 panic_rec=0",
                 "   16.241 I (4767) ota: self-test passed: image confirmed"]
        res, v = run(lines)
        self.assertEqual(v["verdict"], "PASS", v["reasons"])
        self.assertEqual(res["starts"][0]["opened_by"], "rom")
        self.assertEqual(res["starts"][0]["psram_pool_kb"], 4063)

    def test_soak_without_starts(self):
        log = Log()
        for _ in range(3):
            log.add("I (60000) MAIN: SCO=idle heap=59200 min=27228")
        _, v = run(log.lines, expect_starts=0)
        self.assertEqual(v["verdict"], "PASS", v["reasons"])
        log.add("I (312) updater: BOOT reset_reason=PANIC code=4 mode=updater")
        _, v = run(log.lines, expect_starts=0)
        self.assertEqual(v["verdict"], "FAIL")
        _, v = run(["04:02:05.312 s3     9686.178 stat up=9686"], expect_starts=0)
        self.assertEqual(v["reasons"], ["no U1 lines in the log"])

    def test_report_text(self):
        res, v = run(Log().stage(power=0, sw=1).lines, expect_starts=2)
        text = sc.format_report("B1", res, v)
        self.assertTrue(text.startswith("stage B1: PASS - 2 starts, 2 good"))
        self.assertIn("4030320", text)


def saved(*parts):
    p = G.joinpath(*parts)
    return p if p.exists() else None


class DryRunOnSavedLogs(unittest.TestCase):
    """The logs of the bench and of USB kept by earlier goals (skipped when the harness folder is not there)."""

    def check(self, files, want, **kw):
        files = [f for f in files if f]
        if not files:
            self.skipTest("saved log not here")
        lines = sc.read_lines(files)
        psram_min = kw.pop("psram_min", sc.DEFAULT_PSRAM_MIN)
        res, v = run(lines, psram_min, **kw)
        self.assertEqual(v["verdict"], want, v["reasons"][:5])
        return res, v

    def test_bench_psram_fault_of_dec_14(self):
        _, v = self.check([saved("bench_runs", "udplog", "20261214-012912-base-app-start", "udplog.log")], "FAIL")
        self.assertTrue(any("PANIC reset" in r for r in v["reasons"]))
        self.assertTrue(any("app_st=bad" in r for r in v["reasons"]))

    def test_bench_power_on_with_app_bad(self):
        res, _ = self.check([saved("bench_runs", "udplog", "20261214-011249", "udplog.log")], "FAIL")
        self.assertEqual(res["starts"][0]["reason"], "POWERON")

    def test_bench_no_psram_build(self):
        f = [saved("u1-panic", "002-fix-panic", "sandbox", "out", "soak10_udplog.log")]
        self.check(f, "FAIL")                      # PSRAM required: free 0
        self.check(f, "PASS", psram_min=0)

    def test_usb_five_en_starts_with_psram(self):
        base = saved("u1-usb-diag", "003-restore", "sandbox", "out", "logs", "en_psram40")
        files = sorted(base.glob("run*/serial.log")) if base else []
        _, v = self.check(files, "PASS", expect_starts=5, expect_poweron=5)
        self.assertEqual(v["good"], 5)

    def test_usb_sw_reboots(self):
        _, v = self.check([saved("u1-usb-diag", "003-restore", "sandbox", "out", "logs", "sw_reboots_after_ota",
                                 "serial.log")], "PASS", expect_sw=5)
        self.assertEqual(v["good_sw"], 5)


class WatchReplay(unittest.TestCase):
    """watch end to end on a played-back log (--replay): progress, early stop, files; no bench."""

    def watch(self, lines, *args):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "replay.log"
            log.write_text("\n".join(lines) + "\n", encoding="utf-8")
            env = dict(os.environ, BENCH_RUNS=str(Path(tmp) / "runs"))
            p = subprocess.run([sys.executable, str(BENCH / "stage_check.py"), "watch", "--stage", "t", "--replay",
                                str(log), "--sw-restarts", "0", "--seconds", "40"] + list(args), env=env,
                               capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120)
            runs = list((Path(tmp) / "runs" / "stage").glob("*-t"))
            self.assertEqual(len(runs), 1, p.stdout + p.stderr)
            verdict = json.loads((runs[0] / "verdict.json").read_text(encoding="utf-8"))
            u1 = (runs[0] / "u1_lines.log").read_text(encoding="utf-8")
            return p, verdict, u1

    def test_pass_from_off(self):
        p, v, u1 = self.watch(Log().stage(power=3, sw=0).lines, "--from-off", "--power-cycles", "3")
        self.assertEqual(p.returncode, 0, p.stdout[-1500:])
        self.assertEqual(v["verdict"], "PASS")
        self.assertEqual(v["good_poweron"], 4)
        self.assertIn("start 4 POWERON GOOD", p.stdout)
        self.assertIn("self-test passed", u1)

    def test_stops_at_the_first_failed_start(self):
        log = Log().start("POWERON", 1)
        log.start("PANIC", 2)
        log.start("POWERON", 1)
        p, v, _ = self.watch(log.lines, "--power-cycles", "3")
        self.assertEqual(p.returncode, 1)
        self.assertEqual(v["verdict"], "FAIL")
        self.assertTrue(any(r.startswith("procedure: failed") for r in v["reasons"]), v["reasons"])


if __name__ == "__main__":
    unittest.main()
