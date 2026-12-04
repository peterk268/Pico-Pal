# Test audio for tools/aac_host. RP2350-GBC, GPLv3.
#   python3 gen_clips.py <out dir>
# Synthesizes 12 s of dense, music-like stereo (chords, bass, lead, noise-burst
# drums, a noise floor), then encodes it with macOS's afconvert to the .m4a
# layouts Music meets: AAC-LC stereo 44.1 kHz at 128 and 256 kbps, mono 48 kHz,
# stereo 22.05 kHz, and HE-AAC (played as its LC core). Then Apple's own decode
# of each AAC-LC file, as the reference. Needs numpy + afconvert.
import numpy as np, subprocess, wave, os, sys

out = sys.argv[1]
SR, SECS = 44100, 12
rng = np.random.default_rng(1234)
t = np.arange(SR * SECS) / SR
mix = np.zeros((len(t), 2))

def note(f, start, dur, amp, harmonics=8, pan=0.5):
    s, e = int(start * SR), min(len(t), int((start + dur) * SR))
    tt = t[s:e] - start
    env = np.minimum(1, tt * 40) * np.exp(-tt * 2.5)
    sig = sum((0.6 ** k) * np.sin(2 * np.pi * f * (k + 1) * tt + rng.uniform(0, 6)) for k in range(harmonics))
    mix[s:e, 0] += sig * env * amp * (1 - pan)
    mix[s:e, 1] += sig * env * amp * pan

chords = [[220, 277.2, 329.6], [196, 246.9, 293.7], [174.6, 220, 261.6], [164.8, 207.7, 246.9]]
beat = 0.5
for b in range(int(SECS / beat)):
    ch = chords[(b // 4) % 4]
    for i, f in enumerate(ch):
        note(f, b * beat, beat * 1.5, 0.12, pan=0.2 + 0.3 * i)
    note(ch[0] / 2, b * beat, beat, 0.25, harmonics=4)
    note(ch[b % 3] * 4, b * beat + beat / 2, beat / 2, 0.06, harmonics=12, pan=rng.uniform(0.1, 0.9))
    for k in range(4):
        s = int((b * beat + k * beat / 4) * SR)
        L = min(int((0.04 if k % 2 else 0.12) * SR), len(t) - s)
        if L > 0:
            env = np.exp(-np.arange(L) / (L / 5))
            mix[s:s + L] += rng.standard_normal((L, 2)) * env[:, None] * (0.08 if k % 2 else 0.18)
mix += rng.standard_normal(mix.shape) * 0.004
mix *= 0.9 / np.max(np.abs(mix))

src = os.path.join(out, 'src.wav')
with wave.open(src, 'wb') as w:
    w.setnchannels(2); w.setsampwidth(2); w.setframerate(SR)
    w.writeframes((mix * 32767).astype('<i2').tobytes())

def run(*a): subprocess.run(a, check=True)
run('afconvert', '-f', 'm4af', '-d', 'aac', '-b', '128000', src, os.path.join(out, 'st44_128.m4a'))
run('afconvert', '-f', 'm4af', '-d', 'aac', '-b', '256000', src, os.path.join(out, 'st44_256.m4a'))
run('afconvert', '-f', 'WAVE', '-d', 'LEI16@48000', '-c', '1', src, os.path.join(out, 'mono48.wav'))
run('afconvert', '-f', 'm4af', '-d', 'aac', '-b', '96000', os.path.join(out, 'mono48.wav'), os.path.join(out, 'mono48_96.m4a'))
run('afconvert', '-f', 'WAVE', '-d', 'LEI16@22050', src, os.path.join(out, 'st22.wav'))
run('afconvert', '-f', 'm4af', '-d', 'aac', '-b', '96000', os.path.join(out, 'st22.wav'), os.path.join(out, 'st22_96.m4a'))
run('afconvert', '-f', 'm4af', '-d', 'aach', '-b', '64000', src, os.path.join(out, 'he44_64.m4a'))

# Apple's decode of each AAC-LC file: the reference compare.py checks ours against
for n in ('st44_128', 'st44_256', 'mono48_96', 'st22_96'):
    run('afconvert', '-f', 'WAVE', '-d', 'LEI16', os.path.join(out, n + '.m4a'), os.path.join(out, n + '_ref.wav'))
