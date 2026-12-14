"""The parameter registry of the headset (plan u1-audio-fix goal 002, docs/PARAMS.md): the firmware's main/tune_params.c
on the PC (tunehost.dll, built on first use or when a source is newer) — register with the saved value or the default,
clamping, the command "p" (list in pages that fit one reply, get, set, save of what differs only, defaults, reset,
nosave), and hp_tune.py against a board model that answers with the same C code (pages, a lost answer asked again with
the same seq, calibration JSON, the keys); the glue in main.c read from the source (old knobs on the registry).
"""
import ctypes as C
import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "bench"))
import hp_tune  # noqa: E402

ROOT = HERE.parent.parent
MAIN = ROOT / "main"
OTA_TEST = HERE.parent / "ota_test"
DLL = OTA_TEST / "build" / "tunehost.dll"
BUILD = OTA_TEST / "build_tune.cmd"
SOURCES = [MAIN / "tune_params.c", MAIN / "tune_params.h", OTA_TEST / "tune_host.c", BUILD]
REPLY_CAP = 1023        # CTL_MAX_PAYLOAD less the status byte
F, I, B = 0, 1, 2
NOSAVE = 1

_lib = None


def lib():
    global _lib
    if _lib is None:
        if not DLL.exists() or DLL.stat().st_mtime < max(s.stat().st_mtime for s in SOURCES):
            r = subprocess.run(["cmd", "/c", str(BUILD)], capture_output=True, text=True, timeout=300)
            if r.returncode != 0 or not DLL.exists():
                raise RuntimeError("tunehost.dll build failed: " + (r.stdout + r.stderr)[-2000:])
        L = C.CDLL(str(DLL))
        L.host_tp_register.argtypes = [C.c_char_p, C.c_int, C.c_float, C.c_float, C.c_float, C.c_float, C.c_uint,
                                       C.c_int, C.c_int]
        L.host_tp_command.argtypes = [C.c_char_p, C.c_char_p, C.c_int]
        L.host_tp_set.argtypes = [C.c_int, C.c_float]
        L.host_tp_set.restype = C.c_float
        L.host_tp_value.restype = C.c_float
        L.host_applied.restype = C.c_float
        L.host_external.argtypes = [C.c_int, C.c_float]
        L.host_mem_get.argtypes = [C.c_char_p, C.POINTER(C.c_float)]
        L.host_mem_put.argtypes = [C.c_char_p, C.c_float]
        L.host_tp_find.argtypes = [C.c_char_p]
        L.host_tp_register_null_apply.argtypes = [C.c_char_p]
        _lib = L
    return _lib


def reg(name, t=F, lo=0.0, hi=1.0, step=0.1, d=0.0, flags=0, slot=-1, read=False):
    return lib().host_tp_register(name.encode(), t, lo, hi, step, d, flags, slot, int(read))


def cmd(text, cap=REPLY_CAP + 1):
    buf = C.create_string_buffer(cap)
    ok = lib().host_tp_command(text.encode(), buf, cap)
    return bool(ok), buf.value.decode()


def mem(name):
    v = C.c_float()
    return v.value if lib().host_mem_get(name.encode(), C.byref(v)) else None


def board_knobs():
    """The four knobs of main.c as it registers them (values read from the source below)."""
    reg("vol_db", F, -60, 0, 0.5, 0, slot=0)
    reg("hw_db", I, 0, 40, 1, 18, slot=1)
    reg("agc", B, 0, 1, 1, 1, slot=2)
    reg("mute", B, 0, 1, 1, 0, NOSAVE, slot=3, read=True)


class Registry(unittest.TestCase):
    def setUp(self):
        lib().host_mem_clear()
        lib().host_fail_save(0)
        lib().host_tp_init(1)

    def test_register_applies_default_then_saved_value(self):
        self.assertEqual(reg("vol_db", F, -60, 0, 0.5, -6, slot=0), 0)
        self.assertEqual(lib().host_applied(0), -6.0)
        lib().host_mem_put(b"hw_db", 24.0)
        self.assertEqual(reg("hw_db", I, 0, 40, 1, 18, slot=1), 1)
        self.assertEqual(lib().host_applied(1), 24.0)
        self.assertIn("hw_db=24 def=18 min=0 max=40 step=1 t=i saved", cmd("get hw_db")[1])

    def test_bad_registrations_refused(self):
        self.assertEqual(reg("ok_name"), 0)
        for bad in ("ok_name", "", "UPPER", "a b", "x" * 16, "minus-sign"):
            self.assertEqual(reg(bad), -1, bad)
        self.assertEqual(reg("lohi", lo=2, hi=1), -1)
        self.assertEqual(lib().host_tp_register_null_apply(b"noapply"), -1)
        self.assertEqual(reg("x" * 15), 1)          # the NVS key limit itself is fine
        for k in range(46):
            self.assertGreaterEqual(reg("fill%d" % k), 0)
        self.assertEqual(lib().host_tp_count(), 48)
        self.assertEqual(reg("one_more"), -1)

    def test_set_clamps_and_rounds_by_type(self):
        board_knobs()
        self.assertIn("vol_db=-60 ", cmd("set vol_db -99")[1])
        self.assertIn("vol_db=0 ", cmd("set vol_db 3")[1])
        self.assertIn("vol_db=-10.4576 ", cmd("set vol_db -10.4576")[1])    # not rounded to the step
        self.assertIn("hw_db=21 ", cmd("set hw_db 20.6")[1])
        self.assertIn("agc=1 ", cmd("set agc 5")[1])
        self.assertIn("agc=0 ", cmd("set agc off")[1])
        self.assertIn("agc=1 ", cmd("set agc on")[1])
        self.assertEqual(lib().host_applied(1), 21.0)
        ok, text = cmd("set hw_db loud")
        self.assertFalse(ok)
        self.assertIn("no number", text)
        self.assertFalse(cmd("set nothing 1")[0])
        self.assertFalse(cmd("set hw_db")[0])
        self.assertFalse(cmd("get")[0])
        self.assertFalse(cmd("fly")[0])
        self.assertFalse(cmd("")[0])

    def test_read_function_follows_outside_changes(self):
        board_knobs()
        lib().host_external(3, 1.0)                 # the mute key pressed on the board
        self.assertIn("mute=1 ", cmd("get mute")[1])
        self.assertIn("t=b nosave", cmd("get mute")[1])

    def test_save_stores_only_what_differs_and_never_nosave(self):
        board_knobs()
        cmd("set vol_db -6.5")
        cmd("set mute 1")
        ok, text = cmd("save")
        self.assertTrue(ok, text)
        self.assertIn("saved=1", text)
        self.assertEqual(mem("vol_db"), -6.5)
        self.assertIsNone(mem("mute"))
        self.assertIsNone(mem("hw_db"))
        self.assertGreaterEqual(lib().host_commits(), 1)
        cmd("set vol_db 0")                          # back to its default: the saved value goes
        self.assertIn("erased=1", cmd("save")[1])
        self.assertIsNone(mem("vol_db"))

    def test_value_of_an_older_build_equal_to_default_is_erased_on_save(self):
        lib().host_mem_put(b"hw_db", 18.0)
        board_knobs()
        cmd("save")
        self.assertIsNone(mem("hw_db"))

    def test_saved_values_come_back_after_a_restart(self):
        board_knobs()
        cmd("set vol_db -12")
        cmd("set agc 0")
        cmd("set hw_db 30")
        cmd("save")
        lib().host_tp_init(1)                        # a reboot: same store, new table
        board_knobs()
        self.assertEqual([lib().host_applied(k) for k in range(4)], [-12.0, 30.0, 0.0, 0.0])

    def test_defaults_and_reset(self):
        board_knobs()
        cmd("set vol_db -20")
        cmd("save")
        ok, text = cmd("defaults")
        self.assertTrue(ok, text)
        self.assertEqual(lib().host_applied(0), 0.0)
        self.assertEqual(mem("vol_db"), -20.0)       # defaults alone leave the store
        cmd("set vol_db -20")
        ok, text = cmd("reset")
        self.assertTrue(ok, text)
        self.assertEqual(lib().host_applied(0), 0.0)
        self.assertIsNone(mem("vol_db"))
        self.assertNotIn("saved", cmd("get vol_db")[1])

    def test_failed_save_is_reported(self):
        board_knobs()
        cmd("set vol_db -3")
        lib().host_fail_save(1)
        ok, text = cmd("save")
        self.assertFalse(ok)
        self.assertIn("FAILED", text)

    def test_no_store(self):
        lib().host_tp_init(0)
        board_knobs()
        self.assertFalse(cmd("save")[0])
        self.assertTrue(cmd("set vol_db -1")[0])

    def test_list_pages_fit_one_reply_and_cover_everything(self):
        board_knobs()
        for k in range(44):
            reg("module%02d_param" % k, F, -1000.5, 1000.25, 0.125, -999.875)
        names, start, pages = [], 0, 0
        while start is not None:
            ok, text = cmd("list %d" % start)
            self.assertTrue(ok)
            self.assertLessEqual(len(text.encode()), REPLY_CAP)
            got, start = hp_tune.parse_list(text)
            names += [p["name"] for p in got]
            pages += 1
        self.assertEqual(len(names), 48)
        self.assertEqual(len(set(names)), 48)
        self.assertGreater(pages, 2)
        for small in (60, 200):                     # a small buffer still gives whole lines and progress
            ok, text = cmd("list 0", cap=small)
            self.assertTrue(text.startswith("params n=48 from=0 next="))
            for line in text.splitlines()[1:]:
                self.assertIsNotNone(hp_tune.parse_line(line), line)


class FakeChannel:
    """A board on the far side of the S3 that runs the C registry. lose: set of attempt numbers whose answer is lost;
    a repeat of a seq is answered from the copy without running the command again (as main.c does)."""

    def __init__(self, lose=()):
        self.lose = set(lose)
        self.attempt = 0
        self.seq = 100
        self.last = None
        self.runs = []

    def command(self, text, seq=None):
        if seq is None:
            self.seq += 1
            seq = self.seq
        self.attempt += 1
        if self.last and self.last[0] == seq:
            status, reply = self.last[1:]
        else:
            if text.startswith("p ") or text == "p":
                ok, reply = cmd(text[2:])
                status = 0 if ok else 1
            elif text == "agc":
                status, reply = 0, "agc=1 gain_db=0.0"
            else:
                status, reply = 1, "Unknown: '%s'" % text
            self.runs.append(text)
            self.last = (seq, status, reply)
        if self.attempt in self.lose:
            return {"status": None, "text": None, "seq": seq}
        return {"status": status, "text": reply, "seq": seq}


class HpTune(unittest.TestCase):
    def setUp(self):
        lib().host_mem_clear()
        lib().host_tp_init(1)
        board_knobs()

    def run_main(self, argv, ch=None):
        lines = []
        rc = hp_tune.main(argv, channel=ch or FakeChannel(), out=lines.append)
        return rc, lines

    def test_list_get_set_save(self):
        rc, lines = self.run_main(["list"])
        self.assertEqual(rc, 0)
        self.assertEqual([x.split()[0] for x in lines], ["vol_db", "hw_db", "agc", "mute"])
        self.assertEqual(self.run_main(["set", "vol_db", "-7.5"])[0], 0)
        rc, lines = self.run_main(["get", "vol_db"])
        self.assertIn("vol_db=-7.5", lines[0])
        rc, lines = self.run_main(["save"])
        self.assertEqual(rc, 0)
        self.assertEqual(mem("vol_db"), -7.5)
        self.assertEqual(self.run_main(["set", "nope", "1"])[0], 1)

    def test_lost_answer_asked_again_with_the_same_seq(self):
        ch = FakeChannel(lose={1, 2, 3})
        rc, lines = self.run_main(["set", "agc", "off"], ch)
        self.assertEqual(rc, 0)
        self.assertEqual(ch.runs, ["p set agc off"])  # four rounds, run once
        self.assertEqual(lib().host_applied(2), 0.0)
        ch = FakeChannel(lose={1, 2, 3, 4})
        rc, lines = self.run_main(["get", "agc"], ch)
        self.assertEqual((rc, lines), (1, ["no answer"]))

    def test_defaults_from_calibration_json(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "calib.json"
            p.write_text(json.dumps({"params": {"vol_db": -9, "hw_db": 22, "aec_on": 1}, "note": "x"}))
            rc, lines = self.run_main(["defaults", str(p)])
            self.assertEqual(rc, 0)
            self.assertIn("vol_db=-9", lines)
            self.assertIn("not on this board: aec_on", lines)
            self.assertIsNone(mem("vol_db"))
            rc, lines = self.run_main(["defaults", str(p), "--save"])
            self.assertEqual(mem("vol_db"), -9.0)
            self.assertEqual(mem("hw_db"), 22.0)
            p.write_text(json.dumps({"vol_db": -3, "comment": "flat", "agc": False}))
            self.assertEqual(hp_tune.load_calib(p), {"vol_db": -3.0})

    def test_keys(self):
        lines = []
        keys = iter(["+", "+", "-", "[", "0", "[", "-", "down", "right", "right", "left", " ", "down", " ", "a", "m",
                     "s", "x", "q"])
        rc = hp_tune.interactive(hp_tune.Board(FakeChannel()), keys=keys, out=lines.append)
        self.assertEqual(rc, 0)
        # volume: +0.5 +0.5 (clamped at 0) -0.5, -3, back to 0, -3, -0.5 => -3.5
        self.assertEqual(lib().host_applied(0), -3.5)
        # hw_db picked: 18 +1 +1 -1 = 19, space -> default 18
        self.assertEqual(lib().host_applied(1), 18.0)
        # agc picked, space flips it off, then "a" on again; mute on
        self.assertEqual(lib().host_applied(2), 1.0)
        self.assertEqual(lib().host_applied(3), 1.0)
        self.assertEqual(mem("vol_db"), -3.5)
        self.assertIn("vol_db=-3.5 (default 0)", lines[-1])

    def test_step_value(self):
        p = {"type": "f", "value": -10.4576, "step": 0.5, "min": -60, "max": 0}
        self.assertEqual(hp_tune.step_value(p, 1), -10.0)
        self.assertEqual(hp_tune.step_value(p, -1), -11.0)
        self.assertEqual(hp_tune.step_value(dict(p, value=-59.8), -1, 3.0), -60)
        self.assertEqual(hp_tune.step_value({"type": "b", "value": 1.0}, 1), 0.0)


class Glue(unittest.TestCase):
    """main.c: the old commands go through the registry, the command p exists, the module is built."""

    @classmethod
    def setUpClass(cls):
        cls.src = (MAIN / "main.c").read_text(encoding="utf-8")
        cls.cmake = (MAIN / "CMakeLists.txt").read_text(encoding="utf-8")

    def test_built_and_command(self):
        self.assertIn('"tune_params.c"', self.cmake)
        self.assertIn("tune_params_nvs.c", self.cmake)
        self.assertRegex(self.src, r'strcmp\(cmd, "p"\) == 0')
        self.assertIn("tp_command(", self.src)

    def test_old_knobs_registered_with_their_defaults(self):
        for name in ("vol_db", "hw_db", "agc", "mute"):
            self.assertRegex(self.src, r'\.name\s*=\s*"%s"' % name, name)
        self.assertRegex(self.src, r'(?s)"mute"[^;]{0,200}TP_NOSAVE', "mute is never saved: a boot starts with the mic on")
        for old in ("vol", "hw", "agc", "mute"):
            body = re.search(r'strcmp\(cmd, "%s"\) == 0\)(.*?)\n    \} else if' % old, self.src, re.S).group(1)
            self.assertIn("tp_set(", body, old)


if __name__ == "__main__":
    unittest.main()
