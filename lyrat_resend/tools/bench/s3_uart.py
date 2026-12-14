#!/usr/bin/env python3
"""Control channel of the bench: PC, UDP 5006, S3, UART, LyraT and back. Protocol: docs/S3_UART.md.

  s3_uart.py query                 counters of the S3 end, JSON
  s3_uart.py cmd "tone 1"          one console command on the LyraT through the S3
  s3_uart.py tx 0|1|A              the S3's TX: off, on, follow the LyraT
  s3_uart.py linecheck [--baud N]  low speed check of both directions, GPIO1 stays an input until the first one passed
  s3_uart.py power [QDBM]          the S3's Wi-Fi power cap in 0.25 dBm (8..84) now, without a new image; shown in stat as txp=
  s3_uart.py restart               restart the S3 over the network, prints its new boot id
  s3_uart.py reboot                restart the LyraT (console command "reboot 1" through the relay)
  s3_uart.py cmd u1reset [--ms N]  hardware reset of U1 by the S3 (U3): EN low N ms (200) on GPIO21, waits for its updater
                                   (~12 s), app, self-test and PSRAM guard; exit 0 only with app, selftest=pass and PSRAM
                                   path normal; works when U1 hangs and answers nothing (u1-audio-fix 007)
  s3_uart.py cmd u1boot            U1 into its ROM download mode (GPIO0 low + EN pulse); for a future ROM flasher only,
                                   U1 stays there until "cmd u1reset"
  s3_uart.py mode [phone|pc] [--force]   the LyraT's mode (goal 102, docs/DUAL_MODE.md): show it, or switch; exit 1
                                   when the LyraT refused (SCO open without --force, bad request)

As a module: Channel (query, command, raw, set_tx, set_baud), frame(), and line_check(watch, channel, baud).
The S3 is found by broadcast, its address is not stored. Exit code: 0 done, 1 failed, 2 board not found.
"""
import argparse
import json
import os
import random
import re
import socket
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from benchlib import DEFAULT_PORT, RUNS_ROOT, redact, stamp  # noqa: E402
from serial_watch import SerialWatch  # noqa: E402
from udp_record import TAP_REQUEST_PORT, route_address, sender_addresses  # noqa: E402

T_CMD, T_REPLY, T_HB, T_HB_ACK = 1, 2, 3, 4
ST_OK, ST_UNKNOWN, ST_BAD, ST_NO_TX = 0, 1, 2, 3
BAUD = 115200
USTAT = re.compile(r"ustat baud=(\d+) rx_level=(\d) rx_bytes=(\d+) frames=(\d+) bad_hdr=(\d+) bad_crc=(\d+) trunc=(\d+) "
                   r"noise=(\d+) brk=(\d+) frm=(\d+) ovf=(\d+) cmds=(\d+) dups=(\d+) replies=(\d+) hb=(\d+) acks=(\d+) "
                   r"bad_type=(\d+) tx_fail=(\d+)")
USTAT_KEYS = ("baud", "rx_level", "rx_bytes", "frames", "bad_hdr", "bad_crc", "trunc", "noise", "brk", "frm", "ovf", "cmds",
              "dups", "replies", "hb", "acks", "bad_type", "tx_fail")


def crc16(data):
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def frame(kind, seq, payload=b"", flip_crc=False, flip_header=False):
    """A frame as the firmware builds it, or with a wrong check, for the tests of its parser."""
    head = bytes([kind, seq & 0xFF, seq >> 8, len(payload) & 0xFF, len(payload) >> 8])
    check = head[0] ^ head[1] ^ head[2] ^ head[3] ^ head[4]
    crc = crc16(head + bytes([check]) + payload)
    if flip_crc:
        crc ^= 0x0001
    if flip_header:
        check ^= 0x01
    return bytes([0xA5, 0x5A]) + head + bytes([check]) + payload + bytes([crc & 0xFF, crc >> 8])


def parse_ustat(line):
    m = USTAT.search(line)
    return dict(zip(USTAT_KEYS, (int(v) for v in m.groups()))) if m else None


class Channel:
    def __init__(self, board=None):
        if not board and not os.environ.get("BENCH_S3_ADDR"):
            import benchd_client         # benchd knows the S3: no broadcast while it runs (goal 103)
            board = benchd_client.s3_addr()
        self.board = board or os.environ.get("BENCH_S3_ADDR")
        self.socks = []
        for ip in sender_addresses(self.board):
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            try:
                s.bind((ip, 0))
            except OSError:
                s.close()
                continue
            s.setblocking(False)
            self.socks.append(s)
        if not self.socks:
            raise OSError("no local address")
        self.seq = random.randrange(1, 60000)
        self.attempts = self.retries = 0

    def close(self):
        for s in self.socks:
            s.close()

    def _send(self, text):
        data = text.encode("ascii") if isinstance(text, str) else text
        if self.board:
            # One socket only: each copy through another interface would reach the board as a repeat of the command.
            local = route_address(self.board)
            socks = [s for s in self.socks if s.getsockname()[0] == local] or self.socks[:1]
        else:
            socks = self.socks
        for s in socks:
            try:
                s.sendto(data, (self.board or "255.255.255.255", TAP_REQUEST_PORT))
            except OSError:
                pass

    def _recv(self, timeout):
        """One datagram from the board, or None."""
        import select
        ready, _, _ = select.select(self.socks, [], [], timeout)
        for s in ready:
            try:
                data, peer = s.recvfrom(4096)
            except OSError:
                continue
            if self.board is None or peer[0] == self.board:
                return data, peer[0]
        return None

    def _ask(self, text, accept, timeout=0.5, tries=4):
        for _ in range(tries):
            self._send(text)
            end = time.monotonic() + timeout
            while time.monotonic() < end:
                got = self._recv(max(0.0, end - time.monotonic()))
                if got and accept(got[0]):
                    if self.board is None:
                        self.board = got[1]
                    return got[0]
        return None

    def find(self, timeout=8.0):
        end = time.monotonic() + timeout
        self.board_before = self.board
        while time.monotonic() < end:
            if self.query() is not None:
                return True
            self.board = None
        return False

    def query(self):
        got = self._ask("UQ", lambda d: d.startswith(b'{"fw":"s3tap","boot"') and b'"tx_mode"' in d)
        return json.loads(got.decode()) if got else None

    def set_tx(self, mode):
        got = self._ask("UT %s" % mode, lambda d: d.startswith(b"UT "))
        return got.decode() if got else None

    def set_baud(self, baud):
        got = self._ask("UB %d" % baud, lambda d: d.startswith(b"UB "))
        return int(got.split()[1]) if got else None

    def power(self, qdbm=None):
        """The S3's Wi-Fi transmit power cap in 0.25 dBm, set when qdbm is given (8..84, until the next start).
        Returns (applied, esp_err) or None without an answer. -1: a build without Wi-Fi. Goal 093."""
        got = self._ask("UP" if qdbm is None else "UP %d" % qdbm, lambda d: d.startswith(b"UP "))
        if not got:
            return None
        parts = got.split()
        return int(parts[1]), int(parts[2])

    def wifi_off(self, seconds):
        """The S3's Wi-Fi off in 0.3 s for this many seconds (1..300), then on again by itself ("UO", goal 100).
        Returns the S3's code (0 going off, 1 bad value, 2 already off, 3 no Wi-Fi in this build) or None."""
        got = self._ask("UO %d" % seconds, lambda d: d.startswith(b"UO "))
        return int(got.split()[2]) if got else None

    def restart_s3(self, timeout=20.0):
        """Restart of the S3 over the network ("UX <boot>": a repeat after the restart is refused by the new boot id).
        Returns the new boot id once the S3 answers again, None when it did not restart or come back. Goal 093."""
        q = self.query()
        if q is None:
            return None
        got = self._ask("UX %d" % q["boot"], lambda d: d.startswith(b"UX "))
        if not got or got.split()[-1] != b"1":
            return None
        end = time.monotonic() + timeout
        time.sleep(0.6)
        while time.monotonic() < end:
            q2 = self.query()
            if q2 and q2["boot"] != q["boot"]:
                return q2["boot"]
            time.sleep(0.3)
        return None

    def u1_reset(self, ms=200, wait=60.0, boot=False):
        """Hardware reset of U1 through the S3's GPIO21 (EN) ("U1RST <ms>"; "U1BOOT" with GPIO0 low: ROM loader).
        U1 starts in its updater (~12 s), then the app; this waits for the app and its self-test. Returns a dict:
        code (0 pulsed, 1 a pulse was running, 2 bad value, None no answer), alive (a heartbeat of a U1 started after
        the pulse), app (console says mode=app), selftest ("pass", "wait", ...), psram (guard path, "normal" is good),
        s (seconds until the app passed or the wait ended). alive/app are None with boot or wait=0. u1-audio-fix 007."""
        before = self.query() or {}
        word = "U1BOOT" if boot else "U1RST %d" % ms
        got = self._ask(word, lambda d: d.startswith(word.split()[0].encode() + b" "), timeout=1.0, tries=2)
        code = int(got.split()[2]) if got else None
        t0 = time.monotonic()
        result = {"code": code, "alive": None, "app": None, "selftest": None, "psram": None, "s": None, "u1rst": None}
        if code not in (0, 1) or boot or wait <= 0:
            result["u1rst"] = (self.query() or {}).get("u1rst")
            return result
        time.sleep(ms / 1000.0 + 0.3)
        hb_before = before.get("hb", 0)
        result["alive"] = result["app"] = False
        while time.monotonic() - t0 < wait:
            if not result["alive"]:
                q = self.query()
                if q:
                    result["u1rst"] = q.get("u1rst")
                    up = q.get("lyrat_up_s", -1)
                    fresh = 0 <= q.get("last_frame_ms", -1) < 3000
                    # a new heartbeat with a small uptime: the U1 that answers now started after the pulse
                    result["alive"] = fresh and q.get("hb", 0) > hb_before and 0 <= up <= time.monotonic() - t0 + 2
            else:
                r = self.command("ota", retries=1)
                text = r["text"] or ""
                m = re.search(r"selftest=(\w+)", text)
                result["app"] = r["status"] == ST_OK and "mode=app" in text
                result["selftest"] = m.group(1) if m else None
                if result["app"] and result["selftest"] in ("pass", "fail"):
                    break
            time.sleep(0.5)
        if result["app"]:
            r = self.command("psram", retries=2)
            m = re.search(r"PSRAM guard: (?:path=)?(\w+)", r["text"] or "")
            result["psram"] = m.group(1) if m else None
        result["s"] = round(time.monotonic() - t0, 1)
        return result

    def raw(self, data):
        """Bytes onto the line toward the LyraT; returns how many the S3 took, -1 with its TX off."""
        got = self._ask("UW " + data.hex(), lambda d: d.startswith(b"UW "))
        return int(got.split()[1]) if got else None

    def command(self, text, timeout=0.25, retries=7, seq=None):
        """One command with its retries, the same seq in all of them. Returns a dict with status, text, attempts, ms."""
        if seq is None:
            self.seq = (self.seq + 1) & 0xFFFF
            seq = self.seq
        request = ("UC %d %s" % (seq, text)).encode("ascii")
        prefix = ("UR %d " % seq).encode("ascii")
        t0 = time.monotonic()
        for attempt in range(1, retries + 2):
            self.attempts += 1
            if attempt > 1:
                self.retries += 1
            self._send(request)
            end = time.monotonic() + timeout
            while time.monotonic() < end:
                got = self._recv(max(0.0, end - time.monotonic()))
                if not got or not got[0].startswith(prefix):
                    continue    # an old reply of a former attempt, or an answer to something else
                head, _, body = got[0].partition(b"\n")
                return {"status": int(head.split()[2]), "text": body.decode("ascii", "replace"), "seq": seq,
                        "attempts": attempt, "ms": round((time.monotonic() - t0) * 1000.0, 1)}
        return {"status": None, "text": None, "seq": seq, "attempts": retries + 1,
                "ms": round((time.monotonic() - t0) * 1000.0, 1)}


def console_ustat(watch, timeout=3.0):
    """Counters of the LyraT from its own console, a witness the UART cannot influence."""
    for _ in range(3):
        since = watch.now()
        watch.send("ustat")
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            watch.pump(time.monotonic() + 0.1)
            for t, line in reversed(watch.recent):
                if t < since:
                    break
                got = parse_ustat(line)
                if got:
                    return got
    return None


def set_lyrat_baud(watch, baud):
    since = watch.now()
    watch.send("ubaud %d" % baud)
    end = time.monotonic() + 3.0
    while time.monotonic() < end:
        watch.pump(time.monotonic() + 0.1)
        if any(t >= since and "ubaud = %d" % baud in line for t, line in watch.recent):
            return True
    return False


def line_check(watch, channel, baud=9600, seconds=6.0):
    """Both directions at a low speed. The S3 starts to drive GPIO1 only after it read valid frames from the LyraT."""
    r = {"baud": baud, "seconds": seconds, "checks": {}}
    c = r["checks"]
    channel.set_tx(0)
    time.sleep(0.2)
    idle = channel.query()
    r["idle"] = idle
    c["s3_answers"] = idle is not None
    if idle is None:
        return r
    # With the TX an input, GPIO1 reads the pull-down of the LyraT through the wire, GPIO2 the pull-up.
    c["gpio1_input"] = idle["tx_on"] == 0 and idle["pins_ok"] == 1
    r["gpio1_level_undriven"] = idle["tx_level"]
    c["gpio1_sees_pulldown"] = idle["tx_level"] == 0
    c["baud_set"] = bool(set_lyrat_baud(watch, baud) and channel.set_baud(baud) == baud)
    time.sleep(1.5)
    before = channel.query()
    watch.pump(time.monotonic() + seconds)
    after = channel.query()
    r["lyrat_to_s3"] = {k: after[k] - before[k] for k in ("hb", "frames", "bad_hdr", "bad_crc", "trunc", "noise", "rx_bytes")}
    r["lyrat_to_s3"]["gpio2_level"] = after["rx_level"]
    d = r["lyrat_to_s3"]
    c["lyrat_to_s3_frames"] = d["hb"] >= seconds - 2 and d["bad_crc"] == 0 and d["bad_hdr"] == 0
    if c["lyrat_to_s3_frames"]:
        before_ack = console_ustat(watch)
        channel.set_tx(1)
        time.sleep(0.3)
        driven = channel.query()
        r["driven"] = {k: driven[k] for k in ("tx_on", "tx_level", "pins_ok")}
        c["gpio1_output_ok"] = driven["tx_on"] == 1 and driven["pins_ok"] == 1 and driven["tx_level"] == 1
        watch.pump(time.monotonic() + seconds)
        after_ack = console_ustat(watch)
        r["s3_to_lyrat"] = {"acks": after_ack["acks"] - before_ack["acks"], "bad_crc": after_ack["bad_crc"] - before_ack["bad_crc"],
                            "bad_hdr": after_ack["bad_hdr"] - before_ack["bad_hdr"], "gpio13_level": after_ack["rx_level"],
                            "breaks": after_ack["brk"] - before_ack["brk"], "frm": after_ack["frm"] - before_ack["frm"]}
        c["s3_to_lyrat_frames"] = r["s3_to_lyrat"]["acks"] >= seconds - 2 and r["s3_to_lyrat"]["bad_crc"] == 0
        c["gpio13_high_when_driven"] = after_ack["rx_level"] == 1
        echo = channel.command("ustat", timeout=1.0)
        r["echo"] = {"status": echo["status"], "attempts": echo["attempts"], "ms": echo["ms"]}
        c["command_echo"] = echo["status"] == ST_OK and parse_ustat(echo["text"] or "") is not None
    c["baud_restored"] = bool(set_lyrat_baud(watch, BAUD) and channel.set_baud(BAUD) == BAUD)
    r["tx_mode_restored"] = channel.set_tx("A")
    return r


def mode_command(want=None, force=False):
    """Console text of the LyraT's "mode" (goal 102)."""
    return "mode" if not want else "mode %s%s" % (want, " 1" if force else "")


def mute_command(want=None):
    """Console text of the LyraT's "mute" (goal 111): show, or on|off|toggle."""
    return "mute ?" if not want else "mute %s" % want


def mode_reply_ok(status, text):
    """The LyraT took the request: a show ("mode=..."), a switch ("saved") or the same mode ("unchanged")."""
    t = (text or "").strip()
    return status == ST_OK and not t.startswith("mode refused") and ("mode=" in t or "saved" in t or "unchanged" in t)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="action", required=True)
    sub.add_parser("query")
    p = sub.add_parser("cmd")
    p.add_argument("text")
    p.add_argument("--ms", type=int, default=200, help="u1reset: EN low this long (20..2000)")
    p.add_argument("--wait", type=float, default=60.0, help="u1reset: seconds to wait for the app of U1, 0 none")
    p = sub.add_parser("tx")
    p.add_argument("mode", choices=["0", "1", "A"])
    p = sub.add_parser("power")
    p.add_argument("qdbm", nargs="?", type=int)
    sub.add_parser("restart")
    sub.add_parser("reboot")
    p = sub.add_parser("mode")
    p.add_argument("want", nargs="?", choices=["phone", "pc"])
    p.add_argument("--force", action="store_true", help="switch even with SCO open (the call or Zoom audio drops)")
    p = sub.add_parser("mute")
    p.add_argument("want", nargs="?", choices=["on", "off", "toggle"])
    p = sub.add_parser("linecheck")
    p.add_argument("--baud", type=int, default=9600)
    p.add_argument("--seconds", type=float, default=6.0)
    p.add_argument("--port", default=DEFAULT_PORT)
    args = ap.parse_args()
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    channel = Channel()
    if not channel.find():
        print("S3 not found")
        return 2
    if args.action == "query":
        print(json.dumps(channel.query()))
    elif args.action == "cmd" and args.text.strip() in ("u1reset", "u1boot"):
        got = channel.u1_reset(args.ms, args.wait, boot=args.text.strip() == "u1boot")
        print(json.dumps(got))
        good = got["alive"] is None or (got["app"] and got["selftest"] == "pass" and got["psram"] in ("normal", "off"))
        return 0 if got["code"] in (0, 1) and good else 1
    elif args.action == "cmd":
        got = channel.command(args.text)
        print(redact(got["text"] or ""))
        print(json.dumps({k: got[k] for k in ("status", "attempts", "ms")}))
        return 0 if got["status"] == ST_OK else 1
    elif args.action == "tx":
        print(channel.set_tx(args.mode))
    elif args.action == "power":
        got = channel.power(args.qdbm)
        print(json.dumps({"txp": got[0], "err": got[1]} if got else {"txp": None}))
        return 0 if got and got[1] == 0 else 1
    elif args.action == "restart":
        boot = channel.restart_s3()
        print(json.dumps({"restarted": boot is not None, "boot": boot}))
        return 0 if boot is not None else 1
    elif args.action == "mode":
        got = channel.command(mode_command(args.want, args.force))
        print(redact(got["text"] or ""))
        print(json.dumps({k: got[k] for k in ("status", "attempts", "ms")}))
        return 0 if mode_reply_ok(got["status"], got["text"]) else 1
    elif args.action == "mute":
        got = channel.command(mute_command(args.want))
        print(got["text"] or "")
        print(json.dumps({k: got[k] for k in ("status", "attempts", "ms")}))
        return 0 if got["status"] == ST_OK and (got["text"] or "").startswith("mute=") else 1
    elif args.action == "reboot":
        got = channel.command("reboot 1", retries=2)
        print(redact(got["text"] or ""))
        print(json.dumps({k: got[k] for k in ("status", "attempts", "ms")}))
        return 0 if got["status"] == ST_OK else 1
    else:
        out = RUNS_ROOT / "uart" / ("%s-linecheck" % stamp())
        watch = SerialWatch(args.port, out)
        watch.pump(time.monotonic() + 8, until=lambda: watch.sp is not None)
        result = line_check(watch, channel, args.baud, args.seconds)
        watch.close_port()
        watch.finish(0)
        result["pass"] = bool(result["checks"]) and all(result["checks"].values())
        (out / "linecheck.json").write_text(redact(json.dumps(result, indent=2)), encoding="utf-8")
        print(json.dumps(result, indent=2))
        return 0 if result["pass"] else 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
