"""panic_report.py (goal u1-panic/001): the PANIC_REC lines of the firmware, their parse, the decode, the RTC check.

Runs on the PC alone. The lines below are what panic_rec.c prints (its format strings are checked against the source);
the decode is tested with a stand-in addr2line, and once against the real ELF of build_u1 when it and the toolchain are
there (skipped otherwise).
"""
import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(TOOLS / "bench"))
import panic_report as pr  # noqa: E402

SOURCE = TOOLS.parent / "main" / "panic_rec.c"

LINES = [
    "PANIC_REC 1/5 id=7 kind=fault pseudo=0 cause=28 pc=0x400d5a10 excvaddr=0x00000004 core=1 task=mic_rx",
    "PANIC_REC 2/5 id=7 a0=0x800d5b22 sp=0x3ffbc120 ps=0x00060530 stage=tasks uptime_ms=812 boots=8 panics=3 state=new",
    "PANIC_REC 3/5 id=7 depth=10 end=ok bt=400d5a10,400d5b1f,400d6001,400d6102,400d6203,400d6304,400d6405,400d6506",
    "PANIC_REC 4/5 id=7 elf=0123456789abcdef bt=400d6607,40089999",
    "PANIC_REC 5/5 id=7 crc=1a2b3c4d why=LoadProhibited",
]


def udplog_form(line, t=1.5):
    return "01:29:13.132 lyrat %9.3f E (%d) panic: %s" % (t, int(t * 1000), line)


class FormatMatchesFirmware(unittest.TestCase):
    def test_keys_of_the_c_source(self):
        src = SOURCE.read_text(encoding="utf-8")
        body = src[src.index("static int rec_lines("):src.index("int panic_rec_format(")]
        self.assertIn('tb_s(&t, "PANIC_REC ")', body)
        self.assertIn('tb_s(&t, "/5 id=")', body)
        keys = re.findall(r'tb_s\(&t, " (\w+)=', body)
        self.assertEqual(keys, ["kind", "pseudo", "cause", "pc", "excvaddr", "core", "task", "a0", "sp", "ps", "stage",
                                "uptime_ms", "boots", "panics", "state", "depth", "end", "bt", "elf", "bt", "crc", "why"])
        # why is the last field of its line: the parser takes the rest of the line
        self.assertLess(body.index('" crc="'), body.index('" why="'))
        self.assertGreater(body.index('" why="'), body.index("default:"))

    def test_kind_and_stage_names(self):
        src = SOURCE.read_text(encoding="utf-8")
        kinds = re.search(r"s_kind_names\[\] = \{([^}]*)\}", src).group(1)
        self.assertEqual(re.findall(r'"(\w+)"', kinds), ["debug", "iwdt", "twdt", "abort", "fault"])


class Parse(unittest.TestCase):
    def test_full_record_from_udplog_lines(self):
        recs = pr.parse_lines([udplog_form(l) for l in LINES])
        self.assertEqual(len(recs), 1)
        r = recs[0]
        self.assertTrue(r.complete)
        s = r.summary()
        self.assertEqual(s["id"], 7)
        self.assertEqual(s["kind"], "fault")
        self.assertEqual(s["cause_name"], "LoadProhibited")
        self.assertEqual(s["pc"], "0x400d5a10")
        self.assertEqual(s["excvaddr"], "0x00000004")
        self.assertEqual(s["task"], "mic_rx")
        self.assertEqual(s["stage"], "tasks")
        self.assertEqual(s["depth"], 10)
        self.assertEqual(len(s["bt"]), 10)
        self.assertEqual(s["bt"][9], "0x40089999")
        self.assertEqual(s["why"], "LoadProhibited")
        self.assertEqual(s["elf"], "0123456789abcdef")

    def test_order_repeats_and_two_records(self):
        other = [l.replace("id=7", "id=9") for l in LINES]
        lines = [LINES[4], LINES[0], other[0], LINES[2], LINES[0].replace("mic_rx", "XX"), LINES[1], LINES[3]]
        recs = {r.id: r for r in pr.parse_lines(lines)}
        self.assertTrue(recs[7].complete)
        self.assertEqual(recs[7].fields["task"], "mic_rx")      # the first copy of a part wins
        self.assertFalse(recs[9].complete)
        self.assertEqual(recs[9].summary()["parts"], [1])

    def test_why_with_spaces_and_equals(self):
        line = "PANIC_REC 5/5 id=3 crc=00000001 why=assert failed: i2s_channel_enable i2s_common.c:1197 (x=1)"
        r = pr.parse_lines([line])[0]
        self.assertEqual(r.fields["why"], "assert failed: i2s_channel_enable i2s_common.c:1197 (x=1)")
        self.assertNotIn("x", r.fields)

    def test_reply_of_the_console_command(self):
        reply = "\n".join(LINES)
        self.assertTrue(pr.parse_lines(reply.splitlines())[0].complete)
        self.assertEqual(pr.parse_lines(["PANIC_REC none boots=4"]), [])

    def test_empty_second_backtrace_line(self):
        lines = list(LINES)
        lines[3] = "PANIC_REC 4/5 id=7 elf=0123456789abcdef bt=-"
        self.assertEqual(len(pr.parse_lines(lines)[0].bt), 8)


class Helpers(unittest.TestCase):
    def test_stack_pc(self):
        self.assertEqual(pr.stack_pc(0x800d5b22), 0x400d5b1f)
        self.assertEqual(pr.stack_pc(0x400d5b22), 0x400d5b1f)

    def test_cause_names(self):
        self.assertEqual(pr.cause_name("fault", 29), "StoreProhibited")
        self.assertEqual(pr.cause_name("fault", 0), "IllegalInstruction")
        self.assertIn("abort", pr.cause_name("abort", 1))
        self.assertEqual(pr.cause_name("iwdt", 4), "interrupt watchdog")
        self.assertIn("pseudo", pr.cause_name("fault", 4, 1))

    def test_rtc_ranges(self):
        updater = [(".rtc.force_slow", 0x50000000, 0x20), (".rtc_slow_reserved", 0x50001FE8, 0x18),
                   (".rtc_noinit", 0x50000000, 0)]
        ok, rng, hits = pr.rtc_check_ranges((0x50000000, 0x130), 32, updater)
        self.assertTrue(ok)
        self.assertEqual(rng, (0x50000020, 0x50000130))
        ok, _, hits = pr.rtc_check_ranges((0x50000000, 0x130), 0, updater)
        self.assertFalse(ok)
        self.assertEqual(hits[0][0], ".rtc.force_slow")
        ok, _, hits = pr.rtc_check_ranges((0x50001F00, 0x100), 32, updater)
        self.assertFalse(ok)
        self.assertEqual(hits[0][0], ".rtc_slow_reserved")


class Decode(unittest.TestCase):
    def setUp(self):
        self.calls = []

        def fake(exe, elf, addrs):
            self.calls.append(list(addrs))
            return {a: "func_%x at /src/main.c:%d" % (a, a & 0xFFF) for a in addrs}
        self.real = pr.addr2line
        pr.addr2line = fake

    def tearDown(self):
        pr.addr2line = self.real

    def test_decode_and_report(self):
        with tempfile.TemporaryDirectory() as d:
            elf = Path(d) / "fw.elf"
            elf.write_bytes(b"\x7fELF not really")
            rec = pr.parse_lines(LINES)[0]
            dec = pr.decode(rec, elf, exe="addr2line")
            self.assertEqual(self.calls[0][0], 0x400d5a10)
            self.assertEqual(self.calls[0][1], 0x400d5b1f)       # caller: a0 back to its call
            self.assertEqual(len(dec["frames"]), 10)
            self.assertFalse(dec["elf_matches"])                 # its SHA is not the record's
            text = pr.format_report(rec, dec)
            self.assertIn("LoadProhibited", text)
            self.assertIn("/src/main.c:", text)
            self.assertIn("WARNING", text)
            rec.fields["elf"] = pr.elf_sha_prefix(elf)
            self.assertTrue(pr.decode(rec, elf, exe="addr2line")["elf_matches"])
            rec.fields["elf"] = "0000000000000000"              # unknown: no warning
            self.assertIsNone(pr.decode(rec, elf, exe="addr2line")["elf_matches"])

    def test_main_decode_saves(self):
        with tempfile.TemporaryDirectory() as d:
            log = Path(d) / "udplog.log"
            log.write_text("\n".join(udplog_form(l) for l in LINES) + "\n", encoding="utf-8")
            out = Path(d) / "out"
            rc = pr.main(["decode", str(log), "--elf", str(Path(d) / "missing.elf"), "--out", str(out)])
            self.assertEqual(rc, 0)
            rep = json.loads((out / "report.json").read_text(encoding="utf-8"))
            self.assertEqual(rep["records"][0]["record"]["task"], "mic_rx")
            self.assertEqual(len((out / "lines.txt").read_text(encoding="utf-8").strip().splitlines()), 5)
            self.assertEqual(pr.main(["decode", str(out / "report.txt"), "--no-save"]), 1)


class RealElf(unittest.TestCase):
    """addr2line against build_u1 when the build and the toolchain are on this PC."""

    def test_symbol_back_to_its_file(self):
        exe = pr.find_addr2line()
        if not exe or not pr.DEFAULT_ELF.exists():
            self.skipTest("no build_u1 ELF or no xtensa toolchain")
        nm = subprocess.run([exe.replace("addr2line", "nm"), str(pr.DEFAULT_ELF)], capture_output=True, text=True)
        addr = next((int(l.split()[0], 16) for l in nm.stdout.splitlines() if l.endswith(" panic_rec_boot")), None)
        if addr is None:
            self.skipTest("this build has no panic_rec_boot")
        got = pr.addr2line(exe, pr.DEFAULT_ELF, [addr])
        self.assertIn("panic_rec.c", got[addr])


if __name__ == "__main__":
    unittest.main()
