#!/usr/bin/env python3
"""golden_wire.py — freeze what the firmware puts on the SCT bus, BYTES *AND* TIMING, and diff it.

WHY BOTH HALVES
  One refactor can produce two defect shapes, and each defeats the guard built for the other:

    * BYTES changed, timing did not — a clobbered TX modulator overlay ships ~3x under-deviation, and the radio still
      PASSES the STRICT decode test.
    * TIMING changed, bytes did not — an ACK wait added on ~380 call sites destroys the DMR voice feed's 60 ms slot
      pacing (carrier-on 17% -> 26%), while the frames, their order, their payloads and their counts are
      BYTE-IDENTICAL.

  A byte-only golden test passes the second one clean and ships it. That is why timing is asserted
  here and is not optional.

WHAT IS COMPARED
  1. ORDERED FRAME PREFIX, not counts. `sct tape` is a 3000-record WINDOW, so how many frames land in
     it depends on how much INBOUND traffic shared the window — a count delta can mean nothing at all.
     Only the ordered prefix is sound.
  2. PER-UNIT VALUES, against what THIS radio produced when the golden was recorded. The value bytes
     of 0x2c/0x39/0x68/0x69/0x7a are tokenised in the structural line so the golden is radio-independent,
     but the actual values are stored PER SERIAL and asserted separately — otherwise a frozen literal
     would normalise to the same token as a real per-unit value and sail straight through the check
     that exists to catch it.
  3. TIMING, BUCKETED — never exact microseconds. Exact gaps are not reproducible (USB CDC polling,
     ACK jitter, SCT background load), so an exact-match timing golden flaps, gets disabled, and is
     worse than none. Bands are MEASURED from the spread across runs and radios, then widened.

  Note: A band is only meaningful if it can FAIL. `check --prove` runs the known-bad build and requires
  the timing assertions to reject it. A guard never shown to fail on a real bug is not a guard.

  golden_wire.py record <name> [--serials a,b] [--runs 3]
  golden_wire.py check  <name> [--serials a,b] [--runs 1]
  golden_wire.py check  <name> --prove <known-bad.bin>    # flashes it; the check MUST fail
"""
import os as _os, sys as _sys
_sys.path.insert(0, _os.path.dirname(_os.path.abspath(__file__)))
import benchlib as _B   # radio IDs are RESOLVED, never literal — see benchlib.tx_id()/rx_id()/ref_id()
import json
import os
import re
import shlex
import statistics
import subprocess
import sys

# The bench host and the harness directory there, from the site file (lab.host / lab.dir; benchlib reads it)
LAB, LABDIR = _B.site()["lab_host"], _B.site()["lab_dir"]
MAGIC = bytes([0x84, 0xA9, 0x61])
# 0x7A is per-unit too: DMR_OFFSET comes from NAND 0x100 through dmr_offset7a_fill() (THIS radio's value), so the byte
# must be tokenised or the golden stops being radio-independent.
PERUNIT = {0x2C, 0x39, 0x68, 0x69, 0x7A}
import private_ref   # the recorded goldens are kept with the maintainer's references (beside the tools elsewhere)
GOLDEN_DIR = private_ref.recorded("golden")


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


def ssh(cmd, t=1800):
    return subprocess.run(f"ssh {LAB} {shlex.quote(cmd)}", shell=True,
                          capture_output=True, text=True, timeout=t).stdout


def port_of(serial):
    return ssh("for d in /dev/ttyACM*; do udevadm info -q property -n $d 2>/dev/null "
               f"| grep -q ID_SERIAL_SHORT={serial} && echo $d; done").strip().split("\n")[0]


def wait_port(serial, secs=120):
    import time
    end = time.time() + secs
    while time.time() < end:
        p = port_of(serial)
        if p:
            return p
        time.sleep(5)
    return ""


def stamp_of_bin(path):
    return ssh(f"cd {LABDIR} && python3 -c \"import re;b=open('{path}','rb').read();"
               f"m=re.findall(rb'build ([0-9a-f]{{7,8}}[*]?)',b);print(m[0].decode() if m else '')\""
               ).strip()


def flash(binname, serial, want, tries=3):
    """Install and VERIFY against the image's own baked stamp: a DFU install can silently no-op, and without this check
    a cell is scored under the wrong build."""
    import time
    for _ in range(tries):
        p = wait_port(serial)
        if not p:
            continue
        ssh(f"cd {LABDIR} && python3 mon_client.py {p} 'voice dmr stop' 8 >/dev/null 2>&1; "
            f"python3 mon_client.py {p} 'rf off' 8 >/dev/null 2>&1; true", t=200)
        time.sleep(3)
        ssh(f"cd {LABDIR} && python3 dfu_send.py {p} {binname} --install 2>&1 | tail -1", t=900)
        time.sleep(20)
        for _ in range(4):
            p = wait_port(serial) or p
            got = ssh(f"cd {LABDIR} && python3 mon_client.py {p} 'id' 20 2>&1", t=250)
            m = re.search(r"build ([0-9a-f]{8}\*?)", got)
            if m:
                if m.group(1) != want:
                    print(f"     (running {m.group(1)}, wanted {want} — reinstalling)", flush=True)
                    break
                return m.group(1)
            time.sleep(10)
    return None


def parse_tape(txt):
    """-> [(dt_us, dir, byte)] from `sct tape dump`."""
    recs = []
    for ln in txt.splitlines():
        m = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$", ln)
        if m:
            recs.append((int(m.group(2)), m.group(3), int(m.group(4), 16)))
    return recs


def frames_with_timing(recs):
    """Reassemble outbound frames AND the gap from each frame's end to the next frame's start.

    The gap is what carries the pacing. Walk the OUTBOUND records only for framing, but accumulate
    wall-clock over EVERY record, because inbound bytes consume real time between our writes."""
    t, acc = [], 0
    for dt, _, _ in recs:
        acc += dt
        t.append(acc)
    oidx = [i for i, r in enumerate(recs) if r[1] == "O"]
    ob = bytes(recs[i][2] for i in oidx)

    # frame starts, as offsets into the outbound byte stream
    starts, i = [], 0
    while True:
        j = ob.find(MAGIC, i)
        if j < 0 or j + 6 > len(ob):
            break
        n = (ob[j + 3] << 8) | ob[j + 4]
        if n > 4096:
            i = j + 3
            continue
        starts.append((j, ob[j + 5], n, ob[j + 6:j + 6 + n]))
        i = j + 6 + n

    out = []
    for k, (off, ty, n, pay) in enumerate(starts):
        end_ob = off + 6 + n - 1
        if end_ob >= len(oidx):
            break
        t_end = t[oidx[end_ob]]
        gap = None
        if k + 1 < len(starts):
            nxt_ob = starts[k + 1][0]
            if nxt_ob < len(oidx):
                gap = t[oidx[nxt_ob]] - t_end
        out.append(dict(type=ty, n=n, pay=pay, gap=gap))
    return out, t[-1] if t else 0


def radio_id_hex(serial):
    """The radio's own 24-bit DMR ID as it appears on the wire = low 3 bytes of the USB serial (serial 12345678 ->
    '34 56 78'); those exact bytes appear in every 0x43 Full-LC voice frame."""
    return " ".join(serial[i:i + 2] for i in (2, 4, 6))


def canon_line(f, rid=None):
    """Structural form, with everything LEGITIMATELY per-radio tokenised out.

    Two kinds of per-radio content, and BOTH must be tokenised or the golden cannot be shared:
      * cal-derived VALUES (0x2c/0x39/0x68/0x69/0x7a);
      * the radio's own DMR ID, which the 0x43 Full-LC voice frames carry as their source address.
    Missing the second makes the cross-radio common block read 72 frames and look like a firmware defect, when
    tokenising the ID lifts it straight to 146. Stock ships ONE image for every radio, so a structural difference that
    ISN'T identity or cal is a genuine bug — which is precisely why the benign per-radio content has to be removed
    first, or the real signal is buried."""
    pay = f["pay"]
    fld = pay[0] if pay else 0
    if fld in PERUNIT and len(pay) > 1:
        return f"{f['type']:02x} {f['n']:02x} {fld:02x} <PU:{fld:02x}>"
    line = f"{f['type']:02x} {f['n']:02x} {pay.hex(' ')}"
    return line.replace(rid, "<RID>") if rid else line


def perunit_values(frs):
    """-> {field_hex: sorted set of observed value-hex}. Kept per SERIAL in the golden."""
    d = {}
    for f in frs:
        pay = f["pay"]
        if pay and pay[0] in PERUNIT and len(pay) > 1:
            d.setdefault(f"{pay[0]:02x}", set()).add(pay[1:].hex())
    return {k: sorted(v) for k, v in d.items()}


def lcsubstr(a, b):
    """Longest COMMON CONTIGUOUS block of two line lists -> (start_in_a, start_in_b, length).

    WHY ALIGNMENT AND NOT A FIXED PREFIX. The tape is armed ~2 s BEFORE key-down (bench.py sleeps
    before firing), so it records an asynchronous prelude: the 100 ms PLL watchdog, RX polling, and
    whatever else is running. That prelude's PHASE varies per run, so a golden anchored at tape-arm
    diverges almost immediately — measured: only 4 frames were stable across three runs of the SAME
    build on the SAME radio, while the frame count (161) and every timing metric were identical.
    Aligning instead extracts the part that is genuinely reproducible — the deterministic entry
    sequence — without having to GUESS a marker field to anchor on."""
    if not a or not b:
        return 0, 0, 0
    best = (0, 0, 0)
    prev = [0] * (len(b) + 1)
    for i in range(1, len(a) + 1):
        cur = [0] * (len(b) + 1)
        for j in range(1, len(b) + 1):
            if a[i - 1] == b[j - 1]:
                cur[j] = prev[j - 1] + 1
                if cur[j] > best[2]:
                    best = (i - cur[j], j - cur[j], cur[j])
        prev = cur
    return best


def find_block(hay, needle):
    """Index of `needle` as a contiguous block in `hay`, else -1."""
    if not needle or len(needle) > len(hay):
        return -1
    first = needle[0]
    for i in range(len(hay) - len(needle) + 1):
        if hay[i] == first and hay[i:i + len(needle)] == needle:
            return i
    return -1


# SCENARIOS. Besides a keyed TX run, "rx" records the RECEIVE arming sequence itself — where the overlapping
# legacy/engine writers live: no key-down, no HackRF, no far end. That makes it both cheaper and more deterministic than
# the TX scenario; the only RF-domain metrics (carrier_on, deviation) do not apply, so they are omitted rather than
# faked, and the checker skips them when the golden has none.
# ARM SEQUENCES AS DATA, not as duplicated code: adding a mode is a table row, so a new mode cannot accidentally differ
# from the others in ways nobody notices. Each entry: (command, read_secs). The tape is armed BEFORE the mode entry so
# the arm's own sct_boot is recorded; `expect` is the string that proves the arm actually happened.
# No scenario for a retired firmware command (dPMR rx, rxhunt): a scenario that cannot arm is worse than none — the
# failure reads as a radio fault (see armrun.py's ARMS table).
RX_ARMS = ("rx", "analog_rx")
SCENARIOS = ("tx",) + RX_ARMS


def capture(serial, scen="tx"):
    """One run with the tape armed -> (frames, metrics).

    tx: a keyed BER run via bench.py (bench gain is bench.py's default).
    rx: the DMR-RX arm, nothing radiating anywhere."""
    port = port_of(serial)
    if not port:
        return None, "radio not found"
    if scen in RX_ARMS:
        # Note: mon_client.py takes ONE command per invocation (argv[2] is the command, argv[3] the read window) — a
        # semicolon-joined string is sent as a single literal line the monitor rejects, which shows up as "the arm never
        # happened". armrun.py owns the step tables AND the per-step idle_gap: a CLI form that cannot set idle_gap
        # returns the moment the console goes quiet, and an SCT boot is silent for tens of seconds mid-load, so a forced
        # personality reload is cut off right after "booting SCT mode 3 ..." and reported as "the arm never happened".
        out = ssh(f"cd {LABDIR} && toolbox run python3 armrun.py {port} {scen} 2>&1", t=900)
        stamp = re.search(r"build ([0-9a-f]{8}\*?)", ssh(
            f"cd {LABDIR} && python3 mon_client.py {port} id 15 2>&1", t=120))
        con = dev = None
        if "ARM_OK" not in out:
            return None, "arm never happened (armrun reported ARM_FAIL)"
        # A TRUNCATED TAPE IS NOT DATA. The ring holds 3000 bytes; when it overflows, what survives is a different
        # WINDOW of the same wire, and comparing two different windows manufactures "structural divergence" from an
        # identical sequence (measured: one arm lost 16306 bytes while the next two lost 0 and agreed to within 5%, with
        # the firmware's frame count IDENTICAL (139) across both complete runs). Voiding truncated captures is what
        # makes an RX structural golden mean anything at all.
        # Note: MODE-AWARE. In FILL-ONCE the tape drops everything past 3000 records, so lost>0 means the tail is
        # missing and the capture is a different window — VOID. In WRAP the ring deliberately recycles and g_tape_lost
        # counts WRAP EVENTS, so lost>0 is the mode working as intended; voiding on it would reject exactly the captures
        # wrap was chosen to make possible (an arm that re-streams the personality blob cannot fit).
        ml = re.search(r"TAPE_LOST=(\d+)", out)
        mw = re.search(r"TAPE_WRAP=(\d+)", out)
        wrapped = bool(mw and int(mw.group(1)))
        if ml and int(ml.group(1)) > 0 and not wrapped:
            return None, f"tape TRUNCATED (fill-once, lost {ml.group(1)}) — a different window, not a short one"
    else:
        out = ssh(f"cd {LABDIR} && toolbox run python3 bench.py tx --serial " + serial +
                  " --mode ber --pre 'sct boot 0;sct tape' --secs 25 --skip-selftest 2>&1", t=1500)
        if "VOID" in out:
            why = [l.strip() for l in out.splitlines() if "VOID" in l]
            return None, why[0] if why else "VOID"
        con = re.search(r"carrier-on\s+(\d+)%", out)
        dev = re.search(r"RMS deviation\s+(\d+)", out)
        stamp = re.search(r"build ([0-9a-f]{8}\*?)", out)
    # THE TRUNCATION RULE IS THE OPPOSITE FOR TX. A 25 s keyed run puts ~9400 bytes through a 3000-record ring, so it
    # cannot all be captured. But FILL-ONCE keeps the FIRST 3000 records — which IS the mode ENTRY, the deterministic
    # part a refactor touches — and discards the tail, which is the sustain cycle repeating. So the loss here is
    # expected and harmless: both radios capture the same leading window and the structural comparison is valid.
    #   - voiding on lost>0 would reject every TX run for a loss that does not affect what is compared;
    #   - WRAP keeps the TAIL and moves the window START run to run, which makes structure WORSE (cross-radio common
    #     81 -> 32, per-radio 113/133 -> 38/64).
    # RX needs the whole arm to fit; TX needs only its head. Same ring, opposite rule.
    tstat = ssh(f"cd {LABDIR} && python3 mon_client.py {port} 'sct tape stat' 20 2>&1", t=120)
    mlost = re.search(r"lost=(\d+)", tstat)
    if mlost and int(mlost.group(1)) > 0:
        print(f"    (tape tail dropped {mlost.group(1)} bytes — expected; the ENTRY window is intact)")
    tape = ssh(f"cd {LABDIR} && python3 mon_client.py {port} 'sct tape dump 0 3000' 90 2>&1", t=400)
    recs = parse_tape(tape)
    if len(recs) < 100:
        return None, f"tape too short ({len(recs)} records)"
    frs, span = frames_with_timing(recs)
    if not frs:
        return None, "no outbound frames parsed"

    gaps = [f["gap"] for f in frs if f["gap"] is not None]
    pm = [f["pay"][1] for f in frs if len(f["pay"]) >= 2 and f["pay"][0] == 0x1A]
    m = dict(
        stamp=stamp.group(1) if stamp else "?",
        # Note: RF-domain metrics are TX-only. For the rx scenario nothing radiates, so these are absent
        # rather than -1: a sentinel would silently compare as a real value.
        carrier_on=(int(con.group(1)) if con else -1) if scen == "tx" else None,
        dev=(int(dev.group(1)) if dev else -1) if scen == "tx" else None,
        nframes=len(frs),
        inbound=sum(1 for r in recs if r[1] == "I"),
        span_us=span,
        median_gap_us=statistics.median(gaps) if gaps else 0,
        # the discriminator for the dropped-pacing class: pacing removed -> nearly every gap collapses.
        # A COUNT is far more robust than a mean, which one long stall can drag anywhere.
        sub500_frac=round(sum(1 for g in gaps if g < 500) / max(len(gaps), 1), 3),
        pm_seq=[f"{v:02x}" for v in pm],
    )
    return (frs, m), "ok"


def band(vals, rel=0.15, floor=0.0):
    """Observed spread, widened by a MODEST margin: pad = max(half the observed range, rel*max, floor).

    THE MARGIN IS CHOSEN FROM THE OBSERVED VARIATION, NOT FROM WHAT MAKES A TEST PASS. A generous rel (0.45) gives
    sub500_frac [0.018, 0.268] around observations in 0.138-0.148, and median_gap [1230, 5916] around 3066-4080 — bands
    several times wider than anything the hardware does, i.e. a guard that cannot reject much of anything. Measured
    run-to-run spread across 6 runs and 2 radios is ~±15% on median gap and ~±4% on sub500_frac, so rel=0.15 is roughly
    "one more observed-spread beyond the observed spread".

    Note: Do NOT retune these to make `--prove` pass. If a tightened-to-observation band still cannot
    reject the known-bad build, the honest conclusion is that the METRIC does not discriminate and a
    different one is needed — not that the band should be shrunk until it does."""
    lo, hi = min(vals), max(vals)
    pad = max((hi - lo) * 0.5, abs(hi) * rel, floor)
    return [round(lo - pad, 3), round(hi + pad, 3)]


def do_record(name, serials, runs, scen='tx'):
    os.makedirs(GOLDEN_DIR, exist_ok=True)
    per_serial, allm, ref_lines = {}, [], None
    for s in serials:
        got = []
        for r in range(runs):
            (res, why) = capture(s, scen)
            if res is None:
                print(f"  {s} run {r+1}: VOID ({why})", flush=True)
                continue
            frs, m = res
            got.append((frs, m))
            allm.append(m)
            co = f"carrier-on {m['carrier_on']}%  " if m.get("carrier_on") is not None else ""
            print(f"  {s} run {r+1}: {m['nframes']} frames  {co}"
                  f"median gap {m['median_gap_us']:.0f}us  sub500 {m['sub500_frac']}", flush=True)
        if not got:
            print(f"  {s}: no valid runs — cannot record")
            return 1
        # REPRODUCIBLE BLOCK, by alignment — not a prefix. See lcsubstr() for why.
        lines = [[canon_line(f, radio_id_hex(s)) for f in frs] for frs, _ in got]
        common = lines[0]
        for other in lines[1:]:
            i, _, ln = lcsubstr(common, other)
            common = common[i:i + ln]
        per_serial[s] = dict(
            perunit={k: sorted(set().union(*[set(perunit_values(frs).get(k, [])) for frs, _ in got]))
                     for k in set().union(*[set(perunit_values(frs)) for frs, _ in got])},
            # per-RUN values too: a value seen in EVERY recorded run is reliably present, so its ABSENCE later is a real
            # defect rather than a tape-window artefact. Without this the per-unit check is subset-only and blind to a
            # CLOBBERED (removed) value — a vanished DMR-TX 0x39 overlay, 3x under-deviation.
            perunit_runs=[perunit_values(frs) for frs, _ in got],
            stable_block=len(common),
            raw_runs=lines,          # persist raw: every follow-up question otherwise costs a key-down
        )
        print(f"  {s}: reproducible block = {len(common)} of {len(lines[0])} frames", flush=True)
        if ref_lines is None:
            ref_lines = common
        else:
            # CROSS-RADIO DIVERGENCE IS A DEFECT, NOT SOMETHING TO INTERSECT AWAY. Stock ships ONE image for every
            # radio, so the firmware must put the SAME sequence on the bus on every radio. The only legitimate per-radio
            # variation is the cal VALUES, and those are already tokenised out of these lines. So if two radios disagree
            # structurally, either the firmware is branching on something it should not, or a walker is picking up
            # per-radio state — and silently narrowing the golden to the common part would HIDE exactly that.
            i, _, ln = lcsubstr(ref_lines, common)
            if ln < min(len(ref_lines), len(common)):
                print(f"\n  ⚠⚠ CROSS-RADIO STRUCTURAL DIVERGENCE: common block {ln} frames, but this "
                      f"radio has {len(common)} and the previous had {len(ref_lines)}.", flush=True)
                print("     Stock is ONE image for all radios; ours should be too. Investigate before"
                      " trusting this golden — do not just accept the narrowed block.", flush=True)
                j = i + ln
                if j < len(ref_lines) and ln < len(common):
                    print(f"     first divergence:  radio A: {ref_lines[j]}", flush=True)
                    print(f"                        radio B: {common[ln] if ln < len(common) else '(end)'}",
                          flush=True)
            ref_lines = ref_lines[i:i + ln]

    # cross-radio structural agreement: whatever differs between radios is per-unit and must already
    # be tokenised; if a raw byte differs here the tokenisation is incomplete.
    g = dict(
        name=name,
        stamp=allm[0]["stamp"],
        frames=ref_lines,
        timing=dict(
            median_gap_us=band([m["median_gap_us"] for m in allm]),
            sub500_frac=band([m["sub500_frac"] for m in allm], rel=0.0, floor=0.04),
            span_us=band([m["span_us"] for m in allm]),
            nframes=band([float(m["nframes"]) for m in allm]),
        ),
        scenario=scen,
        # WRAP only where the WHOLE sequence must fit but cannot: the dPMR entry re-streams the
        # personality blob ahead of the fields, so without wrap the fields are the part that gets
        # evicted. TX is the opposite case — see the note on the TX truncation check below.
        wrap=(scen in ("dpmr_rx",)),
        # rx: nothing radiates, so there is no RF metric to band. Emit an EMPTY rf block rather than
        # a fabricated one — the checker skips the carrier_on comparison when it is absent.
        rf=(dict(carrier_on=band([float(m["carrier_on"]) for m in allm], rel=0.0, floor=2.0))
            if scen == "tx" else {}),
        per_serial=per_serial,
        runs=len(allm),
        run_metrics=allm,   # raw per-run metrics: re-derive bands offline, no bench time

    )
    p = os.path.join(GOLDEN_DIR, f"{name}.json")
    # REFUSE TO EMIT A GUARD THAT CANNOT DISCRIMINATE. One stalled run (55937 us vs 3389/3468) makes band() treat the
    # fault as normal spread — median_gap_us = [-23204.5, 82317.5], a NEGATIVE lower bound on a DURATION spanning 105 ms
    # around observations at ~3.4 ms — and that band would accept any timing whatsoever.
    #
    # The test is OBJECTIVE, not a tuned threshold: these metrics are physically non-negative, so a
    # lower bound below zero is proof the spread is dominated by something that is not variation.
    # Refuse, name the outlier, and let the operator re-run or investigate — do NOT silently clamp,
    # which would hide the stall while still emitting a uselessly wide band.
    # Note: with zero spread (observations ALL EXACTLY 0.0, as sub500_frac can be) a negative lower bound comes purely
    # from the padding floor, not from any outlier; clamping a physically non-negative lower bound at 0 is objectively
    # correct and hides nothing. The real test is DISCRIMINATION: a guard must at least be able to reject a 2x change,
    # applied against the MEDIAN observation and skipped when the median is 0 (a constant-zero metric is legitimately
    # tight in absolute terms). This is a stated requirement, not a threshold tuned to make a particular run pass.
    NONNEG = ("median_gap_us", "span_us", "nframes", "sub500_frac")
    for k in NONNEG:
        if k in g["timing"] and g["timing"][k][0] < 0:
            g["timing"][k][0] = 0.0
    degenerate = []
    if g.get("wrap"):
        NONNEG = ()          # wrap: window-dependent stats are not comparable, so nothing to band
    for k in NONNEG:
        if k not in g["timing"]:
            continue
        vals = sorted(m[k] for m in allm if k in m)
        if not vals:
            continue
        med = vals[len(vals) // 2]
        if med == 0:
            continue
        lo, hi = g["timing"][k]
        if hi > 2.0 * med or lo < med / 2.0:
            degenerate.append(k)
    if degenerate:
        print("\n⛔ REFUSING TO WRITE THIS GOLDEN — degenerate band(s): " + ", ".join(degenerate))
        for k in degenerate:
            vals = [m[k] for m in allm if k in m]
            print(f"   {k}: band {g['timing'][k]} from observations "
                  f"{[m[k] for m in allm if k in m]}")
        print("   This band cannot reject a 2x change in the metric, so it cannot guard anything.")
        print("   One run is an OUTLIER, not spread — most likely a stall, or a capture that caught")
        print("   only a fragment. Re-run; if it recurs, that intermittent is itself the finding.")
        print("   Nothing was written, so the previous golden still stands.")
        return 1
    with open(p, "w") as fh:
        json.dump(g, fh, indent=1, sort_keys=True)
    print(f"\ngolden written: {p}")
    print(f"  {len(ref_lines)} structural frames, recorded from {len(allm)} runs across {len(serials)} radios")
    print(f"  timing bands: {json.dumps(g['timing'])}")
    print("\n  ⚠ NOW PROVE IT CAN FAIL:  golden_wire.py check " + name + " --prove")
    return 0


def do_check(name, serials, runs):
    p = os.path.join(GOLDEN_DIR, f"{name}.json")
    if not os.path.exists(p):
        print(f"no golden at {p} — record one first")
        return 2
    g = json.load(open(p))
    print(f"golden {name} (recorded from build {g['stamp']}, {g['runs']} runs)\n")
    fails = []
    # SCORED-RUN COUNTER — without it this check can pass having measured nothing (both radios "VOID (radio not found)",
    # every run skipped, and still "GOLDEN CHECK PASSED"). A regression gate that cannot fail is worse than no gate: it
    # launders an unverified build as verified. A serial with zero scored runs is a FAILURE.
    scored = {s: 0 for s in serials}
    for s in serials:
        for r in range(runs):
            (res, why) = capture(s, g.get('scenario', 'tx'))
            if res is None:
                print(f"  {s} run {r+1}: VOID ({why}) — not scored")
                continue
            scored[s] += 1
            frs, m = res
            print(f"\n  {s} run {r+1}  build {m['stamp']}  {m['nframes']} frames")

            # --- structure: the golden block must appear CONTIGUOUSLY somewhere in this run.
            # Position is not asserted, because the asynchronous prelude shifts it (see lcsubstr).
            lines = [canon_line(f, radio_id_hex(s)) for f in frs]
            at = find_block(lines, g["frames"])
            if at >= 0:
                print(f"    structure: golden block of {len(g['frames'])} frames found intact at #{at}")
            else:
                gi, ai, ln = lcsubstr(g["frames"], lines)
                fails.append(f"{s}: golden block of {len(g['frames'])} frames NOT found "
                             f"(longest match {ln})")
                print(f"    STRUCT: golden block NOT found; longest common run = {ln} frames")
                if ln < len(g["frames"]):
                    j = gi + ln
                    exp = g["frames"][j] if j < len(g["frames"]) else "(end)"
                    act = lines[ai + ln] if ai + ln < len(lines) else "(end)"
                    print(f"      diverges after {ln}:  golden: {exp}\n"
                          f"                            actual: {act}")

            # --- per-unit values, against what THIS radio recorded
            exp = g["per_serial"].get(s, {}).get("perunit", {})
            act = perunit_values(frs)
            # values present in EVERY recorded run -> must still be present now
            runs_pu = g["per_serial"].get(s, {}).get("perunit_runs", [])
            always = {}
            if runs_pu:
                for k in set().union(*[set(d) for d in runs_pu]):
                    common = set(runs_pu[0].get(k, []))
                    for d in runs_pu[1:]:
                        common &= set(d.get(k, []))
                    if common:
                        always[k] = sorted(common)
            for k, v in sorted(exp.items()):
                a = act.get(k, [])
                unexpected = sorted(set(a) - set(v))
                missing = sorted(set(always.get(k, [])) - set(a))
                if unexpected:
                    fails.append(f"{s}: per-unit 0x{k} UNEXPECTED value(s) {unexpected} "
                                 f"(frozen literal? wrong cal?)")
                    print(f"    PERUNIT 0x{k}  golden {v}  actual {a}   <== UNEXPECTED")
                if missing:
                    # THE CLOBBER DETECTOR. A dropped DMR-TX 0x39 overlay ships 3x under-deviation; a subset-only check
                    # passes that, because a clobbered value REMOVES bytes rather than adding wrong ones.
                    fails.append(f"{s}: per-unit 0x{k} MISSING value(s) {missing} — present in every "
                                 f"recorded run, so a caller's computed value is being clobbered")
                    print(f"    PERUNIT 0x{k}  MISSING {missing}   <== CLOBBERED?")
                if not unexpected and not missing:
                    print(f"    per-unit 0x{k}: {a} ok (⊆ golden, and all always-present values there)")

                # Note: WRAP-MODE CAPTURES HAVE NO COMPARABLE TIMING. The ring recycles, so what survives is
            # a WINDOW whose start moves run to run — gap statistics over different slices of the same wire are not the
            # same statistic (measured: frames steady at 27/25/24 while median_gap read 8131/4694/1334, a 6x "spread"
            # that is purely which slice was retained). Structure and per-unit values remain valid (they are content,
            # not window), so those still guard. Skipping a metric that cannot discriminate is honest; banding it anyway
            # would be a guard that only looks like one.
            if g.get("wrap"):
                print("    timing: SKIPPED — wrap-mode capture, the retained window moves run to run")
                continue
            # Note: span_us IS NOT A FIRMWARE METRIC FOR RX ARMS — dropped on principle, not to pass.
            # The RX tape spans the WHOLE armrun sequence (rf full, rf freq, audio rx, sct tape, the
            # arm), and each of those is a separate host round-trip whose latency dominates the
            # total. So span there measures the harness's pacing, not the radio (it failed at 6% and then 0.6% on a band
            # whose own recorded spread was 43%, while median_gap, sub500, nframes and the whole structural block were
            # exact). TX keeps it — bench issues ONE command there, so the span really is the keyed window.
            keys = (("median_gap_us", m["median_gap_us"]), ("sub500_frac", m["sub500_frac"]),
                    ("nframes", float(m["nframes"])))
            if g.get("scenario", "tx") == "tx":
                keys = keys + (("span_us", m["span_us"]),)
            for key, val in keys:
                lo, hi = g["timing"][key]
                ok = lo <= val <= hi
                print(f"    {'ok  ' if ok else 'FAIL'} {key:<15} {val:>10.3f}   band [{lo:.3f}, {hi:.3f}]")
                if not ok:
                    fails.append(f"{s}: {key}={val:.3f} outside [{lo:.3f}, {hi:.3f}]")
            if "carrier_on" not in g.get("rf", {}) or m.get("carrier_on") is None:
                continue                      # rx scenario: nothing radiates, no RF metric to check
            lo, hi = g["rf"]["carrier_on"]
            ok = lo <= m["carrier_on"] <= hi
            print(f"    {'ok  ' if ok else 'FAIL'} {'carrier_on':<15} {m['carrier_on']:>10.3f}   "
                  f"band [{lo:.3f}, {hi:.3f}]")
            if not ok:
                fails.append(f"{s}: carrier_on={m['carrier_on']} outside [{lo}, {hi}]")

    print("\n" + "=" * 78)
    for s in serials:
        if scored[s] == 0:
            fails.append(f"{s}: ZERO runs scored — nothing was measured, so nothing is verified")
    if fails:
        print("⛔ GOLDEN CHECK FAILED")
        for f in fails:
            print(f"   {f}")
        return 1
    print("✅ GOLDEN CHECK PASSED — wire bytes, per-unit values and timing all within band")
    return 0


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    cmd, name = sys.argv[1], sys.argv[2]
    # the test radios come from benchlib (tx_id / rx_id); gains are per-radio, resolved by serial in benchlib.GAIN.
    serials = opt("--serials", "%s,%s" % (_B.tx_id(), _B.rx_id())).split(",")
    runs = int(opt("--runs", "3" if cmd == "record" else "1"))
    if cmd == "record":
        scen = opt("--scenario", name if name in RX_ARMS else ("rx" if name == "dmr_rx" else "tx"))
        if scen not in SCENARIOS:
            print(f"unknown --scenario {scen!r}; expected one of {SCENARIOS}")
            return 2
        return do_record(name, serials, runs, scen)
    if cmd == "check":
        # --prove <known-bad.bin>: flash a build KNOWN to carry the bug, run the check, and require
        # it to FAIL. The verdict is INVERTED — a guard that has never been demonstrated to reject a
        # real regression is not a guard, it is a green tick. The bands are widened to stop the check
        # flapping, and generous bands are exactly the ones that quietly stop discriminating; this is
        # the only thing that catches that.
        bad = opt("--prove", "")
        if bad:
            want = stamp_of_bin(bad)
            if not want or want.endswith("*"):
                print(f"REFUSING: {bad} stamp {want!r} — dirty or unreadable.")
                return 1
            print(f"PROVE MODE: flashing KNOWN-BAD {bad} ({want}); the check MUST fail.\n")
            for s in serials:
                if flash(bad, s, want) != want:
                    print(f"VOID: could not flash {s} to {want}")
                    return 1
            rc = do_check(name, serials, runs)
            print("\n" + "=" * 78)
            if rc != 0:
                print(f"✅ PROVEN: the golden REJECTED the known-bad build {want}.")
                print("   The bands discriminate. Re-flash a good build before further testing.")
                return 0
            print(f"⛔ NOT PROVEN: the golden PASSED the known-bad build {want}.")
            print("   The bands are too wide to catch a regression that is known to be present —")
            print("   tighten them (start with sub500_frac and median_gap_us) and re-prove.")
            return 1
        return do_check(name, serials, runs)
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
