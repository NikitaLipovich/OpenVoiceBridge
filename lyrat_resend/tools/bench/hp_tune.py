#!/usr/bin/env python3
"""Tune the headset by ear (keys, live, through the S3): volume in 0.5 dB steps and every parameter of the board's
registry (docs/PARAMS.md: the console command "p"), saved on the board (NVS) when asked.

    python lyrat_resend/tools/bench/hp_tune.py                    # live keys
    python lyrat_resend/tools/bench/hp_tune.py --calib calib.json # live keys, "d" loads these defaults
    python lyrat_resend/tools/bench/hp_tune.py list               # every parameter, one line each
    python lyrat_resend/tools/bench/hp_tune.py get vol_db
    python lyrat_resend/tools/bench/hp_tune.py set vol_db -6.5
    python lyrat_resend/tools/bench/hp_tune.py save               # store the values now in use on the board
    python lyrat_resend/tools/bench/hp_tune.py defaults calib.json [--save]   # apply the PC calibration's values

Keys:  + / -   volume up / down 0.5 dB            ] / [   volume up / down 3 dB      0   volume to 0 dB
       up/down or j/k   pick a parameter           right/left or . / ,   picked parameter one step up / down
       space   picked switch on/off, a number back to its default
       a  AGC on/off      m  microphone mute        l  list all       i  AGC state
       s  save on the board (survives a reboot)     d  load the defaults of --calib (not saved until s)
       q  quit: prints what differs from the defaults
calib.json: {"params": {"vol_db": -6, "hw_db": 18, ...}} or the same names at the top level; other keys are ignored.
Exit code: 0 done, 1 a command failed or was refused, 2 board not found.
"""
import argparse
import json
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

VOL = "vol_db"
VOL_STEP, VOL_COARSE = 0.5, 3.0
LINE = re.compile(r"^(\w+)=(\S+) def=(\S+) min=(\S+) max=(\S+) step=(\S+) t=([fib])(.*)$")
HELP_KEYS = __doc__.split("Keys:")[1].split("calib.json:")[0].rstrip()


def parse_line(line):
    """One line of "p list" / "p get" -> dict, or None."""
    m = LINE.match(line.strip())
    if not m:
        return None
    name, v, d, lo, hi, st, t, rest = m.groups()
    return {"name": name, "value": float(v), "def": float(d), "min": float(lo), "max": float(hi), "step": float(st),
            "type": t, "nosave": " nosave" in rest, "saved": " saved" in rest}


def parse_list(text):
    """Reply of "p list [FROM]" -> (params, next index or None)."""
    lines = (text or "").strip().splitlines()
    if not lines or not lines[0].startswith("params "):
        raise ValueError("not a parameter list: %r" % (text or "")[:80])
    m = re.search(r"next=(\d+)", lines[0])
    return [p for p in (parse_line(x) for x in lines[1:]) if p], (int(m.group(1)) if m else None)


def fmt(v):
    return ("%d" % v) if float(v).is_integer() else ("%.4f" % v).rstrip("0").rstrip(".")


def load_calib(path):
    """calib.json -> {name: number}: the "params" object if there is one, else the numbers at the top level."""
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    src = data.get("params", data) if isinstance(data, dict) else {}
    if not isinstance(src, dict):
        raise ValueError("%s: \"params\" is no object" % path)
    return {k: float(v) for k, v in src.items() if isinstance(v, (int, float)) and not isinstance(v, bool)}


class Board:
    """The "p" commands over a channel with command(text, seq=None) -> {"status", "text", "seq", ...} (s3_uart.Channel)."""

    def __init__(self, ch, repeats=3):
        self.ch = ch
        self.repeats = repeats

    def say(self, text):
        """-> (ok, text). A lost answer is asked again with the same seq: the board answers from its copy and does not
        run the command twice (docs/S3_UART.md). One round of s3_uart is 8 tries in 2 s; during a call the path to the
        board stalled up to 5 s (goal u1-audio-fix/002 #001), so 1 + 3 rounds wait up to 8 s."""
        r = self.ch.command(text)
        for _ in range(self.repeats):
            if r["status"] is not None:
                break
            r = self.ch.command(text, seq=r["seq"])
        if r["status"] is None:
            return False, "no answer"
        return r["status"] == 0, (r["text"] or "").strip()

    def params(self):
        out, start = [], 0
        while start is not None:
            ok, text = self.say("p list %d" % start)
            if not ok:
                raise RuntimeError("p list: %s" % text)
            got, nxt = parse_list(text)
            out += got
            if nxt is not None and nxt <= start:
                raise RuntimeError("p list: no progress at %d" % start)
            start = nxt
        return out

    def get(self, name):
        ok, text = self.say("p get %s" % name)
        return parse_line(text) if ok else None

    def set(self, name, value):
        ok, text = self.say("p set %s %s" % (name, fmt(value)))
        return parse_line(text) if ok else None

    def save(self):
        return self.say("p save")

    def defaults(self, values, save=False):
        """Applies a calibration: {name: value}. -> (applied {name: value in use}, unknown names, save reply or None)."""
        known = {p["name"] for p in self.params()}
        applied, unknown = {}, []
        for name, v in values.items():
            if name not in known:
                unknown.append(name)
                continue
            p = self.set(name, v)
            if p is None:
                raise RuntimeError("p set %s failed" % name)
            applied[name] = p["value"]
        return applied, unknown, (self.save() if save else None)


def step_value(p, direction, step=None):
    """The picked parameter one step up (+1) or down (-1), on the grid of its own step, inside its range; a switch
    flips. step: a bigger step than the parameter's own (the coarse volume keys)."""
    if p["type"] == "b":
        return 0.0 if p["value"] else 1.0
    grid = p["step"] or 1.0
    v = p["value"] + direction * (step or grid)
    v = round(round(v / grid) * grid, 6)
    return max(p["min"], min(p["max"], v))


def changed(params):
    return ["%s=%s (default %s)" % (p["name"], fmt(p["value"]), fmt(p["def"])) for p in params if p["value"] != p["def"]]


def read_key():
    import msvcrt
    k = msvcrt.getwch()
    if k in ("\x00", "\xe0"):
        return {"H": "up", "P": "down", "K": "left", "M": "right"}.get(msvcrt.getwch(), "")
    return k


def interactive(board, calib=None, keys=None, out=print):
    """Live keys. keys: an iterator of keys instead of the keyboard (tests)."""
    params = board.params()
    if not params:
        out("the board has no parameters: an old firmware without the command p?")
        return 1
    by = {p["name"]: p for p in params}
    pick = 0
    out(HELP_KEYS)
    out("  ".join("%s=%s" % (p["name"], fmt(p["value"])) for p in params))
    nxt = (lambda: next(keys, "q")) if keys is not None else read_key

    def show(p, note=""):
        out("%-14s %s%s" % (p["name"], fmt(p["value"]), note))

    def apply(name, value):
        got = board.set(name, value)
        if got is None:
            out("  %s: no answer or refused" % name)
            return None
        by[name].update(got)
        return by[name]

    while True:
        k = nxt()
        if k in ("+", "=", "-", "]", "[", "0") and VOL in by:
            v = by[VOL]
            new = 0.0 if k == "0" else step_value(v, 1 if k in "+=]" else -1, VOL_COARSE if k in "[]" else VOL_STEP)
            if new != v["value"] or k == "0":
                got = apply(VOL, new)
                if got:
                    show(got, " dB")
        elif k in ("up", "k", "down", "j"):
            pick = (pick + (-1 if k in ("up", "k") else 1)) % len(params)
            p = params[pick]
            show(p, "   [picked: min %s max %s step %s]" % (fmt(p["min"]), fmt(p["max"]), fmt(p["step"])))
        elif k in ("right", ".", "left", ","):
            p = params[pick]
            got = apply(p["name"], step_value(p, 1 if k in ("right", ".") else -1))
            if got:
                show(got)
        elif k == " ":
            p = params[pick]
            got = apply(p["name"], (0.0 if p["value"] else 1.0) if p["type"] == "b" else p["def"])
            if got:
                show(got)
        elif k in "aA" and "agc" in by:
            got = apply("agc", 0.0 if by["agc"]["value"] else 1.0)
            if got:
                show(got)
        elif k in "mM" and "mute" in by:
            now = board.get("mute")     # the key on the board changes it too
            got = apply("mute", 0.0 if (now or by["mute"])["value"] else 1.0)
            if got:
                show(got)
        elif k in "iI":
            out("  " + board.say("agc")[1])
        elif k in "lL":
            for p in board.params():
                by[p["name"]].update(p)
                show(p, "  (default %s)%s" % (fmt(p["def"]), " saved" if p["saved"] else ""))
        elif k in "sS":
            out("  " + board.save()[1])
        elif k in "dD":
            if not calib:
                out("  no --calib file given")
                continue
            applied, unknown, _ = board.defaults(load_calib(calib))
            for name, v in applied.items():
                by[name]["value"] = v
            out("  defaults of %s applied: %s%s (s saves them)" % (
                calib, " ".join("%s=%s" % (n, fmt(v)) for n, v in applied.items()),
                ("; not on this board: " + " ".join(unknown)) if unknown else ""))
        elif k in ("q", "Q", "\x1b", "\x03"):
            diff = changed(params)
            out("chosen: " + ("; ".join(diff) if diff else "all at their defaults") +
                ". Saved on the board only after s.")
            return 0


def main(argv=None, channel=None, out=print):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("action", nargs="?", choices=["list", "get", "set", "save", "defaults"], help="no action: live keys")
    ap.add_argument("args", nargs="*")
    ap.add_argument("--calib", help="calibration JSON for the key d")
    ap.add_argument("--save", action="store_true", help="defaults: also save them on the board")
    a = ap.parse_args(argv)
    if channel is None:
        import s3_uart
        channel = s3_uart.Channel()
        if not channel.query():
            out("S3 not found: are the boards on and on Wi-Fi?")
            return 2
    board = Board(channel)
    if a.action is None:
        return interactive(board, a.calib, out=out)
    if a.action == "list":
        for p in board.params():
            out("%-14s %-8s def=%s min=%s max=%s step=%s %s%s%s" % (
                p["name"], fmt(p["value"]), fmt(p["def"]), fmt(p["min"]), fmt(p["max"]), fmt(p["step"]),
                {"f": "float", "i": "int", "b": "switch"}[p["type"]], " nosave" if p["nosave"] else "",
                " saved" if p["saved"] else ""))
        return 0
    if a.action in ("get", "set"):
        need = 1 if a.action == "get" else 2
        if len(a.args) != need:
            ap.error("%s needs %s" % (a.action, "NAME" if need == 1 else "NAME VALUE"))
        if a.action == "get":
            ok, text = board.say("p get %s" % a.args[0])
        else:
            ok, text = board.say("p set %s %s" % (a.args[0], a.args[1]))
        out(text)
        return 0 if ok else 1
    if a.action == "save":
        ok, text = board.save()
        out(text)
        return 0 if ok else 1
    if len(a.args) != 1:
        ap.error("defaults needs the calibration JSON")
    applied, unknown, saved = board.defaults(load_calib(a.args[0]), save=a.save)
    for n, v in applied.items():
        out("%s=%s" % (n, fmt(v)))
    if unknown:
        out("not on this board: " + " ".join(unknown))
    if saved is not None:
        out(saved[1])
        return 0 if saved[0] else 1
    out("applied, not saved (add --save, or hp_tune.py save)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
