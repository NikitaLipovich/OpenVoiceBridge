"""The microphone path toward the phone (plan u1-audio-fix goal 003): the firmware's main/ul_gain.c on the PC
(ulgainhost.dll, built on first use) against its Python mirror tools/bench/ulgain.py: the same samples on reference
buffers (talkers at several levels, hostile full-scale bursts, the test source, settings changed mid-way); nothing over
ul_lim_db; talkers brought into -20..-24 dBFS; the high-pass (DC, 48 Hz, speech band); the fixed-gain mode; the knobs in
ul_gain_ctl.c are the harness's names; the glue in main.c and CMakeLists.txt.
"""
import re
import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "bench"))
import ulgain as U  # noqa: E402

MAIN = HERE.parent.parent / "main"
RATE, FR = U.RATE, U.FRAME


def speech(seconds, level_db, seed=1, noise_db=-30):
    """Noise through a 4 Hz syllable envelope with word pauses, active RMS at level_db, room noise noise_db under."""
    r = np.random.default_rng(seed)
    n = int(seconds * RATE)
    t = np.arange(n) / RATE
    x = np.convolve(r.standard_normal(n), [1, 0.6, 0.2], "same")
    env = np.clip(np.sin(2 * np.pi * 4 * t), 0, None) * (r.random(int(seconds) + 1) > 0.25).repeat(RATE)[:n]
    y = x * env
    m = env > 0.05
    y = y / np.sqrt(np.mean(y[m] ** 2)) * 32768 * 10 ** (level_db / 20)
    y = y + r.standard_normal(n) * 32768 * 10 ** ((level_db + noise_db) / 20)
    return np.clip(np.round(y), -32768, 32767).astype(np.int16), m


def hostile(seed=5):
    rng = np.random.default_rng(seed)
    parts = [np.zeros(RATE // 2, np.int16), speech(3, -40, 9)[0]]
    for _ in range(25):
        parts.append(np.zeros(int(rng.integers(1, 2 * FR)), np.int16))
        amp = int(rng.choice([3000, 20000, 32767]))
        parts.append(np.where(np.arange(int(rng.integers(5, 800))) % 16 < 8, amp, -amp).astype(np.int16))
    parts.append(np.full(600, 32767, np.int16))
    parts.append(np.full(600, -32768, np.int16))
    x = np.concatenate(parts)
    return x[:len(x) // FR * FR]


def active_db(y, m, skip_s):
    s = int(skip_s * RATE)
    v = y[s:].astype(float)[m[s:len(y)]]
    return 10 * np.log10(np.mean(v ** 2) / 32768 ** 2)


def both(x, cfg, changes=()):
    """Runs C and Python frame by frame; changes: [(frame, cfg)] applied before that frame. -> (y_c, y_py)."""
    c, p = U.CUl(cfg), U.PyUl(cfg)
    outs = ([], [])
    nf = len(x) // FR
    ch = dict(changes)
    for f in range(nf):
        if f in ch:
            c.apply(ch[f])
            p.apply(ch[f])
        fr = x[f * FR:(f + 1) * FR]
        for k, u in enumerate((c, p)):
            a = u.pre(fr)
            b = U.lpf_main(a)
            y, _ = u.post(b)
            outs[k].append(y)
    return np.concatenate(outs[0]), np.concatenate(outs[1])


class Parity(unittest.TestCase):
    def test_hpf_coefficients(self):
        for fc in (0, 19, 20, 60, 80, 100, 123.5, 150, 300, 400, 1000):
            self.assertEqual(U.hpf_coefs(fc), U.c_hpf_coefs(fc), fc)

    def test_same_samples_on_reference_buffers(self):
        d = U.defaults()
        cases = {
            "talker-30": (speech(4, -30, 1)[0], d, ()),
            "talker-10": (speech(4, -10, 2)[0], d, ()),
            "hostile": (hostile(), d, ()),
            "test source": (np.zeros(3 * RATE, np.int16), dict(d, test_db=-12.0), ()),
            "fixed gain": (speech(3, -25, 3)[0], dict(d, agc_on=0, gain_db=12.0), ()),
            "changes": (speech(6, -28, 4)[0], d, [(60, dict(d, hpf_hz=150.0, target_db=-20.0)),
                                                   (120, dict(d, hpf_hz=0.0, agc_on=0, lim_db=-6.0)),
                                                   (200, dict(d, hpf_hz=80.0, gain_db=0.0, test_db=-20.0)),
                                                   (300, dict(d, max_db=6.0))]),
        }
        for name, (x, cfg, changes) in cases.items():
            x = x[:len(x) // FR * FR]
            yc, yp = both(x, cfg, changes)
            diff = np.flatnonzero(yc != yp)
            self.assertEqual(len(diff), 0, f"{name}: first differing sample {diff[:5]} c={yc[diff[:5]]} py={yp[diff[:5]]}")
            self.assertGreater(int(np.abs(yc.astype(int)).max()), 100, name)    # not a silent pass


class Behaviour(unittest.TestCase):
    def test_nothing_over_the_ceiling(self):
        x = hostile()
        for lim in (-1.0, -2.0, -6.0):
            for agc in (1, 0):
                cfg = dict(U.defaults(), lim_db=lim, agc_on=agc, gain_db=20.0)
                y, info = U.chain(x, cfg, "c")
                ceil = 32768 * 10 ** (lim / 20)
                self.assertLessEqual(int(np.abs(y.astype(int)).max()), ceil + 1, (lim, agc))
                self.assertTrue(info["lim"].any())
        u = U.CUl(U.defaults())
        u.post(U.lpf_main_fast(u.pre(x)))
        self.assertEqual(u.clips(), 0)
        self.assertGreater(int(np.sum(np.clip(x.astype(int) * 4, -32768, 32767) >= 32767)), 1000)   # a fixed x4 clips

    def test_talkers_to_the_window(self):
        for lv in (-38, -30, -22, -14, -8):
            x, m = speech(30, lv, seed=50 - lv)
            y, _ = U.chain(x, U.defaults(), "c")
            got = active_db(y, m, 10)
            self.assertTrue(-24.5 <= got <= -20.0, (lv, round(got, 1)))
            self.assertLess(int(np.abs(y.astype(int)).max()), 32700)

    def test_high_pass(self):
        t = np.arange(4 * RATE) / RATE
        for f, lo, hi in ((48, -40, -12), (10, -80, -35), (1000, -0.5, 0.5), (3000, -0.5, 0.5)):
            x = np.round(8000 * np.sin(2 * np.pi * f * t) + 1500).astype(np.int16)      # with DC
            u = U.CUl(dict(U.defaults(), agc_on=0, gain_db=0.0))
            a = u.pre(x)[2 * RATE:].astype(float)
            g = 20 * np.log10(np.sqrt(np.mean((a - 0) ** 2)) / (8000 / np.sqrt(2)))
            self.assertTrue(lo <= g <= hi, (f, round(g, 2)))
        x = np.full(2 * RATE, 3000, np.int16)
        a = U.CUl(U.defaults()).pre(x)
        self.assertLessEqual(int(np.abs(a[RATE:].astype(int)).max()), 1)              # DC gone
        a = U.CUl(dict(U.defaults(), hpf_hz=0.0)).pre(x)
        self.assertTrue(np.array_equal(a, x[:len(a)]))                                  # off: untouched

    def test_fixed_gain(self):
        x, m = speech(6, -30, 7)
        cfg = dict(U.defaults(), agc_on=0, gain_db=6.0, hpf_hz=0.0)
        y, info = U.chain(x, cfg, "c")
        self.assertLess(float(np.ptp(info["gain_db"])), 0.01)
        self.assertAlmostEqual(float(info["gain_db"][-1]), 6.0, delta=0.05)

    def test_cli(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "in.wav"
            U.write_wav(p, speech(3, -30, 8)[0])
            self.assertEqual(U.main([str(p), "--out", str(Path(d) / "out.wav"), "--set", "ul_target_db=-20"]), 0)
            self.assertTrue((Path(d) / "out.wav").exists())


class Glue(unittest.TestCase):
    def test_registry_names(self):
        src = (MAIN / "ul_gain_ctl.c").read_text(encoding="utf-8")
        names = set(re.findall(r'\.name = "(ul_[a-z0-9_]+)"', src))
        self.assertEqual(names, set(U.PARAMS) | {"ul_on"})
        self.assertTrue(all(len(n) <= 15 for n in names))
        self.assertIn('"ul_test_db"', src)
        self.assertRegex(src, r'"ul_test_db".*\n?.*TP_NOSAVE')

    def test_main_calls_the_path(self):
        main = (MAIN / "main.c").read_text(encoding="utf-8")
        self.assertIn('#include "ul_gain_ctl.h"', main)
        self.assertIn("ul_gain_start();", main)
        pre, post, ns = main.find("ul_gain_run_pre("), main.find("ul_gain_run_post("), main.find("voice_ns_frame(mono_buf")
        self.assertTrue(0 < pre < ns < post, (pre, ns, post))
        self.assertIn('strcmp(cmd, "ula")', main)
        cm = (MAIN / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('"ul_gain.c"', cm)
        self.assertIn('"ul_gain_ctl.c"', cm)


if __name__ == "__main__":
    unittest.main()
