"""accept — is a radio we have never run fit to use? Per-unit acceptance of a NEW unit, against the bench's reference radio.

Why: the RX and TX must work correctly on every unit and variant, and a hardware-variant defect (an AT1846N-only
write on an AT1846S) reads like a "per-unit VCO fault". A new unit can differ from both bench radios in its factory
record (region, Turbo, RF chip), its calibration (coverage, 'f' mark, rows, codec gains) and its own RF. This runs every
trusted instrument, in order, foundation first (R-P4), and says which parts of THIS unit are proven and which are not.

STAGES (each one is an existing instrument — R-S5; nothing here measures anything itself):
  1 IDENTITY + RECORD + CAL (no RF) — `id`, `rf cal` on the unit: build, region record, Turbo, RF chip, per-level calibration
    coverage (cal_level_ok itself), cal flags. The unit's cal image is saved (cal_<serial>.bin, `flash read`) so it can join
    firmware/monitor/tests/testdata/cal and be checked against stock by `make calhost`.
    FLAGS (not failures — things only host tests have proven on this bench): AT1846N chip · a record that is not region 0
    (informational under the region-0 policy; a stored Turbo byte of 0 is not a flag: stock sets it at boot) ·
    a level with NO calibration in a band · trim invalid ·
    no 'f' mark · default squelch rows · codec gains other than 04/08/0C.
  2 TX — `txcarrier` (TinySA, the frequency authority) keying a REAL over (`dmr2 tx`) at Low on a frequency near each calibrated band's low edge, middle
    and high edge, inside this unit's own Low/Mid/High coverage. Reports ppm per frequency; |ppm| > 2.5 is flagged.
  3 RX — `hrfsens` (the HackRF replaying a real DMR call into BOTH radios at once): this unit vs the reference, same signal.
  4 LINK — `qualify` with the unit as the SENDER, then with the unit as the RECEIVER (roles swapped in-process, restored after).

Args: unit=tx|rx (which bench role is the NEW radio; default tx)  stages=1,2,3,4  n=3 (qualify calls per direction)
      gains=<hrfsens gains, default its own>  tx_pwr=low
Output: run.log summary table + accept_<serial>.json (every stage's numbers and flags). Keys the PA in stages 2 and 4
(dummy load). Exit 1 when stage 1 is VOID or a stage FAILED (stage_failures); the flags alone never fail a run.
"""
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

COV_RE = re.compile(r"cal coverage \(MHz, cal_level_ok\):\s*L=(\S+)\s+M=(\S+)\s+H=(\S+)\s+T=(\S+)")
FLAGS_RE = re.compile(r"cal flags: 0x7a mark (.+?)\s+trim (\S+).*?sql rows VHF (\S+) UHF (\S+)\s+codec gains (\S+)")
REC_RE = re.compile(r"record says region (\d+).*?Turbo (allowed|NOT allowed)")
CHIP_RE = re.compile(r"RF chip \(NAND 0x02FA0120\) = (AT1846\w)")
BANK_RE = re.compile(r"active bank=([AB]) @0x([0-9a-fA-F]+)")
POL_RE = re.compile(r"REGION 0 \(TX (\d+)-(\d+) / (\d+)-(\d+) kHz\)")
OFF_RE = re.compile(r"(\d+) kHz -> carrier offset ([+-]?\d+) Hz\s+\(([+-]?[\d.]+) ppm\)")
PPM_FLAG = 2.5
# How much more HackRF gain the unit may need than the reference before stage 3 FAILS it: one coarse step of hrfsens'
# default ladder (40,30,20 are 10 dB apart). The two bench radios measure EQUAL on the same source (n=4), so a 10 dB
# gap is a real receiver deficit, not ladder granularity.
RX_WORSE_DB = 10


def ranges(text):
    """'136-174,400-520' -> [(136,174),(400,520)]; 'none' -> []."""
    out = []
    for part in ("" if text == "none" else text).split(","):
        if "-" in part:
            a, b = part.split("-", 1)
            out.append((int(a), int(b)))
    return out


def probe_freqs(cov_lmh, policy):
    """Three TX test frequencies (kHz) per band: 0.5 MHz inside each edge and the middle, inside the INTERSECTION of
    Low/Mid/High coverage AND the region-0 policy window (MHz pairs) — exactly where the key-up gate allows a key."""
    def inter(a, b):
        return [(max(x0, y0), min(x1, y1)) for x0, x1 in a for y0, y1 in b if max(x0, y0) <= min(x1, y1)]
    both = inter(inter(inter(cov_lmh[0], cov_lmh[1]), cov_lmh[2]), policy)
    out = []
    for lo, hi in both:
        if hi - lo < 2:
            continue
        out += [lo * 1000 + 500, ((lo + hi) // 2) * 1000, hi * 1000 - 500]
    return out


def stage_failures(stages):
    """The stages that FAILED (not the informational flags): stage 2 rc != 0, a probe frequency with no reading or a
    carrier beyond PPM_FLAG, stage 3 rc != 0 or the unit worse than the reference, stage 4 any direction's qualify
    rc != 0. run() returns 1 when this is non-empty, so an off-frequency, VOID-RX or link-failed unit cannot exit "ok"."""
    out = []
    s2 = stages.get("2")
    if s2 is not None and (s2.get("rc") or s2.get("missing")):
        out.append("2 TX (rc %s, no reading at %s)" % (s2.get("rc"), s2.get("missing") or "-"))
    off = [(k, ppm) for k, _hz, ppm in (s2 or {}).get("offsets", []) if abs(ppm) > PPM_FLAG]
    if off:
        out.append("2 TX off frequency (%s)" % ", ".join("%d kHz %+.2f ppm" % x for x in off))
    s3 = stages.get("3")
    if s3 is not None and s3.get("rc"):
        out.append("3 RX (rc %s)" % s3.get("rc"))
    if s3 is not None and not s3.get("rc"):
        # hrfsens' rc is 1 only when NEITHER radio delivered: judge the UNIT against the reference here
        u, r = s3.get("unit_lowest", "missing"), s3.get("ref_lowest", "missing")
        if u == "missing" or r == "missing":
            out.append("3 RX (no per-radio result from hrfsens)")
        elif s3.get("leak"):
            out.append("3 RX (control leaked: something delivered with the HackRF OFF)")
        elif u is None:
            out.append("3 RX (unit delivered at NO gain; reference lowest -x %s)" % r)
        elif r is not None and u - r > RX_WORSE_DB:
            out.append("3 RX (unit needs -x %d, reference -x %d: > %d dB worse)" % (u, r, RX_WORSE_DB))
    for label, rc in sorted((stages.get("4") or {}).items()):
        if rc:
            out.append("4 LINK %s (qualify rc %s)" % (label, rc))
    return out


def selftest():
    """The parsers and the probe-frequency rule, on the real `rf cal` text of one bench radio and on a narrower unit."""
    ok = True
    t = ("  RF chip (NAND 0x02FA0120) = AT1846S  [ff ff ff ff ff]\n"
         "  factory variant (NAND 0x02fa0000): record says region 0  Turbo allowed\n"
         "  CICADA policy REGION 0 (TX 136000-174000 / 400000-480000 kHz) where calibrated;  refused keys=0\n"
         "  cal coverage (MHz, cal_level_ok): L=136-174,400-520 M=136-174,400-520 H=136-174,400-520 T=136-174,400-520\n"
         "  cal flags: 0x7a mark 'f'  trim valid  sql rows VHF own UHF own  codec gains 04/08/0C\n")
    m = COV_RE.search(t); f = FLAGS_RE.search(t); r = REC_RE.search(t); c = CHIP_RE.search(t)
    p = POL_RE.search(t)
    ok &= bool(m and f and r and c and p)
    cov = [ranges(m.group(i)) for i in range(1, 5)]
    pol = [(int(p.group(1)) // 1000, int(p.group(2)) // 1000), (int(p.group(3)) // 1000, int(p.group(4)) // 1000)]
    ok &= cov[0] == [(136, 174), (400, 520)] and pol == [(136, 174), (400, 480)]
    # the policy trims the cal's 400-520 to 400-480: no probe may land where the key-up gate refuses (E-0306)
    ok &= probe_freqs(cov[:3], pol) == [136500, 155000, 173500, 400500, 440000, 479500]
    # a unit whose High is calibrated only 400-450: probes stay inside it
    ok &= probe_freqs([[(400, 520)], [(400, 520)], [(400, 450)]], pol) == [400500, 425000, 449500]
    ok &= probe_freqs([[(136, 174)], [], [(136, 174)]], pol) == []     # Mid uncalibrated -> no key allowed anywhere
    ok &= ranges("none") == []
    b = BANK_RE.search("  active bank=B @0x02f80000  (NAND ECC flag")
    ok &= bool(b) and b.group(1) == "B" and int(b.group(2), 16) == 0x02F80000   # a radio can run on bank B
    # case-insensitive: the firmware prints the codec gains in lower case
    ok &= FLAGS_RE.search(t.replace("04/08/0C", "04/08/0c")).group(5).upper() == "04/08/0C"
    o = OFF_RE.search("16:48:05   145500 kHz -> carrier offset +215 Hz  (+1.48 ppm)  [centroid +229]")
    ok &= bool(o) and o.group(3) == "+1.48"
    # the verdict: a failed stage makes the run fail; informational flags alone do not
    g3 = {"rc": 0, "unit_lowest": 10, "ref_lowest": 5, "leak": False}
    ok &= stage_failures({"2": {"rc": 0, "missing": []}, "3": g3, "4": {"unit sends": 0, "unit receives": 0}}) == []
    # a deaf unit beside a good reference (hrfsens rc 0), a much worse unit, a control leak, no result: all FAIL
    ok &= len(stage_failures({"3": dict(g3, unit_lowest=None)})) == 1
    ok &= len(stage_failures({"3": dict(g3, unit_lowest=20, ref_lowest=5)})) == 1
    ok &= len(stage_failures({"3": dict(g3, leak=True)})) == 1
    ok &= len(stage_failures({"3": {"rc": 0}})) == 1
    ok &= len(stage_failures({"2": {"rc": 1, "missing": []}})) == 1
    ok &= len(stage_failures({"2": {"rc": 0, "missing": [440000]}})) == 1
    ok &= len(stage_failures({"3": {"rc": 1}})) == 1
    ok &= len(stage_failures({"4": {"unit sends": 0, "unit receives": 1}})) == 1
    ok &= stage_failures({}) == []
    ok &= len(stage_failures({"2": {"rc": 0, "missing": [], "offsets": [(440000, 1200, 2.73)]}})) == 1
    ok &= stage_failures({"2": {"rc": 0, "missing": [], "offsets": [(440000, 600, 1.36)]}}) == []
    print("accept selftest:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


def run(ctx, args):
    import benchctl as B
    unit_role = str(args.get("unit", "tx")).lower()
    if unit_role not in ("tx", "rx"):
        ctx.log("unit= must be tx or rx"); return 1
    unit = B.TX_ID if unit_role == "tx" else B.RX_ID
    ref = B.RX_ID if unit_role == "tx" else B.TX_ID
    stages = [s.strip() for s in str(args.get("stages", "1,2,3,4")).split(",") if s.strip()]
    rep = {"unit": unit, "ref": ref, "flags": [], "stages": {}}
    flags = rep["flags"]

    def flag(msg):
        flags.append(msg); ctx.log("  ⚑ " + msg)

    # ---- 1: identity, record, calibration -------------------------------------------------------------------------
    cov = pol = None
    if "1" in stages:
        ctx.log("── 1 IDENTITY + RECORD + CAL (%s, no RF) ──" % unit)
        txt = (B.mon(unit, "id", read_secs=12) or "") + "\n" + (B.mon(unit, "rf cal", read_secs=20) or "")   # one command per call: B.mon does not split on ";"
        with open(ctx.artifact("rfcal_%s.txt" % unit), "w") as f:
            f.write(txt)
        b = re.search(r"build (\S+)", txt); m = COV_RE.search(txt); fl = FLAGS_RE.search(txt)
        r = REC_RE.search(txt); c = CHIP_RE.search(txt); p = POL_RE.search(txt)
        if not (b and m and fl and r and c and p):
            ctx.log("  ⛔ VOID: `rf cal` did not print the record / chip / coverage / flags lines (build too old?)"); return 1
        cov = [ranges(m.group(i)) for i in range(1, 5)]
        pol = [(int(p.group(1)) // 1000, int(p.group(2)) // 1000), (int(p.group(3)) // 1000, int(p.group(4)) // 1000)]
        s1 = {"build": b.group(1), "region": int(r.group(1)), "turbo": r.group(2) == "allowed", "chip": c.group(1),
              "coverage": dict(zip("LMHT", cov)), "mark": fl.group(1), "trim": fl.group(2),
              "rows": [fl.group(3), fl.group(4)], "codec": fl.group(5)}
        rep["stages"]["1"] = s1
        ctx.log("  build %s · region record %d · Turbo %s · %s" % (s1["build"], s1["region"],
                "allowed" if s1["turbo"] else "NOT allowed", s1["chip"]))
        ctx.log("  coverage L=%s M=%s H=%s T=%s" % tuple(m.group(i) for i in range(1, 5)))
        if s1["chip"] != "AT1846S":
            flag("RF chip %s: the AT1846N arms (0x0F, 0x13, PLL repair) run on this unit — the TX/RX stages below are their proof" % s1["chip"])
        if s1["region"] != 0 or not s1["turbo"]:
            flag("factory record region %d / Turbo %s: informational (CICADA runs region 0; Turbo where calibrated)"
                 % (s1["region"], "allowed" if s1["turbo"] else "withheld"))
        for lv, nm in zip(cov, ("Low", "Mid", "High", "Turbo")):
            for blo, bhi, bn in ((136, 174, "VHF"), (400, 520, "UHF")):
                if not any(a <= bhi and b2 >= blo for a, b2 in lv):
                    flag("%s has NO calibration in %s — that band cannot key%s" % (nm, bn, " at Turbo" if nm == "Turbo" else ""))
        if s1["trim"] != "valid":
            flag("reference trim INVALID -> neutral 2048 (frequency error expected)")
        if "absent" in s1["mark"]:
            flag("no 'f' mark at cal 0x108: SCT 0x7a sends 00 6E as stock does")
        if "default" in s1["rows"]:
            flag("squelch row(s) default (first byte > 200): stock's 0x3C row in use")
        if s1["codec"].upper() != "04/08/0C":                 # the firmware prints hex lower-case
            flag("DMR codec gains %s differ from both bench units (04/08/0C)" % s1["codec"])
        # the ACTIVE bank (stock's picker, as `rf cal` reports it): A 0x02F60000 or B 0x02F80000. Never assume bank A:
        # a radio running on bank B still holds a stale bank A.
        bk = BANK_RE.search(txt)
        base = int(bk.group(2), 16) if bk else 0
        if base not in (0x02F60000, 0x02F80000):
            flag("active cal bank not reported by `rf cal` — cal image not saved"); base = 0
        img = b""
        untrusted = []   # reads the firmware marked NOT TRUSTWORTHY (uncorrectable ECC / OIP timeout)
        for off, n in (((0x000, 0x200), (0x200, 0x200), (0x400, 0x200), (0x600, 0x20)) if base else ()):
            d = B.mon(unit, "flash read 0x%x 0x%x" % (base + off, n), read_secs=12) or ""
            if "NOT TRUSTWORTHY" in d:
                untrusted.append("0x%x" % (base + off))
            for ln in d.replace("\r", "\n").split("\n"):
                mm = re.match(r"\s*([0-9a-f]{8}): ((?:[0-9a-f]{2} ?)+)", ln)
                if mm and int(mm.group(1), 16) == base + len(img):
                    img += bytes.fromhex(mm.group(2).replace(" ", ""))
        if untrusted:
            flag("cal image read NOT TRUSTWORTHY at %s (bad ECC or a page-load timeout: stale bytes) — not saved" % ", ".join(untrusted))
        elif len(img) == 0x620:
            with open(ctx.artifact("cal_%s.bin" % unit), "wb") as f:
                f.write(img)
            ctx.log("  cal image saved: cal_%s.bin (0x620 B, active bank %s) — add to firmware/monitor/tests/testdata/cal for `make calhost`"
                    % (unit, bk.group(1)))
        else:
            flag("cal image read incomplete (%d of 1568 bytes) — not saved" % len(img))

    # ---- 2: TX ----------------------------------------------------------------------------------------------------
    if "2" in stages:
        ctx.log("── 2 TX (%s keyed at %s into the dummy load; TinySA) ──" % (unit, args.get("tx_pwr", "low")))
        freqs = probe_freqs(cov[:3], pol) if cov else [145500, 440000]
        if not cov:
            flag("stage 1 not run: TX probes %s are NOT checked against this unit's calibration coverage" % freqs)
        tc = B.load_recipe("txcarrier")
        logp = ctx.artifact("run.log")
        before = os.path.getsize(logp) if os.path.exists(logp) else 0
        # Key a REAL over (`dmr2 tx`), not txcarrier's default `dmr2 ber` SCT debug generator: the generator sometimes
        # holds a DC level, so its carrier lands at one of two spots per key (370 Hz apart on one radio, ~16 kHz on
        # another, pattern-dependent: 0x0b -16, 0x09 -15.5, 0x02 -8 kHz), while real overs land 10/10 within ±0.5 kHz.
        # Acceptance judges what the radio transmits, so it measures the over path.
        rc = tc.run(ctx, {"freqs": ",".join(str(k) for k in freqs), "pwr": args.get("tx_pwr", "low"), "who": unit_role,
                          "keycmd": "dmr2 tx d8"})
        with open(logp) as f:
            f.seek(before); logtxt = f.read()
        res = [(int(a), int(b2), float(c2)) for a, b2, c2 in OFF_RE.findall(logtxt)]
        missing = sorted(set(freqs) - {k for k, _, _ in res})
        rep["stages"]["2"] = {"rc": rc, "freqs": freqs, "offsets": res, "missing": missing}
        for k, hz, ppm in res:
            if abs(ppm) > PPM_FLAG:
                flag("TX %d kHz carrier %+.2f ppm (> %.1f)" % (k, ppm, PPM_FLAG))
        if rc or missing:
            flag("TX stage incomplete (rc %s, no reading at %s)" % (rc, missing or "-"))

    # ---- 3: RX ----------------------------------------------------------------------------------------------------
    if "3" in stages:
        ctx.log("── 3 RX (HackRF replay into both radios; this unit vs the reference) ──")
        hs = B.load_recipe("hrfsens")
        a = {}
        if args.get("gains"):
            a["gains"] = args["gains"]
        rc = hs.run(ctx, a)
        rep["stages"]["3"] = {"rc": rc}
        if hs.LAST:                                   # the per-radio verdict stage_failures judges
            rep["stages"]["3"].update(unit_lowest=hs.LAST["lowest"].get(unit, "missing"),
                                      ref_lowest=hs.LAST["lowest"].get(ref, "missing"), leak=hs.LAST["leak"])
        if rc:
            flag("RX stage rc %s — read hrfsens' table in run.log" % rc)

    # ---- 4: LINK both directions ----------------------------------------------------------------------------------
    if "4" in stages:
        q = B.load_recipe("qualify")
        n = str(args.get("n", "3"))
        res4 = {}
        for label, snd in (("unit sends", unit), ("unit receives", ref)):
            ctx.log("── 4 LINK: %s (%s -> %s) ──" % (label, snd, unit if snd == ref else ref))
            saved = (B.TX_ID, B.RX_ID)
            try:
                if B.TX_ID != snd:
                    B.TX_ID, B.RX_ID = B.RX_ID, B.TX_ID
                res4[label] = q.run(ctx, {"n": n})
            finally:
                B.TX_ID, B.RX_ID = saved
            if res4[label]:
                flag("LINK %s: qualify rc %s" % (label, res4[label]))
        rep["stages"]["4"] = res4

    with open(ctx.artifact("accept_%s.json" % unit), "w") as f:
        json.dump(rep, f, indent=2)
    ctx.log("── ACCEPT %s vs %s: stages %s · %d flag(s)%s ──" % (unit, ref, ",".join(stages), len(flags),
            "" if flags else " — nothing outside what this bench has proven"))
    for x in flags:
        ctx.log("   ⚑ " + x)
    bad = stage_failures(rep["stages"])
    if bad:
        ctx.log("── ACCEPT FAILED: %s ──" % "; ".join(bad))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else 0)
