#!/usr/bin/env python3
"""tsacarrier.py — measure the TX carrier with the TINYSA, the project's designated frequency authority.

A frequency number from the HackRF alone (a "carrier 4.05 kHz low" claim propped up by off-air captures of unknown
radios asserted to be accurate) is exactly the substitution bench.py's own rule forbids:
    "EVERY NUMBER TRACES TO SOMETHING EXTERNAL ... Spectrum/frequency = TinySA hardware."
This is the check that comes first.

METHOD: max-hold sweep across the key-down, then TWO independent centre estimates:
  * power CENTROID (first moment of the linear-power trace)
  * midpoint of the -26 dB band
NOT argmax — "PSD argmax as the carrier" is on record as 1757 Hz wrong on a 4FSK spectrum.
Agreement between the two estimators is the sanity check; disagreement voids the reading.
"""
import os, re, sys, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "firmware", "tools"))   # mon_client.py: a checkout keeps it in firmware/tools/, the bench host beside this file
from mon_client import Mon
import benchlib as B
from tinysa import TinySA, arm, sweepmax, centre_estimates

CENTER, SPAN, RBW, SECS = 439_000_000, 60_000, 1, 10

# centre_estimates lives ONCE in tinysa.py (imported above): copies here and in the txcarrier recipe would make three
# copies of the bench's FREQUENCY AUTHORITY, and a fix (the -26 dB validity rule) has to land in one place, not three.
tp = B.tinysa_port()
print("tinySA port:", tp)
rx = Mon(B.radio(B.ref_id()))
print("build:", " ".join(rx.cmd("id", read_secs=14).split())[:52])
rx.cmd("rf full", read_secs=25, idle_gap=8)
rx.cmd("rf freq 439000", read_secs=15)
rx.cmd("voice enc off", read_secs=12)
rx.cmd("sct boot 0", read_secs=60, idle_gap=45)

d = TinySA(tp)
try:
    # `dmr2 ber 0x0b 8` is the BER stimulus (the retired `voice dmr ber` family dispatches nothing, and a TinySA view of
    # a radio that was never keyed reads as a dead carrier).
    rx.fire("dmr2 ber 0x0b 8")
    time.sleep(0.5)
    vals, nsweeps = sweepmax(d, CENTER, SPAN, RBW, SECS)   # returns (trace, sweep_count)
finally:
    d.close() if hasattr(d, "close") else None
back = rx.cmd("", read_secs=40, require_sync=False, idle_gap=12)
rx.close()
ks = re.search(r"slots=(\d+)", back)

if not vals:
    print('⛔ no trace captured — VOID'); sys.exit(1)
cen, mid, snr = centre_estimates(vals, CENTER, SPAN)
print(f"\nslots={ks.group(1) if ks else '?'}  sweeps={nsweeps}  trace pts={len(vals) if vals else 0}  SNR={snr:.1f} dB")
if snr < 10 or cen is None:
    print("⛔ WEAK/ABSENT — no key in the window. VOID, do not score."); sys.exit(1)
print(f"  power centroid   = {cen:,.0f} Hz   -> offset {cen - CENTER:+,.0f} Hz")
print(f"  -26 dB midpoint  = {mid:,.0f} Hz   -> offset {mid - CENTER:+,.0f} Hz" if mid else "  -26 dB midpoint: n/a")
if mid and abs(cen - mid) > 1500:
    print(f"\n  ⛔ the two estimators disagree by {abs(cen-mid):,.0f} Hz — VOID, not a reading.")
else:
    off = (cen + mid) / 2 - CENTER if mid else cen - CENTER
    print(f"\n  ⇒ TinySA says our carrier is {off:+,.0f} Hz from 439.000000 MHz ({off/439:+.1f} ppm)")
    print(f"     HackRF said -4035..-4054 Hz. Agreement here CONFIRMS the offset independently;")
    print(f"     disagreement means the HackRF number (and my 4 kHz claim) was the artefact.")
