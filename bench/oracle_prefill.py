#!/usr/bin/env python3
"""ab_prefill.py — close the 542 ms uncovered head, and check the trust base RE-CALIBRATES when it moves.

WHAT IS BEING FIXED. Every call, healthy or not, starts with a window the transmitter
leaves empty:
    PA ramp 43.5 ms, prep (PA hot -> first write) 542.4 ms  =>  uncovered head 9 burst(s)
    prefill=0  wrote=8  wrfloor=0 ms fired=0
The firmware's own print calls each uncovered slot "one PLAINTEXT burst": a slot we do not fill is a slot
the SCT fills with its own frame. `dmr_prime_tick` exists to fill exactly this window with
REAL encrypted primers, and the architecture port orphaned it: it used to be reached from hw_pump_run's
tick, and the port's prologue drain is deliberately fire-and-forget and never calls the pump. So nothing
fed the buffer through the entry tail, while the prologue simultaneously grew the window from the measured
4 bursts / ~300 ms to 9 / 542 ms. The fix re-attaches it (schedhost asserts one primer per drained
burst); `hw prefill <n>` arms it, still default 0.

THE FLOOR IS NOT THIS. `hw wrfloor` re-sends a DUPLICATE and one firing was measured to void a call
outright (`MI RUN BROKEN … far-end MI acquisition is VOID`, 0/23 windows aligned, 91 % muted). A primer is
a FRESH crypted, MI-stamped record, so it covers the slot without breaking 1:1: that is the whole
difference, and `MI run intact` is scored here to prove it stays intact.

ARMS: `hw prefill 0` (the default) vs `hw prefill d8` (the knob's maximum; the head is 9).
SCORED, TX: uncovered-head bursts, `prefill=n wrote=`, `MI run intact`, relayed, LATE/EARLY.
SCORED, RX: `dec` and `rel` (first decrypt / first relay), muted, w, and OFFLINE `nib_analyze` §F: the
aligned-window count, which is measured on the received nibble stream BEFORE any receiver logic and is the
only axis so far that separates "what arrived" from "how we decoded it" (19/23 on a good call vs 0-1/23).

SECOND QUESTION, free with this run: prefill makes the transmitter start stamping ~9 records EARLIER, so
the trust anchor's base (the absolute index of the first DELIVERED sub-frame, measured at 17 with prefill
off) MUST move. That is exactly what the anchor's self-calibration is built for, so `dlt=` and `L=` are
scored per call: a non-zero `dlt` on the first prefill call and `L` settling afterwards is the mechanism
working on air. It is also the honest way to catch it if prefill silently breaks the anchor.

Classified out, not averaged: VOID (RX delivered nothing), SHORT (TX closed its own call), NOTIM
(`entry` != delta: a canon/warm key relays 8 records and is not a head sample).

Usage: ab_prefill.py [calls-per-arm=3]
"""
# oracle_prefill.py: ab_prefill.py's PROVEN call flow, with the ORACLE ring read bolted on.
#
# WHY A COPY RATHER THAN A REBUILD. A harness rebuilt from pieces of this one produces unhealthy calls
# (relayed=9 instead of 140) when it copies the ARM but not the FLOW: this file arms BOTH radios, starts
# the far end receiving (`dmr2 rx`) and waits BEFORE keying, and leaves 9 s between calls. Those are
# load-bearing. Everything above the call loop is therefore left IDENTICAL to ab_prefill.py; the only
# additions are ring reads around a measured call.
#
# The arm sets `hw txrearm 0` + `hw txdelta 0` (the reload path, the firmware default); TXDELTA=1
# overrides both for the measured call only (see below).
#
# A ring read enters PC mode, which FREEZES the SCT (measured: 120 polls / 30.2 s / +0 packets), and
# leaving it re-enumerates the CDC. So the baseline read happens BEFORE the call and the post read
# IMMEDIATELY after the TX command returns, ahead of txlast/stop, which cost ~17 s and let idle traffic
# overwrite the head of the call.
import sys, time, threading, re, os, struct, subprocess
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # deployed flat into the bench directory, beside benchlib
import benchlib as B
from mon_client import Mon

# THESE MUST STAY UP HERE, ABOVE THE MAIN FLOW: the module-level `one("warm", ...)` call uses them, so
# defined below it every run dies with `NameError: RXWIN` before keying, and the crashed run still
# produces a scoreable-looking line (relayed=8 sub=None) that reads as SHORT, i.e. as a build that
# cannot transmit. Definitions before use; see the crash guard in _common.py.
# FAST trims the listener to just past the key and the settles to 3 s. It does NOT touch the number of
# keys (the warm/settle pair keeps every measured call at the same call POSITION, which is load-bearing:
# our RX degrades with position within a session) and it does not touch the key length.
# Note: measured, trimming the SETTLE breaks the measurement. With SETTLE_S=3 three consecutive
# calls came back relayed=8 / sub=None, every one SHORT with no RX answer, where the same recipe
# produced mixed healthy/VOID. Those 9 s sleeps are NOT padding: they let the SCT settle between
# keys, and without them the measured key takes the cold-canon path, which IS the relayed=8 stall.
# The waiting is part of the state machine. Only the RX LISTENER window is trimmed, and even that is
# unproven until a full call scores normally under it.
FAST = os.environ.get("FAST", "0") == "1"
# RX listen window must cover the whole VOICE burst, which starts ~7 s after the key (SCT arm) and
# runs SECS seconds. RXWIN=25 was tuned for an 8 s call; a 20 s call needs ~37 s or its tail is
# truncated (the RX window closes mid-voice and sub-frames read low). Scale it: SECS + 17 (7 s arm +
# 10 s margin), floored at the old 25 so short calls are unchanged.
RXWIN = 16 if FAST else max(25, int(os.environ.get("SECS", "8")) + 17)
SETTLE_S = 9

# ── SELF-PROFILING ────────────────────────────────────────────────────────────
# A single scored call takes ~5.4 min wall-clock, but its three 8 s keys, three RX windows and two
# settles only account for ~117 s of that. The rest is PREP, and nobody has ever measured which part.
# Rather than guess again, every setcmd() is timed and an atexit summary prints the worst offenders,
# so the profile falls out of whatever run happens next at zero extra bench time.
_TIMING = {}


def _prof(name, dt):
    a = _TIMING.setdefault(name, [0, 0.0])
    a[0] += 1; a[1] += dt


def _prof_report():
    if not _TIMING:
        return
    rows = sorted(_TIMING.items(), key=lambda kv: -kv[1][1])
    tot = sum(v[1] for _, v in rows)
    print("\n-- prep profile: %.1f s total in setcmd across %d calls --"
          % (tot, sum(v[0] for _, v in rows)), flush=True)
    for name, (n, dt) in rows[:12]:
        print("   %6.1f s  %3dx  %5.2f s each  %s" % (dt, n, dt / n, name), flush=True)


import atexit as _atexit
_atexit.register(_prof_report)

ORACLE   = "/dev/serial/by-path/pci-0000:00:14.0-usb-0:9.1:1.0"
RING_LEN = 0x2710
MAGICS   = (0xa11846aa, 0xa11846ab, 0xa11846ac)
CAPDIR   = os.path.join(os.path.dirname(os.path.abspath(__file__)), "captures")


def _wait_oracle(timeout=45):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if os.path.exists(ORACLE):
            time.sleep(1.5)
            return True
        time.sleep(1)
    return False


def ring_read(out, label, prev_total=None, tries=5):
    """Read the oracle ring.

    Removes the output file FIRST so a failed read cannot return a stale dump — that exact bug once
    reported a negative packet delta as if it were a measurement. Also refuses a total that has gone
    backwards, and retries: the radio declines a CPS session for several seconds after a key-down.
    """
    if os.path.exists(out):
        os.remove(out)
    for k in range(tries):
        _wait_oracle()
        subprocess.run(["python3", "read_codeplug.py", out, ORACLE,
                        "--start", "0x07000000", "--len", hex(RING_LEN)],
                       capture_output=True, text=True, timeout=180)
        if os.path.exists(out):
            break
        time.sleep(2 + 2 * k)
    if not os.path.exists(out):
        print("      [oracle] read FAILED for %s" % label, flush=True)
        return None
    d = open(out, "rb").read()
    f = struct.unpack_from("<16I", d, 32)
    if f[0] not in MAGICS:
        print("      [oracle] bad magic 0x%08x for %s" % (f[0], label), flush=True)
        return None
    h = dict(magic=f[0], total=f[1], widx=f[2], nrec=f[4], recsz=f[5], file=out)
    if prev_total is not None and h["total"] < prev_total:
        print("      [oracle] total went BACKWARDS %d -> %d (stale dump) for %s"
              % (prev_total, h["total"], label), flush=True)
        return None
    print("      [oracle] %-10s total=%-6d widx=%-4d" % (label, h["total"], h["widx"]), flush=True)
    return h


def voice_in_window(dump, t_key_ms, t_unkey_ms, hz=120e6):
    """How many REAL AMBE records fall inside key-down..key-up, on the ring's own tick clock.

    t_key_ms / t_unkey_ms are relative to the newest ring record (t=0 = the SCT freeze at readback),
    which is the only instant whose wall time we know. Returns (inside, total_voice, span_ms).
    """
    SYNC = bytes.fromhex("84a961")
    FILLER = bytes.fromhex("1bfa7a5a2f8ad8a7000fb4680896d0073400013bd0f82ad3db5c00")
    d = open(dump, "rb").read()
    f = struct.unpack_from("<16I", d, 32)
    magic, total, widx, nrec, recsz = f[0], f[1], f[2], f[4], f[5]
    if magic not in (0xa11846ab, 0xa11846ac):
        return None
    RING = 32 + (96 if magic == 0xa11846ac else 64)
    n = min(total, nrec)
    order = [(widx + i) % nrec for i in range(n)] if total >= nrec else list(range(n))
    tk, kind = [], []
    for i in order:
        r = d[RING + i * recsz: RING + (i + 1) * recsz]
        if len(r) < 40 or r[1:4] != SYNC:
            continue
        ln, fid = r[0], r[7]
        pay = bytes(r[8:min(ln, 35) + 1])
        k = "."
        if fid == 0x01 and ln == 34:
            k = "F" if pay == FILLER else ("z" if pay.count(0) > 14 else "V")
        tk.append(struct.unpack_from("<I", r, 36)[0])
        kind.append(k)
    if len(tk) < 2:
        return None
    mono, acc = [tk[0]], 0
    for j in range(1, len(tk)):
        if tk[j] < tk[j - 1] - 0x40000000:
            acc += 1 << 32
        mono.append(tk[j] + acc)
    end = mono[-1]
    ms = [(m - end) / hz * 1000.0 for m in mono]
    vt = [t for t, k in zip(ms, kind) if k == "V"]
    inside = sum(1 for t in vt if t_key_ms <= t <= t_unkey_ms)
    return inside, len(vt), (ms[-1] - ms[0])


SEED = B.SEED            # the ONE shared root seed, from benchlib (see the note there)
N = int(sys.argv[1]) if len(sys.argv) > 1 else 3
OUT = "/tmp/pf"
# Note: `hw prefill` CLAMPS to 8 (`if(v>8u) v=8u`, engine.inc.c), a bound sized for a head of 3-4
# bursts. The head is 9 bursts, so 8 primers covers 8 of 9; asking for 9 aborts the run on the
# read-back check. Test the mechanism at the maximum the knob allows, and only raise the clamp
# if 8 proves the mechanism works.
ARMS = [("pf_off", "0", 0), ("pf_8", "d8", 8)]

tx = Mon(B.radio(B.tx_id())); rx = Mon(B.radio(B.rx_id()))
B.require_sct(tx)
# ── THE RX GATE IS ONLY FATAL IF THE MEASUREMENT USES THE RX ──────────────────────────────────────
# A deviation measurement is taken off our own IQ capture of the TRANSMISSION; the receiver plays no
# part in it, and the RX SCT can go silent within a session, so a gate that aborts the whole run on it
# kills runs for a reason with no bearing on what they measure. When the recipe has declared the RX
# optional (rx_required=False -> RX_OPTIONAL), report the RX's state and carry on rather than throwing
# away the run.
if os.environ.get("RX_OPTIONAL") == "1":
    if not B.require_sct(rx, fatal=False):
        print("  (RX SCT is unwell — continuing anyway: this measurement is TX-side only, and any"
              " sub-frames figure from this run must NOT be read as a receiver result)", flush=True)
else:
    B.require_sct(rx)
for m, who in ((tx, "TX"), (rx, "RX")):
    print("%s: %s" % (who, " ".join(m.cmd("id", read_secs=10).split())[:46]), flush=True)


def setcmd(mon, c, rs=8, ig=None):
    _t = time.time()
    r = mon.cmd(c, read_secs=rs, **({"idle_gap": ig} if ig else {}))
    _prof(c.split()[0] + " " + (c.split()[1] if len(c.split()) > 1 else ""), time.time() - _t)
    B.check_known(c, r)
    if "RETIRED" in r:
        raise SystemExit("RETIRED knob in the arm: %s -> %r" % (c, " ".join(r.split())[:60]))
    return r


def setnum(mon, c, want):
    """numeric knobs only — a boolean knob echoes '= ON' and would fail this check (see reqsil below)."""
    r = setcmd(mon, c, 6)
    m = re.search(r"=\s*(\d+)", " ".join(r.split()))
    if not m or int(m.group(1)) != want:
        raise SystemExit("knob did not take: `%s` -> %r (wanted %d)" % (c, " ".join(r.split())[:70], want))
    return r


for c, rs, ig in [("rf full", 25, 6), ("rf freq 440000", 12, 5), ("rf pwr low", 8, 5),
                  ("hw txpat 0", 8, 5), ("sct ensure 0", 30, 8),   # load-once: light re-init if already loaded+healthy, boots only when needed (`sct boot 0` FORCES a full PD6-reset+re-stream every call, which HANGS the SCT)
                  ("hop seed " + SEED, 10, 5), ("hop slot 0", 8, 5)]:
    setcmd(tx, c, rs, ig)
e = tx.cmd("voice enc on", read_secs=12)
if "ARMED" not in e:
    time.sleep(1); tx.cmd("voice enc on", read_secs=12)
setcmd(tx, "hw pi 0", 6); setcmd(tx, "hw txrearm 0", 6); setcmd(tx, "hw txdelta 0", 6)   # the RELOAD path, the FIRMWARE-DEFAULT known-good (reload 7/7); the delta keydown (`txrearm 1; txdelta 1`, engine.inc.c: "delta CRASHES lock reliability, 2/7 vs 7/7") fails as VOID
setcmd(tx, "hw txvsel 0c", 6); setnum(tx, "hw wrfloor 0", 0)     # the duplicate floor stays OFF
_r = setcmd(tx, "hw reqsil 1", 6)                                 # boolean: echoes "= ON"
if "ON" not in _r:
    raise SystemExit("reqsil did not take: %r" % " ".join(_r.split())[:70])
# TXWM: A/B the DMR TX WORK_MODE (g_dmr_tx_wm) at runtime. Default (unset) leaves the firmware
# value (0x00). `hw txwm <hex>` persists to key-down (engine reads g_dmr_tx_wm there). Used to isolate
# whether WORK_MODE=0x00 collapses OUR modulator deviation vs the milestone's 0x02.
if os.environ.get("TXWM"):
    _w = setcmd(tx, "hw txwm %s" % os.environ["TXWM"], 6)
    print("      [txwm] TX WORK_MODE override -> %s" % " ".join((_w or "").split())[:70], flush=True)
# REARMUP (stock's KEY-UP front-end re-arm: 0x3d/0x3c/0x6b re-armed for RX at every key-up, the documented
# fix for the modulator-deviation LATCH, voice_paths.inc.c) is not set here: it toggled g_dmr_rearmup,
# which the clean driver never reads.
# TXSLOT: A/B the DMR_CALL_SLOT (0x6f, g_dmr_tx_slot) at the PM=0x02 relay entry. Default firmware
# value is 0x80, which the code says gives ACT=0 (SCT never CALL-ACTIVE -> ~2s "voice stream ended"
# collapse). Stock's active call-start writes 0xc1 (a stock encrypted capture). `hw txslot <hex>`.
if os.environ.get("TXSLOT"):
    _ts = setcmd(tx, "hw txslot %s" % os.environ["TXSLOT"], 6)
    print("      [txslot] DMR_CALL_SLOT -> %s" % " ".join((_ts or "").split())[:70], flush=True)
# TXVOCLOAD: fresh VOCODER_SEL load (0x10=04 + <ms> settle + 0x10=10) on the WARM path: the ACT=0
# fix under test. The warm TX-entry has no 0x10, so the SCT never gets a fresh 0x10->0x0c transition
# and stays ACT=0 (relay collapses ~2s). Non-zero ms enables it. `hw txvocload <ms>` (decimal via d).
if os.environ.get("TXVOCLOAD"):
    _tv = setcmd(tx, "hw txvocload d%s" % os.environ["TXVOCLOAD"], 6)
    print("      [txvocload] fresh vocoder load -> %s" % " ".join((_tv or "").split())[:70], flush=True)
# TXKNOBS: general passthrough: a ';'-separated list of monitor commands sent to the TX radio
# during arm (e.g. "hw hdrn 2;hw pireps 1"). For A/B'ing arbitrary TX knobs without a per-knob env.
if os.environ.get("TXKNOBS"):
    for _cmd in os.environ["TXKNOBS"].split(";"):
        _cmd = _cmd.strip()
        if _cmd:
            _r = setcmd(tx, _cmd, 6)
            print("      [txknobs] %s -> %s" % (_cmd, " ".join((_r or "").split())[:60]), flush=True)

# ---- ENCRYPTION ARM (set once, before the warm-up, so the whole session is one mode) ----
ENC = int(os.environ.get("ENC", "1"))
if ENC:
    _e = tx.cmd("voice enc on", read_secs=12)
    print("ENC arm: ENCRYPTED  (%s)" % " ".join(_e.split())[:60], flush=True)
else:
    _e = tx.cmd("voice enc off", read_secs=12)
    print("ENC arm: PLAIN      (%s)" % " ".join(_e.split())[:60], flush=True)

# ---- PRIVACY-FLAG-ONLY ARM (the discriminating test) ----
EP = os.environ.get("ENCPARTS", "")
if EP:
    # `voice enc on` already ran above (ENC=1 is required for these arms) so the session is armed;
    # now set the three fused flags independently. pi is left at 1 so it is never the variable.
    _r2 = tx.cmd("hw encparts %s" % EP, read_secs=8)
    print("ENCPARTS arm: %s  ->  %s" % (EP, " ".join(_r2.split())[:70]), flush=True)

PI = int(os.environ.get("PI", "-1"))
if PI >= 0:
    _p = tx.cmd("hw pi d%d" % PI, read_secs=8)
    print("PI arm: privacy advert %s  (%s)"
          % ("ON (PI bursts 0x24/0x25)" if PI else "OFF", " ".join(_p.split())[:60]), flush=True)

# `audio rx` is NOT in this prep: it silently undoes the DMR arm. It is the LEGACY ANALOG receive path:
# it boots the SCT into the ANALOG personality, replays the 139-packet analog init, and arms g_audreact,
# a reactive loop that writes WORK_MODE=01/00 on RSSI carrier edges. Nothing after it re-arms the SCT
# into DMR (`voice dmr rxc 1` is retired), so the SCT stays ANALOG and the receiver reports
# slot-found=0, rx-events=0, carrier=0: it never sees the transmission at all. Measured: qualify via
# this prep with it = relayed=143 / sub=0 VOID, while dmr2rx on the SAME two radios, same build, minutes
# apart = relayed=176 / rx-delivered=313. `dmr2 rx` owns its own audio route (digital_rx_output_stage),
# so nothing is lost.
for c, rs, ig in [("sct ensure 0", 30, 8), ("rf full", 25, 6), ("rf freq 440000", 12, 5),   # `sct ensure` = load-once, not `sct boot 0`: no per-call force-reboot, which hangs the RX SCT
                  ("hop seed " + SEED, 10, 5), ("hop slot 0", 8, 5)]:
    setcmd(rx, c, rs, ig)
# There is no RX knob block: the knobs of the LEGACY aes_rx_run have zero references to their globals in
# mode_dmr.inc.c and dmr_tx.inc.c. The clean `dmr2 rx` driver is self-contained (enter (guarded HUNT
# arm) + symmetric decrypt + leave) and shares the fixed loopback session with `dmr2 tx` by
# construction, so none of them apply to it. What is KEPT is the prep a skipped-prep run proved
# essential (sct ensure / rf full / rf freq / hop seed+slot), which is the part that earns this file
# its place as the call primitive.
setcmd(rx, "hw pi 0")
# rxpianchor / rxgapskip are not set here (default 0 = UNCHANGED behaviour). rxpianchor=1 = stock's PI
# phase-anchor (aesfh_voice_rx_pi_anchor: zero the phase at the PI and DECODE IMMEDIATELY; stock does NOT
# mute-until-confirmed), which needs the TX PI on (PI=1). rxgapskip=1 = the faster head acquisition
# (host: locks@27 vs plain@76). Both attack the front-loaded muting (~76-frame blind phase search).

# Relay entry on the LC burst, as stock does (dmr_lc_burst_decode_77 sets PROCESS_MODE=0x02 from the
# decoder, NOT on voice-arrived), is not set here either (default 0 = the control).
# `voice dmr rxc 1` (the LEGACY RX arm) is not sent: `dmr2 rx` performs its own guarded HUNT arm on
# every call, so a separate pre-arm step is not just unnecessary, it would arm a driver that is not run.
setcmd(rx, "rf freq 440000", 8)

HEAD  = re.compile(r"uncovered head (\d+) us = (\d+) burst")
PFW   = re.compile(r"prefill=(\d+) wrote=(\d+)")
INTACT= re.compile(r"MI run intact")
BROKEN= re.compile(r"MI RUN BROKEN")
NIBS  = re.compile(r"in-band MI=ON nibbles=(\d+)")
REL   = re.compile(r"relayed[:=] ?(\d+)")
ENTRY = re.compile(r"entry=(\w+)")
LATE  = re.compile(r"LATE=(\d+)")
KEYED = re.compile(r"keyed=(\d+)")
MUT   = re.compile(r"sub-frames=(\d+) muted=(\d+)")
WIN   = re.compile(r" w=(\d+)")
DES   = re.compile(r"desyncs=(\d+)")
DEC   = re.compile(r"HEADts .* rel=(\d+) dec=(\d+)")
DLT   = re.compile(r"dlt=(--|-?\d+)")
LRN   = re.compile(r"L=(--|\d+)")
NIB   = re.compile(r"NIBDUMP (\d+): ([0-9a-f]+)")
PIMI  = re.compile(r"MI=([0-9a-f]{8})")


def one(tag, arg, want):
    setnum(tx, "hw prefill " + arg, want)
    box = {}
    def _rx(): box["rx"] = rx.cmd("dmr2 rx d%d%s" % (RXWIN, "" if ENC else " plain"),
                                  read_secs=RXWIN + 33, idle_gap=RXWIN + 17)
    cap = CAPTURE.get("on") and tag == CAPTURE.get("tag")
    h0 = None
    if cap:
        os.makedirs(CAPDIR, exist_ok=True)
        h0 = ring_read(os.path.join(CAPDIR, "%s_pre.bin" % tag), "%s pre" % tag)
        _wait_oracle()
    # RX SCT TAPE: capture the RX radio's HPI wire (both directions) for the aes_rx_run arm, so
    # our encrypted-RX command stream can be diffed byte-for-byte against stock's RX reference. Armed
    # FILL-ONCE here (rx is free until the aesrx thread below claims it) so the first 3000 bytes hold
    # the arm; dumped after th.join() when rx is free again. Only the tagged (measured) call.
    rxtape = bool(os.environ.get("RXTAPE")) and tag == os.environ.get("RXTAPETAG", "measured")
    if rxtape:
        rx.cmd("sct tape off", read_secs=6)
        rx.cmd("sct tape on", read_secs=6)          # fill-once: keep the FIRST bytes = the arm
    th = threading.Thread(target=_rx, daemon=True); th.start()
    # LEAD TIME 5.0 s. `dmr2 rx` is self-contained: it runs its own enter() (rf_tune (VCO cal + PLL lock),
    # the demod fork, the SCT arm) INSIDE the call window, so with a 2 s lead the carrier appears while
    # the receiver is still arming and the call scores sub=0 VOID (relayed=143 with sub=0: a healthy TX
    # and a receiver that was not listening yet).
    # 5.0 s is dmr2rx.py's proven value for exactly this wait, not a number tuned here.
    time.sleep(5.0)
    hrf = None
    if os.environ.get("HRF") and tag == os.environ.get("HRFTAG", "measured"):
        # start recording BEFORE the key so the carrier edge and the call head are both in the file
        secs = int(os.environ.get("HRFSECS", "20"))
        hrf_file = os.path.join(CAPDIR, "%s_%s.iq" % (tag, os.environ.get("ARMNAME", "arm")))
        hrf = subprocess.Popen(["toolbox", "run", "hackrf_transfer", "-r", hrf_file,
                                "-f", os.environ.get("HRFHZ", "440000000"),
                                "-l", "40", "-g", "50", "-s", "2000000",
                                "-n", str(2000000 * secs)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        print("      [hackrf] recording %ss -> %s" % (secs, hrf_file), flush=True)
        time.sleep(1.5)
    tape = os.environ.get("TAPE") and tag == os.environ.get("TAPETAG", "measured")
    if tape:
        # non-wrap: keep the FIRST bytes, i.e. the key-down setup, not the voice tail
        tx.cmd("sct tape off", read_secs=6)
        tx.cmd("sct tape on", read_secs=6)
    print("      >>> KEYING NOW (%s) — watch the oracle screen <<<" % tag, flush=True)
    t_key = time.monotonic()
    # RF TAPE, armed against the SCORED call. `rf tape` freezes on the FIRST tx_on after arming,
    # so arming outside this function would capture the WARM key while the score came from the
    # MEASURED one: tape and outcome silently mismatched. Arm it here instead, per tag.
    if os.environ.get("RFTAPE") and tag == os.environ.get("RFTAPETAG", "measured"):
        tx.cmd("rf tape mode %s" % os.environ.get("RFTAPEMODE", "key"), read_secs=8)
        # RFRD_SKIP defaults to 0x1c/0x21/0x0d, copied from stock's status-poll filter — but 0x0d is
        # the PLL-lock register, so our own in-call PLL polls were being discarded by our own filter.
        # RDFILT=0 keeps every read, which is what the PLL question needs.
        tx.cmd("rf tape rdfilt %s" % os.environ.get("RDFILT", "1"), read_secs=8)
    # IQ CAPTURE around the SCORED call, so the air can be compared healthy-vs-VOID with the
    # validated chain (bench.py file -> gr_demod + dsd-fme). Dead-on-tune deliberately: bench.py
    # records that the LIVE off-DC path is UNVALIDATED: the same command decodes 26 calls at offset
    # 0 and ZERO at both +/-250 kHz while reading a HIGHER deviation, so an offset capture here would
    # buy a prettier number and no decode.
    if os.environ.get("IQCAP") and tag == os.environ.get("RFTAPETAG", "measured"):
        import subprocess as _sp
        _iq = os.path.join(CAPDIR, "air_%s.iq" % tag)
        try: os.makedirs(CAPDIR, exist_ok=True)
        except Exception: pass
        _secs = int(os.environ.get("IQSECS", "16"))
        _th = threading.Thread(target=lambda: _sp.run(
            ["toolbox", "run", "hackrf_transfer", "-r", _iq, "-f", "440000000",
             "-s", "4000000", "-n", str(4000000 * _secs),
             "-l", os.environ.get("LNA", "24"), "-g", os.environ.get("VGA", "8"), "-a", "0"],
            capture_output=True, text=True), daemon=True)
        _th.start()
        time.sleep(0.6)

        tx.cmd("rf tape clear", read_secs=8)
        tx.cmd("rf tape on", read_secs=8)
    # DIAGNOSTIC ONLY: re-boot the SCT immediately before THIS key.
    # NOT A FIX. A capture shows stock does NOT reload the SCT per key (it drives the same silicon
    # reliably without this), so a per-key reload is a workaround, not the answer. This exists
    # solely to TEST whether the modulator has latched into a non-modulating state (SOP: "~180-210 Hz
    # instead of ~1300 Hz"), which a VOID call measured at 214 Hz.
    if os.environ.get("SCTBOOTPERKEY") and tag == os.environ.get("RFTAPETAG", "measured"):
        _b = tx.cmd("sct boot 0", read_secs=30, idle_gap=8)
        print("      [sctboot] per-key reload: %s" % " ".join(_b.split())[:50], flush=True)
    # `tone` was a NO-OP on the legacy engine path (digital_tx_run: the tone word is not plumbed
    # through, the vocoder source is the microphone either way), so this is a like-for-like swap.
    txout = tx.cmd("dmr2 tx d%s%s" % (SECS_CUR, "" if ENC else " plain"), read_secs=60, idle_gap=14)
    t_unkey = time.monotonic()
    h1 = None
    if cap:
        # read BEFORE txlast/stop: every second here is ~9 idle packets overwriting the call
        h1 = ring_read(os.path.join(CAPDIR, "%s_post.bin" % tag), "%s post" % tag,
                       prev_total=(h0 or {}).get("total"))
        CAPTURE["result"] = dict(h0=h0, h1=h1, t_key=t_key, t_unkey=t_unkey,
                                 t_read=time.monotonic())
    if hrf is not None:
        try:
            hrf.wait(timeout=40)
        except Exception:
            hrf.terminate()
        print("      [hackrf] capture complete", flush=True)
    th.join(timeout=RXWIN + 23)
    # Note: if this thread has not finished, box["rx"] is UNSET and every RX metric reads 0, which is
    # indistinguishable from "the receiver heard nothing": a VOID call may simply be an uncollected
    # result. Record which it is.
    _alive = th.is_alive()
    try:
        os.makedirs(CAPDIR, exist_ok=True)
        open(os.path.join(CAPDIR, "rx_%s.txt" % tag), "w").write(box.get("rx", "") or "")
        # SAVE THE TX SIDE TOO. hw_dmr_tx_relay prints its CYCLE CLOCK block at the end of every
        # call (WR write->write min/avg/max and the LATE/EARLY counts, in microseconds against the
        # 60000 us target). That is the relay's own timing record; parsing txout for one summary line
        # and discarding the rest would lose every call's cadence. Mirrors the rx_<tag>.txt the
        # receiver already gets.
        open(os.path.join(CAPDIR, "tx_%s.txt" % tag), "w").write(txout or "")
    except Exception:
        pass
    _rxtxt = box.get("rx", None)
    print("      [rxcap] thread_alive=%s rx_captured=%s len=%d"
          % (_alive, _rxtxt is not None, len(_rxtxt or "")), flush=True)
    if rxtape and not _alive:
        # rx is free (thread joined). Dump the RX HPI wire captured during the aes_rx_run arm + call.
        rst = rx.cmd("sct tape stat", read_secs=12)
        rdmp = rx.cmd("sct tape dump 0 d3000", read_secs=180, idle_gap=40)
        rx.cmd("sct tape off", read_secs=6)
        try:
            os.makedirs(CAPDIR, exist_ok=True)
            open(os.path.join(CAPDIR, "rxtape_%s.txt" % tag), "w").write(rdmp or "")
            print("      [rxtape] %s -> %d chars" % (" ".join(rst.split())[:60], len(rdmp or "")), flush=True)
        except Exception as _e:
            print("      [rxtape] save failed: %s" % _e, flush=True)
    elif rxtape and _alive:
        print("      [rxtape] SKIPPED dump — aesrx thread still alive, rx port busy", flush=True)
    if tape:
        st = tx.cmd("sct tape stat", read_secs=12)
        dmp = tx.cmd("sct tape dump 0 d3000", read_secs=180, idle_gap=40)
        tx.cmd("sct tape off", read_secs=6)
        try:
            os.makedirs(CAPDIR, exist_ok=True)
            open(os.path.join(CAPDIR, "tape_%s.txt" % tag), "w").write(dmp or "")
            print("      [tape] %s  -> %d chars" % (" ".join(st.split())[:60], len(dmp or "")), flush=True)
        except Exception as _e:
            print("      [tape] save failed: %s" % _e, flush=True)
    if os.environ.get("RFSNAP") and tag == os.environ.get("RFSNAPTAG", "measured"):
        # read BEFORE `dmr2 stop`: teardown reconfigures the RF chain and would erase the state
        regs = {}
        for r in [int(x, 0) for x in os.environ.get("RFREGS", "").split()] or list(range(0x00, 0x80)):
            try:
                rr = tx.cmd("rf r %02x" % r, read_secs=5)
                m = re.search(r"reg\s*([0-9a-fA-F]{2})\s*=\s*([0-9a-fA-F]{4})", rr or "")
                if m:
                    regs[int(m.group(1), 16)] = int(m.group(2), 16)
            except Exception:
                pass
        try:
            os.makedirs(CAPDIR, exist_ok=True)
            with open(os.path.join(CAPDIR, "rfsnap_%s.txt" % tag), "w") as fh:
                for k in sorted(regs):
                    fh.write("%02x %04x\n" % (k, regs[k]))
            print("      [rfsnap] %d AT1846S registers captured" % len(regs), flush=True)
        except Exception as _e:
            print("      [rfsnap] save failed: %s" % _e, flush=True)

    txl = tx.cmd("hw txlast", read_secs=12)
    globals()["txl_last"] = txl
    tx.cmd("dmr2 stop", read_secs=6); rx.cmd("dmr2 stop", read_secs=6)
    r = box.get("rx", "")
    globals()["box_last"] = box
    open("%s_%s.txt" % (OUT, tag), "w").write("=== TXCMD ===\n%s\n=== TXLAST ===\n%s\n=== RX ===\n%s\n"
                                              % (txout, txl, r))

    def g(rgx, s, i=1, d=-1):
        m = rgx.search(s); return int(m.group(i)) if m else d
    hm = HEAD.search(txout); pm = PFW.search(txout); dm = DEC.search(r)
    nm = NIB.search(r); dl = DLT.search(r); lm = LRN.search(r); em = ENTRY.search(txout)
    o = dict(tag=tag, pf=want, entry=(em.group(1) if em else "?"),
             head_us=(int(hm.group(1)) if hm else -1), head_b=(int(hm.group(2)) if hm else -1),
             wrote=(int(pm.group(2)) if pm else -1),
             intact=bool(INTACT.search(txout)), broken=bool(BROKEN.search(txout)),
             nibs=g(NIBS, txout), rel=g(REL, txout), late=g(LATE, txl), keyed=g(KEYED, txl),
             sub=g(MUT, r, 1, 0), mut=g(MUT, r, 2), win=g(WIN, r), des=g(DES, r),
             frel=(int(dm.group(1)) if dm else -1), fdec=(int(dm.group(2)) if dm else -1),
             dlt=(dl.group(1) if dl else "?"), lrn=(lm.group(1) if lm else "?"),
             nib=(nm.group(2) if nm else ""), pimi=(PIMI.search(r).group(1) if PIMI.search(r) else ""))
    _gm = re.search(r"gate relay tried=(\d+) fired=(\d+) off=(\d+) already=(\d+) ambe=(\d+) priv=(\d+) bal=(\w+)", r)
    o["gate"] = ("tried=%s fired=%s already=%s ambe=%s bal=%s"
                 % (_gm.group(1), _gm.group(2), _gm.group(4), _gm.group(5), _gm.group(7))) if _gm else "--"
    o["cls"] = ("VOID" if o["sub"] == 0 else "SHORT" if o["keyed"] < 6000 else
                "NOTIM" if o["entry"] != "delta" else "OK")
    o["mutf"] = (o["mut"] / o["sub"]) if o["sub"] > 0 else -1
    o["head_ms"] = (o["fdec"] - o["frel"]) if (o["fdec"] > 0 and o["frel"] > 0) else -1
    print("  %-11s pf=%d %-5s head=%dburst(%dus) wrote=%2d MI=%s nibs=%3d relayed=%3d LATE=%3d | "
          "RX rel=%4d dec=%4d (head %4dms) muted=%3d/%3d (%3.0f%%) w=%2d des=%d dlt=%-3s L=%-3s"
          % (tag, o["pf"], o["cls"], o["head_b"], o["head_us"], o["wrote"],
             "BROKEN" if o["broken"] else ("intact" if o["intact"] else "?"),
             o["nibs"], o["rel"], o["late"], o["frel"], o["fdec"], o["head_ms"],
             o["mut"], o["sub"], 100 * o["mutf"], o["win"], o["des"], o["dlt"], o["lrn"]), flush=True)
    # the nonce ROTATES PER PTT now, so record it per call: the offline §E/§F analysis needs this call's
    # nonce, and two consecutive keys showing the SAME value would mean the rotation did not take.
    print("               GATE %s" % o["gate"], flush=True)
    return o


CAPTURE = {"on": False, "tag": None, "result": None}
CAPTAG = os.environ.get("CAPTAG", "measured")
SECS_CUR = os.environ.get("SECS", "8")
box_last = {}
txl_last = ""

print("\nwarm-up call (discarded — a cold key is not a head sample)", flush=True)
CAPTURE.update(on=(CAPTAG=="warm"), tag="warm")
owarm = one("warm", "0", 0); time.sleep(SETTLE_S)

# The proven flow's own settle call: the FIRST key after arming is always short (relayed~9), only
# the second is healthy (~140). Keep it, and only capture the call AFTER it.
print("\n-- settle call (discarded) --", flush=True)
one("settle", "0", 0); time.sleep(SETTLE_S)

# FAST=1: shrink the windows that dominate a call, not the call itself.
# A scored call costs ~5-6 min, and the TX key is only 8 s of that. The rest is waiting: the RX
# listener runs `aesrx d25` (25 s for an 8 s key), and the warm and settle calls are each followed by
# a 9 s sleep — three times over, because oracle_prefill keys warm+settle+measured every time.
TXD = int(os.environ.get("TXDELTA", "0"))   # DEFAULT 0 = RELOAD (firmware-default known-good).
if TXD != 0:
    # TXDELTA=1 is the DELTA keydown, which SKIPS the SCT reload: engine.inc.c defaults txdelta to 0
    # because "the delta CRASHES lock reliability (2/7 vs reload 7/7)", and its documented failure mode
    # ("worked once per boot") IS the VOID. Set TXDELTA=1 only for a deliberate delta A/B. This
    # overrides after the settle call.
    print("\n-- overriding to txrearm/txdelta=%d for the measured call --" % TXD, flush=True)
    setcmd(tx, "hw txrearm %d" % TXD, 6)
    setcmd(tx, "hw txdelta %d" % TXD, 6)
    # Note: this moves TWO knobs (txrearm and txdelta), so an A/B on TXDELTA cannot attribute an
    # effect to either.

# ── GENERIC ARM HOOK ──────────────────────────────────────────────────────────────────────────────
# PRECMD="cmd1;cmd2" runs monitor commands on the TX radio HERE — after the warm and settle calls, just
# before the measured one — and PRINTS EACH REPLY so the arm is provable from the call log rather than
# assumed. This exists because the prep block above RESETS knobs on every run (e.g. line ~192 sets
# `hw txvsel 0c`), so a recipe that sets one before calling this script has it silently overwritten.
# Special-casing another env var per experiment is how TXDELTA ended up moving two knobs with a comment
# claiming one; a generic hook keeps experiment logic in the versioned recipe where it belongs.
PRECMD = os.environ.get("PRECMD", "")
if PRECMD:
    print("\n-- PRECMD arm for the measured call --", flush=True)
    for _c in [c.strip() for c in PRECMD.split(";") if c.strip()]:
        # SHORT read window ON PURPOSE. This runs BETWEEN the settle key and the measured key, and
        # engine.inc.c checks sct_warm_valid() at key-down: if the warm state is lost the key takes the
        # cold-canon + forced-reload path, which is the documented relayed=8 stall. Every second spent
        # here widens that gap, so arm commands get a tight window, not a generous one.
        _r = tx.cmd(_c, read_secs=3)
        print("   PRECMD %s -> %s" % (_c, " ".join((_r or "").split())[:90]), flush=True)

print("\n-- MEASURED call, with the oracle ring captured around it --", flush=True)
# ab_prefill clears the receiver's LEARNED TRUST BASE before each block, because the base depends on
# TX head timing: a call teaches base X, the next call commits at X while its true base differs, and the
# result is ~93% muted with dlt=-- (it cannot even re-learn). Dropping this when the ARMS loop was
# replaced is why our measured calls muted 76-85% while the settle calls in the SAME run managed 8-17%.
# rxtrustsfc/rxtrustoff retired: the legacy trust base belongs to aes_rx_run. `dmr2 rx` derives its
# session from the shared seed/slot/nonce every call, so there is no learned base to clear.
CAPTURE.update(on=(CAPTAG=="measured"), tag="measured")
o = one("measured", "0", 0)
if CAPTAG == "warm": o = owarm

RECOVER = os.environ.get("RECOVER", "")
if RECOVER:
    import re as _re
    _MUT = _re.compile(r"sub-frames=(\d+) muted=(\d+)")

    def _sub():
        m = _MUT.search(box_last.get("rx", "") or "")
        return int(m.group(1)) if m else 0

    print("\n-- phase 1: drive the receiver to a CONFIRMED dead state --", flush=True)
    dead = 0
    for i in range(7):
        time.sleep(9)
        oo = one("kill%d" % i, "0", 0)
        sub = _sub()
        print("   kill%d: relayed=%s  RX sub=%d  %s"
              % (i, oo["rel"], sub, "ZERO" if sub == 0 else "alive"), flush=True)
        dead = dead + 1 if sub == 0 else 0
        if dead >= 2:
            print("   => confirmed dead (2 consecutive zero-RX calls)", flush=True)
            break
    if dead < 2:
        print("   !! never reached a confirmed dead state — the ladder below would be meaningless.")
        print("      Not running it. (The fault did not reproduce this session.)", flush=True)
    else:
        LADDER = [
            ("control-nothing", None),
            ("rx-rearm-aesrx",  lambda: None),
            # `dmr2 rx` self-arms every call, so a "re-arm the RX" rung no longer exists as a
            # distinct action — the next call does it. What remains escalatory is reloading the SCT.
            ("rx-stop",         lambda: setcmd(rx, "dmr2 stop", 10, 5)),
            ("rx-sctboot",      lambda: setcmd(rx, "sct boot 0", 30, 8)),
            ("tx-cold-txdelta0", lambda: setcmd(tx, "hw txdelta 0", 6)),
        ]
        print("\n-- phase 2: escalation ladder, cheapest first --", flush=True)
        revived = None
        for label, act in LADDER:
            if act is not None:
                act()
            time.sleep(9)
            oo = one("rec_%s" % label, "0", 0)
            sub = _sub()
            print("   %-18s relayed=%-4s RX sub=%-4d %s"
                  % (label, oo["rel"], sub, "REVIVED" if sub > 0 else "still dead"), flush=True)
            if sub > 0:
                revived = label
                break
        print("\n==== WHAT RESETS THE RECEIVER ====")
        if revived is None:
            print("  NOTHING on the ladder revived it. The reset is outside this list —")
            print("  next candidates: a power cycle, or re-running the full arm.")
        elif revived == "control-nothing":
            print("  It revived with NO action: recovery is SPONTANEOUS, so the ladder cannot")
            print("  attribute anything. Treat the fault as intermittent, not state-driven.")
        else:
            print("  MINIMAL RESET = %s" % revived)
            print("  (cheapest rung that worked; rungs above it had already failed)")

SWEEP = os.environ.get("SWEEP", "")
if SWEEP:
    # muted% alone cannot separate "fixed startup cost amortised over fewer frames" from "lock rate
    # that genuinely degrades on short calls", so report LOCK RATE = locked windows / superframes,
    # which normalises out length. sub-frames are 20 ms; a superframe is 18 of them.
    import re as _re
    MUT = _re.compile(r"sub-frames=(\d+) muted=(\d+)")
    WIN = _re.compile(r" w=(\d+)")
    print("\n%5s %6s %6s %7s %5s %7s %8s" % ("secs", "rel", "sub", "muted%", "w", "sfs", "lock%"), flush=True)
    rows = []
    for L in [int(x) for x in SWEEP.split()]:
        globals()["SECS_CUR"] = str(L)
        time.sleep(9)
        oo = one("sw%d" % L, "0", 0)
        r = box_last.get("rx", "")
        m = MUT.search(r); wm = WIN.search(r)
        sub = int(m.group(1)) if m else 0
        mut = int(m.group(2)) if m else -1
        w = int(wm.group(1)) if wm else -1
        sfs = sub / 18.0 if sub else 0
        lock = (100.0 * w / sfs) if sfs else -1
        rows.append((L, oo["rel"], sub, mut, w, sfs, lock))
        print("%5d %6d %6d %6.0f%% %5d %7.1f %7.0f%%"
              % (L, oo["rel"], sub, (100.0 * mut / sub) if sub else -1, w, sfs, lock), flush=True)
    good = [r for r in rows if r[2] > 0 and r[1] > 50]      # only calls that actually transmitted
    print("\n  usable calls (relayed>50): %d of %d" % (len(good), len(rows)))
    if len(good) >= 3:
        lr = [r[6] for r in good]
        print("  lock%% by length: " + "  ".join("%ds=%.0f%%" % (r[0], r[6]) for r in good))
        if max(lr) - min(lr) < 15:
            print("  => LOCK RATE FLAT: the extra muting on short calls is a FIXED startup cost")
            print("     amortised over fewer sub-frames — not a short-call defect.")
        else:
            print("  => LOCK RATE VARIES WITH LENGTH: a real short-call effect, not amortisation.")
    else:
        print("  NOT ENOUGH USABLE CALLS — do not read a curve into this.")

tx.cmd("dmr2 stop", read_secs=6); rx.cmd("dmr2 stop", read_secs=6)

print("\n==== ORACLE vs the transmitter ====")
print("  TX: relayed=%s keyed=%sms class=%s" % (o["rel"], o["keyed"], o["cls"]))
r = CAPTURE.get("result") or {}
h0, h1 = r.get("h0"), r.get("h1")
if not h1:
    print("  oracle: post-call ring read FAILED — nothing to compare (not an absence of reception)")
else:
    produced = h1["total"] - (h0 or h1)["total"]
    lost = max(0, produced - h1["nrec"])
    print("  oracle: produced=%d during the window, ring depth=%d, lost-to-wrap=%d"
          % (produced, h1["nrec"], lost))
    if lost:
        print("  *** capture is PARTIAL and lost its HEAD — do not reason from it")
    # key-down / key-up expressed on the ring clock: t=0 is the readback (the SCT freeze)
    t_read = r["t_read"]
    kd_ms = (r["t_key"] - t_read) * 1000.0
    ku_ms = (r["t_unkey"] - t_read) * 1000.0
    # PRIMARY VERDICT: packets produced vs the idle baseline. Immune to ring wrap.
    IDLE = 145.0            # measured idle production over an equivalent window on this radio
    ratio = produced / IDLE
    print("  oracle: produced=%d vs idle~%d  => %.2fx  %s"
          % (produced, int(IDLE), ratio,
             "RECEIVED (a voice call roughly doubles the idle rate)" if ratio >= 1.5
             else "NOT RECEIVED (flat at the idle rate)"))
    v = voice_in_window(h1["file"], kd_ms, ku_ms)
    print("  ring clock: keydown %+.0f ms, keyup %+.0f ms (t=0 = readback)" % (kd_ms, ku_ms))
    if v is None:
        print("  oracle: dump carries no per-record ticks — cannot place the call in time")
    else:
        inside, nv, span = v
        span_s = span / 1000.0
        covers = (span_s * 1000.0) >= abs(kd_ms)      # does retained history reach back to key-down?
        print("  oracle: %d of %d voice records inside key-down..key-up (ring spans %.1f s)"
              % (inside, nv, span_s))
        if lost or not covers:
            print("  ⚠ that count is UNRELIABLE: lost-to-wrap=%d and the ring only reaches back %.1f s"
                  % (lost, span_s))
            print("    while key-down is %.1f s back — the window falls off the front of the ring."
                  % (abs(kd_ms) / 1000.0))
            print("    Judge this arm on `produced` above, not on the in-window count.")
        elif inside:
            print("  => THE ORACLE DEMODULATED THE MEASURED CALL.")
        else:
            print("  => complete capture, no voice in the key window: stock was handed no AMBE.")
print("  dumps: %s" % CAPDIR)
