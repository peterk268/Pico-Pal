# Compare FAAD2's whole-file decode with Apple's decode of the same file.
# RP2350-GBC, GPLv3.
#   python3 compare.py <apple.wav> <faad.pcm> <channels> <min SNR dB>
# Apple's decoder (afconvert) trims the encoder priming that ours plays, so the
# two are aligned first: the offset is searched by cross-correlation. Then the
# SNR of ours against Apple's, over the overlap (minus the first and last 4096
# frames), must reach <min SNR dB>.
import sys, numpy as np

def load_wav(p):   # 16-bit PCM; tolerates WAVE_FORMAT_EXTENSIBLE (afconvert)
    with open(p, 'rb') as f:
        data = f.read()
    i = 12
    while i + 8 <= len(data):
        cid, n = data[i:i + 4], int.from_bytes(data[i + 4:i + 8], 'little')
        if cid == b'data':
            return np.frombuffer(data[i + 8:i + 8 + n], '<i2')
        i += 8 + n + (n & 1)
    raise ValueError('no data chunk in ' + p)

ch = int(sys.argv[3])
ref = load_wav(sys.argv[1]).astype(np.float64).reshape(-1, ch)
out = np.fromfile(sys.argv[2], '<i2').astype(np.float64).reshape(-1, ch)
min_snr = float(sys.argv[4])

# out[n + d] ~ ref[n]: correlate a mid-file window of channel 0 over d in [-4096, 4096]
W, s0 = 16384, len(ref) // 3
a = ref[s0:s0 + W, 0]
best, d = -2.0, 0
for k in range(-4096, 4097):
    if s0 + k < 0 or s0 + k + W > len(out):
        continue
    b = out[s0 + k:s0 + k + W, 0]
    c = float(np.dot(a, b) / (np.linalg.norm(a) * np.linalg.norm(b) + 1e-9))
    if c > best:
        best, d = c, k

n0 = max(0, -d) + 4096
n1 = min(len(ref), len(out) - d) - 4096
r, y = ref[n0:n1], out[n0 + d:n1 + d]
e = y - r
snr = 10 * np.log10(np.sum(r ** 2) / max(np.sum(e ** 2), 1e-9))
ok = n1 - n0 > len(ref) // 2 and snr >= min_snr
print('  %s FAAD2 vs Apple: offset %+d frames, %d frames compared, SNR %.1f dB (need %.0f), max diff %d LSB'
      % ('ok  ' if ok else 'FAIL', d, n1 - n0, snr, min_snr, int(np.max(np.abs(e)))))
sys.exit(0 if ok else 1)
