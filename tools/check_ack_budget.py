#!/usr/bin/env python3
"""check_ack_budget — ONE SCT ack-wait budget, and it must be stock's.

Every stock SCT sender ends in the same dispatch call with a budget of 200 — the codec relay helper, the LOCAL_TONE
sender and the rest of that family (D878). Budgets chosen per call site drift into guesses (an arm table at 120, init at
45, the LOCAL_TONE drain at 8 — 25x tighter than stock), and the same failure then keeps resurfacing somewhere new:
E-0102 on the codec pair (fixed by raising that path to stock's 200), MIXED answered/silent across the 91 boot init
packets, a LOCAL_TONE rejection during rapid tune sequences. A budget that differs per call site is a guess per call
site.

A longer budget costs NOTHING on a healthy write: the drain returns as soon as RDY drops. It spends
time only where a reply is genuinely missing, which is exactly when waiting is the right thing to do.

WHAT IT CHECKS
  1. SCT_ACK_MS exists and equals stock's 200;
  2. no sct_wait_drain()/sct_wait_drain_f() call site passes a NUMERIC wait_ms — every one must use
     the shared constant, so a new call site cannot quietly reintroduce a guess.

  3. A NAK IS RE-DRIVEN, NOT DROPPED. The trunk's observer clears `staged`/`force` on the SEND, before the reply, so
     hw_converge_locked's failure branch must RE-ARM the intent (`st->stage = sendv; st->staged = 2;  (2 = a re-armed
     refusal) st->known = 0;`), multi-byte records must stay dirty on a NAK, and FREQ must NOT be re-driven (rf_tune
     idles 0x30 — inside a TX arm that un-keys the over).
  4. hw_field_apply returns on SCT_W_SUPPRESSED BEFORE the ack wait (nothing aired, nothing to wait for).

Prove it: `python3 check_ack_budget.py --selftest` reintroduces a literal budget and requires a fail.
Order-only prerequisite of the build, like the other gates.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
# stock's dispatch budget: 200 (D878).
# Note: WHAT IS PROVEN vs ASSERTED, because this number is gated and must not be overclaimed:
#   PROVEN  — stock's dispatch consumes that argument as a POLL COUNT, one delay per iteration. So 200 is 200 polls,
#             not a raw duration.
#   ASSERTED— that each poll is ONE MILLISECOND. That comes from the comment in codec_wr_p_at ("up to 200
#             one-millisecond polls"), not from the RE: stock's delay routine does not decompile cleanly, so the unit
#             could not be confirmed from the image.
# It does not change the decision either way: SCT_ACK_MS is a CEILING, the drain returns as soon as RDY drops, and a
# more generous ceiling than stock's costs nothing on a healthy write while helping on a slow one (45 -> 200 fixed the
# codec path's E-0102). But the gate asserts what it can defend: this pins the firmware's single budget, and cites stock
# as its source.
STOCK_MS = 200
DEF = re.compile(r"#define\s+SCT_ACK_MS\s+(\d+)")
CALL = re.compile(r"sct_wait_drain(?:_f)?\(\s*([^,]+),\s*([^,]+),")


def sources():
    out = {}
    for f in fwsrc.names():
        if f.endswith(".inc.c"):
            with open(fwsrc.path(f), encoding="utf-8", errors="replace") as fh:
                out[f] = fh.read()
    return out


def check(src):
    bad = []
    blob = "\n".join(src.values())

    m = DEF.search(blob)
    if not m:
        bad.append("SCT_ACK_MS is not defined — the shared ack budget is gone")
    elif int(m.group(1)) != STOCK_MS:
        bad.append("SCT_ACK_MS = %s, expected %d — stock's sct_hpi_dispatch poll count. Do not "
                   "retune without re-deriving from the image; guessed budgets let three fixed defects "
                   "each resurfaced." % (m.group(1), STOCK_MS))

    for fname, text in sorted(src.items()):
        for i, line in enumerate(text.splitlines(), 1):
            if line.lstrip().startswith(("*", "/*", "//")):
                continue
            for c in CALL.finditer(line):
                budget = c.group(2).strip()
                if re.fullmatch(r"\d+|0[xX][0-9a-fA-F]+", budget):
                    bad.append("%s:%d passes a LITERAL ack budget (%s) — use SCT_ACK_MS. "
                               "Six different guessed budgets let three fixed defects resurface."
                               % (fname, i, budget))
    eng = src.get("engine.inc.c", "")
    cv = re.search(r"static int hw_converge_locked\(void\)\{.*?\n\}", eng, re.S)
    if not cv:
        bad.append("hw_converge_locked() not found")
    else:
        body = cv.group(0)
        if not re.search(r"st->stage\s*=\s*sendv;\s*st->staged\s*=\s*2;\s*st->known\s*=\s*0;", body):
            bad.append("the converge does not RE-ARM a NAK'd field — the observer already cleared it on the "
                       "send, so a refused write is silently dropped and the give-up can never fire")
        if not re.search(r"else\s+if\s*\(\s*i\s*==\s*F_FREQ\s*\)\s*\{[^}]*st->staged\s*=\s*0;", body):
            bad.append("a FREQ that missed lock is re-driven by the converge — rf_tune idles 0x30 inside the TX arm")
        if not re.search(r"else\s+bp->dirty\s*=\s*1;", body):
            bad.append("a NAK'd 0x39/0x3d/0x7a record is cleared as sent instead of staying dirty")
    fa = re.search(r"static int hw_field_apply\(int fi, uint32_t v\)\{.*?\n\}", eng, re.S)
    if not fa:
        bad.append("hw_field_apply() not found")
    else:
        b = fa.group(0); sup = b.find("SCT_W_SUPPRESSED) return 1;"); w = b.find('sct_wait_drain("hwck"')
        if sup < 0 or w < 0 or sup > w:
            bad.append("hw_field_apply waits for a reply to a SUPPRESSED (never-aired) send")
    return bad


def selftest():
    src = sources()
    if check(src):
        print("selftest: the CURRENT tree already fails:")
        for b in check(src):
            print("   " + b)
        return 1
    rc = 0
    # (a) a new call site with a guessed budget
    a = dict(src)
    k = "sct.inc.c"
    a[k] = a[k] + '\nstatic void _probe(void){ (void)sct_wait_drain("probe", 45, 8, 0); }\n'
    if check(a):
        print("  caught: a new call site passing a literal budget")
    else:
        print("  MISSED: a new call site passing a literal budget"); rc = 1
    # (b) the constant retuned away from stock
    b = dict(src)
    b[k] = b[k].replace("#define SCT_ACK_MS 200", "#define SCT_ACK_MS 45", 1)
    if check(b):
        print("  caught: SCT_ACK_MS retuned away from stock's 200")
    else:
        print("  MISSED: SCT_ACK_MS retuned away from stock's 200"); rc = 1
    for name, f, old, new in [
        ("converge drops a NAK'd field", "engine.inc.c",
         "st->stage = sendv; st->staged = 2; st->known = 0;", "(void)0;"),
        ("converge re-drives a FREQ that missed lock", "engine.inc.c",
         "} else if(i == F_FREQ){", "} else if(0){"),
        ("NAK'd byte record cleared as sent", "engine.inc.c",
         "else                                             bp->dirty = 1;", "else bp->dirty = 0;"),
        ("waits on a suppressed send", "engine.inc.c",
         "if(sr & (int)SCT_W_SUPPRESSED) return 1;", "(void)sr;"),
    ]:
        m = dict(src)
        if old not in m[f]:
            print("  SELFTEST BROKEN: %r not in %s" % (old, f)); rc = 1; continue
        m[f] = m[f].replace(old, new, 1)
        if check(m): print("  caught: %s" % name)
        else:        print("  MISSED: %s" % name); rc = 1
    print("selftest: %s" % ("PASS" if rc == 0 else "FAIL"))
    return rc


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad = check(sources())
    if bad:
        print("check_ack_budget FAILED:")
        for b in bad:
            print("   " + b)
        return 1
    n = sum(len(CALL.findall(t)) for t in sources().values())
    print("ack budget: ONE constant SCT_ACK_MS=%d (stock's sct_hpi_dispatch poll count; the ms-per-"
          "poll unit is asserted, not proven — see the header) across %d drain call site(s); no "
          "literals" % (STOCK_MS, n))
    return 0


if __name__ == "__main__":
    sys.exit(main())
