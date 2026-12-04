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

THE MATRIX (who=all — N-radio nets, Stage 7 "ivmatrix"): every member of the bench does the cycle above, and each
draw is recorded as (sender, over), where the sender is the DMR ID the radio's own key derivation used for that over
(`dmr2 stat` voice-key: tx-sender=). In a net of N radios two members can draw the same IV_0 (role is one bit), and the
voice key is kept apart by the sender's DMR ID in the KDF (design D, "AESFH/keys/v2"‖sender). So the property proven is:
every (sender, IV_0) distinct across members x overs x reboots — per sender every over distinct and every reboot resumed
above them, the sender equal to the radio's DMR ID (`dmrid`), and no two members sharing a DMR ID. A key-down that draws
two IVs (#110) is recorded as two draws and noted; who=tx keeps the strict one-draw check.

Args: who=tx|all (default tx)  n=3 (reboot cycles per radio)  secs=3 (TX hold per over)
"""
import os, re, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
if __name__ == "__main__":                       # the offline --selftest from the REPO layout (joinota's convention)
    _here = os.path.dirname(os.path.abspath(__file__))
    sys.path[1:1] = [os.path.dirname(_here), os.path.join(os.path.dirname(os.path.dirname(_here)), "tools")]
import _common as C

RX_REQUIRED = False
ALL_MEMBERS = lambda args: args.get("who", "tx") == "all"   # the matrix drives every member: all must be prepared + proven safe

ROLE = re.compile(r"dmr2 role = (\d).*?over=(\d+) lease-hi=(\d+) lease-fail=(\d+)", re.S)
SENDER = re.compile(r"voice-key: tx-sender=(\d+)")     # `dmr2 stat`: the DMR ID the TX key derivation used
SRC_ID = re.compile(r"src ID\s+(\d+)")                   # `dmrid`: the radio's DMR ID (benchctl.DMRID_RE's shape)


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


def _sender(B, sid, ctx, tag):
    """The DMR ID this radio's TX key derivation used for its last over (`dmr2 stat` voice-key: tx-sender=)."""
    for _ in range(2):
        m = SENDER.search(B.mon(sid, "dmr2 stat", read_secs=12, idle_gap=3.0) or "")
        if m:
            ctx.log("    %-22s tx-sender=%s" % (tag, m.group(1)))
            return int(m.group(1))
    raise B.BenchError("%s: `dmr2 stat` did not report voice-key: tx-sender= (a build before the v2 voice key?)" % tag)


def _dmrid(B, sid):
    m = SRC_ID.search(B.mon(sid, "dmrid", read_secs=8) or "")
    return int(m.group(1)) if m else None


def cycle_verdict(c, strict):
    """One key-down + reboot cycle -> [problem]. c: before/after/resumed (dmr2 role reads), sender (tx-sender after the
    key-down), dmrid (the radio's own). strict: exactly one draw per key-down (who=tx); else >= 1 (the matrix, #110)."""
    bad, a, b, r = [], c["before"], c["after"], c["resumed"]
    drawn = b["over"] - a["over"]
    if drawn < 1:
        bad.append("%s cycle %d: the key-down drew no IV (over %d -> %d)" % (c["tag"], c["i"], a["over"], b["over"]))
    elif strict and drawn != 1:
        bad.append("%s cycle %d: one key-down moved over %d -> %d (expected exactly +1)" % (c["tag"], c["i"], a["over"], b["over"]))
    if r["over"] <= b["over"] - 1:
        bad.append("%s cycle %d: REBOOT RESUMED AT over=%d but over %d was already used — IV_0 REUSE"
                   % (c["tag"], c["i"], r["over"], b["over"] - 1))
    if r["over"] != b["hi"]:
        bad.append("%s cycle %d: resumed at over=%d, expected the persisted lease-hi %d" % (c["tag"], c["i"], r["over"], b["hi"]))
    if r["role"] != b["role"]:
        bad.append("%s cycle %d: role %d did not survive the reboot (now %d)" % (c["tag"], c["i"], b["role"], r["role"]))
    if b["fail"]:   # RAM counter: read BEFORE the reboot clears it
        bad.append("%s cycle %d: lease-fail=%d after the key-down (a lease did not persist, E-0602)" % (c["tag"], c["i"], b["fail"]))
    if c.get("sender") is not None and c.get("dmrid") is not None and c["sender"] != c["dmrid"]:
        bad.append("%s cycle %d: the over was keyed for sender %d but the radio's DMR ID is %d" % (c["tag"], c["i"], c["sender"], c["dmrid"]))
    return bad


def matrix_verdict(cycles, strict):
    """Every cycle of every radio -> (problems, draws, doubles). draws: every (sender, over) drawn; doubles: key-downs that
    drew more than one IV (#110). The matrix property: every (sender, over) distinct, and no two radios one sender."""
    bad, draws, doubles, by_radio = [], [], 0, {}
    for c in cycles:
        bad += cycle_verdict(c, strict)
        sender = c.get("sender") if c.get("sender") is not None else c["tag"]
        n = c["after"]["over"] - c["before"]["over"]
        doubles += 1 if n > 1 else 0
        draws += [(sender, o) for o in range(c["before"]["over"], c["after"]["over"])]
        by_radio.setdefault(c["tag"], set()).add(sender)
    seen = {}
    for d in draws:
        seen[d] = seen.get(d, 0) + 1
    rep = sorted(d for d, k in seen.items() if k > 1)
    if rep:
        bad.append("(sender, over) drawn more than once: %s — a two-time pad" % rep[:6])
    owners = {}
    for tag, ss in by_radio.items():
        if len(ss) > 1:
            bad.append("%s keyed under more than one sender ID: %s" % (tag, sorted(ss)))
        for s_ in ss:
            owners.setdefault(s_, set()).add(tag)
    for s_, tags in owners.items():
        if len(tags) > 1:
            bad.append("radios %s all key as sender %s — their equal IVs would share keystream" % (sorted(tags), s_))
    return bad, draws, doubles


def run(ctx, args):
    import benchctl as B
    import benchlib as BL
    who  = args.get("who", "tx")
    n    = max(1, min(10, int(args.get("n", "3"))))
    secs = max(2, min(10, int(args.get("secs", "3"))))
    if who not in ("tx", "all"):
        ctx.log("  ⛔ who=%s: tx (one radio, the strict lease proof) or all (the matrix)" % who); return 1
    radios = [("tx", BL.tx_id())] if who == "tx" else [(("tx", "rx")[i] if i < 2 else "m%d" % i, s)
                                                       for i, s in enumerate(C.members())]
    cycles = []
    for tag, sid in radios:
        dmrid = _dmrid(B, sid) if who == "all" else None
        if who == "all":
            ctx.log("  %s (%s): DMR ID %s" % (tag, sid, dmrid))
        for i in range(1, n + 1):
            ctx.log("  %s cycle %d/%d on %s" % (tag, i, n, sid))
            a = _role(B, sid, ctx, "before key:")
            B.mon(sid, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=8.0)
            b = _role(B, sid, ctx, "after key:")
            snd = _sender(B, sid, ctx, "after key:") if who == "all" else None
            C.reboot(sid, ctx)
            r = _role(B, sid, ctx, "after reboot:")
            cycles.append(dict(tag=tag, i=i, before=a, after=b, resumed=r, sender=snd, dmrid=dmrid))
    bad, draws, doubles = matrix_verdict(cycles, strict=(who == "tx"))
    if who == "tx":
        ctx.log("  over indices drawn across %d reboot cycles: %s (IV_0 = role<<31 | over<<12)" % (n, [o for _, o in draws]))
    else:
        for tag, sid in radios:
            mine = [d for c in cycles if c["tag"] == tag for d in
                    [(c["sender"], o) for o in range(c["before"]["over"], c["after"]["over"])]]
            ctx.log("  %s draws (sender, over): %s" % (tag, mine))
        ctx.log("  %d draws by %d radios; %d key-down(s) drew two IVs (#110 — distinct, noted)" % (len(draws), len(radios), doubles))
    if bad:
        for m in bad:
            ctx.log("  ✗ " + m)
        ctx.log("  VERDICT: FAIL — %s" % ("the v3 over counter is not reboot-safe on this build" if who == "tx"
                                          else "a (sender, IV_0) can repeat across the net"))
        return 1
    if who == "tx":
        ctx.log("  VERDICT: PASS — %d key-downs, %d reboots: every IV_0 distinct, every reboot resumed above "
                "all used indices, role kept, lease-fail 0" % (n, n))
    else:
        ctx.log("  VERDICT: PASS — %d radios x %d cycles: every (sender, IV_0) distinct (%d draws), every reboot resumed "
                "above its radio's used overs, each radio keyed as its own DMR ID, no two radios one sender" % (len(radios), n, len(draws)))
    return 0


def _selftest():
    """The verdict against the faults it exists to catch (R-C3), and the parsers on the firmware's own lines."""
    ok = True
    def check(c, what):
        nonlocal ok
        if not c:
            print("  FAIL %s" % what); ok = False
    def rd(over, hi, role=1, fail=0): return dict(role=role, over=over, hi=hi, fail=fail)
    def cyc(tag, i, o0, o1, res, sender, dmrid, hi=None, role_after=1, fail=0):
        return dict(tag=tag, i=i, before=rd(o0, o0), after=rd(o1, o1 if hi is None else hi, fail=fail),
                    resumed=rd(res, 0, role=role_after), sender=sender, dmrid=dmrid)
    good = [cyc("tx", 1, 10, 11, 11, 501, 501), cyc("tx", 2, 11, 12, 12, 501, 501),
            cyc("rx", 1, 10, 11, 11, 502, 502), cyc("rx", 2, 11, 13, 13, 502, 502)]   # equal IVs across radios, one #110 double
    bad, draws, dbl = matrix_verdict(good, strict=False)
    check(bad == [] and len(draws) == 5 and dbl == 1, "a healthy matrix passes, with equal IVs on two senders and one double (%s)" % bad)
    check(matrix_verdict(good[:2], strict=True)[0] == [], "a healthy single radio passes strict")
    check(matrix_verdict([good[3]], strict=True)[0] != [], "★ strict: a double draw fails who=tx (its exact contract)")
    for what, cs in (
            # disjoint overs, so ONLY the one-sender-per-radio rule can catch it (no (sender, over) repeats yet — the IVs
            # would collide later); with equal overs the repeat rule would catch it first and hide a broken check (R-C5)
            ("two radios keying as ONE sender", [good[0], cyc("rx", 1, 20, 21, 21, 501, 501)]),
            # a lease PERSISTED too low: it resumes exactly at lease-hi (that rule passes) and lease-hi was already used —
            # only the reuse rule sees it
            ("a reboot that resumes inside the used range", [cyc("tx", 1, 10, 11, 10, 501, 501, hi=10)]),
            ("a reboot that resumes away from lease-hi", [cyc("tx", 1, 10, 11, 14, 501, 501, hi=11)]),
            ("an over keyed for another sender than the radio's DMR ID", [cyc("tx", 1, 10, 11, 11, 777, 501)]),
            ("the same (sender, over) twice", [good[0], dict(good[1], before=rd(10, 10), after=rd(11, 11), resumed=rd(11, 0))]),
            ("a key-down that drew nothing", [cyc("tx", 1, 10, 10, 10, 501, 501)]),
            ("lease-fail after a key-down", [cyc("tx", 1, 10, 11, 11, 501, 501, fail=1)]),
            ("a role lost over the reboot", [cyc("tx", 1, 10, 11, 11, 501, 501, role_after=0)]),
            # its DMR ID unread (`dmrid` gave nothing), so the sender == DMR ID rule is skipped and this rule is the guard
            ("one radio under two sender IDs", [dict(good[0], dmrid=None), dict(good[1], sender=599, dmrid=None)])):
        check(matrix_verdict(cs, strict=False)[0] != [], "★ R-C3: the verdict catches %s" % what)
    m = SENDER.search("voice-key: tx-sender=9098066 rx-talker=0 talkers-named=92 talker-changes=1")
    check(m and m.group(1) == "9098066", "SENDER parses the firmware's voice-key line")
    m = SRC_ID.search("  src ID  16757381\n")
    check(m and m.group(1) == "16757381", "SRC_ID parses `dmrid`")
    m = ROLE.search("dmr2 role = 1 (v3) over=4231 lease-hi=4232 lease-fail=0")
    check(m and m.groups() == ("1", "4231", "4232", "0"), "ROLE parses `dmr2 role`")
    print("ivlease selftest: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__" and "--selftest" in sys.argv:
    sys.exit(_selftest())
