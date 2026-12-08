#!/usr/bin/env python3
"""Tune the headphone output of the LyraT by ear during a call (keys, live, through the S3).

    python lyrat_resend/tools/bench/hp_tune.py            # start at the board's start value (100)
    python lyrat_resend/tools/bench/hp_tune.py --vol 70   # start from 70

Keys:  + / -   output volume of the codec (ES8388) by 5      ] / [  by 1
       0..9    jump to 0, 10 ... 90 % (0 = silent)            a  AGC on/off (call level control)
       m       microphone mute toggle                          s  show AGC state
       q       quit: prints the value to make the default
The volume is the codec's analog output after the AGC; it is not stored on the board (a reboot goes back to 100).
"""
import argparse
import msvcrt
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import s3_uart  # noqa: E402


def say(ch, text):
    r = ch.command(text)
    return (r["text"] or "no answer").strip() if r["status"] is not None else "no answer"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--vol", type=int, default=None, help="set this volume first (0..100)")
    args = ap.parse_args()
    ch = s3_uart.Channel()
    if not ch.query():
        print("S3 not found: are the boards on and on Wi-Fi?")
        return 2
    vol = 100 if args.vol is None else max(0, min(100, args.vol))
    if args.vol is not None:
        say(ch, "vol %d" % vol)
    agc = say(ch, "agc ?")
    agc_on = "agc=1" in agc
    print(__doc__.split("Keys:")[1].split("The volume")[0].rstrip())
    print("volume %d   %s" % (vol, agc))
    while True:
        k = msvcrt.getwch()
        new = vol
        if k in "+=":
            new = vol + 5
        elif k == "-":
            new = vol - 5
        elif k == "]":
            new = vol + 1
        elif k == "[":
            new = vol - 1
        elif k.isdigit():
            new = int(k) * 10
        elif k in "aA":
            agc_on = not agc_on
            print("  " + say(ch, "agc on" if agc_on else "agc off"))
            continue
        elif k in "mM":
            print("  " + say(ch, "mute toggle"))
            continue
        elif k in "sS":
            print("  " + say(ch, "agc ?"))
            continue
        elif k in "qQ\x1b":
            print("chosen: volume %d, agc %s. Tell Claude these numbers to make them the default." %
                  (vol, "on" if agc_on else "off"))
            return 0
        else:
            continue
        new = max(0, min(100, new))
        if new != vol:
            vol = new
            print("volume %3d  %s" % (vol, say(ch, "vol %d" % vol)))


if __name__ == "__main__":
    sys.exit(main())
