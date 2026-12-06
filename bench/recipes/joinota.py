"""joinota — a radio JOINS an existing net over the air: the net's master invites, the joiner takes the net's key and the next member index.

What it proves (PAIR_VER 3, firmware pair_wire.inc.c + net_reg.inc.c):
  · the master (the tx role, A) invites with `pair invite`; the joiner types the code (`pair join`); the two radios finish
    by themselves, as a pairing does;
  · the MASTER CHANGES NOTHING OF ITS OWN: the same key (seedkcv), the same v3 role, the same mastership term and plan
    version, the same v3 over counter (no new IV drawn);
  · the JOINER holds the net's key (its seedkcv is A's), the member index A's registry had as `next` before the join, its
    own DMR ID frozen (`cfg show` NET idx=N (granted)), and A's hop plan (the same digest);
  · A's registry (`plan net`) now holds the joiner at that index, and `next` moved on by one;
  · then voice works both ways: vbert (arms=enc-fixed by default) between the members, through the real recipe.

TWO RADIOS (the bench pair; the default without a third member): the joiner is the rx role, B — already a member of A's
net. So B is wiped first (`cfg wipe`: no key, no identity, no plans) and given a NEW DMR ID: the registry never admits a
DMR ID it holds (the voice key of every over is derived from the sender's DMR ID, so one ID on two radios under one key
would share keystream), and B's own ID is member 1 of A's net. The new ID is chosen here: not in A's registry, its low 16
bits clashing with no member's, not reserved (fresh_id). Afterwards B is PUT BACK (restore=1, the default): wiped again,
its DMR ID set back to the site's, the bench seed and role 1 provisioned (`provision who=rx`, its Very Low kept), its
channel list re-imported (exported before the wipe) and A's plan pushed to it — so the bench is what it was, with one
burned index and one burned DMR ID in A's registry (each later run picks the next free ID).
A FURTHER MEMBER (who=m<i>, i >= 2; m2 — the third — is the default when the site lists one): the joiner is members[i],
C, which joins the net under its site DMR ID and STAYS a member (no restore). C is not wiped: the join replaces whatever key it holds, and its
DMR ID is already the site's (the preflight checks it), so its channel list and Very Low stay. If its site DMR ID is
already in A's registry (it joined before) the run is refused — a member is never admitted twice under one key.

Refused cleanly, before anything is changed, when the precondition is not met: A and B do not share a key; A is not the
plan master; A's registry cannot invite (`plan net`: invite: ...); B is not a member of A's net (2 radios); with restore=1,
A does not run the bench seed (B could not be put back into A's net by provisioning); C's DMR ID is already a member.

REFUSALS (refuse=<case>, docs/developer/protocols/pairing.md "What can go wrong"): a join that must be REFUSED with
NOTHING changed — the master's key, role, term, plan version and over counter, its registry (members and next), and the
joiner's key, identity and plan — each proven to be the refusal asked for, not a join that simply never happened:
  wrongcode  the joiner types a different code with the same 8-bit on-air session tag (pairota's), so the exchange runs
             and the inviter's KEY CONFIRMATION refuses it: inviter FAIL MISMATCH, joiner FAIL; the registry is never
             asked (refused= unchanged). Runs on the joiner as it is.
  dupid      the joiner re-joins under its OWN DMR ID, already a member (a member is never admitted twice under one key):
             both wizards FAIL DMRID, A's registry refused= +1. Runs on the joiner as it is — it keeps its key and index.
  clash      the joiner is wiped and given a new DMR ID whose LOW 16 BITS are a member's (mastership names a radio by
             them): both FAIL DMRID, refused= +1. The joiner is left wiped, under its own DMR ID again (the site's: a
             clash ID fails every later preflight); two radios: the restore puts B back; a third member then joins
             again under a NEW ID (`newid=`, and the site file updated), as the registry never re-admits its old one.

POWER CUT (cut=joiner|master, three radios; operator 2026-12-02 "Run it now"): one radio is RESET at ITS OWN PLAN step,
watched on that radio. cut=joiner: its CONFIRM has opened, so it holds the net's key in RAM, unsaved. cut=master: it has
stored the new member (write-ahead) and is airing the CONFIRM / handing the plan over, so the joiner is left to give up
and undo. (Triggered on the joiner's PLAN instead, the master had already finished — DONE — by the reset: HW 19:30Z.) A `reset` loses the RAM and keeps the NAND, as a power cut does; a cut INSIDE a
NAND write is nvstorehost's (at every chip operation). The joiner's console is not held in a listen — its background RX
service receives, as on the front panel — so the joiner's wizard can be watched and the reset lands. NOTHING may be
half-joined (cut_verdict): the master's key, role, term and plan version unchanged and its over counter not lower; its
registry holds the joiner at the old next with next +1 (after a master reset: read back from the NAND); the joiner
either OUT — no key, no identity — or IN — the net's key with its granted identity. OUT: the joiner gets its site DMR ID
back (it is not frozen without a key); a retry joins under a NEW ID (newid=), as the cut burned this one. No vbert and no
plan-filing check (nothing was filed when the joiner is out).
cut=key (#129, the S5 plan's "power cut mid-blob"): the JOINER is reset at LISTEN while the master's ML-KEM key blob is
part-received (`pair pq: armed=1 blob=n/198`, 0 < n < 198). Nothing of the join exists yet but in its RAM and the master
has had no REPLY: the joiner must come back OUT, the master end FAIL (never DONE) with nothing stored — its registry and
next unchanged, so the same DMR ID can join again.

Keys the PA (the pairing frames, the plan handover, the registry send, the vbert overs) into the DUMMY LOAD.

Args: who=rx|m<i> (the joiner: m2 the third member, m3 the fourth...; default m2 with a third member, else rx)  newid=<decimal DMR ID> (the ID the joiner joins
      under: 2 radios default fresh_id; 3 radios default the site's)  restore=1|0 (2 radios)
      refuse=wrongcode|dupid|clash  beacon=150 (the inviter's offer budget, s)  finish=450 (s to wait for both wizards)
      vbert=1|0  vbert_arms=enc-fixed  vbert_secs=60
      wipe=1 (3 radios: wipe C first — a member rejoining under newid=, since its ID is frozen while it holds the key)
      chan=<n> (select the joiner's channel n before the join)
      cut=joiner|master|key (who=m<i>: reset that radio at its own PLAN step, or the joiner mid key blob; see POWER CUT)

WHERE THE PLAN LANDS (#114, operator 2026-12-02 "Same freq + CC channel"): the net's plan is filed on the joiner's channel
of the master's channel-in-use frequency + colour code (file_target, the firmware's chan_slot_for_net): its channel in use
when that is one, else its lowest-numbered. The verdict reads that channel's digest (selecting it, then the channel in use
again), requires the channel in use's own plan unchanged when the plan went elsewhere, and `plan`'s filed-other= +1 (else +0).
"""
import os, re, sys, threading, time, hashlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
if __name__ == "__main__":                       # the offline --selftest from the REPO layout (pairota's convention)
    _here = os.path.dirname(os.path.abspath(__file__))
    sys.path[1:1] = [os.path.dirname(_here), os.path.join(os.path.dirname(os.path.dirname(_here)), "tools")]
import benchctl as B

RX_REQUIRED = True
KEEP_TIMESYNC = True        # the joiner syncs its clock to its new master as part of the join
DMR_ID_MAX = 16776415       # the firmware's (radio_id.inc.c): the menu's range


def _joiner_tag(args):
    import _common as C
    w = args.get("who")
    if w:
        return w
    return "m2" if len(C.members()) >= 3 else "rx"


def _member_index(who):
    """who=m<i> (i >= 2: a member that is neither the tx nor the rx role) -> i; anything else -> None."""
    m = re.match(r"^m(\d+)$", str(who or ""))
    return int(m.group(1)) if m and int(m.group(1)) >= 2 else None


ALL_MEMBERS = lambda args: _member_index(_joiner_tag(args)) is not None   # a member's join drives every member

# ── the console lines this recipe reads (firmware: net_reg.inc.c nreg_show, net_ident.inc.c nid_show, pair_wire.inc.c) ──
NET_HEAD = re.compile(r"net: members=(\d+) next=(\d+) kcv=0x([0-9A-Fa-f]+)( PEER-UNKNOWN)? invite: ([^\n]*)")
NET_ROW  = re.compile(r"^\s*\[(\d+)\] (\d+)", re.M)
NET_CNT  = re.compile(r"admits=(\d+) refused=(\d+)")
NID_RE   = re.compile(r"NET: idx=(\d+) \((granted|the role)\) dmrid=(\d+)")
MS_RE    = re.compile(r"\b(MASTER|slave) T(\d+)")
VER_RE   = re.compile(r"plan v(\d+)\.(\d+)")
DIG_RE   = re.compile(r"digest=([0-9A-Fa-f]{16})")
OVER_RE  = re.compile(r"\bover=(\d+) lease-hi=(\d+)")
INVITE   = re.compile(r"INVITE CODE:\s*(\d{6})")
JOINIDX  = re.compile(r"join=1 idx=(\d+)")
FILED_RE = re.compile(r"\bfiled-other=(\d+)")      # `plan` sync line: pairing plans filed on another channel (#114)
# `plan`'s first line: what a channel hops — the version, its own record or the base copy, ranges, the hopset size. The
# digest is NOT a plan's identity across a join: it is keyed by the channel key, which the join changes (#114, HW 17:34Z)
PLAN_SIG = re.compile(r"plan v(\d+)\.(\d+)\s+ch \d+ (own|base)\b.*?ranges=(\d+)\s+hopset N=(\d+)")
# a `chan list` row as chan_show_rec prints it after Mon.cmd strips the line (provision.py chan_read's shape)
CH_ROW   = re.compile(r"^(\*?)(\d{1,2}) {2,3}.{12} (\d{3})\.(\d{3})  (DMR|FM)(.*)$")
DMRID_RE = re.compile(r"src ID\s+(\d+)")
VLOW_RE  = re.compile(r"LIVE:.*?\bvlow=(\d+)", re.S)


def parse_net(text):
    """`plan net` -> {"n", "next", "kcv", "peer_unknown", "ready", "why", "members": {idx: dmr_id}, "admits", "refused"},
    or None. admits / refused = the registry's counters since boot (net_reg.inc.c nreg_show), None when not printed."""
    m = NET_HEAD.search(text or "")
    if not m:
        return None
    body = (text or "")[m.end():]
    mem = {int(a): int(b) for a, b in NET_ROW.findall(body.split("admits=")[0])}
    c = NET_CNT.search(body)
    return {"n": int(m.group(1)), "next": int(m.group(2)), "kcv": m.group(3).lower(), "peer_unknown": bool(m.group(4)),
            "ready": m.group(5).strip() == "ready", "why": m.group(5).strip(), "members": mem,
            "admits": int(c.group(1)) if c else None, "refused": int(c.group(2)) if c else None}


def parse_nid(text):
    """`cfg show`'s NET line -> {"idx", "dmrid", "granted"}, or None (no stored key). granted = the net granted the index
    (a join, `cfg idx`); else it is the role's."""
    m = NID_RE.search(text or "")
    return None if not m else {"idx": int(m.group(1)), "dmrid": int(m.group(3)), "granted": m.group(2) == "granted"}


def net_members(kcvs, want):
    """Pure (--selftest): {serial: kcv} of the bench's radios, in the bench's order -> [serial] of those holding `want`
    (the net's key). The post-join voice matrix runs between these only: a radio outside the net cannot decrypt, and its
    0 % is no finding (S5 2026-12-05/06: m3, not yet joined, failed every matrix it was put in)."""
    return [sid for sid, k in kcvs.items() if want and k == want]


def kcv_of(seed_hex):
    """The seed's check value as `cfg show` prints it (radio_cfg.inc.c seed_kcv), as _common.seed_id reads it."""
    h = hashlib.sha256(b"aesfh-seed-kcv-v1" + bytes.fromhex(seed_hex)).digest()
    return "kcv:%08x" % int.from_bytes(h[:4], "big")


def id_ok(dmr_id, members):
    """May `dmr_id` join a net whose registry holds `members` ({idx: id})? The firmware's rules (crypto-core registry.c):
    24 bits within the menu's range, low 16 bits not 0 / 0xFFFF, not a member, low 16 bits no member's."""
    lo = dmr_id & 0xFFFF
    if not 1 <= dmr_id <= DMR_ID_MAX or lo in (0, 0xFFFF):
        return False
    return all(v != dmr_id and (v & 0xFFFF) != lo for v in members.values())


def fresh_id(base, members):
    """A DMR ID for the joiner that the registry will admit: the first of base+0x1001, +0x2002, ... (each step moves the low
    16 bits) that id_ok allows. None when none is found."""
    for k in range(1, 4000):
        c = (base + 0x1001 * k) % (DMR_ID_MAX + 1)
        if id_ok(c, members):
            return c
    return None


def clash_id(members):
    """A DMR ID the registry must refuse for its LOW 16 BITS alone: a member's low 16 bits under other high bits — in the
    menu's range and itself no member (so only the low-16 rule can refuse it). None when none is found."""
    for v in sorted(members.values()):
        for hi in range(1, 256):
            c = ((((v >> 16) + hi) & 0xFF) << 16) | (v & 0xFFFF)
            if 1 <= c <= DMR_ID_MAX and c not in members.values():
                return c
    return None


# what each refusal must look like on the two wizards (pair_wire.inc.c pair_refusal_fail / the proof check): the inviter's
# reason, the joiner's (None = any FAIL: after a wrong code it is never sent a proof), and whether the REGISTRY refused it
REFUSALS = {"wrongcode": ("MISMATCH", None, False),   # the inviter's key confirmation refuses the joiner's proof
            "dupid":     ("DMRID", "DMRID", True),     # the joiner's DMR ID is a member already (no wipe: as it is)
            "clash":     ("DMRID", "DMRID", True)}     # a new DMR ID whose low 16 bits are a member's (after a wipe)


def refusal_verdict(mode, a0, a1, net0, net1, j0, j1, wa, wj):
    """Pure (--selftest): a refused join's checks -> [failure, ...] (empty = PASS). NOTHING may change — the master's key,
    role, term, plan version, over counter; its registry; the joiner's key, identity and plan — and the refusal must be
    the one asked for: both wizards FAIL with REFUSALS[mode]'s reasons, and A's registry refused= moved by exactly one
    when the registry is what refuses it (and not at all after a wrong code: the registry is never asked)."""
    out = []
    why_a, why_j, by_reg = REFUSALS[mode]
    for k, what in (("kcv", "key"), ("role", "v3 role"), ("term", "mastership term"), ("ver", "plan version"),
                    ("over", "v3 over counter")):
        if a0.get(k) is None or a0.get(k) != a1.get(k):
            out.append("the MASTER's %s changed or did not read (%s -> %s)" % (what, a0.get(k), a1.get(k)))
    if not net0 or not net1 or net1["members"] != net0["members"] or net1["next"] != net0["next"]:
        out.append("A's registry changed or did not read (%s -> %s): a refused join adds no member and uses no index"
                   % (net0 and (net0["members"], net0["next"]), net1 and (net1["members"], net1["next"])))
    elif net0.get("refused") is None or net1.get("refused") is None:
        out.append("A's registry counters (admits= refused=) did not read: the refusal cannot be attributed")
    elif net1["refused"] - net0["refused"] != (1 if by_reg else 0) or net1["admits"] != net0["admits"]:
        out.append("A's registry admits/refused moved %s/%s -> %s/%s; want refused +%d, admits +0"
                   % (net0["admits"], net0["refused"], net1["admits"], net1["refused"], 1 if by_reg else 0))
    for k, what in (("kcv", "key"), ("nid", "identity"), ("digest", "hop plan")):
        if j0.get(k) != j1.get(k):
            out.append("the joiner's %s changed (%s -> %s): a refused join leaves it as it was" % (what, j0.get(k), j1.get(k)))
    if not wa or not wj:
        out.append("a wizard did not read (A %s, joiner %s)" % (wa, wj))
    else:
        if wa["step"] != "FAIL" or wa["why"] != why_a:
            out.append("the inviter's wizard ended %s %s; want FAIL %s" % (wa["step"], wa["why"], why_a))
        if wj["step"] != "FAIL" or (why_j and wj["why"] != why_j):
            out.append("the joiner's wizard ended %s %s; want FAIL %s" % (wj["step"], wj["why"], why_j or "(any reason)"))
    return out


CUTS = ("joiner", "master", "key")
PAIR_FINISH_S = 150        # the firmware's PAIR_FINISH_MS (pair_wire.inc.c): a joiner at PLAN gives up this long after its CONFIRM
# `pair`'s hybrid line while a pairing is armed: how much of the peer's key blob is parked (pair_wire.inc.c)
BLOB_RE = re.compile(r"pair pq: armed=1 blob=(\d+)/(\d+)")


def blob_of(t):
    """`pair`'s text -> (units parked, units in the blob), or None when no pairing session is armed."""
    m = BLOB_RE.search(t or "")
    return (int(m.group(1)), int(m.group(2))) if m else None


def key_cut_due(w, blob):
    """cut=key fires on the joiner's wizard at LISTEN with the master's key blob PART-received: started, not whole."""
    return bool(w) and w["step"] == "LISTEN" and bool(blob) and 0 < blob[0] < blob[1]


def cut_verdict(cut, a0, a1, net0, net1, jpre, j1, jid, at, wa, wj):
    """Pure (--selftest): a join cut by a reset (cut=joiner|master|key) -> (outcome "in" | "out" | None, [failure, ...]).
    jpre = the joiner just before the exchange ({"kcv", "nid"}), j1 = after; at = the wizards when the reset was issued
    ({"j", "a"}); wa / wj = the wizards at the end — the reset radio's reads IDLE (its RAM went). Nothing may be
    half-joined: the joiner holds the key and identity it had before (OUT — after a wipe that is the all-zero seed's check
    value, `cfg show`'s "no key", HW 2026-12-02 19:18Z) or the net's key with the identity granted (IN); the master
    changed nothing of its own; its registry kept the member it stored before the CONFIRM aired."""
    out = []
    # where the reset must land: cut=joiner at the joiner's PLAN step (it holds the net's key in RAM, unsaved); cut=master
    # at the master's PLAN step (its registry stored, the CONFIRM and the plan handover not finished — the joiner is left
    # to give up and undo). A master already DONE had finished the join: its reset tests nothing of the join (HW 19:30Z).
    # cut=key: the JOINER, at LISTEN, with the master's ML-KEM key blob part-received (#129) — nothing of the join exists
    # yet anywhere but in its RAM, and the master has had no REPLY, so it stores nothing.
    who, w = ("master", at and at.get("a")) if cut == "master" else ("joiner", at and at.get("j"))
    if cut == "key":
        if not key_cut_due(w, at and at.get("blob")):
            out.append("the cut did not land at the joiner's LISTEN with the key blob part-received (%s, blob %s)"
                       % (w and w["step"], at and at.get("blob")))
    elif not w or w["step"] != "PLAN":
        out.append("the cut did not land at the %s's PLAN step (%s)" % (who, w and w["step"]))
    for k, what in (("kcv", "key"), ("role", "v3 role"), ("term", "mastership term"), ("ver", "plan version")):
        if a0.get(k) is None or a0.get(k) != a1.get(k):
            out.append("the MASTER's %s changed or did not read (%s -> %s)" % (what, a0.get(k), a1.get(k)))
    o0, o1 = a0.get("over"), a1.get("over")
    if o0 is None or o1 is None or (o1 < o0 if cut == "master" else o1 != o0):
        out.append("the MASTER's v3 over counter %s -> %s; want %s" % (
            o0, o1, "not lower (a reset resumes at or above its lease)" if cut == "master" else "unchanged"))
    if cut == "key":                                  # no REPLY reached the master: its registry is as it was
        if not net0 or not net1 or net1["members"] != net0["members"] or net1["next"] != net0["next"]:
            out.append("A's registry after the key cut is %s; want it unchanged %s — the master had no REPLY to store"
                       % (net1 and (net1["members"], net1["next"]), net0 and (net0["members"], net0["next"])))
    else:
        want = None
        if net0:
            want = dict(net0["members"]); want[net0["next"]] = jid
        if not net0 or not net1 or net1["members"] != want or net1["next"] != net0["next"] + 1:
            out.append("A's registry after the cut is %s; want %s with next %s — the member is stored before its CONFIRM airs"
                       % (net1 and (net1["members"], net1["next"]), want, net0 and net0["next"] + 1))
    kcv, nid = j1.get("kcv"), j1.get("nid")
    if not jpre or jpre.get("kcv") is None or jpre.get("kcv") == a1.get("kcv"):
        out.append("the joiner's key before the exchange (%s) did not read, or was the net's own: OUT cannot be told from IN"
                   % (jpre and jpre.get("kcv")))
    if kcv is not None and jpre and kcv == jpre.get("kcv") and nid == jpre.get("nid") and kcv != a1.get("kcv"):
        outcome = "out"
    elif kcv is not None and kcv == a1.get("kcv") and net0 and nid == {"idx": net0["next"], "dmrid": jid, "granted": True}:
        outcome = "in"
    else:
        outcome = None
        out.append("the joiner is HALF-joined: key %s, identity %s — want what it had before (%s, %s), or the net's key "
                   "(%s) with idx=%s dmrid=%s granted" % (kcv, nid, jpre and jpre.get("kcv"), jpre and jpre.get("nid"),
                                                          a1.get("kcv"), net0 and net0["next"], jid))
    if cut == "key" and outcome == "in":
        out.append("the joiner is IN after a reset before its REPLY: it cannot hold the net's key")
    reset, other, oname = (wa, wj, "joiner") if cut == "master" else (wj, wa, "master")
    if not reset or reset["step"] != "IDLE":
        out.append("the reset radio's wizard reads %s, not IDLE: the reset did not happen" % (reset and reset["step"]))
    if not other or other["step"] not in ("DONE", "FAIL"):
        out.append("the %s's wizard did not end (%s)" % (oname, other and other["step"]))
    elif outcome == "out" and other["step"] == "DONE":
        out.append("the %s's wizard says DONE while the joiner is out: the two radios disagree about the join" % oname)
    elif outcome == "in" and cut == "master" and other["step"] != "DONE":
        out.append("the joiner holds the net's key and identity but its wizard ended %s %s" % (other["step"], other["why"]))
    return outcome, out


def _inviter_why(a):
    """Why A cannot invite at all (its key, mastership, registry), or None — the part every run shares."""
    net = a.get("net")
    if not a.get("kcv"):
        return "the master's key did not read (`cfg show` seedkcv=)"
    if not a.get("master"):
        return "the tx role (A) is not the plan master (`plan`): only the net's master invites"
    if not net:
        return "A's registry did not read (`plan net`) — a build without the join?"
    if not net["ready"]:
        return "A cannot invite: %s (`plan net`)" % net["why"]
    return None


def parse_chans(text):
    """`chan list` -> [{"no", "inuse", "khz", "dmr", "cc"}] in list order (cc None on an FM row)."""
    out = []
    for line in (text or "").replace("\r", "").splitlines():
        m = CH_ROW.match(line.strip())
        if m:
            c = re.search(r" Cc(\d+)", m.group(6))
            out.append({"no": int(m.group(2)), "inuse": m.group(1) == "*", "khz": int(m.group(3)) * 1000 + int(m.group(4)),
                        "dmr": m.group(5) == "DMR", "cc": int(c.group(1)) if c else None})
    return out


def file_target(master_rows, joiner_rows):
    """Pure (--selftest): the joiner channel NUMBER the net's plan must be filed on (#114; the firmware's
    channels.inc.c chan_slot_for_net): the master's channel in use names the net (frequency + colour code); the joiner's
    channel in use when it is a DMR channel of that net, else its lowest-numbered one, else the channel in use.
    -> (number, the joiner's channel in use's number), or (None, None) when a list did not read."""
    am = [r for r in master_rows if r["inuse"]]; ju = [r for r in joiner_rows if r["inuse"]]
    if len(am) != 1 or len(ju) != 1 or not am[0]["dmr"]:
        return None, None
    net = (am[0]["khz"], am[0]["cc"])
    hit = lambda r: r["dmr"] and (r["khz"], r["cc"]) == net
    if hit(ju[0]):
        return ju[0]["no"], ju[0]["no"]
    for r in sorted(joiner_rows, key=lambda r: r["no"]):
        if hit(r):
            return r["no"], ju[0]["no"]
    return ju[0]["no"], ju[0]["no"]


def precondition_refuse(mode, a, j):
    """Pure (--selftest): why a refusal run (refuse=<mode>) must not start, or None. j["dmrid"] = the joiner's DMR ID now.
    dupid needs the joiner to BE a member (it re-joins under its own ID, key and all); clash needs an ID to clash with."""
    why = _inviter_why(a)
    if why:
        return why
    members = a["net"]["members"]
    if mode == "dupid" and j.get("dmrid") not in members.values():
        return ("the joiner's DMR ID %s is not a member of A's net %s — refuse=dupid re-joins a member under its own ID"
                % (j.get("dmrid"), members))
    if mode == "clash" and clash_id(members) is None:
        return "no DMR ID clashes with a member's low 16 bits inside the menu's range"
    return None


def precondition(who, a, j, restore, bench_kcv):
    """Pure (--selftest): why this run must not start, or None. a / j = the master's / the joiner's state before anything
    is changed: {"kcv", "master", "net": parse_net(...) of A, "nid": parse_nid(...), "site_id"[, "join_id"]}."""
    why = _inviter_why(a)
    if why:
        return why
    net = a["net"]
    if who == "rx":
        if j.get("kcv") != a["kcv"]:
            return "B does not hold A's key (%s vs %s): the two-radio join re-joins a member of A's net" % (j.get("kcv"), a["kcv"])
        nid = j.get("nid")
        if not nid or net["members"].get(nid["idx"]) != nid["dmrid"]:
            return "B (%s) is not a member of A's registry %s" % (nid, net["members"])
        if restore and a["kcv"] != bench_kcv:
            return ("A does not run the bench seed, so B could not be put back into A's net afterwards (restore=1): "
                    "`benchctl run provision` first, or restore=0 and put B back yourself")
    else:
        sid = j.get("join_id", j.get("site_id"))
        if sid is None:
            return "the third member has no DMR ID in the site file"
        if sid in net["members"].values():
            return ("C's DMR ID %d is already member %s of A's net — a DMR ID is never admitted twice under one key "
                    "(give C a new ID in the site file, or re-key the net)" % (sid, [k for k, v in net["members"].items() if v == sid]))
        if not id_ok(sid, net["members"]):
            return "C's DMR ID %d cannot join A's net (reserved, or its low 16 bits are a member's)" % sid
    return None


def verdict(a0, a1, j1, net0, net1, jid):
    """Pure (--selftest): the join's checks -> [failure, ...] (empty = PASS). a0 / a1 = the master before / after
    ({"kcv", "role", "term", "ver", "over", "digest"}), j1 = the joiner after ({"kcv", "nid", "digest", "wiz"}), net0 /
    net1 = A's registry before / after, jid = the joiner's DMR ID."""
    out = []
    for k, what in (("kcv", "key"), ("role", "v3 role"), ("term", "mastership term"), ("ver", "plan version"),
                    ("over", "v3 over counter")):
        if a0.get(k) is None or a0.get(k) != a1.get(k):
            out.append("the MASTER's %s changed or did not read (%s -> %s): the inviter must change nothing of its own"
                       % (what, a0.get(k), a1.get(k)))
    if j1.get("kcv") is None or j1.get("kcv") != a1.get("kcv"):
        out.append("the joiner does not hold the net's key (%s vs %s)" % (j1.get("kcv"), a1.get("kcv")))
    nid = j1.get("nid")
    want = net0["next"] if net0 else None
    if not nid or nid["idx"] != want or nid["dmrid"] != jid or not nid["granted"]:
        out.append("the joiner's identity is %s; want idx=%s (A's next before, granted) dmrid=%s" % (nid, want, jid))
    if not net1 or net1["members"].get(want) != jid or net1["next"] != (want or 0) + 1:
        out.append("A's registry after the join is %s; want %s at index %s and next %s"
                   % (net1 and (net1["members"], net1["next"]), jid, want, (want or 0) + 1))
    if a1.get("digest") and j1.get("digest") != a1.get("digest"):
        out.append("the joiner's hop plan is not A's (digest %s vs %s)" % (j1.get("digest"), a1.get("digest")))
    return out


# ── reading a radio ─────────────────────────────────────────────────────────────────────────────────────────────────
def _state(sid):
    """The master-side state the join must leave alone, and what the joiner is compared with."""
    import _common as C
    import pairota as PO
    cs = B.mon(sid, "cfg show", read_secs=8) or ""
    pl = B.mon(sid, "plan", read_secs=10) or ""
    st = B.mon(sid, "dmr2 role", read_secs=10) or ""    # the v3 over counter and lease are printed by `dmr2 role`
    ms, ver, dig, ov = MS_RE.search(pl), VER_RE.search(pl), DIG_RE.search(pl), OVER_RE.search(st)
    return {"kcv": C.seed_id(cs), "nid": parse_nid(cs), "role": PO._role(sid),
            "master": bool(ms and ms.group(1) == "MASTER"), "term": int(ms.group(2)) if ms else None,
            "ver": (int(ver.group(1)), int(ver.group(2))) if ver else None, "digest": dig.group(1).lower() if dig else None,
            "over": int(ov.group(1)) if ov else None}


def _plan_read(sid, tries=3):
    """`plan` -> (its plan signature (ver, seq, own|base, ranges, N) or None, filed-other or None). A read the console
    cut short (it came back without the sync line, once, right after a join) is read again — up to `tries`."""
    sig = filed = None
    for i in range(tries):
        t = B.mon(sid, "plan", read_secs=12) or ""
        m, f = PLAN_SIG.search(t), FILED_RE.search(t)
        sig = m.groups() if m else sig; filed = int(f.group(1)) if f else filed
        if sig is not None and filed is not None:
            break
        time.sleep(3.0)
    return sig, filed


def _net(sid):
    return parse_net(B.mon(sid, "plan net", read_secs=10) or "")


def _dmrid(sid):
    m = DMRID_RE.search(B.mon(sid, "dmrid", read_secs=6) or "")
    return int(m.group(1)) if m else None


def run(ctx, args):
    import _common as C
    import benchlib as BL
    import pairota as PO
    who = _joiner_tag(args)
    mi = _member_index(who)
    if who != "rx" and mi is None:
        ctx.log("  ⛔ who=%s — rx (two radios: B re-joins) or m<i>, i >= 2 (a further member joins)" % who); return 1
    refuse = args.get("refuse")
    if refuse is not None and refuse not in REFUSALS:
        ctx.log("  ⛔ refuse=%s — %s" % (refuse, "|".join(REFUSALS))); return 1
    cut = args.get("cut")
    if cut is not None and (cut not in CUTS or mi is None or refuse):
        ctx.log("  ⛔ cut=%s — %s, a further member (who=m<i>), not with refuse=" % (cut, "|".join(CUTS))); return 1
    # a refusal changes nothing on B (wrongcode, dupid) — only clash wipes it, so only clash needs B put back
    restore = args.get("restore", "1") != "0" and who == "rx" and refuse in (None, "clash")
    A = B.TX_ID
    J = B.RX_ID if who == "rx" else C.member(mi)
    # protocol v4 (#129): ~50 s per beacon iteration (a ~13 s OFFER with the ML-KEM key + a listen that holds two
    # REPLY airings with the ciphertext) inside a 300 s window — pairota gives the reasons
    beacon = min(int(args.get("beacon", "150")), 300)
    finish = min(int(args.get("finish", "450")), 600)
    rxsecs = beacon + 45
    ctx.log("  master (inviter) = %s, joiner = %s (%s), restore=%d" % (A, J, C.member_tag(J), restore))

    # ── the precondition, read-only ────────────────────────────────────────────────────────────────────────────────
    a0 = _state(A); net0 = _net(A)
    a0["net"] = net0
    j0 = _state(J); j0["site_id"] = BL.member_dmr_id(J)
    if who != "rx" and args.get("newid"):
        j0["join_id"] = int(args["newid"])     # C joins under a NEW DMR ID (its old one is burned under this key)
    ctx.log("  A: key %s, %s T%s, plan v%s, role %s, over %s; registry %s"
            % (a0["kcv"], "MASTER" if a0["master"] else "slave", a0["term"], a0["ver"], a0["role"], a0["over"],
               net0 and (net0["members"], "next", net0["next"], net0["why"])))
    ctx.log("  joiner: key %s, identity %s, site DMR ID %s%s" % (j0["kcv"], j0["nid"], j0["site_id"],
                                                               ", joins as %s" % j0["join_id"] if "join_id" in j0 else ""))
    if refuse:
        why = precondition_refuse(refuse, a0, dict(j0, dmrid=_dmrid(J)))
        if not why and restore and a0["kcv"] != kcv_of(BL.SEED):
            why = "A does not run the bench seed, so B could not be put back after its wipe (restore=1)"
    else:
        why = precondition(who, a0, j0, restore, kcv_of(BL.SEED))
    if why:
        ctx.log("  ⛔ NOT RUN — %s" % why); return 1
    jid = None
    if not refuse:
        jid = (j0.get("join_id", j0["site_id"]) if who != "rx" else int(args["newid"]) if args.get("newid")
               else fresh_id(j0["nid"]["dmrid"], net0["members"]))
        if jid is None or not id_ok(jid, net0["members"]):
            ctx.log("  ⛔ NOT RUN — no DMR ID for the joiner that A's registry would admit (newid=%s)" % args.get("newid")); return 1
    vlow = None; chans = None
    if restore:   # what the wipe takes and the restore puts back: the Very Low APC and the channel list
        m = VLOW_RE.search(B.mon(J, "cfg show", read_secs=8) or "")
        vlow = int(m.group(1)) if m and int(m.group(1)) else None
        import provision as PV
        if PV.run(ctx, {"who": "rx", "chans_export": "1"}) not in (0, None):
            ctx.log("  ⛔ NOT RUN — B's channel list could not be exported (the restore could not put it back)"); return 1
        chans = ctx.artifact("chans_%s.json" % J)
        ctx.log("  B's Very Low APC %s and channel list (%s) kept for the restore" % (BL.apc_fmt(vlow) if vlow else "none", chans))

    rc = 1
    try:
        rc = (_refuse(ctx, refuse, A, J, a0, net0, beacon, finish, rxsecs) if refuse else
              _join(ctx, args, A, J, jid, a0, net0, beacon, finish, rxsecs,
                    wipe=(who == "rx" or args.get("wipe") == "1"), cut=cut))
    finally:
        if restore and not _restore(ctx, A, J, j0, vlow, chans):
            rc = 1
    return rc


def _join(ctx, args, A, J, jid, a0, net0, beacon, finish, rxsecs, wipe, cut=None):
    import _common as C
    import pairota as PO
    # ── B leaves A's net (its DMR ID is frozen while it holds the key) and takes the new DMR ID it joins under ─────────
    if wipe:
        w = " ".join((B.mon(J, "cfg wipe", read_secs=10) or "").split())
        if "WIPED" not in w:
            ctx.log("  ⛔ `cfg wipe` on the joiner did not report WIPED (%s)" % w[:90]); return 1
        C.reboot(J, ctx)
    if _dmrid(J) != jid:
        d = " ".join((B.mon(J, "dmrid %d" % jid, read_secs=8) or "").split())
        if _dmrid(J) != jid:
            ctx.log("  ⛔ the joiner's DMR ID did not take %d (%s)" % (jid, d[:90])); return 1
    ctx.log("  joiner %s; DMR ID %d; identity %s" % ("wiped and rebooted" if wipe else "as it is", jid,
                                                    parse_nid(B.mon(J, "cfg show", read_secs=8) or "")))
    if args.get("chan"):          # the joiner on a chosen channel first (#114: one that is not the master's net files elsewhere)
        B.mon(J, "chan %d" % int(args["chan"]), read_secs=8)
    # where the net's plan must land (#114): the master's channel in use names the net; the joiner's channels decide
    a_rows = parse_chans(B.mon(A, "chan list", read_secs=10) or ""); j_rows = parse_chans(B.mon(J, "chan list", read_secs=10) or "")
    target, j_inuse = file_target(a_rows, j_rows)
    if target is None:
        ctx.log("  ⛔ the channel lists did not read (A %d rows, joiner %d) — the plan's channel cannot be checked" % (len(a_rows), len(j_rows)))
        return 1
    if args.get("chan") and j_inuse != int(args["chan"]):
        ctx.log("  ⛔ the joiner is on channel %s, not chan=%s" % (j_inuse, args["chan"])); return 1
    j_pre_sig, f0 = _plan_read(J)
    ctx.log("  the net's plan must be filed on the joiner's channel %d (in use %d, its plan %s); filed-other %s"
            % (target, j_inuse, j_pre_sig, f0))
    jpre = _state(J) if cut else None      # what a cut joiner must be left holding when it is OUT
    if cut:
        ctx.log("  joiner before the exchange: key %s identity %s" % (jpre["kcv"], jpre["nid"]))
    ex = _exchange(ctx, A, J, lambda code: code, beacon, finish, rxsecs, cut=cut)
    if ex is None:
        return 1
    wa, wj, at = ex
    if cut:
        return _cut_check(ctx, cut, A, J, jid, a0, net0, jpre, wa, wj, at)
    if not (wa and wa["step"] == "DONE" and wj and wj["step"] == "DONE"):
        ctx.log("  ❌ FAIL — the join did not finish on both radios (A %s, joiner %s)" % (wa and (wa["step"], wa["why"]),
                                                                                         wj and (wj["step"], wj["why"])))
        return 1
    # ── the checks: the master unchanged, the joiner in, the registry moved on ─────────────────────────────────────────
    time.sleep(3.0)
    a1 = _state(A); net1 = _net(A); j1 = _state(J)
    ctx.log("  A after: key %s T%s v%s role %s over %s registry %s" % (a1["kcv"], a1["term"], a1["ver"], a1["role"], a1["over"],
                                                                      net1 and (net1["members"], net1["next"])))
    ctx.log("  joiner after: key %s identity %s digest %s" % (j1["kcv"], j1["nid"], j1["digest"]))
    j_post_sig, f1 = _plan_read(J)
    fails = []
    if target != j_inuse:
        # filed on another channel: that channel hops the net's plan, the channel in use still its own (by its plan
        # line: version, own/base, ranges, hopset size — its digest moves with the key the join brought)
        if j_pre_sig is None or j_post_sig != j_pre_sig:
            fails.append("the joiner's channel in use (%d) changed plan (%s -> %s): the net's plan belongs to channel %d"
                         % (j_inuse, j_pre_sig, j_post_sig, target))
        B.mon(J, "chan %d" % target, read_secs=8); time.sleep(1.0)
        j1 = dict(j1, digest=_state(J)["digest"])
        B.mon(J, "chan %d" % j_inuse, read_secs=8)
        ctx.log("  joiner channel %d (the net's): digest %s" % (target, j1["digest"]))
    want_f = 1 if target != j_inuse else 0
    if f0 is None or f1 is None or f1 - f0 != want_f:
        fails.append("the joiner's filed-other moved %s -> %s; want +%d (a firmware without #114?)" % (f0, f1, want_f))
    fails += verdict(a0, a1, j1, net0, net1, jid)
    for f in fails:
        ctx.log("  ❌ %s" % f)
    if fails:
        return 1
    ctx.log("  ✅ joined: member %d (DMR ID %d) holds A's key and plan; A changed nothing of its own" % (net0["next"], jid))
    # ── voice, both ways, through the real recipe ───────────────────────────────────────────────────────────────────
    if args.get("vbert", "1") != "0":
        import vbert as VB
        va = {"arms": args.get("vbert_arms", "enc-fixed"), "dir": "matrix" if J != B.RX_ID else "both",
              "secs": args.get("vbert_secs", "60"), "overs": "1"}
        if va["dir"] == "matrix":                         # the net's radios only: those holding A's key now
            import _common as C
            net = net_members({s: C.seed_id(B.mon(s, "cfg show", read_secs=8) or "") for s in C.members()}, a1["kcv"])
            va["members"] = ",".join(C.member_tag(s) for s in net)
        ctx.log("  vbert %s" % va)
        vr = VB.run(ctx, va)
        if vr not in (0, None):
            ctx.log("  ❌ vbert after the join: rc=%s" % vr); return 1
    return 0


def _exchange(ctx, A, J, typed, beacon, finish, rxsecs, cut=None):
    """One invitation, as the operators run it: A `pair invite` (a code), the joiner `pair join <typed(code)>` and listens,
    A `pair beacon`; then wait for BOTH wizards to end (DONE or FAIL; the joiner's console is inside its listen until it
    ends). -> (A's wizard, the joiner's, the cut's record or None), or None when A gave no code (nothing was armed).
    cut=joiner|master|key: the joiner does NOT listen on its console (its background RX service receives, as on the front
    panel), its wizard is polled, and at its PLAN step the `cut` radio is reset; the reset radio's wizard then ends IDLE."""
    import _common as C
    import pairota as PO
    # the plan handover's evidence (#141): both radios' `ctl` before the invite, differenced after the wizards end
    actl0 = B.mon(A, "ctl", read_secs=10) or ""; jctl0 = B.mon(J, "ctl", read_secs=10) or ""
    t = B.mon(A, "pair invite", read_secs=10, idle_gap=4.0) or ""
    m = INVITE.search(t)
    if not m:
        ctx.log("  ⛔ no INVITE CODE from `pair invite`: %s" % " ".join(t.split())[:160]); return None
    code = m.group(1); jcode = typed(code)
    ctx.log("  A pair invite -> code %s; the joiner types %s" % (code, jcode))
    j = B.mon(J, "pair join %s" % jcode, read_secs=8) or ""
    ctx.log("  joiner pair join %s -> %s" % (jcode, " ".join(j.split())[:70]))
    box = {}; th = None
    if not cut:
        th = threading.Thread(target=lambda: box.update(rx=B.mon(J, "dmr2 rx d%d data" % rxsecs, read_secs=rxsecs + 20,
                                                                  idle_gap=8.0) or ""), daemon=True)
        th.start()
    time.sleep(6.0)
    tb = B.mon(A, "pair beacon %d" % beacon, read_secs=15, idle_gap=4.0) or ""
    ctx.log("  A pair beacon %d s: %s" % (beacon, " ".join(tb.split())[:100]))
    t_end = time.time() + finish; wa = wj = None; at = None
    # a wizard has ended: DONE or FAIL — or IDLE on the radio that was reset (its RAM, the wizard with it, went)
    ended = lambda w, reset: bool(w) and (w["step"] in ("DONE", "FAIL") or (reset and w["step"] == "IDLE"))
    while time.time() < t_end:
        if cut and at is None:
            victim = A if cut == "master" else J               # the radio reset is the one watched: no poll gap between
            if cut == "key":                                   # one read: the wizard and the blob from the same `pair`
                try:
                    tv = B.mon(victim, "pair", read_secs=6) or ""
                except B.BenchError:
                    tv = ""
                wv, blob = PO._wiz_text(tv), blob_of(tv)
                due, past = key_cut_due(wv, blob), ("CONFIRM", "PLAN", "DONE", "FAIL")
            else:
                wv, blob = PO._wiz(victim), None
                due, past = bool(wv) and wv["step"] == "PLAN", ("DONE", "FAIL")
            if due:
                at = {"a": wv, "j": PO._wiz(J)} if cut == "master" else {"j": wv, "a": PO._wiz(A), "blob": blob}
                ctx.log("  ✂ CUT: the %s's wizard reads %s%s (A %s, joiner %s) — resetting it (%s)"
                        % ("master" if cut == "master" else "joiner", wv["step"],
                           " with the key blob at %d/%d units" % blob if blob else "",
                           at["a"] and at["a"]["step"], at["j"] and at["j"]["step"], victim))
                C.reboot(victim, ctx)
                at["t"] = time.time()
                t_end = max(t_end, at["t"] + PAIR_FINISH_S + 30)   # the joiner left at PLAN gives up after PAIR_FINISH_S
                continue
            if wv and wv["step"] in past:
                ctx.log("  the %s's wizard reached %s %s before the cut could land%s" % (
                    "master" if cut == "master" else "joiner", wv["step"], wv["why"],
                    " (the key blob came whole between two reads)" if cut == "key" else ""))
                wa, wj = PO._wiz(A), PO._wiz(J)
                break
            time.sleep(1.0)
            continue
        wa = PO._wiz(A)
        if th is None or not th.is_alive():
            wj = PO._wiz(J)
        if ended(wa, cut == "master" and at) and ended(wj, cut == "joiner" and at):
            break
        time.sleep(5.0)
    if th is not None:
        th.join(timeout=5)
    ctx.log("  wizards: A %s | joiner %s" % (wa, wj))
    pa = B.mon(A, "pair", read_secs=6) or ""; pj = B.mon(J, "pair", read_secs=6) or ""
    ctx.log("  A: %s" % " ".join(pa.split())[:300]); ctx.log("  joiner: %s" % " ".join(pj.split())[:300])
    if not at:                                           # a reset radio's counters restarted: no delta to take
        _ho_evidence(ctx, A, J, actl0, jctl0)
    return wa, wj, at


def _ho_evidence(ctx, A, J, actl0, jctl0):
    """#141: what the master's plan handover took, both sides, as DELTAS over the exchange (the counters are since boot).
    The master commits a join when its ARQ reads every handover message ACKed; an ACK is taken only from the joiner's
    DMR ID with the message's N(S), and the joiner owes one only for a message that authenticated under the net's key.
    So A's acked= against the joiner's resp_due= / ack_withheld= / rej_auth= says whether the joiner really ACKed."""
    import ctlrx as CX
    import pairota as PO
    actl1 = B.mon(A, "ctl", read_secs=10) or ""; jctl1 = B.mon(J, "ctl", read_secs=10) or ""
    q0, q1 = CX._arq(actl0), CX._arq(actl1)
    if q0 and q1:
        ctx.log("  A handover ARQ: %s  pending=%d"
                % (" ".join("%s=%+d" % (k, q1[k] - q0[k]) for k in ("sent", "acked", "resends", "failed")), q1["pending"]))
    else:
        ctx.log("  A handover ARQ: no arq: line read (before %s, after %s)" % ("ok" if q0 else "UNREAD", "ok" if q1 else "UNREAD"))
    ctx.log("  A ctl: %s" % PO._ctl_delta(actl0, actl1))
    ctx.log("  joiner ctl: %s" % PO._ctl_delta(jctl0, jctl1))


def _cut_check(ctx, cut, A, J, jid, a0, net0, jpre, wa, wj, at):
    """After a cut=joiner|master|key exchange: cut_verdict on what the reset left. A joiner left OUT gets its site DMR ID back
    (a radio with no key is not frozen); one left IN is a member under jid and the site file must take it."""
    import benchlib as BL
    if at is None:
        ctx.log("  ⛔ NOT A TEST — the cut never landed (%s)" % ("the joiner's wizard never read LISTEN with its key blob part-received"
                                                            if cut == "key" else "the %s's wizard never read PLAN" % cut)); return 1
    time.sleep(3.0)
    a1 = _state(A); net1 = _net(A); j1 = _state(J)
    ctx.log("  A after: key %s T%s v%s role %s over %s registry %s" % (a1["kcv"], a1["term"], a1["ver"], a1["role"], a1["over"],
                                                                      net1 and (net1["members"], net1["next"])))
    ctx.log("  joiner after: key %s identity %s" % (j1["kcv"], j1["nid"]))
    outcome, fails = cut_verdict(cut, a0, a1, net0, net1, jpre, j1, jid, at, wa, wj)
    if outcome == "out":
        site = BL.member_dmr_id(J)
        B.mon(J, "dmrid %d" % site, read_secs=8)
        back = _dmrid(J)
        ctx.log("  joiner OUT (the key and identity it had before): its site DMR ID %s back: %s. %s"
                % (site, "yes" if back == site else "NO — reads %s" % back,
                   "A stored nothing (no REPLY reached it): DMR ID %d can join again" % jid if cut == "key" else
                   "DMR ID %d stays in A's registry at index %d (burned): a retry joins under a new ID" % (jid, net0["next"])))
        if back != site:
            fails.append("the joiner's site DMR ID did not take back (%s): the next preflight will refuse it" % back)
    elif outcome == "in":
        ctx.log("  joiner IN: member %d under DMR ID %d (it had saved before the reset) — the site file must take %d"
                % (net0["next"], jid, jid))
    for f in fails:
        ctx.log("  ❌ %s" % f)
    if fails:
        return 1
    ctx.log("  ✅ cut=%s: nothing half-joined — the joiner is %s; A changed nothing of its own and %s"
            % (cut, outcome.upper(), "stored no member (its registry unchanged)" if cut == "key" else
               "kept member %d (DMR ID %d) stored before the cut" % (net0["next"], jid)))
    return 0


def _refuse(ctx, mode, A, J, a0, net0, beacon, finish, rxsecs):
    """refuse=<mode>: a join that must be REFUSED, with nothing changed on either radio (refusal_verdict). wrongcode and
    dupid run on the joiner AS IT IS (a member keeps its key, index and plan); clash wipes it first (its DMR ID is frozen
    while it holds a key) and gives it clash_id() — afterwards it is left wiped under its OWN DMR ID again (two radios:
    the restore puts B back)."""
    import _common as C
    import pairota as PO
    if mode != "clash":
        return _refuse_exchange(ctx, mode, A, J, a0, net0, beacon, finish, rxsecs)
    own = _dmrid(J)
    cid = clash_id(net0["members"])
    w = " ".join((B.mon(J, "cfg wipe", read_secs=10) or "").split())
    if "WIPED" not in w:
        ctx.log("  ⛔ `cfg wipe` on the joiner did not report WIPED (%s)" % w[:90]); return 1
    C.reboot(J, ctx)
    try:
        B.mon(J, "dmrid %d" % cid, read_secs=8)
        if _dmrid(J) != cid:
            ctx.log("  ⛔ the joiner's DMR ID did not take %d" % cid); return 1
        ctx.log("  joiner wiped; DMR ID %d = low 16 bits 0x%04x, a member's (%s)" % (cid, cid & 0xFFFF, net0["members"]))
        return _refuse_exchange(ctx, mode, A, J, a0, net0, beacon, finish, rxsecs)
    finally:
        # its own DMR ID back (a wiped radio's ID is not frozen): the clash ID would fail every later preflight — the site
        # names this radio by its own ID, and two radios on one low 16 bits fight over mastership
        B.mon(J, "dmrid %d" % own, read_secs=8)
        back = _dmrid(J)
        ctx.log("  joiner's own DMR ID %s back: %s (it stays wiped: no key)" % (own, "yes" if back == own else "NO — reads %s" % back))


def _refuse_exchange(ctx, mode, A, J, a0, net0, beacon, finish, rxsecs):
    """The refused exchange itself and refusal_verdict on what it left."""
    import pairota as PO
    jpre = _state(J)
    ctx.log("  joiner before: key %s identity %s digest %s" % (jpre["kcv"], jpre["nid"], jpre["digest"]))
    ex = _exchange(ctx, A, J, PO._colliding_code if mode == "wrongcode" else (lambda code: code), beacon, finish, rxsecs)
    if ex is None:
        return 1
    wa, wj = ex[:2]
    time.sleep(3.0)
    a1 = _state(A); net1 = _net(A); j1 = _state(J)
    ctx.log("  A after: key %s T%s v%s role %s over %s registry %s admits/refused %s/%s -> %s/%s"
            % (a1["kcv"], a1["term"], a1["ver"], a1["role"], a1["over"], net1 and (net1["members"], net1["next"]),
               net0.get("admits"), net0.get("refused"), net1 and net1.get("admits"), net1 and net1.get("refused")))
    ctx.log("  joiner after: key %s identity %s digest %s" % (j1["kcv"], j1["nid"], j1["digest"]))
    fails = refusal_verdict(mode, a0, a1, net0, net1, jpre, j1, wa, wj)
    for f in fails:
        ctx.log("  ❌ %s" % f)
    if fails:
        return 1
    ctx.log("  ✅ refused (%s): inviter FAIL %s, joiner FAIL %s; nothing changed on either radio%s"
            % (mode, wa["why"], wj["why"], "; A's registry refused +1" if REFUSALS[mode][2] else "; the registry was never asked"))
    return 0


def _restore(ctx, A, J, j0, vlow, chans):
    """B back as it was: the site's DMR ID, the bench seed and role 1 (provision), its channel list, A's plan. -> True."""
    import _common as C
    import provision as PV
    ok = True
    ctx.log("  ── restore: B back to the site's DMR ID %s in A's net ──" % j0["site_id"])
    try:
        B.mon(J, "pair cancel", read_secs=6)
        if "WIPED" not in (B.mon(J, "cfg wipe", read_secs=10) or ""):
            ctx.log("  ❌ restore: `cfg wipe` did not report WIPED"); ok = False
        C.reboot(J, ctx)
        B.mon(J, "dmrid %d" % j0["site_id"], read_secs=8)
        if _dmrid(J) != j0["site_id"]:
            ctx.log("  ❌ restore: B's DMR ID is %s, not the site's %s" % (_dmrid(J), j0["site_id"])); ok = False
        pa = {"who": "rx"}
        if vlow:
            pa["vlow_rx"] = str(vlow)
        if PV.run(ctx, pa) not in (0, None):
            ctx.log("  ❌ restore: `provision who=rx` failed"); ok = False
        if chans and os.path.exists(chans) and PV.run(ctx, {"who": "rx", "chans": chans}) not in (0, None):
            ctx.log("  ❌ restore: B's channel list did not re-import (%s)" % chans); ok = False
        # A's plan to B: B listens while A advertises and pushes (B adopts a newer plan than the none it has)
        box = {}
        th = threading.Thread(target=lambda: box.update(rx=B.mon(J, "dmr2 rx d40 data", read_secs=60, idle_gap=8.0) or ""), daemon=True)
        th.start(); time.sleep(6.0)
        B.mon(A, "plan advert", read_secs=15, idle_gap=4.0); B.mon(A, "plan push", read_secs=20, idle_gap=4.0)
        th.join(timeout=70)
        # (no `plan save` on B: an adopted plan is saved on adoption, and a save bumps the version past A's)
        a, j = _state(A), _state(J)
        if j["kcv"] != a["kcv"] or not j["nid"] or j["nid"]["idx"] != 1 or j["nid"]["dmrid"] != j0["site_id"]:
            ctx.log("  ❌ restore: B is %s / %s, not A's key with idx 1 and DMR ID %s" % (j["kcv"], j["nid"], j0["site_id"])); ok = False
        if a["digest"] and j["digest"] != a["digest"]:
            ctx.log("  ❌ restore: B's hop plan is not A's (digest %s vs %s): `plan advert` + `plan push` on A" % (j["digest"], a["digest"]))
            ok = False
    except B.BenchError as e:
        ctx.log("  ❌ restore: %s" % e); ok = False
    if ok:
        ctx.log("  ✅ restored: B is member 1 of A's net again under DMR ID %s" % j0["site_id"])
    else:
        ctx.log("  ⚠ B is NOT as it was. By hand: `cfg wipe`, `dmrid %s`, `benchctl run provision who=rx`, the channel list "
                "(`provision who=rx chans=%s`), then A's plan (`plan advert`/`plan push` on A while B listens)" % (j0["site_id"], chans))
    return ok


def _selftest():
    """The parsers on the firmware's own lines, and the verdict / precondition / ID choice, each against a fault it must
    catch (R-C3)."""
    ok = True
    def check(c, what):
        nonlocal ok
        if not c:
            print("  FAIL %s" % what); ok = False
    net_txt = ("net: members=3 next=18 kcv=0x0A1B2C3D invite: ready\n  [0] 2310101 R-1A2B (this radio)\n  [1] 2310202\n"
               "  [17] 2311717\n  admits=1 refused=0 saves=3 savefail=0 rebuilt=1 lost=0 skips=1\n")
    n = parse_net(net_txt)
    check(n and n["n"] == 3 and n["next"] == 18 and n["ready"] and n["members"] == {0: 2310101, 1: 2310202, 17: 2311717},
          "parse_net reads `plan net`")
    n2 = parse_net("net: members=1 next=2 kcv=0x01 PEER-UNKNOWN invite: the other member's DMR ID is not known yet\n  [0] 5\n")
    check(n2 and n2["peer_unknown"] and not n2["ready"], "parse_net reads an invite that is refused")
    check(parse_nid("  NET: idx=18 (granted) dmrid=2310505 (frozen while this key is held; `cfg wipe` lifts it)") ==
          {"idx": 18, "dmrid": 2310505, "granted": True}, "parse_nid reads a granted identity")
    check(parse_nid("  NET: idx=1 (the role) dmrid=2310202 (frozen while") == {"idx": 1, "dmrid": 2310202, "granted": False},
          "parse_nid reads a pair's identity")
    check(parse_nid("  NET: none (no stored key: the DMR ID is not frozen)") is None, "parse_nid: no key")
    # fresh_id never hands out a member's ID nor one whose low 16 bits clash, nor a reserved one
    mem = {0: 0x23A101, 1: 0x23B202}
    f = fresh_id(0x23B202, mem)
    check(f is not None and id_ok(f, mem) and (f & 0xFFFF) not in (0xA101, 0xB202), "fresh_id: a free DMR ID (%s)" % f)
    check(not id_ok(0x24B202, mem) and not id_ok(0x230000, mem) and not id_ok(0x23FFFF, mem) and not id_ok(0x23A101, mem),
          "id_ok refuses a low-16 clash, reserved, a member")
    naive = lambda base, m: base + 0x10000           # FAULT: a different ID with the SAME low 16 bits
    check(not id_ok(naive(0x23B202, mem), mem), "★ R-C3: a low-16 clash from a naive ID choice is refused by id_ok")
    # the verdict
    a0 = {"kcv": "kcv:11", "role": "0", "term": 5, "ver": (5, 2), "over": 40, "digest": "ab"}
    net0 = {"next": 2, "members": {0: 1, 1: 2}}
    net1 = {"next": 3, "members": {0: 1, 1: 2, 2: 77}}
    j1 = {"kcv": "kcv:11", "nid": {"idx": 2, "dmrid": 77, "granted": True}, "digest": "ab"}
    check(verdict(a0, dict(a0), j1, net0, net1, 77) == [], "verdict: a good join passes")
    for k, v in (("kcv", "kcv:22"), ("role", "1"), ("term", 6), ("ver", (6, 0)), ("over", 41)):
        bad = dict(a0); bad[k] = v
        check(verdict(a0, bad, dict(j1, kcv=bad["kcv"]), net0, net1, 77) != [],
              "★ R-C3: the master's %s changing (a re-root / seizure / new IV) fails the verdict" % k)
    check(verdict(a0, dict(a0), dict(j1, nid={"idx": 3, "dmrid": 77, "granted": True}), net0, net1, 77) != [],
          "★ R-C3: the joiner at another index than A's next fails")
    check(verdict(a0, dict(a0), dict(j1, kcv="kcv:99"), net0, net1, 77) != [], "★ R-C3: the joiner on another key fails")
    check(verdict(a0, dict(a0), dict(j1, nid={"idx": 2, "dmrid": 77, "granted": False}), net0, net1, 77) != [],
          "★ R-C3: an index not granted (the role's) fails")
    check(verdict(a0, dict(a0), j1, net0, dict(net1, next=2), 77) != [], "★ R-C3: A's next not moved on fails")
    check(verdict(a0, dict(a0), dict(j1, digest="cd"), net0, net1, 77) != [], "★ R-C3: the joiner on another plan fails")
    # the precondition
    a = {"kcv": "kcv:11", "master": True, "net": {"ready": True, "why": "ready", "members": {0: 10, 1: 20}, "next": 2}}
    jb = {"kcv": "kcv:11", "nid": {"idx": 1, "dmrid": 20, "granted": False}}
    check(precondition("rx", a, jb, 1, "kcv:11") is None, "precondition: the bench pair on the bench seed may run")
    check(precondition("rx", a, jb, 1, "kcv:99") is not None, "★ precondition: restore=1 off the bench seed is refused")
    check(precondition("rx", a, jb, 0, "kcv:99") is None, "precondition: restore=0 off the bench seed may run")
    check(precondition("rx", dict(a, master=False), jb, 0, "") is not None, "★ precondition: a slave A is refused")
    check(precondition("rx", a, dict(jb, kcv="kcv:12"), 0, "") is not None, "★ precondition: B on another key is refused")
    check(precondition("rx", a, dict(jb, nid={"idx": 1, "dmrid": 21, "granted": False}), 0, "") is not None,
          "★ precondition: B not in A's registry is refused")
    check(precondition("rx", dict(a, net=dict(a["net"], ready=False, why="x")), jb, 0, "") is not None,
          "★ precondition: an A that cannot invite is refused")
    check([_member_index(w) for w in ("m2", "m3", "m11", "m1", "m0", "mx", "rx", "", None)] == [2, 3, 11, None, None, None, None, None, None],
          "who=m<i>: a further member (i >= 2) by its index; m0/m1 are the tx/rx roles, anything else refused")
    check(ALL_MEMBERS({"who": "m3"}) and not ALL_MEMBERS({"who": "rx"}), "a fourth member's join drives every member; the pair's does not")
    check(precondition("m2", a, {"site_id": 20}, 0, "") is not None, "★ precondition: C already a member is refused")
    check(precondition("m2", a, {"site_id": 30}, 0, "") is None, "precondition: a new C may join")
    check(precondition("m2", a, {"site_id": (20 & 0xFFFF) | 0x10000}, 0, "") is not None, "★ precondition: C clashing low 16 bits")
    check(kcv_of("00" * 32).startswith("kcv:") and len(kcv_of("00" * 32)) == 12, "kcv_of is the reader's shape")
    check(precondition("m2", a, {"site_id": 20, "join_id": 30}, 0, "") is None, "precondition: C may join under newid=")
    check(precondition("m2", a, {"site_id": 30, "join_id": 20}, 0, "") is not None, "★ precondition: newid= a member is refused")
    # the registry counters (net_reg.inc.c nreg_show's own line)
    check(n["admits"] == 1 and n["refused"] == 0, "parse_net reads admits= refused=")
    check(parse_net("net: members=1 next=2 kcv=0x01 invite: ready\n  [0] 5\n")["refused"] is None,
          "parse_net: no counters line = None (never 0)")
    # clash_id: a member's low 16 bits under other high bits, itself no member, in range
    cm = {0: 16564636, 1: 16223694, 2: 9098057}
    c = clash_id(cm)
    check(c is not None and (c & 0xFFFF) in {v & 0xFFFF for v in cm.values()} and c not in cm.values() and 1 <= c <= DMR_ID_MAX
          and not id_ok(c, cm), "clash_id: %s clashes on the low 16 bits only" % c)
    # the refusal verdict: a clean refusal passes; each way a refusal can be faked or leak must fail it (R-C3)
    rn0 = {"next": 3, "members": {0: 1, 1: 2, 2: 3}, "admits": 1, "refused": 0}
    rj = {"kcv": "kcv:11", "nid": {"idx": 2, "dmrid": 3, "granted": True}, "digest": "ab"}
    fa = lambda why: {"step": "FAIL", "why": why}
    good = {"dupid": (dict(rn0, refused=1), fa("DMRID"), fa("DMRID")), "clash": (dict(rn0, refused=1), fa("DMRID"), fa("DMRID")),
            "wrongcode": (dict(rn0), fa("MISMATCH"), fa("LOST"))}
    for mode, (rn1, wa, wj) in good.items():
        check(refusal_verdict(mode, a0, dict(a0), rn0, rn1, rj, dict(rj), wa, wj) == [], "refusal_verdict: a clean %s passes" % mode)
    rn1, wa, wj = good["dupid"]
    for what, args in (
            ("the master's key changed", (dict(a0, kcv="kcv:22"), rn1, dict(rj), wa, wj)),
            ("the master's over counter moved", (dict(a0, over=41), rn1, dict(rj), wa, wj)),
            ("a member added", (dict(a0), dict(rn1, members={0: 1, 1: 2, 2: 3, 3: 9}), dict(rj), wa, wj)),
            ("an index used (next moved)", (dict(a0), dict(rn1, next=4), dict(rj), wa, wj)),
            ("an admit counted", (dict(a0), dict(rn1, admits=2), dict(rj), wa, wj)),
            ("the registry never refused it (refused= unchanged)", (dict(a0), dict(rn0), dict(rj), wa, wj)),
            ("the counters did not read", (dict(a0), dict(rn1, refused=None), dict(rj), wa, wj)),
            ("the joiner's key changed", (dict(a0), rn1, dict(rj, kcv="kcv:99"), wa, wj)),
            ("the joiner's identity changed", (dict(a0), rn1, dict(rj, nid={"idx": 3, "dmrid": 3, "granted": True}), wa, wj)),
            ("the joiner's plan changed", (dict(a0), rn1, dict(rj, digest="cd"), wa, wj)),
            ("the inviter reached DONE", (dict(a0), rn1, dict(rj), {"step": "DONE", "why": ""}, wj)),
            ("a refusal for another reason (NOPEER: never heard)", (dict(a0), rn1, dict(rj), fa("NOPEER"), wj)),
            ("the joiner's wizard did not read", (dict(a0), rn1, dict(rj), wa, None))):
        a1_, net1_, j1_, wa_, wj_ = args
        check(refusal_verdict("dupid", a0, a1_, rn0, net1_, rj, j1_, wa_, wj_) != [], "★ R-C3: refusal_verdict catches %s" % what)
    check(refusal_verdict("wrongcode", a0, dict(a0), rn0, dict(rn0, refused=1), rj, dict(rj), fa("MISMATCH"), fa("LOST")) != [],
          "★ R-C3: a wrong code the REGISTRY refused (the proof was never checked) fails")
    check(refusal_verdict("wrongcode", a0, dict(a0), rn0, dict(rn0), rj, dict(rj), fa("NOPEER"), fa("NOPEER")) != [],
          "★ R-C3: a wrong code never heard (inviter NOPEER, not MISMATCH) fails")
    # precondition_refuse
    check(precondition_refuse("dupid", a, {"dmrid": 20}) is None, "precondition_refuse: dupid on a member may run")
    check(precondition_refuse("dupid", a, {"dmrid": 30}) is not None, "★ precondition_refuse: dupid on a non-member is refused")
    check(precondition_refuse("wrongcode", dict(a, master=False), {"dmrid": 20}) is not None,
          "★ precondition_refuse: a slave inviter is refused")
    check(precondition_refuse("clash", a, {"dmrid": 99}) is None, "precondition_refuse: clash may run")
    # #114: the channel list rows (chan_show_rec after reply_text) and where the net's plan must land
    m_list = ("1   VHF 145.500  145.500  DMR  pwr=1 Cc1 TS1 TG 9 clear\n8   UHF 440.000  440.000  DMR  pwr=1 Cc1 TS1 TG 9 clear\n"
              "*17  DMR ENC      440.000  DMR  pwr=0 Cc1 TS1 TG 9 AES\n12  FM TEST      440.000  FM   pwr=1 Wide T- R- sq=carrier\n")
    mr = parse_chans(m_list)
    check(len(mr) == 4 and mr[2] == {"no": 17, "inuse": True, "khz": 440000, "dmr": True, "cc": 1} and mr[3]["cc"] is None
          and not mr[3]["dmr"], "parse_chans reads `chan list` (%s)" % mr)
    j_on1 = parse_chans("*1   VHF 145.500  145.500  DMR  pwr=1 Cc1 TS1 TG 9 clear\n8   UHF 440.000  440.000  DMR  pwr=1 Cc1 TS1 TG 9 clear\n"
                        "9   UHF 440.000  440.000  DMR  pwr=1 Cc1 TS1 TG 9 clear\n")
    check(file_target(mr, j_on1) == (8, 1), "★ #114 on another net's channel: the LOWEST channel of the master's net (%s)" % (file_target(mr, j_on1),))
    j_on9 = [dict(r, inuse=(r["no"] == 9)) for r in j_on1]
    check(file_target(mr, j_on9) == (9, 9), "★ #114 on a channel of the net: that one (%s)" % (file_target(mr, j_on9),))
    j_cc2 = [dict(r, cc=2) if r["no"] in (8, 9) else r for r in j_on1]
    check(file_target(mr, j_cc2) == (1, 1), "★ #114 the frequency with another Cc is another net: the channel in use (%s)" % (file_target(mr, j_cc2),))
    j_fm = [dict(r, dmr=False) if r["no"] == 8 else r for r in j_on1]
    check(file_target(mr, j_fm) == (9, 1), "#114 an FM channel of the frequency is skipped (%s)" % (file_target(mr, j_fm),))
    check(file_target([], j_on1) == (None, None), "#114 an unread list is (None, None), never a guess")
    sig = PLAN_SIG.search("plan v0.0  ch 1 base  slave T21 (master=49564)  ranges=0  hopset N=0  VALID  band=live")
    check(sig and sig.groups() == ("0", "0", "base", "0", "0"), "PLAN_SIG reads a base, empty plan line (%s)" % (sig and sig.groups(),))
    sig2 = PLAN_SIG.search("plan v21.1  ch 17 own  MASTER T21  ranges=2  hopset N=3520  VALID  band=live")
    check(sig2 and sig2.groups() == ("21", "1", "own", "2", "3520"), "PLAN_SIG reads an own plan line")
    check(FILED_RE.search("sync: adv tx=0/rx=1  applied=1 rejected=0 other-net=0  pair-handover=0 filed-other=1").group(1) == "1",
          "FILED_RE reads the sync line")
    freq_only = lambda m, j: next((r["no"] for r in sorted(j, key=lambda r: r["no"]) if r["khz"] == [x for x in m if x["inuse"]][0]["khz"]), None)
    check(freq_only(mr, j_cc2) != file_target(mr, j_cc2)[0], "★ R-C3: a frequency-only rule would file on the wrong Cc (caught)")
    # the power cut (cut=joiner|master): a clean cut of each kind passes; each way a cut can half-join, or not be a cut,
    # must fail it (R-C3). jpre = the joiner before the exchange: after a wipe, `cfg show` reads the ALL-ZERO seed's check
    # value as its key (HW 2026-12-02 19:18Z: kcv:f55254c5) — "no key" is that, never None.
    Z = kcv_of("00" * 32)
    cn0 = {"next": 6, "members": {0: 1, 1: 2, 5: 9}}
    cn1 = {"next": 7, "members": {0: 1, 1: 2, 5: 9, 6: 77}}
    at = {"j": {"step": "PLAN", "why": ""}, "a": {"step": "PLAN", "why": ""}}
    w = lambda s, why="": {"step": s, "why": why}
    jpre = {"kcv": Z, "nid": None}
    out_j = {"kcv": Z, "nid": None}
    in_j = {"kcv": "kcv:11", "nid": {"idx": 6, "dmrid": 77, "granted": True}}
    check(Z == "kcv:f55254c5", "the zero seed's check value is the one a wiped radio printed on the bench (%s)" % Z)
    clean = {("joiner", "out"): (dict(a0), out_j, w("FAIL", "PLAN"), w("IDLE")),
             ("joiner", "in"): (dict(a0), in_j, w("DONE"), w("IDLE")),
             ("master", "out"): (dict(a0, over=a0["over"] + 4), out_j, w("IDLE"), w("FAIL", "LOST")),
             ("master", "in"): (dict(a0), in_j, w("IDLE"), w("DONE"))}
    for (cutk, want), (a1_, j1_, wa_, wj_) in clean.items():
        r = cut_verdict(cutk, a0, a1_, cn0, cn1, jpre, j1_, 77, at, wa_, wj_)
        check(r == (want, []), "cut_verdict: a clean cut=%s leaving the joiner %s passes (%s)" % (cutk, want, r))
    r = cut_verdict("master", a0, dict(a0, over=a0["over"] + 4), cn0, cn1, jpre, out_j, 77,
                    dict(at, j=w("CONFIRM")), w("IDLE"), w("FAIL", "LOST"))
    check(r == ("out", []), "cut_verdict: a master reset while the joiner still waits at CONFIRM passes (%s)" % (r,))
    held = {"kcv": "kcv:33", "nid": {"idx": 2, "dmrid": 77, "granted": True}}     # a joiner that held another net's key
    r = cut_verdict("joiner", a0, dict(a0), cn0, cn1, held, dict(held), 77, at, w("FAIL", "PLAN"), w("IDLE"))
    check(r == ("out", []), "cut_verdict: OUT is the key AND identity held before, whatever they were (%s)" % (r,))
    jbase = clean[("joiner", "out")]; mbase = clean[("master", "out")]
    for what, cutk, args in (
            ("the joiner with the net's key and its old (no) identity", "joiner", (jbase[0], dict(out_j, kcv="kcv:11"), jbase[2], jbase[3], cn1, at, jpre)),
            ("the joiner with the granted identity and its old key", "joiner", (jbase[0], dict(out_j, nid=in_j["nid"]), jbase[2], jbase[3], cn1, at, jpre)),
            ("the joiner on a third key", "master", (mbase[0], dict(out_j, kcv="kcv:99"), mbase[2], mbase[3], cn1, at, jpre)),
            ("the joiner's key not read", "master", (mbase[0], dict(out_j, kcv=None), mbase[2], mbase[3], cn1, at, jpre)),
            ("no reading of the joiner before the exchange", "joiner", (jbase[0], out_j, jbase[2], jbase[3], cn1, at, None)),
            ("a joiner that held the net's key before (OUT cannot be told from IN)", "joiner",
             (jbase[0], dict(out_j, kcv="kcv:11"), jbase[2], jbase[3], cn1, at, dict(jpre, kcv="kcv:11"))),
            ("the joiner in at another index", "master", (mbase[0], dict(in_j, nid=dict(in_j["nid"], idx=7)), mbase[2], w("DONE"), cn1, at, jpre)),
            ("the joiner in on another key", "master", (mbase[0], dict(in_j, kcv="kcv:99"), mbase[2], w("DONE"), cn1, at, jpre)),
            ("the registry lost the member (not written ahead)", "master", (mbase[0], out_j, mbase[2], mbase[3], dict(cn0), at, jpre)),
            ("next not moved on", "master", (mbase[0], out_j, mbase[2], mbase[3], dict(cn1, next=6), at, jpre)),
            ("next moved on but the index holds another DMR ID", "master",
             (mbase[0], out_j, mbase[2], mbase[3], dict(cn1, members={0: 1, 1: 2, 5: 9, 6: 78}), at, jpre)),
            ("next moved on but an older member gone", "joiner", (jbase[0], out_j, jbase[2], jbase[3], dict(cn1, members={0: 1, 1: 2, 6: 77}), at, jpre)),
            ("the master's key changed", "joiner", (dict(a0, kcv="kcv:22"), out_j, jbase[2], jbase[3], cn1, at, jpre)),
            ("the master's term changed", "master", (dict(mbase[0], term=6), out_j, mbase[2], mbase[3], cn1, at, jpre)),
            ("the master's over counter lower after its reset", "master", (dict(a0, over=a0["over"] - 1), out_j, mbase[2], mbase[3], cn1, at, jpre)),
            ("the master's over counter moved though only the joiner was reset", "joiner", (dict(a0, over=a0["over"] + 1), out_j, jbase[2], jbase[3], cn1, at, jpre)),
            ("a cut that did not land at PLAN", "joiner", (jbase[0], out_j, jbase[2], jbase[3], cn1, dict(at, j=w("CONFIRM")), jpre)),
            ("a master reset after it had finished (DONE: HW 19:30Z)", "master", (mbase[0], in_j, w("IDLE"), w("DONE"), cn1, dict(at, a=w("DONE")), jpre)),
            ("a master reset before its PLAN step", "master", (mbase[0], out_j, mbase[2], mbase[3], cn1, dict(at, a=w("OFFER")), jpre)),
            ("no cut at all", "joiner", (jbase[0], out_j, jbase[2], jbase[3], cn1, None, jpre)),
            ("the master DONE while the joiner is out", "joiner", (jbase[0], out_j, w("DONE"), jbase[3], cn1, at, jpre)),
            ("the reset joiner's wizard not IDLE (no reset)", "joiner", (jbase[0], out_j, jbase[2], w("FAIL", "LOST"), cn1, at, jpre)),
            ("the reset master's wizard not IDLE (no reset)", "master", (mbase[0], out_j, w("FAIL", "PLAN"), mbase[3], cn1, at, jpre)),
            ("the joiner's wizard never ended", "master", (mbase[0], out_j, mbase[2], w("PLAN"), cn1, at, jpre)),
            ("the joiner in while its wizard FAILed", "master", (mbase[0], in_j, mbase[2], w("FAIL", "LOST"), cn1, at, jpre))):
        a1_, j1_, wa_, wj_, n1_, at_, jp_ = args
        r = cut_verdict(cutk, a0, a1_, cn0, n1_, jp_, j1_, 77, at_, wa_, wj_)
        check(r[1] != [], "★ R-C3: cut_verdict catches %s (%s)" % (what, r))
    # cut=key (#129, a power cut mid key blob): the joiner reset at LISTEN with the master's ek part-received — the master
    # has had no REPLY, so it stores nothing and ends FAIL; the joiner comes back OUT
    check(blob_of("x\n  pair pq: armed=1 blob=90/198 waiting trailer-bad=0\n") == (90, 198)
          and blob_of("  pair pq: armed=0 trailer-bad=0 kem-bad=0") is None, "blob_of reads `pair`'s hybrid line")
    check(key_cut_due(w("LISTEN"), (1, 198)) and key_cut_due(w("LISTEN"), (197, 198)),
          "key_cut_due fires at LISTEN with the blob started and not whole")
    for what, wv_, b_ in (("no unit yet", w("LISTEN"), (0, 198)), ("the blob whole", w("LISTEN"), (198, 198)),
                          ("the REPLY gone (CONFIRM)", w("CONFIRM"), (90, 198)), ("no pairing armed", w("LISTEN"), None)):
        check(not key_cut_due(wv_, b_), "★ R-C3: key_cut_due holds off with %s" % what)
    atk = {"j": w("LISTEN"), "a": w("OFFER"), "blob": (90, 198)}
    r = cut_verdict("key", a0, dict(a0), cn0, dict(cn0), jpre, out_j, 77, atk, w("FAIL", "NOPEER"), w("IDLE"))
    check(r == ("out", []), "cut_verdict: a clean cut=key leaving the joiner OUT and A's registry unchanged passes (%s)" % (r,))
    for what, (a1_, j1_, wa_, wj_, n1_, at_) in (
            ("a key cut once the blob was whole", (dict(a0), out_j, w("FAIL", "NOPEER"), w("IDLE"), dict(cn0), dict(atk, blob=(198, 198)))),
            ("a key cut before any of the blob", (dict(a0), out_j, w("FAIL", "NOPEER"), w("IDLE"), dict(cn0), dict(atk, blob=(0, 198)))),
            ("a key cut after the REPLY (CONFIRM)", (dict(a0), out_j, w("FAIL", "NOPEER"), w("IDLE"), dict(cn0), dict(atk, j=w("CONFIRM")))),
            ("no key cut at all", (dict(a0), out_j, w("FAIL", "NOPEER"), w("IDLE"), dict(cn0), None)),
            ("the master storing a member with no REPLY", (dict(a0), out_j, w("FAIL", "NOPEER"), w("IDLE"), cn1, atk)),
            ("the master's next moved on", (dict(a0), out_j, w("FAIL", "NOPEER"), w("IDLE"), dict(cn0, next=7), atk)),
            ("the master DONE with the joiner out", (dict(a0), out_j, w("DONE"), w("IDLE"), dict(cn0), atk)),
            ("the master's wizard never ended", (dict(a0), out_j, w("OFFER"), w("IDLE"), dict(cn0), atk)),
            ("the joiner IN after a reset before its REPLY", (dict(a0), in_j, w("FAIL", "NOPEER"), w("IDLE"), dict(cn0), atk)),
            ("the reset joiner's wizard not IDLE", (dict(a0), out_j, w("FAIL", "NOPEER"), w("FAIL", "LOST"), dict(cn0), atk)),
            ("the master's over counter moved", (dict(a0, over=a0["over"] + 1), out_j, w("FAIL", "NOPEER"), w("IDLE"), dict(cn0), atk)),
            ("the master's key changed", (dict(a0, kcv="kcv:22"), out_j, w("FAIL", "NOPEER"), w("IDLE"), dict(cn0), atk))):
        r = cut_verdict("key", a0, a1_, cn0, n1_, jpre, j1_, 77, at_, wa_, wj_)
        check(r[1] != [], "★ R-C3: cut_verdict (cut=key) catches %s (%s)" % (what, r))
    # net_members: the post-join voice matrix is the net's radios (those holding A's key), in the bench's order
    km = {"T": "kcv:aa", "R": "kcv:aa", "M": "kcv:aa", "N": "kcv:bb", "Z": None}
    check(net_members(km, "kcv:aa") == ["T", "R", "M"], "net_members keeps the radios holding the net's key, in order")
    check(net_members(km, None) == [], "net_members: no key read for the master, no members (not every radio)")
    for what, fn in (("every radio, whatever its key", lambda k, w: list(k)),
                     ("the radios NOT holding the key", lambda k, w: [s for s, x in k.items() if x != w])):
        check(fn(km, "kcv:aa") != ["T", "R", "M"], "★ R-C3: the check refuses %s" % what)
    print("joinota selftest: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__" and "--selftest" in sys.argv:
    sys.exit(_selftest())
