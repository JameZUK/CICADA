#!/usr/bin/env python3
"""iq2wav_gated — int8 IQ -> narrowband FM discriminator -> 48 kHz mono WAV, GATED-CARRIER AWARE.

Normalises against the CARRIER-ON portion only. Scaling by the absolute peak fails here: a
DMR TDMA transmitter gates its PA off for half of every 60 ms frame, and with no carrier the
discriminator emits random phase steps up to +-pi — the largest value it can produce — so the peak
comes from the SILENCE and crushes the real audio. See the full note below.

Usage: iq2wav_gated.py in.iq out.wav [fs=4e6] [offset_hz=0|auto] [bw_hz=6500] [--debug]
"""
# int8 IQ -> narrowband FM discriminator -> 48 kHz mono WAV, GATED-CARRIER AWARE.
#   argv: in.iq out.wav [fs=4e6] [offset_hz=0|auto] [bw_hz=6500] [--debug]
#
# WHY THIS EXISTS. A plain discriminator normalises its output by its PEAK:
#     pk = np.max(np.abs(out)); s16 = out/pk*22000
# A DMR TDMA transmitter keys the PA for its 30 ms slot and gates it OFF for the other 30 ms. With no
# carrier, the discriminator emits random phase steps up to +-pi -- the largest value it can produce. So
# on a properly-gated DMR signal the GAPS set `pk`, and the real 4FSK (+-1944 Hz = a 0.254 rad step at
# 48 kHz, i.e. pi/12) is scaled down ~12x into the noise floor of the 16-bit output. dsd-fme then cannot
# sync. A transmitter that (incorrectly) holds the carrier on continuously has no gaps and normalises
# correctly -- so a peak-normalising tool is silently biased toward that defect.
#
# The demod chain below is that plain chain unchanged (same offset search, same boxcar decimation, same
# single-pole IIR, same discriminator). The ONLY changes are:
#   1. detect carrier-present samples from the post-filter envelope,
#   2. blank the discriminator output during gaps (silence, not amplified noise),
#   3. normalise using ONLY carrier-present samples, via a robust percentile rather than max().
# On a continuous-carrier signal the mask is all-True and this reduces to the plain behaviour.
import sys, numpy as np, wave

infn, outfn = sys.argv[1], sys.argv[2]
args = [a for a in sys.argv[3:] if not a.startswith("--")]
debug = "--debug" in sys.argv
fs     = float(args[0]) if len(args) > 0 else 4e6
offarg = args[1] if len(args) > 1 else "auto"
bw     = float(args[2]) if len(args) > 2 else 6500.0

d = np.fromfile(infn, dtype=np.int8).astype(np.float32)
iq = d[0::2] + 1j*d[1::2]
n = len(iq)

def find_offset(iq):
    """carrier offset from the keyed (strong-envelope) region, DC-spike-proof via keyed-minus-idle PSD."""
    amp = np.abs(iq); blk = int(fs*0.1); nb = n//blk
    if nb < 3: return 0.0
    env = np.array([amp[i*blk:(i+1)*blk].mean() for i in range(nb)])
    lo, hi = np.percentile(env, [10, 90]); thr = lo + 0.6*(hi-lo)
    keyed = np.where(env > thr)[0]; idle = np.where(env < lo + 0.2*(hi-lo))[0]
    if keyed.size < 2: return 0.0
    NF = 1<<18; win = np.hanning(NF)
    def apsd(blocks):
        acc = np.zeros(NF); u = 0
        for bi in blocks[:20]:
            seg = iq[bi*blk: bi*blk+NF]
            if seg.size < NF: continue
            acc += np.abs(np.fft.fftshift(np.fft.fft(seg*win)))**2; u += 1
        return acc/max(u,1)
    pk = apsd(keyed)
    if idle.size >= 3: pk = pk - apsd(idle)
    fax = np.fft.fftshift(np.fft.fftfreq(NF, 1/fs))
    pk[np.abs(fax) < 150] = 0
    m = np.abs(fax) < 60e3
    return float(fax[m][np.argmax(pk[m])])

if offarg.lower() == "auto":
    offset = find_offset(iq); print("auto carrier offset = %+.0f Hz" % offset)
else:
    offset = float(offarg)
if offset:
    iq = iq * np.exp(-2j*np.pi*(offset/fs)*np.arange(n))

# --- demod chain: identical to iq2wav_narrow ---
dec = int(round(fs/48000.0))
m = (n//dec)*dec
iqd = iq[:m].reshape(-1, dec).mean(axis=1)
fsd = fs/dec
a = np.exp(-2*np.pi*bw/fsd)
y = np.empty_like(iqd); acc = 0j
for i in range(len(iqd)):
    acc = a*acc + (1-a)*iqd[i]; y[i] = acc
disc = np.angle(y[1:] * np.conj(y[:-1]))
# Gating envelope must come from the PRE-IIR signal. FM is constant-envelope, so |iqd| tracks CARRIER
# PRESENCE only. The post-IIR |y| dips whenever the instantaneous frequency swings (the filter averages
# a rotating phasor), so using it reports ~29 dB of "contrast" on a continuous carrier and would classify
# every modulated signal as gated. Smooth over ~0.5 ms to ride out symbol transitions.
env_raw = np.abs(iqd[1:])
ksm = max(1, int(0.0005*fsd))
amp = np.convolve(env_raw, np.ones(ksm)/ksm, mode='same')

# --- resample both to exactly 48 kHz ---
tgt = int(len(disc)*48000.0/fsd)
grid = np.linspace(0, len(disc)-1, tgt); src = np.arange(len(disc))
out  = np.interp(grid, src, disc)
aout = np.interp(grid, src, amp)

# --- carrier-present mask (the gated-carrier fix) ---
# Split the envelope into carrier-on / carrier-off. Use the midpoint between robust low and high levels;
# on a continuous carrier the low level IS the signal, so the mask degenerates to all-True and this whole
# stage is a no-op (verified against a known-good continuous-carrier capture).
lo, hi = np.percentile(aout, [5, 95])
contrast_db = 20*np.log10(max(hi,1e-9)/max(lo,1e-9))
if contrast_db < 6.0:
    on = np.ones(len(aout), dtype=bool)   # continuous carrier -> no gating
else:
    # Threshold within 6 dB of the FULL-carrier level, not at the midpoint: a PA ramping up/down passes
    # through every intermediate amplitude, and while it does the discriminator produces large bogus
    # excursions. Admitting those poisons the scale reference (bench: a midpoint threshold gave a 1.83 rad
    # reference on a gated DMR signal = ~14 kHz "deviation", ~7x the real +-1944 Hz).
    on = aout > hi*(10**(-6.0/20.0))
    k = max(1, int(0.0015*48000))         # erode ~1.5 ms each side of every edge
    idx = np.flatnonzero(np.diff(on.astype(np.int8)))
    for i in idx:
        on[max(0,i-k):min(len(on),i+k+1)] = False

# Blank the gaps by default. `--noblank` keeps the gap noise and only fixes the SCALE — closer to what a
# real receiver's limiter presents to a decoder (full-scale noise between bursts), which some decoders'
# symbol-clock recovery prefers over digital silence. Both are worth trying on a gated capture.
if "--noblank" not in sys.argv:
    out[~on] = 0.0                                 # silence in the gaps, not amplified noise
sel = np.abs(out[on])
pk = (np.percentile(sel, 99.5) if sel.size else np.max(np.abs(out))) + 1e-9
s16 = np.clip(out/pk*22000, -32767, 32767).astype(np.int16)

w = wave.open(outfn, 'w'); w.setnchannels(1); w.setsampwidth(2); w.setframerate(48000)
w.writeframes(s16.tobytes()); w.close()
print("wrote %s: %d samples @48kHz (fsd=%.0f, bw=%.0f, offset=%+.0f)" % (outfn, len(s16), fsd, bw, offset))
print("  carrier contrast %.1f dB -> %s; carrier-on %.0f%%; scale-ref(99.5%% of ON) %.4f rad %s"
      % (contrast_db, "GATED (blanking gaps)" if contrast_db >= 6.0 else "CONTINUOUS (no-op)",
         100*on.mean(), pk, "" if not debug else "[debug]"))
if debug:
    print("  peak-of-all %.4f rad (what iq2wav_narrow would have used) -> %.1fx mis-scale"
          % (np.max(np.abs(np.interp(grid, src, disc))), np.max(np.abs(np.interp(grid, src, disc)))/pk))
