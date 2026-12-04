"""ksprobe — prove on the radios that two members with equal (key slot, IV_0) are keyed apart by their sender DMR ID.

Why (N-radio nets, Stage 7): every member draws its IV_0 from its own space, so two members can draw the SAME one in
the same key slot. Design D keeps their keystreams unrelated by naming the sender in the voice key derivation
(K_sf = HKDF(salt = slot | IV, ikm = channel key, info = "AESFH/keys/v2" | sender DMR ID)). crypto-core proves the
derivation on the host (test_kdf_v2, with the sender-ignored fault); this proves it on the radios, with their own
channel keys and their own sender source (dmr_lc_src, the SRC every over is keyed for).

THE INSTRUMENT: `voice kcv <slot> [iv0] [sender]` derives the over key with the TX path's own function and prints a
3-byte check value (a fixed label encrypted under K_tx: equal keys give equal values; no keystream is shown). It keys
nothing and leaves the TX state alone, so no equal-IV over ever goes on the air.

PER KEY SLOT (n slots), on EVERY member, IV_0 = 0 for all:
  own      `voice kcv <slot> 0`            -> the probe arm: must differ between every two members;
  control  `voice kcv <slot> 0 <ctrl>`     -> every member derives as ONE sender: must be EQUAL on all members — the
                                              radios hold the same channel key and the instrument can read "equal"
                                              (an instrument that reads "different" both ways proves nothing);
  repeat   `voice kcv <slot> 0`            -> equal to own (the derivation is deterministic).
Also: each member's own sender is its DMR ID (`dmrid`), no two members share one, and one member's own value
changes from slot to slot (the slot is in the derivation).
PASS = all of it, for every slot. Never keys the PA.

Args: n=3 (key slots)  slot=1000003 (the first slot, decimal)  ctrl=1234567 (the control arm's sender, decimal)
"""
import os, re, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
if __name__ == "__main__":                       # the offline --selftest from the REPO layout (joinota's convention)
    _here = os.path.dirname(os.path.abspath(__file__))
    sys.path[1:1] = [os.path.dirname(_here), os.path.join(os.path.dirname(os.path.dirname(_here)), "tools")]
import _common as C

RX_REQUIRED = False
ALL_MEMBERS = lambda args: True                  # every member derives: all must be prepared and proven safe

KCV = re.compile(r"voice kcv: slot=(\d+) iv0=0x([0-9a-fA-F]{8}) sender=(\d+) kcv=([0-9a-fA-F]{6})")   # puthex32 = 0x + 8
SRC_ID = re.compile(r"src ID\s+(\d+)")           # `dmrid`: the radio's DMR ID (benchctl.DMRID_RE's shape)


def parse_kcv(text):
    """`voice kcv` reply -> dict(slot, iv0, sender, kcv) or None."""
    m = KCV.search(text or "")
    if not m:
        return None
    return dict(slot=int(m.group(1)), iv0=int(m.group(2), 16), sender=int(m.group(3)), kcv=m.group(4).lower())


def verdict(rows, ctrl):
    """rows: [dict(tag, dmrid, slot, own, ctl, rep)] with own/ctl/rep parsed `voice kcv` replies (or None).
    -> [problem]. The rules in the module docstring, each its own check."""
    bad = []
    for r in rows:
        for arm in ("own", "ctl", "rep"):
            if r[arm] is None:
                bad.append("%s slot %d: no `voice kcv` reply for the %s arm" % (r["tag"], r["slot"], arm))
    if bad:
        return bad
    for r in rows:
        for arm in ("own", "ctl", "rep"):
            if r[arm]["slot"] != r["slot"] or r[arm]["iv0"] != 0:
                bad.append("%s slot %d: the %s arm derived for slot %d iv0 %08x, not the one asked"
                           % (r["tag"], r["slot"], arm, r[arm]["slot"], r[arm]["iv0"]))
        if r["ctl"]["sender"] != ctrl:
            bad.append("%s slot %d: the control arm derived for sender %d, not %d" % (r["tag"], r["slot"], r["ctl"]["sender"], ctrl))
        if r["dmrid"] is not None and r["own"]["sender"] != r["dmrid"]:
            bad.append("%s slot %d: its own sender is %d but its DMR ID is %d" % (r["tag"], r["slot"], r["own"]["sender"], r["dmrid"]))
        if r["rep"]["kcv"] != r["own"]["kcv"]:
            bad.append("%s slot %d: the same derivation twice gave %s then %s" % (r["tag"], r["slot"], r["own"]["kcv"], r["rep"]["kcv"]))
    for s in sorted(set(r["slot"] for r in rows)):
        at = [r for r in rows if r["slot"] == s]
        senders = [r["own"]["sender"] for r in at]
        if len(set(senders)) != len(senders):
            bad.append("slot %d: two members key as one sender %s — design D's separation does not apply" % (s, senders))
        own = [(r["tag"], r["own"]["kcv"]) for r in at]
        seen = {}
        for tag, k in own:
            seen.setdefault(k, []).append(tag)
        for k, tags in seen.items():
            if len(tags) > 1:
                bad.append("★ slot %d: %s derived the SAME key (kcv %s) for equal (slot, IV_0) — shared keystream" % (s, tags, k))
        ctl = set(r["ctl"]["kcv"] for r in at)
        if len(ctl) != 1:
            bad.append("slot %d: the control arm (one sender on every member) gave %d different values %s — the members do "
                       "not hold one channel key, or the instrument cannot read equality" % (s, len(ctl), sorted(ctl)))
        if len(at) < 2:
            bad.append("slot %d: only %d member(s) — nothing to compare" % (s, len(at)))
    for tag in sorted(set(r["tag"] for r in rows)):
        ks = [r["own"]["kcv"] for r in rows if r["tag"] == tag]
        if len(ks) > 1 and len(set(ks)) != len(ks):
            bad.append("%s: its own key did not change with the slot %s — the slot is not in the derivation" % (tag, ks))
    return bad


def run(ctx, args):
    import benchctl as B
    n     = max(1, min(10, int(args.get("n", "3"))))
    slot0 = int(args.get("slot", "1000003"))
    ctrl  = int(args.get("ctrl", "1234567"))
    if not (0 < ctrl < (1 << 24)):
        ctx.log("  ⛔ ctrl=%d: a sender must be 1 .. 2^24-1" % ctrl); return 1
    radios = [(("tx", "rx")[i] if i < 2 else "m%d" % i, s) for i, s in enumerate(C.members())]
    rows = []
    for tag, sid in radios:
        m = SRC_ID.search(B.mon(sid, "dmrid", read_secs=8) or "")
        dmrid = int(m.group(1)) if m else None
        ctx.log("  %s (%s): DMR ID %s" % (tag, sid, dmrid))
        for k in range(n):
            s = slot0 + k
            own = parse_kcv(B.mon(sid, "voice kcv %d 0" % s, read_secs=6))
            ctl = parse_kcv(B.mon(sid, "voice kcv %d 0 %d" % (s, ctrl), read_secs=6))
            rep = parse_kcv(B.mon(sid, "voice kcv %d 0" % s, read_secs=6))
            ctx.log("    slot %d: own %s (sender %s)  control %s  repeat %s" % (
                s, own and own["kcv"], own and own["sender"], ctl and ctl["kcv"], rep and rep["kcv"]))
            rows.append(dict(tag=tag, dmrid=dmrid, slot=s, own=own, ctl=ctl, rep=rep))
    bad = verdict(rows, ctrl)
    if bad:
        for b in bad:
            ctx.log("  ✗ " + b)
        ctx.log("  VERDICT: FAIL"); return 1
    ctx.log("  VERDICT: PASS — %d members x %d slots, IV_0 equal: every member's key different (its own sender), the "
            "control (one sender) equal on all, repeatable, and changing with the slot" % (len(radios), n))
    return 0


def _selftest():
    """The verdict against the faults it exists to catch (R-C3) — each case built so only ITS rule can catch it — and the
    parser on the firmware's own line."""
    ok = True
    def check(c, what):
        nonlocal ok
        if not c:
            print("  FAIL %s" % what); ok = False
    def kv(slot, sender, kcv, iv0=0): return dict(slot=slot, iv0=iv0, sender=sender, kcv=kcv)
    CT = 999
    def row(tag, dmrid, slot, own, ctl="c0ffee", rep=None, sender=None):
        snd = dmrid if sender is None else sender
        return dict(tag=tag, dmrid=dmrid, slot=slot, own=kv(slot, snd, own), ctl=kv(slot, CT, ctl), rep=kv(slot, snd, rep or own))
    good = [row("tx", 11, 5, "aaaaaa", "c0ffe5"), row("rx", 22, 5, "bbbbbb", "c0ffe5"),
            row("tx", 11, 6, "cccccc", "c0ffe6"), row("rx", 22, 6, "dddddd", "c0ffe6")]
    check(verdict(good, CT) == [], "healthy members pass (%s)" % verdict(good, CT))
    def with_(i, **kw):
        g = [dict(r) for r in good]; g[i] = dict(g[i], **kw); return g
    for what, rows in (
            ("two members deriving the same key", with_(1, own=kv(5, 22, "aaaaaa"), rep=kv(5, 22, "aaaaaa"))),
            ("a control arm that differs between members", with_(1, ctl=kv(5, CT, "012345"))),
            ("a repeat that differs", with_(0, rep=kv(5, 11, "abcdef"))),
            ("an own sender that is not the DMR ID", with_(0, own=kv(5, 77, "aaaaaa"), rep=kv(5, 77, "aaaaaa"))),
            # dmrid unread, so only the shared-sender rule can see two members on one sender
            ("two members on one sender", [dict(r, dmrid=None) for r in good[:1]] +
                                          [dict(good[1], dmrid=None, own=kv(5, 11, "bbbbbb"), rep=kv(5, 11, "bbbbbb"))] + good[2:]),
            ("a key that does not change with the slot", with_(2, own=kv(6, 11, "aaaaaa"), rep=kv(6, 11, "aaaaaa"))),
            ("a reply for another slot", with_(0, own=kv(9, 11, "aaaaaa"))),
            ("a non-zero IV_0", with_(0, own=kv(5, 11, "aaaaaa", iv0=1))),
            ("a control derived for another sender", with_(0, ctl=kv(5, 1000, "c0ffe5"))),
            ("a missing reply", with_(1, ctl=None)),
            ("one member only", [good[0]])):
        check(verdict(rows, CT) != [], "★ R-C3: the verdict catches %s" % what)
    # the firmware's exact line (voice_cmds.inc.c: puthex32 prints "0x" + 8 digits, puthex(.., 6) six lowercase)
    p = parse_kcv("voice kcv: slot=1000003 iv0=0x00000000 sender=16564636 kcv=1a2b3c\n")
    check(p == dict(slot=1000003, iv0=0, sender=16564636, kcv="1a2b3c"), "parse_kcv reads the firmware's line (%s)" % p)
    check(parse_kcv("voice kcv: slot=1000003 iv0=00000000 sender=16564636 kcv=1a2b3c") is None,
          "parse_kcv refuses an iv0 without the 0x puthex32 prints (a printer change must fail here, not on the bench)")
    check(parse_kcv("usage: voice kcv <slot DEC> [iv0 HEX] [sender DEC]") is None, "parse_kcv refuses the usage line")
    print("ksprobe selftest: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__" and "--selftest" in sys.argv:
    sys.exit(_selftest())
