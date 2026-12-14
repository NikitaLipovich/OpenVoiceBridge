"""The lossless coding of the S3 stream packets (u1-audio-fix 001), the PC side of s3_eth_bridge/main/s3_codec.c.

The S3 codes its packets only when the PC asks with "TAP1 <call> <mic> Z"; such a packet has version 2 in byte 2 and,
after the same 24-byte header, one block per channel instead of the PCM (layout in s3_codec.h). to_v1(packet) gives the
packet as version 1 with the PCM interleaved as before: udp_record.TapRecorder turns every packet into version 1 at
arrival, so its journal, the live consumers (call_stream) and --forward see the old format.

  decode_block(buf, pos, frames) -> (int16 array, next pos)
  to_v1(packet) -> bytes of the version 1 packet; ValueError on a broken payload
  encode(x, channels) -> payload bytes, by the firmware's own C (tools/ota_test/build/s3codec.dll, built on first use)
  s3_codec.py FILE.wav [...]   coded size of each recording as the S3 would code it (packets of 240 frames)
"""
import ctypes as C
import struct
import subprocess
import sys
from pathlib import Path

import numpy as np

HEADER = 24
V1, V2 = 1, 2
RAW, ZERO, RICE = 0, 1, 2
MAX_FRAMES = 256

OTA_TEST = Path(__file__).resolve().parent.parent / "ota_test"
DLL = OTA_TEST / "build" / "s3codec.dll"
BUILD = OTA_TEST / "build_s3codec.cmd"
_lib = None


def _bits(buf, pos, nbytes):
    return np.unpackbits(np.frombuffer(buf, np.uint8, nbytes, pos))


def decode_block(buf, pos, frames):
    """One channel's block at buf[pos:] -> (int16 samples, position after the block). ValueError when broken."""
    try:
        return _decode_block(buf, pos, frames)
    except (IndexError, struct.error) as e:
        raise ValueError("block cut: %s" % e) from None


def _decode_block(buf, pos, frames):
    mode = buf[pos]
    pos += 1
    if mode == ZERO:
        return np.zeros(frames, np.int16), pos
    if mode == RAW:
        if pos + 2 * frames > len(buf):
            raise ValueError("raw block cut")
        return np.frombuffer(buf, "<i2", frames, pos).copy(), pos + 2 * frames
    if mode != RICE:
        raise ValueError("block mode %d" % mode)
    order, k, unary = buf[pos], buf[pos + 1], struct.unpack_from("<H", buf, pos + 2)[0]
    pos += 4
    if order > 2 or k > 17 or order > frames:
        raise ValueError("block order %d k %d" % (order, k))
    warm = np.frombuffer(buf, "<i2", order, pos).astype(np.int64)
    pos += 2 * order
    m = frames - order
    rem_bytes = (m * k + 7) // 8
    if pos + unary + rem_bytes > len(buf):
        raise ValueError("rice block cut")
    zeros = np.flatnonzero(_bits(buf, pos, unary) == 0)
    if len(zeros) < m:
        raise ValueError("rice block short")
    q = np.diff(np.concatenate(([-1], zeros[:m]))) - 1
    pos += unary
    u = q.astype(np.int64) << k
    if k:
        r = _bits(buf, pos, rem_bytes)[:m * k].reshape(m, k).astype(np.int64)
        u |= r @ (1 << np.arange(k - 1, -1, -1, dtype=np.int64))
    pos += rem_bytes
    e = np.where(u & 1, -((u + 1) >> 1), u >> 1)
    x = np.empty(frames, np.int64)
    x[:order] = warm
    if order == 0:
        x[:] = e
    elif order == 1:
        x[1:] = warm[0] + np.cumsum(e)
    else:
        # x[i] - x[i-1] = d[i]; d[i] = d[i-1] + e[i]; d[1] = x[1] - x[0]
        d = (warm[1] - warm[0]) + np.cumsum(e)
        x[2:] = warm[1] + np.cumsum(d)
    if x.min(initial=0) < -32768 or x.max(initial=0) > 32767:
        raise ValueError("rice block out of range")
    return x.astype(np.int16), pos


def to_v1(packet):
    """A version 2 packet as version 1 (PCM interleaved); a version 1 packet unchanged."""
    if len(packet) < HEADER or packet[2] != V2:
        return packet
    channels, frames = packet[14], packet[15] * 8
    if channels not in (1, 2) or not 0 < frames <= MAX_FRAMES:
        raise ValueError("header channels %d frames %d" % (channels, frames))
    pos, chans = HEADER, []
    for _ in range(channels):
        x, pos = decode_block(packet, pos, frames)
        chans.append(x)
    pcm = chans[0] if channels == 1 else np.stack(chans, axis=1).reshape(-1)
    head = bytearray(packet[:HEADER])
    head[2] = V1
    return bytes(head) + pcm.astype("<i2").tobytes()


def _build():
    r = subprocess.run(["cmd", "/c", str(BUILD)], capture_output=True, text=True, timeout=300)
    if r.returncode or not DLL.exists():
        raise RuntimeError("s3codec.dll build failed: " + (r.stdout + r.stderr)[-2000:])


def lib():
    global _lib
    if _lib is None:
        if not DLL.exists():
            _build()
        _lib = C.CDLL(str(DLL))
        _lib.s3_codec_block.restype = C.c_size_t
        _lib.s3_codec_block.argtypes = [C.c_void_p, C.c_size_t, C.c_size_t, C.c_void_p]
    return _lib


def encode(x, channels=1):
    """Payload of one packet of interleaved int16 samples, coded by the firmware's C."""
    x = np.ascontiguousarray(x, dtype=np.int16)
    frames = len(x) // channels
    out = b""
    for c in range(channels):
        buf = C.create_string_buffer(1 + 2 * frames)
        n = lib().s3_codec_block(x[c:].ctypes.data, frames, channels, buf)
        out += buf.raw[:n]
    return out


def make_v2(seq, frame, boot, x, channels=1, ovf=0, send_fail=0, stream=0):
    """The S3's version 2 packet of these samples (tests, the simulator)."""
    frames = len(x) // channels
    head = b"S3" + bytes([V2, stream]) + struct.pack("<IIH", seq, frame, boot) + bytes([channels, frames // 8])
    return head + struct.pack("<II", ovf, send_fail) + encode(x, channels)


def main(argv=None):
    import wave
    for path in (argv if argv is not None else sys.argv[1:]):
        with wave.open(path) as w:
            ch = w.getnchannels()
            x = np.frombuffer(w.readframes(w.getnframes()), "<i2")
        n = len(x) // (240 * ch)
        coded = sum(len(encode(x[i * 240 * ch:(i + 1) * 240 * ch], ch)) for i in range(n))
        print("%s: %.3f of the PCM, %.0f kbit/s" % (Path(path).name, coded / (n * 480 * ch), coded * 8 / (n * 0.015) / 1000))
    return 0


if __name__ == "__main__":
    sys.exit(main())
