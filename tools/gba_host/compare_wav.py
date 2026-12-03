#!/usr/bin/env python3
"""Compare gba_host audio with the mGBA reference (PP_WAV from pp_trace_run).

usage: compare_wav.py OURS.wav REF.wav

Loudness envelopes (RMS per 100 ms window), aligned at the lag within +-1 s
that fits best (the two emulators run a few frames apart), then:
  - correlation of the envelopes (1.0 = same shape over time)
  - per-second RMS side by side, with the ratio
Exact sample match is not expected: the mixers resample differently.
Standard library only.
"""
import math
import struct
import sys

WIN = 0.1


def read_wav(path):
    d = open(path, "rb").read()
    rate = struct.unpack_from("<I", d, 24)[0]
    i = 12
    while i < len(d):
        tag, ln = d[i:i + 4], struct.unpack_from("<I", d, i + 4)[0]
        if tag == b"data":
            pcm = d[i + 8:i + 8 + ln]
            break
        i += 8 + ln
    n = len(pcm) // 4
    s = struct.unpack("<%dh" % (2 * n), pcm[:4 * n])
    mono = [(s[2 * k] + s[2 * k + 1]) / 2 for k in range(n)]
    return rate, mono


def envelope(rate, x):
    w = int(rate * WIN)
    return [math.sqrt(sum(v * v for v in x[i:i + w]) / w) for i in range(0, len(x) - w + 1, w)]


def corr(a, b):
    n = min(len(a), len(b))
    if n < 2:
        return 0.0
    a, b = a[:n], b[:n]
    ma, mb = sum(a) / n, sum(b) / n
    va = sum((x - ma) ** 2 for x in a)
    vb = sum((y - mb) ** 2 for y in b)
    if va == 0 or vb == 0:
        return 0.0
    return sum((x - ma) * (y - mb) for x, y in zip(a, b)) / math.sqrt(va * vb)


def main():
    ra, a = read_wav(sys.argv[1])
    rb, b = read_wav(sys.argv[2])
    ea, eb = envelope(ra, a), envelope(rb, b)
    best = (-2.0, 0)
    for lag in range(-10, 11):
        x, y = (ea[lag:], eb) if lag >= 0 else (ea, eb[-lag:])
        c = corr(x, y)
        if c > best[0]:
            best = (c, lag)
    c, lag = best
    print(f"envelope correlation {c:.3f} at lag {lag * WIN:+.1f} s (ours vs reference)")
    x, y = (ea[lag:], eb) if lag >= 0 else (ea, eb[-lag:])
    per = int(1 / WIN)
    for s in range(min(len(x), len(y)) // per):
        xa = math.sqrt(sum(v * v for v in x[s * per:(s + 1) * per]) / per)
        ya = math.sqrt(sum(v * v for v in y[s * per:(s + 1) * per]) / per)
        ratio = xa / ya if ya > 1 else float("nan")
        print(f"  second {s:3d}: ours {xa:7.0f}  ref {ya:7.0f}  ratio {ratio:5.2f}")


if __name__ == "__main__":
    main()
