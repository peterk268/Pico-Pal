#!/usr/bin/env python3
"""Pico Pal alarm sounds: the built-in wake chime + previews of the firmware
sleep noises.

  python3 make_alarm_sounds.py           (run from this folder)

Writes:
  chime.wav / Chime.mp3     the wake chime (mono, 44.1 kHz, LAME CBR 64k)
  ../../inc/alarm_chime.h   Chime.mp3 as a const byte array; the firmware
                            copies it to /alarm/Chime.mp3 on the SD card
  noise_*.wav               20 s of each sleep noise, for auditioning on a PC

The noise previews run the SAME recurrences as alarm_noise_fill() in alarm.h
(pink = Paul Kellet's filter, brown = leaky integrator, 2nd-order Butterworth
high-pass, ocean = pink/brown crossfade under a slow swell). White is rendered
for reference only -- it was dropped from the firmware as too harsh. The per-type gains
printed at the end are what alarm.h's ALARM_NOISE_GAIN_* must hold. Re-run
after touching either side and keep them in step.

Everything is synthesised from scratch; no recorded audio is used.
"""
import os, subprocess
import numpy as np
import scipy.io.wavfile as wav
from scipy.signal import lfilter

SR = 44100
HERE = os.path.dirname(os.path.abspath(__file__))
INC = os.path.join(HERE, '..', '..', 'inc', 'alarm_chime.h')

# --------------------------------------------------------------------------
# Wake chime
# --------------------------------------------------------------------------
# Same key as the power-on chime (D#6 -> G#6 -> C#7), one octave down and
# softer: it only plays when the light failed to wake you, fading in over 90 s
# from silence. Mallet-like tones -- near-pure sine with a little 2nd/3rd
# partial, 6 ms attack, exponential decay -- no reverb, mono.
NOTE = {'C#5': 554.37, 'D#5': 622.25, 'G#5': 830.61, 'A#5': 932.33,
        'C#6': 1108.73, 'D#6': 1244.51, 'G#6': 1661.22}

def mallet(f, dur, amp, tau):
    t = np.arange(int(dur * SR)) / SR
    x = (np.sin(2*np.pi*f*t)
         + 0.12*np.sin(2*np.pi*2*f*t) * np.exp(-t/(tau*0.4))
         + 0.05*np.sin(2*np.pi*3*f*t) * np.exp(-t/(tau*0.25)))
    env = np.exp(-t / tau)
    a = int(0.006 * SR)
    env[:a] *= 0.5 - 0.5*np.cos(np.pi*np.arange(a)/a)
    r = int(0.030 * SR)                      # tail to exact zero, no click
    env[-r:] *= 0.5 + 0.5*np.cos(np.pi*np.arange(r)/r)
    return amp * x * env

# (start s, note, level). Two rising phrases, the second answering higher,
# then a rest so the loop breathes. 4.8 s per loop.
PHRASES = [
    (0.00, 'G#5', 0.80), (0.24, 'C#6', 0.85), (0.48, 'D#6', 0.90), (0.72, 'G#6', 1.00),
    (2.20, 'G#5', 0.80), (2.44, 'C#6', 0.85), (2.68, 'D#6', 0.90), (2.92, 'A#5', 0.85),
    (3.16, 'D#6', 0.95),
]
LOOP_S = 4.8

def make_chime():
    n = int(LOOP_S * SR)
    x = np.zeros(n)
    for st, note, amp in PHRASES:
        s = mallet(NOTE[note], 1.2, amp, 0.32)
        i = int(st * SR)
        m = min(len(s), n - i)
        x[i:i+m] += s[:m]
    x *= 10 ** (-1.0 / 20) / np.max(np.abs(x))      # peak -1 dBFS
    return x

# --------------------------------------------------------------------------
# Sleep noises -- mirror of alarm_noise_fill()
# --------------------------------------------------------------------------
HP_HZ = 120.0     # keeps sub-bass out of the small speaker (and its headroom)

def butter_hp(fc):
    w0 = 2*np.pi*fc/SR
    alpha = np.sin(w0) / (2*np.sqrt(0.5))
    c = np.cos(w0)
    b = np.array([(1+c)/2, -(1+c), (1+c)/2])
    a = np.array([1+alpha, -2*c, 1-alpha])
    return b/a[0], a/a[0]

def white(n, rng):
    # Triangular PDF from two uniforms: same as the C (two xorshift draws).
    return (rng.random(n) + rng.random(n) - 1.0).astype(np.float32)

def pink_from(w):
    # Paul Kellet's refined pink filter, run sample by sample as in C.
    b = [0.0]*7
    out = np.empty_like(w)
    for i, x in enumerate(w):
        b[0] = 0.99886*b[0] + x*0.0555179
        b[1] = 0.99332*b[1] + x*0.0750759
        b[2] = 0.96900*b[2] + x*0.1538520
        b[3] = 0.86650*b[3] + x*0.3104856
        b[4] = 0.55000*b[4] + x*0.5329522
        b[5] = -0.7616*b[5] - x*0.0168980
        out[i] = b[0]+b[1]+b[2]+b[3]+b[4]+b[5]+b[6] + x*0.5362
        b[6] = x*0.115926
    return out

BROWN_LEAK = 0.9985
def brown_from(w):
    return lfilter([1.0], [1.0, -BROWN_LEAK], w).astype(np.float32)

def ocean_env(n, rng):
    """Per-sample swell, same state machine as the C: each wave gets a random
    period (7-12 s) and height (0.6-1.0); rise over the first 40%, fall over
    the rest. Returns (env 0..1 incl. floor, brightness k 0..1)."""
    env = np.empty(n, np.float32); k = np.empty(n, np.float32)
    i = 0
    while i < n:
        period = 7.0 + 5.0*rng.random()
        height = 0.6 + 0.4*rng.random()
        m = int(period*SR)
        ph = np.arange(m)/m
        s = np.where(ph < 0.4, 0.5-0.5*np.cos(np.pi*ph/0.4),
                               0.5+0.5*np.cos(np.pi*(ph-0.4)/0.6))
        s = s*height
        e = 0.22 + 0.78*s*s
        mm = min(m, n-i)
        env[i:i+mm] = e[:mm]; k[i:i+mm] = s[:mm]
        i += mm
    return env, k

TARGET_RMS_DB = -18.0

def rms(x):
    return float(np.sqrt(np.mean(np.square(x))))

def main():
    os.chdir(HERE)
    # ---- chime
    c = make_chime()
    wav.write('chime.wav', SR, (c*32767).astype(np.int16))
    subprocess.run(['lame', '--quiet', '-m', 'm', '-b', '64', '--cbr', '-q', '0',
                    '--noreplaygain', 'chime.wav', 'Chime.mp3'], check=True)
    data = open('Chime.mp3', 'rb').read()
    with open(INC, 'w') as f:
        f.write('/*\n * alarm_chime.h -- built-in wake chime (MP3, generated).\n'
                ' *\n * Made by assets/alarm_sound/make_alarm_sounds.py; do not edit by hand.\n'
                ' * Synthesised from scratch (no recorded audio): two rising mallet\n'
                " * phrases in the power-on chime's key, 4.8 s loop, mono 64 kbps.\n"
                ' * Written to /alarm/Chime.mp3 when the card is formatted and when\n'
                ' * the alarm opens on an /alarm folder with no sounds in it\n'
                ' * (alarm_write_chime_mounted). Pinned in .flash_assets by name.\n */\n'
                '#pragma once\n#include <stdint.h>\n\n')
        f.write(f'#define ALARM_CHIME_MP3_LEN {len(data)}u\n\n')
        f.write('static const uint8_t alarm_chime_mp3[ALARM_CHIME_MP3_LEN] = {\n')
        for i in range(0, len(data), 16):
            f.write('    ' + ', '.join(f'0x{v:02X}' for v in data[i:i+16]) + ',\n')
        f.write('};\n')
    print(f'chime: {LOOP_S:.1f} s, {len(data)} bytes MP3 -> {os.path.normpath(INC)}')

    # ---- noises. Per channel, as in C:
    #   w = tri();  pink = kellet(w);  brown = leak*brown + w
    #   y = {w*GW | pink*GP | brown*GB | (pink*GP*k + brown*GB*(1-k))*env*GO}
    #   out = hp(y)
    rng = np.random.default_rng(1)
    tgt = 10 ** (TARGET_RMS_DB/20)
    n = int(20.0*SR)
    hb, ha = butter_hp(HP_HZ)
    hp = lambda x: lfilter(hb, ha, x)
    env, k = ocean_env(n, rng)
    raw = []
    for _ in range(2):                         # independent L/R
        w = white(n, rng)
        raw.append((w, pink_from(w), brown_from(w)))
    GW = tgt / rms(hp(raw[0][0]))
    GP = tgt / rms(hp(raw[0][1]))
    GB = tgt / rms(hp(raw[0][2]))
    oc = lambda r: hp((r[1]*GP*k + r[2]*GB*(1-k)) * env)
    GO = tgt / rms(oc(raw[0]))
    outs = {
        'white': [hp(r[0]*GW) for r in raw],
        'pink':  [hp(r[1]*GP) for r in raw],
        'brown': [hp(r[2]*GB) for r in raw],
        'ocean': [oc(r)*GO for r in raw],
    }
    for kind, chans in outs.items():
        st = np.stack(chans, 1)
        pk = 20*np.log10(np.max(np.abs(st)))
        clip = np.mean(np.abs(st) > 1.0) * 100
        print(f'{kind:5s}: peak {pk:5.1f} dBFS  clipped {clip:.4f}%')
        wav.write(f'noise_{kind}.wav', SR, (np.clip(st, -1, 1)*32767).astype(np.int16))
    print(f'\nalarm.h gains:  GW {GW:.6f}  GP {GP:.6f}  GB {GB:.6f}  GO {GO:.6f}')
    b, a = butter_hp(HP_HZ)
    print(f'HP {HP_HZ} Hz biquad: b0 {b[0]:.9f} b1 {b[1]:.9f} b2 {b[2]:.9f} a1 {a[1]:.9f} a2 {a[2]:.9f}')

if __name__ == '__main__':
    main()
