"""ivlease — prove the v3 over counter never re-issues an IV_0 across a REBOOT.

Why: v3 keys every superframe from HKDF(seed, slot, IV_sf) with IV_0 = role<<31 | over<<12. A RAM-only `over` would
make the first over after every boot re-use the previous boot's first keystream (a two-time pad), so a lease is
persisted in flash (v3lease_store.inc.c over crypto-core's iv_lease, host-proven by test_iv_lease). The host test
proves the logic against a flash model; this proves the real flash, the boot-time load and the TX chokepoint, which no
host test can reach (path D, R-P1).

WHAT ONE CYCLE DOES (TX radio only; the RX is not needed):
  1. read `dmr2 role` (v3 is the only codec)
     -> role, over, lease-hi, lease-fail;
  2. key ONE short encrypted v3 over (`dmr2 tx d<secs>`) — the TX chokepoint draws the IV_0;
  3. read again: `over` must have advanced by exactly one (one draw per key-down, none from the RX arm);
  4. soft-reset (_common.reboot) and read again: the radio must resume AT the persisted lease-hi —
     ABOVE every over index it has used — with the role unchanged.
PASS = every over index used across all cycles is distinct, every reboot resumed above all of them, the role survived,
and lease-fail stayed 0. A build without the persisted lease fails step 4 on the first cycle (it resumes at over=0).

Keys the PA (short encrypted overs) into the standing dummy-load configuration (R-B5). The firmware persists the lease
in the TX radio's flash; the recipe soft-resets that radio once per cycle.

Args: n=3 (reboot cycles)  secs=3 (TX hold per over)
"""
import os, re, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C

RX_REQUIRED = False

ROLE = re.compile(r"dmr2 role = (\d).*?over=(\d+) lease-hi=(\d+) lease-fail=(\d+)", re.S)


def _role(B, sid, ctx, tag):
    # The reply is one line but the read can close early (seen right after a reboot: cut at "the two
    # rad"), so wait for an idle gap and retry once before calling it a failure.
    for _ in range(2):
        out = B.mon(sid, "dmr2 role", read_secs=10, idle_gap=3.0) or ""
        m = ROLE.search(out)
        if m:
            break
    if not m:
        raise B.BenchError("%s: `dmr2 role` did not report over/lease-hi (an older build?):\n%s"
                           % (tag, out[-400:]))
    r = dict(role=int(m.group(1)), over=int(m.group(2)), hi=int(m.group(3)), fail=int(m.group(4)))
    ctx.log("    %-22s role=%d over=%d lease-hi=%d lease-fail=%d" % (tag, r["role"], r["over"], r["hi"], r["fail"]))
    return r


def run(ctx, args):
    import benchctl as B
    import benchlib as BL
    n    = max(1, min(10, int(args.get("n", "3"))))
    secs = max(2, min(10, int(args.get("secs", "3"))))
    tx   = BL.tx_id()
    used, bad = [], []
    for i in range(1, n + 1):
        ctx.log("  cycle %d/%d on %s" % (i, n, tx))
        a = _role(B, tx, ctx, "before key:")
        B.mon(tx, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=8.0)
        b = _role(B, tx, ctx, "after key:")
        if b["over"] != a["over"] + 1:
            bad.append("cycle %d: one key-down moved over %d -> %d (expected exactly +1)" % (i, a["over"], b["over"]))
        used.append(a["over"])                    # the index this key-down drew
        C.reboot(tx, ctx)
        c = _role(B, tx, ctx, "after reboot:")
        if c["over"] <= max(used):
            bad.append("cycle %d: REBOOT RESUMED AT over=%d but over %d was already used — IV_0 REUSE"
                       % (i, c["over"], max(used)))
        if c["over"] != b["hi"]:
            bad.append("cycle %d: resumed at over=%d, expected the persisted lease-hi %d" % (i, c["over"], b["hi"]))
        if c["role"] != b["role"]:
            bad.append("cycle %d: role %d did not survive the reboot (now %d)" % (i, b["role"], c["role"]))
        if b["fail"]:   # RAM counter: read it BEFORE the reboot clears it
            bad.append("cycle %d: lease-fail=%d after the key-down (a lease did not persist, E-0602)" % (i, b["fail"]))
    if len(set(used)) != len(used):
        bad.append("over indices repeated across cycles: %s" % used)
    ctx.log("  over indices drawn across %d reboot cycles: %s (IV_0 = role<<31 | over<<12)" % (n, used))
    if bad:
        for m in bad:
            ctx.log("  ✗ " + m)
        ctx.log("  VERDICT: FAIL — the v3 over counter is not reboot-safe on this build")
        return 1
    ctx.log("  VERDICT: PASS — %d key-downs, %d reboots: every IV_0 distinct, every reboot resumed above "
            "all used indices, role kept, lease-fail 0" % (n, n))
    return 0
