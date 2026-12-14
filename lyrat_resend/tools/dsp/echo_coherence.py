"""Is there headphone->microphone echo on U1? (plan u1-audio-fix goal 004): coherence of a call record's down (what the
headphones played) with its up (the microphone line, before the board's processing) at the delays of a local echo.

  python tools/dsp/echo_coherence.py CALL_DIR [--lag-ms 20 200] [--json R.json]

Method: magnitude-squared coherence (MSC) over 300..3400 Hz from 512-sample Hann windows (hop 256) where both lines are
valid (no zero-fill gap of >= 60 samples) and down is active (> -50 dBFS), for every delay in --lag-ms (1 ms steps).
Null: the same at delays 2000 ms later (no physical relation, same data). Positive control: up -> down at 360..400 ms
(the far end's return of the sent voice, present in the call of 2026-12-14) - shows the method sees an echo there is.

Verdict, printed last:
  ECHO none    max MSC <= threshold = max(1.5 x null p99, 3 / windows): keep ec_on 0 (the default)
  ECHO present max MSC above it: the headphones leak into the mic - turn the AEC on and keep it:
               s3_uart.py cmd "p set ec_on 1" ; s3_uart.py cmd "p save"   (check "eca": deg=0, starved=0 in a call)
  ECHO unknown fewer than 100 windows of both lines with the far end talking: record a call with more far-end speech
Exit code 0 none, 1 present, 2 unknown. The echo level bound printed (dB below up) is -10log10(MSC/(1-MSC)).
"""
import argparse
import json
import sys
import wave
from pathlib import Path

import numpy as np

RATE = 16000
N, HOP = 512, 256


def read_wav(p):
    with wave.open(str(p), "rb") as w:
        x = np.frombuffer(w.readframes(w.getnframes()), np.int16).reshape(-1, w.getnchannels())
    return x[:, 0].astype(float)


def valid_mask(x, minrun=60):
    z = (x == 0).astype(np.int8)
    m = np.ones(len(x), bool)
    d = np.diff(np.r_[0, z, 0])
    for a, b in zip(np.where(d == 1)[0], np.where(d == -1)[0]):
        if b - a >= minrun:
            m[a:b] = False
    return m


def spectra(x, m, starts, band, w):
    X = np.zeros((len(starts), int(band.sum())), complex)
    ok = np.zeros(len(starts), bool)
    for i, s in enumerate(starts):
        X[i] = np.fft.rfft(x[s:s + N] * w)[band]
        ok[i] = m[s:s + N].all()
    return X, ok


def msc(Xs, oks, dst, dstm, starts, lag, band, w, sel0):
    Yd, okt = spectra(dst, dstm, starts + lag, band, w)
    sel = oks & okt & sel0
    n = int(sel.sum())
    if n < 2:
        return float("nan"), n
    Sxy = np.sum(np.conj(Xs[sel]) * Yd[sel], 0)
    C = np.abs(Sxy) ** 2 / (np.sum(np.abs(Xs[sel]) ** 2, 0) * np.sum(np.abs(Yd[sel]) ** 2, 0))
    return float(np.mean(C)), n


def run(call_dir, lag0=20, lag1=200):
    d = Path(call_dir)
    dn = read_wav(sorted(d.glob("*_down.wav"))[0])
    up = read_wav(sorted(d.glob("*_up.wav"))[0])
    n = min(len(dn), len(up))
    dn, up = dn[:n], up[:n]
    md, mu = valid_mask(dn), valid_mask(up)
    f = np.fft.rfftfreq(N, 1 / RATE)
    band = (f >= 300) & (f <= 3400)
    w = np.hanning(N)
    starts = np.arange(0, n - N - int(2.5 * RATE), HOP)
    lvl = lambda x: np.array([10 * np.log10(np.mean(x[s:s + N] ** 2) / 32768 ** 2 + 1e-20) for s in starts])
    act_d, act_u = lvl(dn) > -50, lvl(up) > -40
    Xd, okd = spectra(dn, md, starts, band, w)
    test = [msc(Xd, okd, up, mu, starts, int(l * RATE / 1000), band, w, act_d) for l in range(lag0, lag1 + 1)]
    null = [msc(Xd, okd, up, mu, starts, int(l * RATE / 1000), band, w, act_d) for l in range(lag0 + 2000, lag1 + 2001)]
    Xu, oku = spectra(up, mu, starts, band, w)
    pos = [msc(Xu, oku, dn, md, starts, int(l * RATE / 1000), band, w, act_u) for l in range(360, 401)]
    ct = np.array([c for c, _ in test])
    cn = np.array([c for c, _ in null])
    cp = np.array([c for c, _ in pos])
    windows = min(k for _, k in test)
    thr = max(1.5 * float(np.nanpercentile(cn, 99)), 3.0 / max(windows, 1))
    cmax = float(np.nanmax(ct))
    verdict = "unknown" if windows < 100 else ("present" if cmax > thr else "none")
    r = {"call": str(d), "windows": windows, "seconds": round(windows * HOP / RATE, 1),
         "msc_max": round(cmax, 4), "lag_of_max_ms": int(lag0 + np.nanargmax(ct)), "msc_mean": round(float(np.nanmean(ct)), 4),
         "null_p99": round(float(np.nanpercentile(cn, 99)), 4), "threshold": round(thr, 4),
         "echo_bound_db_below_up": round(float(-10 * np.log10(cmax / (1 - cmax))), 1),
         "positive_control_msc": round(float(np.nanmax(cp)), 4), "positive_control_lag_ms": int(360 + np.nanargmax(cp)),
         "verdict": verdict}
    return r


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("call_dir")
    ap.add_argument("--lag-ms", nargs=2, type=int, default=[20, 200])
    ap.add_argument("--json")
    a = ap.parse_args(argv)
    r = run(a.call_dir, *a.lag_ms)
    print(json.dumps(r, indent=1))
    if a.json:
        Path(a.json).write_text(json.dumps(r, indent=1), encoding="utf-8")
    if r["verdict"] == "present":
        print('ECHO present: s3_uart.py cmd "p set ec_on 1" ; s3_uart.py cmd "p save"  (then "eca": deg=0, starved=0)')
    elif r["verdict"] == "none":
        print("ECHO none: keep ec_on 0")
    else:
        print("ECHO unknown: too little far-end speech with both lines valid (< 100 windows)")
    return {"none": 0, "present": 1, "unknown": 2}[r["verdict"]]


if __name__ == "__main__":
    sys.exit(main())
