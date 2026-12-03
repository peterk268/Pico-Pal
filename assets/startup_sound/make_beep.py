import numpy as np, scipy.io.wavfile as wav
from scipy.signal import butter, sosfilt, sosfiltfilt
SR=44100

def gate_tone(f, dur, amp=1.0, ramp=0.004, harm=True):
    """flat-topped gated tone - the FX3 shape: fast ramp, dead-flat hold, hard cut"""
    n=int(SR*dur); t=np.arange(n)/SR
    ph=2*np.pi*f*t
    s=np.sin(ph)
    if harm:                       # measured piezo colour: h2 -44, h4 -39, h5 -35 dB
        s += 0.006*np.sin(2*ph) + 0.011*np.sin(4*ph) + 0.018*np.sin(5*ph)
    r=max(1,int(SR*ramp))
    e=np.ones(n)
    w=0.5-0.5*np.cos(np.pi*np.arange(r)/r)      # raised-cosine, no click
    e[:r]=w; e[-r:]=w[::-1]
    return amp*s*e

def seq(events, total):
    """events: (start_s, freq, dur_s, amp)"""
    out=np.zeros(int(SR*total))
    for st,f,d,a in events:
        s=gate_tone(f,d,a); i=int(st*SR)
        n=min(len(s),len(out)-i); out[i:i+n]+=s[:n]
    return out

def piezo(x, crush=0, lp=7200, hp=520, res=3000, resq=1.4, resg=2.2):
    """tiny-speaker voicing: band-limit + a resonant hump, optional bit-crush"""
    y=sosfilt(butter(2,hp,'highpass',fs=SR,output='sos'),x)
    w=res/(SR/2)
    b,a=[0],[0]
    from scipy.signal import iirpeak
    bb,aa=iirpeak(w, resq)
    from scipy.signal import lfilter
    y=y+(resg-1.0)*lfilter(bb,aa,y)
    y=sosfilt(butter(4,lp,'lowpass',fs=SR,output='sos'),y)
    if crush:
        q=2**(crush-1); y=np.round(y/np.abs(y).max()*q)/q
    return y

def write(name, x, peak=0.85):
    x=piezo(x) if x.dtype==np.float64 else x
    n=len(x); r=int(SR*0.003)
    x[:r]*=np.linspace(0,1,r); x[-r:]*=np.linspace(1,0,r)
    x=x*peak/(np.abs(x).max()+1e-12)
    m=(x*32767).astype(np.int16)
    wav.write(f"{name}.wav", SR, np.stack([m,m],1))
    print(f"  {name}.wav   {n/SR*1000:.0f} ms")

# ---- exact measured timing, re-zeroed to t=0 -------------------------------
# 1  faithful shape, own clean notes: G#6 -> C#7 -> C#7  (perfect fourth)
write("beep_1_fourth", seq([(0.000, 1661.2, 0.058, 1.00),
                            (0.060, 2217.5, 0.054, 0.95),
                            (0.154, 2217.5, 0.022, 0.80)], 0.190))

# 2  same shape, wider leap: G#6 -> D7 (tritone) - closer to the measured 1.361 ratio
write("beep_2_wide",   seq([(0.000, 1661.2, 0.058, 1.00),
                            (0.060, 2262.0, 0.054, 0.95),
                            (0.154, 2262.0, 0.022, 0.80)], 0.190))

# 3  two notes only, no third - tightest version
write("beep_3_short",  seq([(0.000, 1661.2, 0.056, 1.00),
                            (0.058, 2217.5, 0.058, 0.95)], 0.125))

# 4  three rising notes, evenly clipped - more "power on" statement
write("beep_4_rise",   seq([(0.000, 1244.5, 0.050, 0.92),
                            (0.052, 1661.2, 0.050, 1.00),
                            (0.104, 2217.5, 0.062, 0.95)], 0.175))

# 5  faithful w/ 8-bit crush for extra vintage grit
x=seq([(0.000, 1661.2, 0.058, 1.00),
       (0.060, 2217.5, 0.054, 0.95),
       (0.154, 2217.5, 0.022, 0.80)], 0.190)
write("beep_5_crushed", piezo(x, crush=8))
