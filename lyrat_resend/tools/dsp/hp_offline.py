"""Offline run of the U1 headphone path (plan u1-audio-fix goal 005): the firmware's main/hp_path.c (hphost.dll, built
by tools/ota_test/build_hp.cmd when missing or older) over a downlink wav, frame by frame as i2s_tx_task feeds it
(240 samples, one stream from the first frame, or a new stream after each run of >= --gap-ms of exact zeros when
--gaps), at a given volume and amplifier profile. Writes the processed wav and prints/writes a JSON report: peaks in/out
against the ceiling, limiter samples, clamps, repaired spikes, the largest sample step in/out and the difference to the
input: clicks in/out (a lone outstanding second difference).

  python tools/dsp/hp_offline.py IN.wav --out OUT.wav [--vol-db 0] [--amp nhpt|tda1308] [--json R.json]
         [--set name=value ...]   (cfg names: ceil_nhpt ceil_tda dc_hz lpf_hz ramp_ms fade_ms rel_ms dck
          gate_db gate_ms; gate_db -90 = gate off)
"""
import argparse
import ctypes as C
import json
import subprocess
import sys
import wave
from pathlib import Path

import numpy as np

TOOLS = Path(__file__).resolve().parent.parent
MAIN = TOOLS.parent / "main"
OTA = TOOLS / "ota_test"
DLL = OTA / "build" / "hphost.dll"
BUILD = OTA / "build_hp.cmd"
SOURCES = [MAIN / "hp_path.c", MAIN / "hp_path.h", OTA / "hp_host.c", BUILD]
FRAME = 240
CFG_NAMES = ["on", "amp", "ceil_nhpt", "ceil_tda", "dc_hz", "lpf_hz", "ramp_ms", "fade_ms", "rel_ms", "dck", "gate_db",
             "gate_ms"]
AMPS = {"nhpt": 0, "tda1308": 1}

_lib = None


def lib():
    global _lib
    if _lib is None:
        if not DLL.exists() or DLL.stat().st_mtime < max(s.stat().st_mtime for s in SOURCES):
            r = subprocess.run(["cmd", "/c", str(BUILD)], capture_output=True, text=True, timeout=300)
            if r.returncode != 0 or not DLL.exists():
                raise RuntimeError("hphost.dll build failed: " + (r.stdout + r.stderr)[-2000:])
        L = C.CDLL(str(DLL))
        L.hph_cfg.argtypes = [C.c_int, C.c_int] + [C.c_float] * 7 + [C.c_int]
        L.hph_process.argtypes = [C.POINTER(C.c_short), C.POINTER(C.c_short), C.c_int, C.c_float, C.c_int, C.c_int]
        L.hph_gate.argtypes = [C.c_float, C.c_float]
        L.hph_get_cfg.argtypes = [C.POINTER(C.c_float)]
        L.hph_stats.argtypes = [C.POINTER(C.c_uint), C.POINTER(C.c_float)]
        _lib = L
    return _lib


class Path_:
    """The C path with its own configuration (one instance at a time: the DLL keeps one state)."""

    def __init__(self, **cfg):
        self.L = lib()
        self.L.hph_init()
        self.set(**cfg)
        self.delay = self.L.hph_delay()

    def cfg(self):
        o = (C.c_float * 12)()
        self.L.hph_get_cfg(o)
        return dict(zip(CFG_NAMES, [float(v) for v in o]))

    def set(self, **kw):
        c = self.cfg()
        for k, v in kw.items():
            if k not in c:
                raise KeyError(k)
            c[k] = AMPS.get(v, v) if k == "amp" else float(v)
        self.L.hph_cfg(int(c["on"]), int(c["amp"]), *[c[k] for k in CFG_NAMES[2:9]], int(c["dck"]))
        self.L.hph_gate(c["gate_db"], c["gate_ms"])

    def frame(self, x, vol_db=0.0, first=False, real=None):
        x = np.ascontiguousarray(x, dtype=np.int16)
        out = np.zeros(len(x), dtype=np.int16)
        self.L.hph_process(x.ctypes.data_as(C.POINTER(C.c_short)), out.ctypes.data_as(C.POINTER(C.c_short)), len(x),
                           float(vol_db), int(first), len(x) if real is None else int(real))
        return out

    def stats(self):
        u = (C.c_uint * 7)()
        f = (C.c_float * 2)()
        self.L.hph_stats(u, f)
        d = dict(zip(["frames", "lim_samples", "clamps", "spikes", "starts", "tails", "gated"], list(u)))
        d["peak_out"], d["min_gr"] = float(f[0]), float(f[1])
        return d

    def run(self, x, vol_db=0.0, gaps_ms=0.0):
        """x int16 mono; frames of 240 as the firmware. With gaps_ms > 0 a run of zeros that long ends the stream."""
        n = len(x) // FRAME * FRAME
        out = np.zeros(n, dtype=np.int16)
        first = True
        zrun = 0
        gap = int(gaps_ms * 16) if gaps_ms > 0 else 0
        for k in range(0, n, FRAME):
            f = x[k:k + FRAME]
            if gap:
                nz = np.flatnonzero(f)
                if first and len(nz) == 0:
                    zrun += FRAME
                    continue        # silence between streams: the firmware writes nothing (auto_clear zeros)
                if len(nz) == 0:
                    zrun += FRAME
                    if zrun >= gap:
                        # the stream stopped: the previous frame was its last, nothing to fade now
                        first = True
                    continue
                zrun = FRAME - 1 - nz[-1]
            out[k:k + FRAME] = self.frame(f, vol_db, first)
            first = False
        return out


def clicks(v, k=8.0, floor=0.02):
    """Samples whose second difference stands out of its neighbourhood: > k times the RMS of the second difference in
    +-5 ms around it and > floor (full scale 1). Speech has some (consonants); what counts is that the path adds none
    (clicks_out <= clicks_in at unity volume); a step or a lone spike makes one or two."""
    d2 = np.abs(np.diff(v, 2))
    w = 80
    e = np.convolve(d2 ** 2, np.ones(2 * w + 1) / (2 * w + 1), mode="same")
    rms = np.sqrt(np.maximum(e - d2 ** 2 / (2 * w + 1), 0) * (2 * w + 1) / (2 * w))   # without the sample itself
    return int(((d2 > k * rms) & (d2 > floor)).sum())


def report(x, y, delay, ceil_db, stats):
    xf = x[: len(y)].astype(np.float64) / 32768
    yf = y.astype(np.float64) / 32768
    db = lambda v: round(20 * np.log10(v + 1e-12), 2)
    al = yf[delay:]
    ref = xf[: len(al)]
    r = {
        "seconds": round(len(y) / 16000, 2),
        "peak_in_dbfs": db(np.abs(xf).max()),
        "peak_out_dbfs": db(np.abs(yf).max()),
        "ceil_dbfs": ceil_db,
        "over_ceiling_out": int((np.abs(yf) > 10 ** (ceil_db / 20) + 1.5 / 32768).sum()),
        "clipped_out": int((np.abs(y.astype(np.int32)) >= 32767).sum()),
        "max_step_in": round(float(np.abs(np.diff(xf)).max()), 4),
        "max_step_out": round(float(np.abs(np.diff(yf)).max()), 4),
        "clicks_in": clicks(xf),
        "clicks_out": clicks(yf),
        "dc_in_lsb": round(float(xf.mean() * 32768), 2),
        "dc_out_lsb": round(float(yf.mean() * 32768), 2),
    }
    # gate: frames of the input louder than -45 dBFS whose output (delay-aligned) is all zeros - speech cut by the gate
    nf = (len(y) - delay) // FRAME
    pin = np.abs(xf[: nf * FRAME]).reshape(nf, FRAME).max(1)
    pout = np.abs(yf[delay: delay + nf * FRAME]).reshape(nf, FRAME).max(1)
    r["speech_frames_gated"] = int(((pin > 10 ** (-45 / 20)) & (pout == 0)).sum())
    r["zero_out_frames_pct"] = round(100.0 * float((pout == 0).mean()), 1)
    r["zero_in_frames_pct"] = round(100.0 * float((pin == 0).mean()), 1)
    r.update(stats)
    return r


def read_wav(p):
    w = wave.open(str(p))
    ch, fs = w.getnchannels(), w.getframerate()
    if fs != 16000 or w.getsampwidth() != 2:
        raise SystemExit(f"{p}: need 16 kHz 16-bit, got {fs} Hz {8 * w.getsampwidth()} bit")
    return np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16).reshape(-1, ch)[:, 0].copy()


def write_wav(p, y):
    w = wave.open(str(p), "wb")
    w.setnchannels(1)
    w.setsampwidth(2)
    w.setframerate(16000)
    w.writeframes(y.astype(np.int16).tobytes())
    w.close()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("wav")
    ap.add_argument("--out")
    ap.add_argument("--vol-db", type=float, default=0.0)
    ap.add_argument("--amp", choices=list(AMPS), default="nhpt")
    ap.add_argument("--gaps-ms", type=float, default=0.0, help="a run of zeros this long ends a stream (0: one stream)")
    ap.add_argument("--set", action="append", default=[], metavar="NAME=VALUE")
    ap.add_argument("--json")
    a = ap.parse_args(argv)
    kw = {"amp": a.amp}
    for s in a.set:
        k, v = s.split("=", 1)
        kw[k] = float(v)
    p = Path_(**kw)
    x = read_wav(a.wav)
    y = p.run(x, a.vol_db, a.gaps_ms)
    c = p.cfg()
    ceil = c["ceil_tda"] if int(c["amp"]) == 1 else c["ceil_nhpt"]
    r = report(x, y, p.delay, ceil, p.stats())
    r.update({"wav": str(a.wav), "vol_db": a.vol_db, "cfg": c})
    if a.out:
        write_wav(a.out, y)
    txt = json.dumps(r, indent=1, ensure_ascii=False)
    if a.json:
        Path(a.json).write_text(txt, encoding="utf-8")
    print(txt)
    return 0


if __name__ == "__main__":
    sys.exit(main())
