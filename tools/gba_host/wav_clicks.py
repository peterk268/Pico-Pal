#!/usr/bin/env python3
"""Frame-boundary clicks in gba_host audio (a --wav file).

usage: wav_clicks.py OURS.wav [SAMPLES_PER_FRAME]

Prints one number: the mean sample-to-sample step across the boundaries
between frames (every SAMPLES_PER_FRAME samples, default 738) divided by the
mean step everywhere else, over the non-silent frames. About 1.0 is clean.
A step that lands on every boundary is a 60 Hz crackle: the run-10 bug (the
APU's frames slid off the real ones, so each frame ended on a frozen
DirectSound latch and the next one jumped) read ~10. compare_wav.py's
envelope correlation can't see this. Standard library only.
"""
import struct
import sys


def read_wav(path):
    d = open(path, "rb").read()
    i = 12
    while i < len(d):
        tag, ln = d[i:i + 4], struct.unpack_from("<I", d, i + 4)[0]
        if tag == b"data":
            pcm = d[i + 8:i + 8 + ln]
            break
        i += 8 + ln
    n = len(pcm) // 4
    s = struct.unpack("<%dh" % (2 * n), pcm[:4 * n])
    return s[0::2], s[1::2]


def main():
    spf = int(sys.argv[2]) if len(sys.argv) > 2 else 738
    worst = 0.0
    for ch in read_wav(sys.argv[1]):
        at = rest = 0.0
        n_at = n_rest = 0
        for f in range(len(ch) // spf - 1):
            frame = ch[f * spf:(f + 1) * spf + 1]
            if max(abs(v) for v in frame) < 50:   # silence says nothing
                continue
            for k in range(spf - 1):
                rest += abs(frame[k + 1] - frame[k])
            n_rest += spf - 1
            at += abs(frame[spf] - frame[spf - 1])
            n_at += 1
        if n_at and rest:
            worst = max(worst, (at / n_at) / (rest / n_rest))
    print("%.2f" % worst)


if __name__ == "__main__":
    main()
