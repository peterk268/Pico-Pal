import numpy as np, scipy.io.wavfile as wav
exec(open('retro.py').read().split('# ---- exact measured timing')[0])

PCM_FRAME_COUNT = 6144          # mp3.h -- the one-shot dma_buf ceiling
S = 0.832                       # uniform time scale: 166.6ms -> ~138ms

# variant 4 "beep_4_rise", every start + duration scaled; ramps stay 4ms (they
# are anti-click, not musical timing)
ev = [(0.000*S, 1244.5, 0.050*S, 0.92),
      (0.052*S, 1661.2, 0.050*S, 1.00),
      (0.104*S, 2217.5, 0.062*S, 0.95)]
x = seq(ev, 0.104*S + 0.062*S + 0.004)
write("beep_4_rise_139", x)

sr, d = wav.read('beep_4_rise_139.wav')
p = d[:,0].astype(np.int16)
nz = np.nonzero(p)[0]; p = p[nz[0]:nz[-1]+1]
n = len(p)
print(f"\nframes {n}  ({n/44100*1000:.1f} ms)   ceiling {PCM_FRAME_COUNT} ({PCM_FRAME_COUNT/44100*1000:.1f} ms)")
print("FITS ONE SHOT" if n <= PCM_FRAME_COUNT else "STILL TOO LONG")
print(f"one-shot transfer = {n*2} words = {n*2*4} bytes  (dma_buf is {PCM_FRAME_COUNT*2*4} bytes)")
for i,(st,f,du,a) in enumerate(ev):
    print(f"  note {i+1}: {f:7.1f} Hz  start {st*1000:6.1f} ms  dur {du*1000:5.1f} ms")
