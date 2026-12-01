#!/usr/bin/env python3
"""bench.py — the RF test framework. Validated tools only, positive control first, VOID is not FAIL.

WHY THIS EXISTS
  Hand-rolled DSP produces confident wrong answers, and each one sends an investigation into the wrong subsystem:
    * PSD argmax as the carrier            -> off by 1757 Hz on a 4FSK spectrum
    * envelope smoothed across TDMA gaps   -> deviation inflated 1.67x where K=1.0 must be identity
    * empty k-means cluster kept its SEED  -> an UNPOPULATED level printed as exactly +/-1944 Hz, a
      perfect spec match, and a WAV scaled off that phantom level (24x wrong) giving a confident
      0-sync decode on a recording that contains 26 calls
    * a double-escaped regex               -> every field parsed as '?' and the harness MANUFACTURING
      a "silent to both" verdict out of a parse failure
    * a validator blind to its own IF offset -> 0 syncs claimed on a good file
  And a receiver measured against a transmitter that is not modulating reads as "the receiver is deaf". The lesson is
  not "be more careful"; it is that a measurement must not depend on an estimator written here.

THREE RULES, ENFORCED IN CODE
  1. EVERY NUMBER TRACES TO SOMETHING EXTERNAL. DSP = GNU Radio blocks (gr_demod.py). Decode = dsd-fme.
     Spectrum/frequency = TinySA hardware. The only local arithmetic is mean/RMS/percentile.
  2. SELFTEST BEFORE HARDWARE. `bench.py selftest` decodes golden fixtures with recorded expected
     answers. Any hardware subcommand runs it first and REFUSES to report if it fails, so a broken
     toolchain can never be mistaken for a broken radio.
  3. VOID IS NOT FAIL. Unhealthy capture (clipping, or ampmax at the noise floor), transmitter that
     did not key, unparsed output, unverified flash -> VOID, re-run. Never scored as a negative.

  bench.py selftest
  bench.py tx   --serial <id> [--mode ber|tx|relay] [--freq 439000] [--cc 1] [--secs 25]
                [--pre "cmd;cmd"] [--post-freq] [--if-offset 250000] [--tag name]
  bench.py list
  bench.py file <path.iq> [--rate 4e6] [--bw 7000] [--sym 4800] [--fmode -fs|-fm]

`file` judges ANY candidate reference with the same chain the fixtures pass through, so an external or
archived capture is accepted as a reference only on a CALL (TGT/SRC recovered), never on `Sync:` alone.

--pre runs monitor commands AFTER the standard `rf full`/`rf freq` prep and BEFORE the key-down, so a
state hypothesis (e.g. `sct boot 0`) can be A/B'd without leaving the validated harness.

WHICH TX PATH EACH MODE EXERCISES — an A/B of a knob the measured path never reads is a null result:

  --mode ber    `dmr2 ber 0x0b 8` — the BER path.
  --mode tx     `dmr2 tx 8 plain` — a clear-DMR key-down.
  --mode relay  `voice enc on` in the prep, then the same key-down: armed encryption sends the payload through the
                CHAN_D relay, the path where the firmware's own crypted + FEC'd payload reaches the air. VOIDs the cell
                unless the key-down summary shows relayed > 0, so a mis-armed run cannot be scored.

  Note: `voice enc on` does NOT key the PA — it starts a CRYPTO session (no GPIO, no RF), so it belongs in the prep
    exactly like any other arming command.
  Note: --secs sizes the CAPTURE, not the key-down. Keep it comfortably above the key-down or the capture ends
    mid-transmission.
  Note: ENCRYPTED emission -- dummy load.

--tag distinguishes captures from the same build: the IQ is named by build stamp, so without it two
arms of an A/B on one binary silently OVERWRITE each other.
"""
import os
import re
import subprocess
import sys
import threading
import time

import benchlib

LAB = os.path.dirname(os.path.abspath(__file__))   # the bench directory: deploy.sh installs this file there, beside gr_demod.py
CAPS = f"{LAB}/captures"
WORK = os.path.expanduser("~/captures/bench")       # scratch captures and decoder text, outside the harness directory
REF = os.path.expanduser("~/reference-captures")

# ---- golden fixtures: recorded expected answers, so the toolchain is testable ------------------
FIXTURES = [
    dict(name="DMR: our TX",
         path=f"{CAPS}/REF_d878_dmr.iq", rate=4e6, bw=7000, sym=4800, mode="-fs",
         min_syncs=20, min_calls=20, expect_src="16757380"),
    dict(name="dPMR: our TX, oracle-validated",
         path=f"{REF}/our_dpmr_tx_439.000_oracle_validated_keyed.iq", rate=4e6, bw=4000, sym=2400,
         mode="-fm", min_syncs=20, min_calls=15, expect_src="0815398"),
]


def sh(c, t=2400):
    return subprocess.run(c, shell=True, capture_output=True, text=True, timeout=t).stdout


def dc_vs_signal(iq, rate, carrier_hz):
    """Delegates to benchlib. Kept as a thin alias ONLY so existing callers keep working; the implementation lives in
    ONE place (two copies of a guard drift apart)."""
    return benchlib.dc_vs_signal(iq, rate, carrier_hz)


# THE PI HEADER ON THE AIR. dsd-fme prints one line per Privacy Indicator header it decodes,
#     "Slot 1 DMR PI H- ALG ID: 25; KEY ID: 01; MI(32): 12345678; DMRA AES-256"   (recorded in tx_sched.inc.c)
# so a capture can say whether the transmitter AIRED the call-start PI — the burst a receiver anchors its decrypt on.
# Without it, "the receiver never got the PI" (pi-bursts=0) cannot be split into a TX that did not air it and an RX
# that did not hear it.
PI_RE = re.compile(r"PI H-\s*ALG ID:\s*(\w+);\s*KEY ID:\s*(\w+);\s*MI\(32\):\s*([0-9A-Fa-f]{8})")


PI_BAD_RE = re.compile(r"CRC ERR|FEC ERR")


def pi_parse(txt, rejected=None):
    """[(alg, keyid, mi)] for every CRC-VALID PI header dsd-fme decoded, in order (hex strings as printed).
    dsd-fme marks a damaged block inline — `(CRC ERR)` / `FEC ERR`. A PI header so marked is NOT an aired-and-intact
    header: "TX aired the PI" must not be claimed from it. Those are dropped (and appended to `rejected` when a list is
    given, so a caller can say how many).
    WHERE THE MARK IS (read from dsd-fme's source, lwvmobile/dsd-fme): for an AES/DES PI (ALG 0x24/0x25) dmr_pi.c prints
    the PI line, then "\n" and LFSR128d's "\n IV(128): …\n" (0x22: LFSR64), and only then does dmr_dburst.c append
    " (CRC ERR)" — two lines below the PI, so the PI line alone would accept every CRC-failed AES header. The marker is
    looked for up to the end of that burst's output (the next Sync / PI / timestamped line, at most 3 lines on), the way
    the VLC parser reads the line after a VLC. A Sync line's "CACH/Burst FEC ERR" does NOT apply: it comes from
    dmr_data.c's END label, reached by `goto END` when the slot-type Golay fails, which SKIPS the burst handler — so no
    PI is ever printed under its own failed Sync, and a Sync-line rule could only fire on a stale Sync from another
    burst, undercounting "TX aired the PI"."""
    out = []
    lines = (txt or "").splitlines()
    for i, ln in enumerate(lines):
        m = PI_RE.search(ln)
        if not m:
            continue
        t = tuple(x.upper() for x in m.groups())
        tail = []
        for nx in lines[i + 1:i + 4]:                    # this burst's continuation lines (IV(128) …, the error mark)
            if "Sync:" in nx or PI_RE.search(nx) or re.match(r"\s*\d\d:\d\d:\d\d", nx):
                break
            tail.append(nx)
        if PI_BAD_RE.search(ln) or any(PI_BAD_RE.search(x) for x in tail):
            if rejected is not None:
                rejected.append(t)
            continue
        out.append(t)
    return out


def pi_selftest():
    """The parser on dsd-fme's recorded line, and on two faults it must NOT accept (R-C3)."""
    good = "Slot 1 DMR PI H- ALG ID: 25; KEY ID: 01; MI(32): 12345678; DMRA AES-256"
    ok = pi_parse(good) == [("25", "01", "12345678")]
    ok = ok and pi_parse(good.replace("MI(32): 12345678", "MI(32): 1234567")) == []      # truncated MI
    ok = ok and pi_parse(good.replace("PI H-", "VC*")) == []                              # not a PI line
    ok = ok and len(pi_parse(good + "\n" + good)) == 2                                    # one per header
    # a CRC-failed header is not an aired PI
    rej = []
    ok = ok and pi_parse(good + " (CRC ERR)", rej) == [] and len(rej) == 1
    ok = ok and pi_parse(good + " (FEC ERR)") == []                                     # FEC-damaged, on its own line
    # a failed Sync belongs to a burst dsd-fme printed NO PI for: the next burst's intact PI is accepted
    ok = ok and pi_parse("18:13:21 Sync: +DMR MS/DM MODE/MONO | Color Code=XX | CACH/Burst FEC ERR\n" + good) == [("25", "01", "12345678")]
    ok = ok and pi_parse("18:13:21 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | PI\n" + good) == [("25", "01", "12345678")]
    # dsd-fme's real AES layout: PI line, IV(128) line, then the CRC mark on the line after — rejected
    aes_bad = good + "\n IV(128): 1234567800000000000000000000ABCD\n (CRC ERR) "
    rej = []
    ok = ok and pi_parse(aes_bad, rej) == [] and len(rej) == 1
    ok = ok and pi_parse(good + "\n IV(128): 1234567800000000000000000000ABCD\n") == [("25", "01", "12345678")]
    # ...and the NEXT burst's error is not charged to this PI (the look-ahead stops at the next Sync)
    ok = ok and pi_parse(good + "\n IV(128): 12\n18:13:22 Sync: +DMR | CACH/Burst FEC ERR\n (CRC ERR)") == [("25", "01", "12345678")]
    return ok


def decode(iq, rate, bw, sym, mode, tag, ifo=0.0):
    """gr_demod (GNU Radio) -> dsd-fme. Returns (syncs, calls, srcs, info) or None on tooling error.

    ifo = the IF offset the signal was DELIBERATELY parked at (iqreplay.py uses +250 kHz so the
    HackRF's LO leakage lands out of channel). It must be declared: pass 1 only searches +/-20 kHz.
    """
    os.makedirs(WORK, exist_ok=True)
    wav = f"{WORK}/{tag}.wav"
    g = sh(f"cd {LAB} && python3 gr_demod.py {iq} {wav} --rate {rate:g} --bw {bw:g} --sym {sym:g} "
           f"--if-offset {ifo:g} 2>&1")
    if not os.path.exists(wav):
        return None, g.strip().splitlines()[-1] if g.strip() else "gr_demod produced no wav"
    txt = re.sub(r"\x1b\[[0-9;]*m", "", sh(f"dsd-fme {mode} -i {wav} -o /dev/null 2>&1"))
    os.remove(wav)
    # KEEP THE DECODER'S OWN TEXT. Every verdict below is parsed from it, and the parsed tuples alone cannot answer the
    # first question asked of them (was each aired PI header CRC-valid?). ~tens of kB.
    try:
        with open(f"{WORK}/{tag}.dsd.txt", "w") as fh:
            fh.write(txt)
    except OSError:
        pass
    syncs = len(re.findall(r"Sync:", txt))
    ids = re.findall(r"(?:TGT|TG)=(\d+)\s+(?:SRC|Src)=(\d+)", txt)
    srcs = sorted({s for _, s in ids if s != "0"})
    calls = len([1 for _, s in ids if s != "0"])
    info = " ".join(l.strip() for l in g.splitlines()
                    if re.search(r"offset|RMS deviation|carrier-on|scale ref", l))

    # ---- STRICT LAYER -------------------------------------------------------------------------
    # dsd-fme is DELIBERATELY lenient: it reconstructs TGT/SRC from the embedded LC spread across a
    # voice superframe even when the Voice LC HEADER failed its CRC. That leniency can hide a real fault:
    # a TX decoded as "26 calls" here while a stock radio would never open the call,
    # because a commercial radio sets the call up from a CRC-VALID VLC and rejects a bad one.
    # dsd-fme has no CRC-enforcement flag, so strictness = refusing to discard the error markers it
    # already prints. Every number below is still dsd-fme's own; this only stops ignoring it.
    lines = [l.rstrip() for l in txt.splitlines()]
    vlc_ok, vlc_bad = 0, 0
    for i, l in enumerate(lines):
        if "| VLC" not in l:
            continue
        nxt = next((x for x in lines[i + 1:i + 3] if x.strip()), "")
        if re.search(r"CRC ERR|FEC ERR|Protected LC", nxt):
            vlc_bad += 1
        elif "TGT=" in nxt and "SRC=" in nxt:
            vlc_ok += 1
    st = dict(
        syncs=syncs, calls=calls, srcs=srcs,
        vlc_ok=vlc_ok,                                   # CRC-valid Voice LC Headers  <- THE bar
        vlc_bad=vlc_bad,                                 # headers a stock radio would reject
        crc_err=len(re.findall(r"CRC ERR", txt)),
        fec_err=len(re.findall(r"FEC ERR", txt)),
        ccs=sorted({c for c in re.findall(r"Color Code=(\w+)", txt) if c != "XX"}),
        audio_err=int(m.group(1)) if (m := re.search(r"Total audio errors: (\d+)", txt)) else None,
        pi=pi_parse(txt, _pi_rej := []),                 # CRC-valid PI headers aired (alg, keyid, MI)
        pi_bad=len(_pi_rej),                             # PI headers dsd-fme printed under a CRC/FEC error
    )
    # STRICT PASS = a header a commercial radio would accept, plus a recovered call.
    st["strict"] = vlc_ok > 0 and calls > 0
    return st, info


def fmt(st):
    """Summary: the lenient verdict AND the strict one, so old results stay comparable."""
    verdict = ("STRICT PASS — CRC-valid Voice LC Header; a stock radio would open this call"
               if st["strict"] else
               "STRICT FAIL — no CRC-valid Voice LC Header; a stock radio would NOT open this call")
    return (f"syncs={st['syncs']} calls={st['calls']} src={st['srcs']}\n"
            f"  STRICT: VLC ok={st['vlc_ok']} bad={st['vlc_bad']}  CRC ERR={st['crc_err']}  "
            f"FEC ERR={st['fec_err']}  CC={st['ccs']}  audio_err={st['audio_err']}\n"
            f"  PI headers={len(st.get('pi', []))} "
            f"{' '.join('kid=%s mi=%s' % (k, m) for _a, k, m in st.get('pi', [])[:4])}\n"
            f"  => {verdict}")


def selftest(verbose=True):
    ok = True
    if verbose:
        print("SELFTEST — golden fixtures through GNU Radio + dsd-fme (no bespoke DSP)")
    if not pi_selftest():
        print("  FAIL  PI-header parser: the recorded dsd-fme line or a fault case parsed wrongly")
        ok = False
    elif verbose:
        print("  PASS  PI-header parser: recorded line parsed; truncated MI, a non-PI line and a CRC/FEC-damaged header refused")
    for fx in FIXTURES:
        if not os.path.exists(fx["path"]):
            print(f"  MISSING  {fx['name']}: {fx['path']}")
            ok = False
            continue
        st, info = decode(fx["path"], fx["rate"], fx["bw"], fx["sym"], fx["mode"], "self")
        if st is None:
            print(f"  TOOLFAIL {fx['name']}: {info}")
            ok = False
            continue
        syncs, calls, srcs = st["syncs"], st["calls"], st["srcs"]
        # The selftest gate stays LENIENT on purpose: it proves the TOOLCHAIN still works, and both
        # fixtures are this firmware's own TX, whose Voice LC Header is known-bad. Gating the toolchain check on
        # strictness would make a real transmitter defect look like broken tooling. Strictness is a
        # verdict about a RADIO, not about the decode chain — it is reported, never used to gate here.
        good = (syncs >= fx["min_syncs"] and calls >= fx["min_calls"]
                and fx["expect_src"] in srcs)
        if verbose:
            print(f"  {'PASS' if good else 'FAIL'}  {fx['name']}")
            print(f"          syncs={syncs} (>={fx['min_syncs']})  calls={calls} "
                  f"(>={fx['min_calls']})  src={srcs} (want {fx['expect_src']})")
            print(f"          strict: VLC ok={st['vlc_ok']} bad={st['vlc_bad']} "
                  f"(reported, not gated)")
            if info:
                print(f"          {info}")
        ok = ok and good
    if verbose:
        print(f"  => toolchain {'TRUSTWORTHY' if ok else 'BROKEN — fix it before believing any radio result'}")
    return ok


def port_of(serial):
    """DELEGATE TO benchlib SO NAMES RESOLVE: a radio may be given by serial or by the name `id`, benchlib.inventory()
    and every other tool print. Matching ID_SERIAL_SHORT only would fail a name as `VOID: radio ... not found`, which
    reads exactly like an unplugged radio, while benchlib.gain_for() in main() accepts names — two halves of one flag
    disagreeing. benchlib.radio() takes either form."""
    return benchlib.radio(serial, required=False)


# THE DEFAULT IS THE RIG-CORRECT GAIN, AND IT IS PRINTED WITH EVERY RESULT.
#
# MEASURED on one radio @ 439.000, dummy load (all 8 s key-downs):
#     -l 32 -g 14   ampmax 128  clip 12.511%   VOID    <- an older SOP value. It CLIPS. Do not go back.
#     -l 24 -g 20   ampmax 128  clip 10.840%   VOID
#     -l 24 -g  8   ampmax  91  clip  0.000%   ok      <- centre of the SOP's own 60-120 target band
#     -l 16 -g  8   ampmax  41  clip  0.000%   ok, but SNR-degraded (FEC ERR 55 vs 26, 10 calls vs 25)
# The LNA is the clipping stage, so cutting -g alone does not fix a clip; drop -l.
#
# Note: THIS IS A RIG PROPERTY, NOT A CONSTANT. It is right for the CURRENT coupling. If the tap, pad or
# antenna changes, it is wrong again — which is why nothing here is trusted: the capture-health check
# below VOIDs on ANY clipped sample and on ampmax at the noise floor, so a stale gain can only ever
# cost a re-run, never a bad number. Verify against a fresh sweep after touching the RF path.
# The gains come from benchlib — ONE definition, so they cannot drift per tool.
LNA, VGA = benchlib.LNA, benchlib.VGA


def tx_test(serial, mode, freq, cc, secs, pre="", ifo=0.0):
    sys.path.insert(0, os.path.join(LAB, "..", "firmware", "tools"))   # mon_client.py in a checkout; beside this file on the bench host
    from mon_client import Mon
    import numpy as np

    port = port_of(serial)
    if not port:
        print(f"VOID: radio {serial} not found")
        return
    os.makedirs(WORK, exist_ok=True)
    m = Mon(port)
    # FORCE TEXT MODE FIRST. A radio left in framed mode (`proto on`) by an earlier session wraps every reply in
    # STX/len/crc/ETX envelopes, so the ping/pong sync never matches, the `id` regex finds no build stamp (->
    # `build ?`), and every subsequent command silently fails to take — INCLUDING `rf freq`. The run then keys (or
    # doesn't) on the WRONG FREQUENCY and reports `ampmax at the noise floor`, which reads exactly like a dead
    # transmitter. Same fix as dfu_send.py's forced `proto off`. Costs 0.6 s and is idempotent in text mode.
    m.proto_off()
    stamp = "?"
    for ln in m.cmd("id", read_secs=14).splitlines():
        g = re.search(r"build ([0-9a-f]{7,8}\*?)", ln)
        if g:
            stamp = g.group(1)
    # gains are printed with EVERY result: a deviation figure whose front-end gain is not recorded
    #   alongside it cannot be audited later.
    print(f"TX TEST  radio {serial} @ {port}  build {stamp}  mode `{mode}`  {freq} kHz  "
          f"gain -l {LNA} -g {VGA}")
    if stamp.endswith("*"):
        print("  VOID: dirty build stamp — binary is not traceable to a commit")
        m.close()
        return
    # `?` = the `id` reply never parsed, i.e. the console is not talking to us. Every command after this point would be
    # a no-op that could not be detected, so the cell is uninterpretable — never a transmitter result.
    if stamp == "?":
        print("  VOID: no build stamp — the console did not answer `id`, so no command can be")
        print("        assumed to have taken (check the radio is alive and not hung)")
        m.close()
        return
    m.cmd("rf full", read_secs=25, idle_gap=6)
    m.cmd(f"rf freq {freq}", read_secs=15)
    # `voice enc off` is what forces the clear path. The relay mode is DEFINED by enc=1, so it arms instead of
    # clearing.
    if mode == "relay":
        _e = m.cmd("voice enc on", read_secs=12)
        if "ARMED" not in _e:
            print("  VOID: `voice enc on` did not report ARMED — encryption is not latched, so the")
            print("        key-down would take the stockgram path and measure the wrong thing")
            print(f"        got: {_e.strip()[:160]}")
            m.close()
            return
        if "seed is all-zero" in _e:
            print("  VOID: seed is all-zero — run `pair` or `hop seed` first. The relay would run,")
            print("        but under a null session, which is not the thing under test.")
            m.close()
            return
        print(f"  ENC ARMED: {[l for l in _e.splitlines() if 'ARMED' in l][0].strip()[:110]}")
        # ECHO THE KNOB AND READ IT. txfec/txpat are the two knobs this mode exists to make live,
        # and they persist across runs — a `relay` cell that does not record them is not
        # reproducible. No-arg forms report without setting.
        relay_knobs = {}
        for _k in ("txfec", "txpat"):
            _o = m.cmd(f"hw {_k}", read_secs=10)
            relay_knobs[_k] = next((l.strip() for l in _o.splitlines()
                                    if "=" in l and ("record" in l or "payload" in l)), "?")
            print(f"  {_k}: {relay_knobs[_k][:100]}")
    else:
        m.cmd("voice enc off", read_secs=12)
    for c in [c.strip() for c in pre.split(";") if c.strip()]:
        # SCT boots are slow and stream a lot; give them room (see mon-client memo: idle_gap >= 45).
        out = m.cmd(c, read_secs=60 if "boot" in c else 15, idle_gap=45 if "boot" in c else 6)
        last = [l.strip() for l in out.splitlines() if l.strip()]
        print(f"  pre `{c}` -> {last[-1] if last else '(no output)'}")

    # --tag. The name is (build stamp, mode) only, so without a tag an A/B on ONE binary writes both arms to the same
    # path and the second silently destroys the first — an arm scored against the other arm's capture.
    _tag = ""
    if "--tag" in sys.argv:
        _tag = "_" + re.sub(r"[^A-Za-z0-9._-]", "_", sys.argv[sys.argv.index("--tag") + 1])
    iq = f"{WORK}/tx_{stamp}_{mode}{_tag}.iq"
    if os.path.exists(iq):
        os.remove(iq)
    res = {}

    # --if-offset ON THE LIVE CAPTURE.
    # The HackRF is a ZERO-IF (direct-conversion) receiver, so its LO leakage and DC offset land as a
    # large static vector at exactly the tuned frequency — the documented "large spike in the center of
    # your FFT display regardless of the frequency you are tuned to"
    # (https://hackrf.readthedocs.io/en/latest/troubleshooting.html). Tuned DEAD ON the carrier (-f freq*1000), the
    # DMR signal sits on top of that spike.
    #
    # WHY THAT CORRUPTS A DEVIATION FIGURE, NOT JUST THE PICTURE: FM-demodulating (wanted signal +
    # strong static vector at 0 Hz) pulls the instantaneous frequency toward zero. It COMPRESSES the
    # frequency trace by a factor set by the DC:signal amplitude ratio — so peak AND RMS scale down by
    # the SAME factor, and the error grows as the wanted signal gets weaker (measured: RMS 460 Hz where the TinySA
    # independently implied ~1050-1100 Hz, 2.4x apart, with peak and RMS down by an identical 2.92x and ampmax at 73
    # against the documented 91). iqreplay.py parks the signal ~250 kHz off DC for the same reason (see gr_demod.py's
    # --if-offset note). hackrf_debug -S reports 0 shortfalls, so this is NOT dropped samples.
    #
    # Tune AWAY by ifo and tell the demodulator, so the spike falls outside the channel. The decoder
    # must be TOLD (gr_demod pass 1 only searches +/-20 kHz) — never let it guess.
    # SIGN: tune BELOW. `--if-offset` means "the offset the signal is PARKED AT", and gr_demod selects the band at +ifo
    # (iqreplay GENERATES the signal at +250 kHz, which is where the convention comes from). Tuning the RECEIVER to
    # f+ifo puts the signal at -ifo, so gr_demod would select +ifo = the IQ-imbalance MIRROR IMAGE (a negative
    # --if-offset does not help: it flips the tune direction too). MEASURED on a capture taken at +250000
    # (burst-minus-idle difference spectrum, whole capture, DC notched so the static LO cannot set the block threshold):
    #     signal  -253.4 kHz  +84.2 dB      image  +253.4 kHz  +36.7 dB   (47.5 dB down)
    # 47.5 dB is exactly the gap between the +72 dB dead-on-tune lock and the +25 dB off-DC lock — a conjugate image
    # preserves |deviation|, so such captures give a plausible RMS yet decode ZERO calls. Tune BELOW so the signal lands
    # at +ifo, where the demodulator looks.
    cap_freq = freq * 1000 - int(ifo)

    def cap():
        res["rc"] = subprocess.run(
            ["hackrf_transfer", "-r", iq, "-f", str(cap_freq), "-s", "4000000",
             "-n", str(4000000 * secs), "-l", LNA, "-g", VGA, "-a", "0"],
            capture_output=True, text=True).returncode

    th = threading.Thread(target=cap)
    th.start()
    time.sleep(2.0)
    # --cmd lets ANY monitor command be the stimulus (is a bad Voice LC Header a property of the BUILD or of the
    # INVOCATION?). relay uses the SAME key-down as `tx`; what makes it the relay is the armed `enc` in the prep.
    # The stimuli are `dmr2` commands (the `voice dmr ...` family is retired: it prints "RETIRED — use `dmr2`" and
    # dispatches NOTHING, and a harness keying nothing reads exactly like a transmitter that failed):
    #   `dmr2 ber D S`        the BER stimulus: parse_num HEX args, the SCT debug pattern.
    #   `dmr2 tx S plain`     the clear-DMR stimulus. dmr2 takes CC from the radio's configured colour code (g_dmr_cc,
    #                         default 1) rather than an argument: a caller wanting another CC must set it on the radio.
    cmd = ("dmr2 ber 0x0b 8" if mode == "ber" else "dmr2 tx 8 plain")
    if "--cmd" in sys.argv:
        cmd = sys.argv[sys.argv.index("--cmd") + 1]
    # CHECK THE SYNC RETURN. `Mon.fire()` returns False when the ping/pong handshake did not land, meaning the command
    # may never have reached the radio. A dropped stimulus shows up only as a quiet capture, i.e. exactly like a
    # transmitter that failed to key — a VOID that must not be scored as a FAIL (mon_client's own CLI prints
    # `[synced=...]` for this reason).
    fired_ok = m.fire(cmd)
    if not fired_ok:
        print(f"  VOID: `{cmd}` was fired UNSYNCED — cannot assume the radio received it")
    th.join(timeout=secs + 120)
    rep = m.cmd("", read_secs=40, require_sync=False, idle_gap=12)
    m.close()

    # "Did it key?" is judged from the RF CAPTURE, not from console text. When the `slots=` telemetry line is present it
    # is used as a corroborating check; when it is absent (older builds) the capture-health checks below are the
    # arbiter, and an ampmax at the noise floor still VOIDs the cell. The capture cannot lie about what was radiated.
    # Both formats are matched: `slots=N ms=N` and the engine form `slots: N relayed: N ... keyed N ms` — and the
    # FREQUENCY the firmware says it keyed on is recorded (a key-down on the 145500 boot default radiates out of band
    # and makes every receiver reading VOID rather than negative).
    keyed = re.search(r"slots=(\d+)\s+ms=(\d+)", rep) or re.search(r"slots:\s*(\d+).*?(\d+)\s*ms", rep, re.S)
    how = keyed.group(0)[:80] if keyed else "no slots line — judging from the capture alone"
    fkhz = re.search(r"@(\d+)\s*kHz", rep)
    if fkhz:
        how += f"   [firmware says {fkhz.group(1)} kHz]"
        if fkhz.group(1) == "145500":
            print("  VOID: keyed on the 145500 boot default — `rf freq` never took")
            return
    print(f"  fired `{cmd}` -> {how}")
    if keyed and int(keyed.group(1)) < 20:
        print("  VOID: transmitter reported a short/aborted key-down")
        return

    # PROVE THE MEASURED PATH IS THE PATH UNDER TEST.
    # A `--mode relay` cell exists to measure the firmware's own crypted+FEC'd payload on the air. If the relay
    # did not actually run, the capture is of the SCT's own vocoder output and every conclusion drawn
    # from it is about a code path nobody executed.
    # `relayed:` is the engine's own count of records written to CHAN_D (engine.inc.c, latched into
    # g_txlast_relayed), so it is a witness, not an inference.
    if mode == "relay":
        _rel = re.search(r"relayed:?\s*(\d+)", rep)
        if not _rel:
            print("  VOID: no `relayed` count in the key-down summary — cannot confirm the CHAN_D")
            print("        relay ran, so the capture may be the SCT's own vocoder output.")
            print("        `relayed:` comes from the ENGINE path (engine.inc.c:3596); the legacy")
            print("        path prints `slots= ms=` and has no relay at all. Check `hw txpath` is 1")
            print("        (auto: enc=relay PM=0x02) — 0 is the legacy bypass.")
            return
        if int(_rel.group(1)) == 0:
            print("  VOID: relayed=0 — the relay did NOT run; `voice enc on` did not reach the")
            print("        relay path (check `voice dmr aesv`, and that enc really latched)")
            return
        print(f"  RELAY PATH CONFIRMED: relayed={_rel.group(1)}   "
              f"txfec[{relay_knobs.get('txfec','?')[:44]}]  "
              f"txpat[{relay_knobs.get('txpat','?')[:44]}]")
    elif mode == "tx":
        print("  ⚠ mode `tx` is the STOCKGRAM path — `hw txpat`/`hw txfec` are INERT here.")
        print("    Use --mode relay to measure our own relayed payload on the air.")
    if not os.path.exists(iq) or os.path.getsize(iq) < 10_000_000:
        print(f"  VOID: capture missing/short (rc={res.get('rc')})")
        return

    # the scan lives in benchlib beside amp_verdict, the rule that judges it. ONE copy.
    amax, clip_pct = benchlib.amp_scan(iq)
    print(f"  capture ampmax={amax} clip={clip_pct:.3f}%")
    if clip_pct:
        print("  VOID: capture CLIPPED — every deviation number would be garbage")
        print(f"        the LNA is the clipping stage: retry with --lna below {LNA} "
              f"(cutting --vga alone will NOT fix it)")
        os.remove(iq)
        return
    if amax < 25:
        print("  VOID: ampmax at the noise floor — nothing was radiated, or gain too low")
        print(f"        if it definitely keyed, retry with --lna above {LNA}")
        os.remove(iq)
        return
    # Not a VOID: the numbers are still sound (an FM discriminator is amplitude-independent between
    # the noise floor and the rails). But low SNR inflates an RMS inst-freq estimate — measured:
    # ampmax 41 read dev 1419 where ampmax 91 read 1342 on the same radio and build.
    if amax < 60:
        print(f"  ⚠ ampmax {amax} is below the 60-120 target band — usable, but SNR-degraded, and low")
        print("    SNR biases RMS deviation UPWARD. Prefer more --lna for absolute deviation work.")

    st, info = decode(iq, 4e6, 7000, 4800, "-fs", "tx", ifo)

    # ENFORCE THE DC-LOCK GUARD ON EVERY KEYED MEASUREMENT.
    # A deviation figure is only meaningful if the demodulator locked onto the TRANSMISSION rather
    # than the receiver's own DC/LO artefact. This costs one FFT and it is not optional: the failure
    # it catches is completely silent otherwise.
    carr = None
    m_off = re.search(r"carrier offset\s+([-+]?\d+)", info or "")
    if m_off:
        carr = float(m_off.group(1))
    # ONE gate, in benchlib. bench.py must not carry its own copy of the rule.
    if carr is not None and not benchlib.dc_guard_ok(iq, 4e6, carr):
        if "--keep" not in sys.argv and os.path.exists(iq):
            os.remove(iq)
        return
    if "--keep" in sys.argv:
        print(f"  capture kept: {iq}")
    else:
        os.remove(iq)
    if st is None:
        print(f"  VOID: tooling error — {info}")
        return
    print(f"  {info}")
    print(f"  {fmt(st)}")
    print(f"  => {'DECODES — transmitter emits DMR' if st['calls'] else 'FAIL — no decodable DMR call'}")
    # THE 1702 Hz "REFERENCE" IS NOT A DEVIATION TARGET.
    # REF_d878_dmr.iq is a fine DECODE fixture (28 syncs / 26 calls / SRC recovered) and stays one.
    # Its DEVIATION number is not admissible:
    #   * measured on the file itself: ampmax 128, CLIPPED 0.34%. benchlib.amp_verdict() VOIDs any
    #     clipped capture outright — "every deviation number would be garbage" — so quoting it would print, as the
    #     target to aim at, a number this tool's own guard refuses to report.
    #   * its p99.5|dev| is 4810 Hz = 2.5x the +/-1944 outer symbol. Healthy captures of this
    #     transmitter read ~2900 (1.5x, consistent with filter overshoot). 4810 is the signature of a
    #     distorted or over-deviated capture, not of a well-configured one.
    #   * it also sits ~6.5 kHz low in carrier offset and runs a different duty (22% vs 17%).
    # Compare against the SPEC and against a HEALTHY capture, never against this number.
    print("  reference: DMR spec RMS 1449 Hz (equiprobable +/-1944/+/-648).")
    print("  ⚠ take absolute deviation only from a capture with ampmax in 60-120 and 0% clip —")
    print("    on this bench that is roughly --lna 24 --vga 14 (ampmax ~100). At ampmax ~52 the same")
    print("    transmitter reads ~4% HIGH (1103 vs 1057), exactly the upward low-SNR bias.")
    # THE DECODE IS THE ADMISSIBILITY GATE FOR AN ABSOLUTE DEVIATION FIGURE.
    # A deviation number is computed from the SAME WAV dsd-fme decodes. If the call does not open,
    # the frequency trace that produced the number is not the transmission — whatever else it is.
    # This is a stronger check than the amp/clip/DC guards, and it is free. Measured: off-DC captures reading
    # 1321-1429 Hz decode ZERO calls, against 1076-1086 Hz on captures that decode 26 — higher claimed deviation, worse
    # decode: a path adding spurious excursions, not one removing an artefact.
    # REPORT, do not VOID: the capture may be perfectly good for a decode-independent purpose, and
    #   VOIDing would discard the very evidence that exposes a broken measurement path.
    if not st["calls"]:
        print("  ⛔ DEVIATION NOT ADMISSIBLE: this capture decodes 0 calls. The number above describes")
        print("     whatever the demodulator locked onto, not a verified transmission. Compare only")
        print("     against figures from DECODING captures.")


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    cmd = sys.argv[1]

    def opt(n, d):
        return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d

    # REJECT UNKNOWN FLAGS. A silently-ignored flag yields a plausible, confident, wrong answer: three cells run as
    # `--dbg 0x09` / `--dbg 0x02` / default, with no --dbg in this tool, transmit the IDENTICAL pattern, agree to 0.8%,
    # and read exactly like "deviation is payload-independent". An unrecognised flag is a HARD ERROR, because every flag
    # here selects what gets transmitted or measured.
    # Keep this list and the `if "--x" in sys.argv` tests in step — a flag that is read but not listed is as broken as
    # one listed but not read.
    _KNOWN = {"--carrier", "--serial", "--mode", "--freq", "--cc", "--secs", "--pre", "--if-offset",
              "--lna", "--vga", "--cmd", "--skip-selftest", "--rate", "--bw", "--sym", "--fmode",
              "--keep", "--post-freq", "--tag"}
    _bad = [a for a in sys.argv[2:] if a.startswith("--") and a not in _KNOWN]
    if _bad:
        print(f"VOID: unknown flag(s) {' '.join(_bad)}")
        print(f"      known: {' '.join(sorted(_KNOWN))}")
        print("      Refusing to run — a silently-dropped flag produces a confident WRONG answer.")
        print("      To vary the transmitted pattern use --cmd, e.g.")
        print("        --cmd 'voice dmr ber 0x09 8'   (CT3258 Table 1-23 Debug byte, HEX)")
        return 2

    if cmd == "selftest":
        return 0 if selftest() else 1
    if cmd == "capqual":
        # IS THIS CAPTURE ALLOWED TO ACCUSE ANYONE? A decode verdict with NO capture-health check can report "nothing
        # decodable on air — a TX finding" for an over its own receiver DELIVERED 136 frames of, when the capture is the
        # HackRF's DC/LO artefact (carrier-on 100% across a 30 s window holding an 8 s burst, carrier offset +73 Hz and
        # +0 Hz, RMS deviation 115-139 against the golden fixture's 1702). The internal control settles it: the same
        # verdict on a cell that delivered 136 and one that delivered 0 — a measurement that reads identically for
        # opposite outcomes carries no information about them. `bench.py tx` runs both guards on every keyed
        # measurement; this `file` path runs them too.
        path = sys.argv[2]
        if not os.path.exists(path):
            print(f"MISSING: {path}")
            return 1
        amax, clip_pct = benchlib.amp_scan(path)
        ok, msg = benchlib.amp_verdict(amax, clip_pct)
        print(f"  ampmax={amax} clip={clip_pct:.3f}%  {msg}".rstrip())
        if not ok:
            print("  CAPQUAL: VOID — this capture cannot support a claim about EITHER radio.")
            return 1
        # The DC-lock guard needs the carrier offset the decoder reports, so ask the decoder.
        st, info = decode(path, float(opt("--rate", "4e6")), float(opt("--bw", "7000")),
                          float(opt("--sym", "4800")), opt("--fmode", "-fs"), "capqual",
                          float(opt("--if-offset", "0")))
        m_off = re.search(r"carrier offset\s+([-+]?\d+)", info or "")
        if m_off is None:
            print("  CAPQUAL: VOID — no carrier offset reported, so the DC-lock guard cannot run.")
            return 1
        print(f"  {info}")
        if not benchlib.dc_guard_ok(path, float(opt("--rate", "4e6")), float(m_off.group(1))):
            print("  CAPQUAL: VOID — locked on the DC/LO artefact, not the transmission.")
            return 1
        print("  CAPQUAL: OK — this capture may be used to judge the transmission.")
        return 0
    if cmd == "list":
        for fx in FIXTURES:
            e = "ok" if os.path.exists(fx["path"]) else "MISSING"
            print(f"  [{e}] {fx['name']}: {fx['path']}")
        return 0
    if cmd == "file":
        path = sys.argv[2]
        if not os.path.exists(path):
            print(f"MISSING: {path}")
            return 1
        # The default IF offset is 0. The decode decides: the SAME command decodes 26 calls at offset 0 and ZERO calls
        # at BOTH +250k and -250k, while reading a HIGHER deviation — and a cleaner capture cannot decode worse.
        # Whatever the live off-DC path measures on this bench, it is not a signal dsd-fme can demodulate, so its
        # deviation figure is not admissible. The offset remains correct for iqreplay (which GENERATES the signal at
        # +250 kHz); it is the LIVE capture path that is unvalidated.
        st, info = decode(path, float(opt("--rate", "4e6")), float(opt("--bw", "7000")),
                          float(opt("--sym", "4800")), opt("--fmode", "-fs"), "file",
                          float(opt("--if-offset", "0")))
        print(f"{path}  ({os.path.getsize(path)/1e6:.0f} MB)")
        if st is None:
            print(f"  TOOLFAIL: {info}")
            return 1
        print(f"  {info}")
        print(f"  {fmt(st)}")
        if not st["calls"]:
            print("  => NOT a decodable reference (Sync alone does not count)")
        return 0
    if cmd == "tx":
        # --skip-selftest is ONLY for use inside a bisect that ran the selftest once up front.
        if "--skip-selftest" not in sys.argv and not selftest(verbose=True):
            print("\nREFUSING to run a hardware test on a broken toolchain.")
            return 1
        print()
        global LNA, VGA
        # per-radio gain by SERIAL (benchlib.GAIN) unless overridden. A single global gain VOIDs one bench radio or the
        # other — they differ by ~24 dB of coupling.
        _ser = opt("--serial", benchlib.tx_id())
        _dl, _dv = benchlib.gain_for(_ser)
        LNA, VGA = opt("--lna", _dl), opt("--vga", _dv)
        # An unrecognised --mode must not fall through to the `tx` branch (a typo would run the wrong path under
        # whatever name was asked for) -- the same class of silent substitution the --KNOWN flag guard refuses.
        _mode = opt("--mode", "ber")
        if _mode not in ("ber", "tx", "relay"):
            print(f"VOID: unknown --mode {_mode!r} (known: ber, tx, relay)")
            print("      Refusing to run — an unrecognised mode silently ran the stockgram path.")
            return 2
        tx_test(_ser, _mode,
                int(opt("--freq", "439000")), opt("--cc", "1"), int(opt("--secs", "25")),
                opt("--pre", ""), float(opt("--if-offset", "0")))
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
