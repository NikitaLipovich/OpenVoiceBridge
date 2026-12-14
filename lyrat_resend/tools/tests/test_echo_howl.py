"""The echo and howl control of U1 (plan u1-audio-fix goal 004): the firmware's main/echo_howl.c on the PC (echohost.dll,
built on first use by tools/dsp/echo_offline.py). Synthetic voices only (speech_synth.py):
- AEC: echo of the far voice through a headphone->MEMS path cancelled by >= 20 dB, also after the path doubles;
- double talk: the near voice comes out no worse than with the AEC off (the double-talk test and the two paths hold);
- howl: a closed loop with gain > 1 at 460 Hz grows without the stage and is held down by the notches alone and by
  the AEC alone; voices (harmonics one F0 apart) never make a notch;
- the reference timeline: the delay maps sample-exact, idle headphones give zeros, a stalled writer re-syncs;
- the glue in main.c / CMakeLists.txt / echo_howl_ctl.c.
"""
import re
import sys
import unittest
from pathlib import Path

import numpy as np
import scipy.signal as ss

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "dsp"))
sys.path.insert(0, str(HERE))
import echo_offline as eo  # noqa: E402
import speech_synth  # noqa: E402

MAIN = HERE.parent.parent / "main"
RATE, FR = eo.RATE, eo.FRAME


def rms_db(x):
    return 10 * np.log10(np.mean(np.asarray(x, float) ** 2) / 32768 ** 2 + 1e-20)


def voice(seconds, seed, level_db):
    x, _ = speech_synth.script(seconds, [(0.1, seconds - 0.2)], level_db=level_db, seed=seed)
    return x.astype(float)


def headphone_ir(erl_db):
    t = np.arange(int(0.02 * RATE)) / RATE
    h = np.zeros_like(t)
    k0 = int(0.0015 * RATE)
    tt = t[k0:] - t[k0]
    h[k0:] = np.exp(-tt / 0.0012) * np.cos(2 * np.pi * 2000 * tt) + 0.3 * np.exp(-tt / 0.0006)
    return h * 10 ** (-erl_db / 20) / np.sqrt(np.sum(h ** 2))


def i16(x):
    return np.clip(np.round(x), -32768, 32767).astype(np.int16)


def echo_scene(erl_db, T=24, sys_ms=40, near_from=None, near_to=None, double_at=None, seed=1):
    n = T * RATE
    far = voice(T, seed, -26)[:n]
    near = np.zeros(n)
    if near_from is not None:
        a, b = int(near_from * RATE), int(near_to * RATE)
        near[a:b] = voice(near_to - near_from, seed + 10, -28)[:b - a]
    echo = ss.lfilter(headphone_ir(erl_db), 1, far)
    if double_at is not None:
        echo[int(double_at * RATE):] *= 2
    D = int(sys_ms * RATE / 1000)
    echo = np.r_[np.zeros(D), echo[:-D]]
    noise = np.random.default_rng(seed).standard_normal(n) * 32768 * 10 ** (-65 / 20)
    return i16(far), i16(near + echo + noise), near + noise, echo


class Aec(unittest.TestCase):
    def test_echo_cancelled_and_path_change_tracked(self):
        far, mic, clean, echo = echo_scene(10, double_at=14)
        r = eo.Echo(delay_ms=35, res_db=0, howl_on=0).run(mic, far)
        y = r["y"].astype(float)
        for a, b in ((4, 12), (17, 24)):     # converged, and after the path doubled at 14 s
            s = slice(a * RATE, b * RATE)
            res = rms_db(y[s] - clean[s]) - rms_db(echo[s])
            self.assertLess(res, -20, (a, b, res))
        self.assertEqual(r["stats"]["resets"], 0)

    def test_double_talk_never_worse_than_off(self):
        for erl in (6, 30):
            far, mic, clean, echo = echo_scene(erl, near_from=12, near_to=22)
            s = slice(13 * RATE, 22 * RATE)
            off = rms_db(mic[s] - clean[s])
            y = eo.Echo(delay_ms=35, howl_on=0, res_db=0).run(mic, far)["y"].astype(float)
            on = rms_db(y[s] - clean[s])
            self.assertLess(on, off + 1.0, (erl, on, off))

    def test_near_alone_untouched(self):
        T = 8
        near = i16(voice(T, 4, -28))
        r = eo.Echo(delay_ms=35).run(near, np.zeros(T * RATE, np.int16))
        y = r["y"].astype(float)
        self.assertLess(rms_db(y - near[:len(y)]) - rms_db(near), -40)
        self.assertEqual(r["stats"]["howls"], 0)


class Howl(unittest.TestCase):
    @staticmethod
    def loop(cfg, LG=3.0, T=24, fh=460.0):
        """out -> 380 ms -> peaking +24 dB at fh -> headphones (reference) -> 40 ms -> headphone path -> mic."""
        n = T * RATE // FR * FR
        near = voice(T, 7, -28)[:n]
        h = headphone_ir(10)
        A = 10 ** (24 / 40)
        w0 = 2 * np.pi * fh / RATE
        al = np.sin(w0) / 8
        b = np.array([1 + al * A, -2 * np.cos(w0), 1 - al * A])
        a = np.array([1 + al / A, -2 * np.cos(w0), 1 - al / A])
        b, a = b / a[0], a / a[0]
        fg = np.arange(100, 4000, 5.0)
        L = np.abs(ss.freqz(h, 1, worN=fg, fs=RATE)[1] * ss.freqz(b, a, worN=fg, fs=RATE)[1])
        g = 10 ** (LG / 20) / L.max()
        Dl, Ds = int(0.38 * RATE), int(0.04 * RATE)
        e = eo.Echo(**cfg)
        out, hp = np.zeros(n), np.zeros(n)
        zp, zh = np.zeros(2), np.zeros(len(h) - 1)
        noise = np.random.default_rng(3).standard_normal(n) * 32768 * 10 ** (-65 / 20)
        for f in range(n // FR):
            i, j = f * FR, (f + 1) * FR
            src = out[i - Dl:j - Dl] if i >= Dl else np.zeros(FR)
            y, zp = ss.lfilter(b, a, src * g, zi=zp)
            hp[i:j] = np.clip(y, -32768, 32767)
            hs = hp[i - Ds:j - Ds] if i >= Ds else np.zeros(FR)
            ec, zh = ss.lfilter(h, 1, hs, zi=zh)
            out[i:j] = e.run(i16(near[i:j] + ec + noise[i:j]), i16(hp[i:j]))["y"]
        sos = ss.butter(4, [420, 530], "bandpass", fs=RATE, output="sos")
        bo, bn = ss.sosfilt(sos, out), ss.sosfilt(sos, near)
        tail = slice((T - 8) * RATE, T * RATE)
        return rms_db(bo[tail]), rms_db(bn[tail]), e.stats()

    def test_loop_grows_without_and_is_held_with_each_stage(self):
        off, near, _ = self.loop(dict(aec_on=0, howl_on=0))
        self.assertGreater(off, near + 15)
        notch, _, st = self.loop(dict(aec_on=0, howl_on=1))
        self.assertLess(notch, near + 3)
        self.assertGreater(st["howls"], 0)
        self.assertLess(abs(st["last_howl_hz"] - 460), 25)
        aec, _, _ = self.loop(dict(aec_on=1, howl_on=0, delay_ms=35))
        self.assertLess(aec, near + 3)

    def test_voices_make_no_notch(self):
        for seed in range(4):
            x, _ = speech_synth.script(20, [(0.2, 6), (7, 6), (14, 5.5)], level_db=-12, noise_db=-60, seed=seed)
            r = eo.Echo(aec_on=0).run(x)
            self.assertEqual(r["stats"]["howls"], 0, seed)

    def test_steady_tone_gets_a_deep_notch_then_released(self):
        t = np.arange(6 * RATE) / RATE
        x = i16(np.where(t < 3, 0.25 * 32768 * np.sin(2 * np.pi * 1700 * t), 0))
        e = eo.Echo(aec_on=0, howl_db=24)
        y = e.run(x)["y"].astype(float)
        self.assertLess(rms_db(y[2 * RATE:3 * RATE]), rms_db(x[2 * RATE:3 * RATE]) - 20)
        f = e.notches()
        self.assertEqual(len(f), 1)
        self.assertLess(abs(f[0][0] - 1700), 20)
        # released after the hold: 20 s + 24 dB at 3 dB/s
        e.run(np.zeros(30 * RATE, np.int16))
        self.assertEqual(e.notches(), [])

    def test_notch_coefficients(self):
        b0, b1, b2, a1, a2 = eo.notch_coefs(1000, 20, 10)
        w = np.exp(-1j * 2 * np.pi * np.array([1000, 3000]) / RATE)
        H = (b0 + b1 * w + b2 * w ** 2) / (1 + a1 * w + a2 * w ** 2)
        self.assertAlmostEqual(20 * np.log10(abs(H[0])), -20, delta=0.1)
        self.assertGreater(20 * np.log10(abs(H[1])), -0.5)


class Timeline(unittest.TestCase):
    def test_delay_is_sample_exact(self):
        """mic = 0.5 x reference D ms later: a one-partition filter (7.5 ms) placed at delay_ms = D cancels it, one
        placed 10 ms late cannot (the echo is before its first tap)."""
        n = 6 * RATE // FR * FR
        rng = np.random.default_rng(5)
        ref = i16(rng.standard_normal(n) * 3000)
        for ms in (0, 35, 100):
            mic = i16(np.r_[np.zeros(ms * 16), ref[:n - ms * 16].astype(float)] * 0.5)
            tail = slice(4 * RATE, n)
            ok = eo.Echo(delay_ms=ms, parts=1, howl_on=0, res_db=0).run(mic, ref)
            self.assertLess(rms_db(ok["y"][tail]) - rms_db(mic[tail]), -25, ms)
            self.assertEqual(ok["stats"]["underruns"], 0)
            late = eo.Echo(delay_ms=ms + 10, parts=1, howl_on=0, res_db=0).run(mic, ref)
            self.assertGreater(rms_db(late["y"][tail]) - rms_db(mic[tail]), -3, ms)

    def test_idle_writer_gives_zeros_and_stall_resyncs(self):
        n = 6 * RATE // FR * FR
        nf = n // FR
        rng = np.random.default_rng(2)
        ref = i16(rng.standard_normal(n) * 3000)
        write = np.ones(nf, np.uint8)
        write[100:110] = 0      # the headphone side stalls for 150 ms
        e = eo.Echo(delay_ms=20, howl_on=0)
        r = e.run(i16(rng.standard_normal(n) * 30), ref, write)
        hv = r["frames"]["have_ref"]
        self.assertTrue(np.all(hv[102:110] == 0))
        self.assertTrue(np.all(hv[111:] == 1))
        self.assertGreaterEqual(r["stats"]["resyncs"], 2)


class Glue(unittest.TestCase):
    def test_main_and_build(self):
        m = (MAIN / "main.c").read_text(encoding="utf-8")
        self.assertIn('#include "echo_howl_ctl.h"', m)
        self.assertRegex(m, r"echo_howl_start\(\);")
        # the reference after the headphone path, the stage before the gate/noise suppression and the gain
        tx = m.index("hp_path_run(mono_buf, stereo_buf")
        self.assertGreater(m.index("echo_howl_ref_stereo(stereo_buf"), tx)
        run = m.index("echo_howl_run(mono_buf")
        self.assertLess(m.index("ul_gain_run_pre(mono_buf"), run)
        self.assertLess(run, m.index("voice_ns_frame(mono_buf"))
        self.assertLess(run, m.index("ul_gain_run_post(mono_buf"))
        self.assertIn('"eca"', m)
        cm = (MAIN / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertRegex(cm, r'"echo_howl\.c" "echo_howl_ctl\.c"')
        ctl = (MAIN / "echo_howl_ctl.c").read_text(encoding="utf-8")
        names = re.findall(r'\.name = "(\w+)"', ctl)
        self.assertEqual(names, ["ec_on", "ec_delay_ms", "ec_parts", "ec_res_db", "ec_howl", "ec_howl_db",
                                 "ec_howl_th"])
        self.assertTrue(all(len(x) <= 15 for x in names))


if __name__ == "__main__":
    unittest.main()
