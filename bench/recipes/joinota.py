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
      via=tx|rx (#145: which net radio invites; default tx. via=rx needs rx to be the net's master — re-key with
               `pairota init=rx` first — and a further member as the joiner (who=m<i>), never a refusal or a cut)
      hackrf=1 (#145: the exchange ON AIR, an independent receiver: when the master's wizard has matched the REPLY — its
               CONFIRM and plan now air, and re-air after each REPLY — the HackRF records the rendezvous channel the
               joiner's `pair join` named for 150 s; pairota's airing list (UTC, length, dBFS: who keyed) and dsd-fme decode.
               Not with cut=)
      listen=1 (`dmr2 rx d<secs> data` on the joiner's console for the exchange — beacon + 45 s. Default 0 since
               2026-12-08 (#155): the joiner receives on its background service, as from the front panel, and its wizard
               is polled, so the finish is read as it happens. A console listen holds the joiner's console past the
               registry's window: its post-join hold lands too late and the registry check is UNVERIFIED)
      tape=1 (#145: the joiner's SCT wire, `sct tape rxbad`, frozen just after its first bad receive — an over of bursts
             with no header, or a pairing frame damaged on the air — saved as joiner_tape.txt; decode: tape_decode.py)
      hop=1 (#155: the FIELD case — at its DONE the master reloads its stored plan (`plan load stored`, as vbert's FH arm
             and a boot do) and the joiner keeps hopping the plan the join armed, so BOTH hop the net's plan through
             the registry's window; the joiner's registry must equal A's (a miss FAILS) — counted only when both read
             one plan (size + digest) armed, A's reload within 15 s of its first DONE read, else UNVERIFIED. Both go back to the bench
             channel before vbert. Default 0: the joiner is held on the bench channel with the master. Not with cut=
             or refuse=)
      probe=1|<cmd;cmd> (#145: the radios' RF state WHILE the joiner's wizard waits for the CONFIRM — read once it has sat
             in CONFIRM 30 s, so it has keyed and its receive is the damaged one — and AFTER both wizards end; saved as
             probe_<during|after>_<joiner|master>.txt, and every field that differs logged. 1 = `st` (RSSI, PLL, AT1846S
             0x30/0x1F/0x3A/0x44, pins), `pa`, AT1846S 0x05/0x32/0x33/0x34/0x48/0x49. Read-only commands only; needs
             listen=0, not with cut=)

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
NET_TOJ  = re.compile(r"to-joiner=(\d+)")
PB_HEAD  = re.compile(r"pb roster (\d+)/")
PB_ROW   = re.compile(r"\bidx (\d+)\s+(?:HERE|gone)\s+id (\d+|--)")
# #155: the master sends its registry PAIR_LINGER_MS + PAIR_PARK_MARGIN_MS (25 s) after its finish, the joiner's copy
# under the ARQ (5 tries x 7.5 s): the joiner holds it ~65 s after the finish at worst. Polled up to this long.
JOINER_REG_WAIT_S = 90
# #155: the post-join hold must land before the registry is due — 25 s after the master's finish (the joiner's linger ends
# at 20 s, the master's first group try at 25). It runs at the first DONE read; this bounds that read's lag + the hold.
HOLD_BY_S = 15
NID_RE   = re.compile(r"NET: idx=(\d+) \((granted|the role)\) dmrid=(\d+)")
MS_RE    = re.compile(r"\b(MASTER|slave) T(\d+)")
VER_RE   = re.compile(r"plan v(\d+)\.(\d+)")
DIG_RE   = re.compile(r"digest=([0-9A-Fa-f]{16})")
OVER_RE  = re.compile(r"\bover=(\d+) lease-hi=(\d+)")
INVITE   = re.compile(r"INVITE CODE:\s*(\d{6})")
RENDEZ   = re.compile(r"rendezvous (\d{5,7}) kHz")


def rendezvous_khz(text):
    """Pure (--selftest): the pairing channel `pair join` names (`... rendezvous 440000 kHz Cc 1 Slot 1`) -> kHz, or None."""
    m = RENDEZ.search(text or "")
    return int(m.group(1)) if m else None


def hrf_due(w):
    """Pure (--selftest): start the join's HackRF capture now? The master's wizard has matched the joiner's REPLY (its
    CONFIRM and the plan handover air from here, and re-air after every REPLY) — not before (a 150 s capture of OFFERs
    would end before the first CONFIRM)."""
    return bool(w) and (bool(w.get("matched")) or w.get("step") in ("CONFIRM", "PLAN"))


# #145 probe=: the joiner's RF chip and pins WHILE its wizard waits for the CONFIRM (it has keyed: its receive is damaged
# then — first burst clean, ~0.45 s lost, every block flagged; SCT tapes 2026-12-07) against AFTER both wizards ended (whole
# again at the same master level). One state read each time, both radios, diffed. READ-ONLY commands only: `pa` alone
# is the status read (`pa safe` acts), `rf r <reg>` reads one AT1846S register.
PROBE_DEFAULT = "st;pa;rf r 05;rf r 32;rf r 33;rf r 34;rf r 48;rf r 49"
PROBE_READONLY = ("st", "status", "pa", "ctl", "pair", "dmr2 stat")
PROBE_RFREAD = re.compile(r"rf r [0-9a-fA-F]{1,2}")
PROBE_WAIT_S = 30          # the joiner has sat in CONFIRM this long: it has aired at least one REPLY (~14 s each)
PROBE_KV = re.compile(r"(0x[0-9A-Fa-f]{2}|reg [0-9A-Fa-f]{2}|[A-Za-z][\w-]*)\s?=\s?(-?(?:0x)?[0-9A-Fa-f]+)")
PROBE_KEYED = re.compile(r"MODE: \S+\s+TX\b")


def probe_cmds(spec):
    """Pure (--selftest): probe= -> its commands ('1' = PROBE_DEFAULT; ';'-separated), [] when not asked, None when any is
    not a read (the whole probe is refused, not trimmed)."""
    if not spec:
        return []
    cmds = [c.strip() for c in (PROBE_DEFAULT if spec == "1" else spec).split(";") if c.strip()]
    ok = all(c in PROBE_READONLY or PROBE_RFREAD.fullmatch(c) for c in cmds)
    return cmds if cmds and ok else None


def probe_kv(text):
    """Pure (--selftest): every `name=value` a probe printed, per command section (`## cmd`), as {'cmd:name': value}."""
    out, sec = {}, ""
    for ln in (text or "").splitlines():
        if ln.startswith("## "):
            sec = ln[3:].strip(); continue
        for k, v in PROBE_KV.findall(ln):
            out.setdefault("%s:%s" % (sec, k), v)
    return out


def probe_diff(during, after):
    """Pure (--selftest): the fields that differ between the two reads -> ['cmd:name during->after', ...] (a field only one
    read has shows '-' for the other)."""
    a, b = probe_kv(during), probe_kv(after)
    return ["%s %s->%s" % (k, a.get(k, "-"), b.get(k, "-")) for k in sorted(set(a) | set(b)) if a.get(k) != b.get(k)]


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
            "admits": int(c.group(1)) if c else None, "refused": int(c.group(2)) if c else None,
            "to_joiner": int(NET_TOJ.search(body).group(1)) if NET_TOJ.search(body) else None}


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
    """`pair`'s text -> (units parked, the data units that complete it), or None when no pairing session is armed.
    Since #160 the parked count includes the blob's 32 parity units: any 198 of its 230 complete it, so it may read
    past the second number (complete); 0 < parked < needed is still "part-received" (key_cut_due)."""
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
    # A digest that did not read is UNVERIFIED — said as such, and still a failure, never a pass (R-C5): 2026-12-08 a reply
    # lost to a USB drop (#127) was reported as "the joiner's hop plan is not A's", while the joiner held A's plan.
    if a1.get("digest") is None or j1.get("digest") is None:
        out.append("a hop-plan digest did not read (A %s, joiner %s): the plans are UNVERIFIED, not compared"
                   % (a1.get("digest"), j1.get("digest")))
    elif j1.get("digest") != a1.get("digest"):
        out.append("the joiner's hop plan is not A's (digest %s vs %s)" % (j1.get("digest"), a1.get("digest")))
    return out


# ── reading a radio ─────────────────────────────────────────────────────────────────────────────────────────────────
def _state(sid):
    """The master-side state the join must leave alone, and what the joiner is compared with."""
    import _common as C
    import pairota as PO
    cs = B.mon(sid, "cfg show", read_secs=8) or ""
    pl = _plan_text(sid)
    st = B.mon(sid, "dmr2 role", read_secs=10) or ""    # the v3 over counter and lease are printed by `dmr2 role`
    ms, ver, dig, ov = MS_RE.search(pl), VER_RE.search(pl), DIG_RE.search(pl), OVER_RE.search(st)
    return {"kcv": C.seed_id(cs), "nid": parse_nid(cs), "role": PO._role(sid),
            "master": bool(ms and ms.group(1) == "MASTER"), "term": int(ms.group(2)) if ms else None,
            "ver": (int(ver.group(1)), int(ver.group(2))) if ver else None, "digest": dig.group(1).lower() if dig else None,
            "over": int(ov.group(1)) if ov else None}


def _plan_text(sid, tries=3):
    """`plan`'s reply, read again when it came back without its digest line — a reply lost to a USB drop (#127: the
    command was written, the port went, nothing came back) or cut short — up to `tries`. A digest still unread after
    that stays None, which the verdict reports as UNVERIFIED."""
    pl = ""
    for i in range(tries):
        pl = B.mon(sid, "plan", read_secs=10) or ""
        if DIG_RE.search(pl):
            break
        time.sleep(3.0)
    return pl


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


def parse_pb(text):
    """Pure (--selftest): a `pb` reply -> {idx: DMR ID or None}, or None when the roster did not read."""
    if not PB_HEAD.search(text or ""):
        return None
    return {int(i): (None if d == "--" else int(d)) for i, d in PB_ROW.findall(text)}


def roster_verdict(pb0, pb1, when="after the join"):
    """Pure (--selftest): A's roster before and after the join (#156) -> [failures]. A join is a new net for the joiner
    only: every member A knew by DMR ID before, it still knows after. An unread roster is UNVERIFIED — a failure.
    when = which read pb1 is. The one that tells a kept roster from a cleared one is "at A's DONE" (_at_done): a cleared
    roster refills from the other members' next airings (their time sync), so minutes later both read the same — HW
    2026-12-08 on a build that clears it, the late read passed."""
    if pb0 is None or pb1 is None:
        return ["A's roster did not read (before %s, %s %s): its roster across the join is UNVERIFIED"
                % (pb0 is not None, when, pb1 is not None)]
    if not any(d is not None for d in pb0.values()):     # R-C5: nothing to lose -> "kept" is vacuous, never a pass
        return ["A knew no member by DMR ID before the join (%s): whether a join keeps its roster is UNVERIFIED" % pb0]
    lost = sorted(i for i, d in pb0.items() if d is not None and pb1.get(i) != d)
    if lost:
        return ["A lost %d member(s) of its roster %s (idx %s; %d before, %d %s) — the join cleared the master's roster "
                "(#156)" % (len(lost), when, lost, len(pb0), len(pb1), when)]
    return []


def post_join_held(ok, secs):
    """Pure (--selftest): the joiner counts as held on the bench channel for the registry (#155) only when the hold
    worked AND landed within HOLD_BY_S of the first DONE read — a hold run after a console listen ended (minutes after
    the finish, HW 2026-12-08: 125 s) leaves the whole registry window to the joiner's hopping."""
    return bool(ok) and secs is not None and 0 <= secs <= HOLD_BY_S


FH_RE = re.compile(r"hop\s+(RANGE|LIST)\s+N=(\d+)[^\n]*?\bfh=(on|off)")


def fh_state(text, plan_text=""):
    """Pure (--selftest): a `hop` reply and a `plan` reply -> (mode, N, FH on, plan digest) — ("RANGE", 3520, True,
    "00112233aabbccdd") for the bench's stored plan — or None when `hop` did not read; the digest None when `plan` did
    not (both_hopping never counts that)."""
    m = FH_RE.search(text or "")
    d = DIG_RE.search(plan_text or "")
    return (m.group(1), int(m.group(2)), m.group(3) == "on", d.group(1).lower() if d else None) if m else None


def _fh_read(sid):
    """hop=1 (#155): a radio's FH state and plan digest, read now -> fh_state."""
    return fh_state(B.mon(sid, "hop", read_secs=10) or "", _plan_text(sid))


def both_hopping(afh, jfh, a_secs):
    """Pure (--selftest): hop=1 (#155) measures the field case only when BOTH radios read the same plan armed (FH on,
    N > 0, one mode and size, one digest — a stored plan of the same size that is not the one the join handed over
    would hop apart) and the master's reload landed within HOLD_BY_S of its first DONE read — before its registry is
    due (25 s after its finish). Anything else (a read that failed, one radio fixed, two plans, a late reload) leaves
    the registry check UNVERIFIED, never a pass."""
    return (bool(afh and jfh) and afh[2] and jfh[2] and afh[1] > 0 and afh[3] is not None and afh[:2] == jfh[:2]
            and afh[3] == jfh[3] and a_secs is not None and 0 <= a_secs <= HOLD_BY_S)


RXLOG_HEAD = re.compile(r"rx log: (\d+) entries, (recording|held)")
RXLOG_MSG = re.compile(r"MSG type=([0-9a-fA-F]+) len=(\d+) src=([0-9a-fA-F]+) rows=(\d+) par=(\d+) -> (\S+)")


def parse_rxlog(text):
    """Pure (--selftest): a `ctl rxlog` reply -> {"n", "state", "over", "lost", "tx", "msgs": [(type, verdict)]}, or None
    when it did not read. type is the control type (0x13 = the registry, CFG_REG); verdict pair|ok|refused|-."""
    m = RXLOG_HEAD.search(text or "")
    if not m:
        return None
    body = text[m.end():]
    return {"n": int(m.group(1)), "state": m.group(2),
            "over": len(re.findall(r" OVER ", body)), "lost": len(re.findall(r" LOST ", body)),
            "tx": len(re.findall(r" TX ", body)),
            "msgs": [(int(t, 16), v) for t, _, _, _, _, v in RXLOG_MSG.findall(body)]}


def joiner_reg_verdict(net1, jnet, held=True, hop=False):
    """Pure (--selftest): A's registry after the join vs the joiner's (#155) -> [failures]. The joiner holds every member
    A holds, at the same indices, and A's next. A registry that did not read is UNVERIFIED — a failure, never a pass.
    held = the joiner was held on the bench channel after the join (_hold_fixed); False = it may be hopping against a
    master fixed on it, so a miss would measure the bench, not the delivery: UNVERIFIED too. hop=True (the field arm):
    held = both radios read hopping one plan in time (both_hopping)."""
    if not held and hop:
        return ["hop=1: the master and the joiner did not both read hopping one plan in time after the join (the "
                "post-join FH lines): the joiner's registry is UNVERIFIED"]
    if not held:
        return ["the joiner's hopping did not clear after the join (it hops the net's plan, the master is fixed on the "
                "bench channel): the joiner's registry is UNVERIFIED"]
    if not net1 or not jnet:
        return ["a registry did not read (A %s, joiner %s): the joiner's registry is UNVERIFIED"
                % (net1 and net1["members"], jnet and jnet["members"])]
    if jnet["members"] != net1["members"] or jnet["next"] != net1["next"]:
        return ["the joiner's registry is %s next %s; A's is %s next %s — the net's member list did not reach the joiner"
                % (jnet["members"], jnet["next"], net1["members"], net1["next"])]
    return []


def _joiner_reg(ctx, J, net1, wait_s=JOINER_REG_WAIT_S):
    """The joiner's `plan net`, read until it matches A's registry or wait_s has passed (the registry reaches it 25-65 s
    after the finish, #155). -> the last parse (None when it never read)."""
    t_end = time.time() + wait_s
    while True:
        jnet = _net(J)
        if not joiner_reg_verdict(net1, jnet) or time.time() >= t_end:
            return jnet
        time.sleep(8.0)


def _reg_window(ctx, A, J, post):
    """#155: what the registry's window left, read directly: the joiner's receive log since its finish (restarted by
    _at_done; saved as joiner_rxlog.txt) — every over and message it received, with the verdict, CFG_REG = type 0x13 —
    and the master's ARQ across the same window (its `ctl` at its DONE -> now): the registry's copy to the joiner is
    sent=+1, and acked=+1 or failed=+1."""
    import ctlrx as CX
    rl = B.mon(J, "ctl rxlog", read_secs=15, idle_gap=4.0) or ""
    open(ctx.artifact("joiner_rxlog.txt"), "w").write(rl)
    r = parse_rxlog(rl)
    if r is None:
        ctx.log("  joiner rx log: DID NOT READ (%s)" % " ".join(rl.split())[:80])
    else:
        ctx.log("  joiner rx log since its finish (%s): %d entries — overs %d, lost %d, own TX %d, messages %s; "
                "registry (0x13) %s" % (r["state"], r["n"], r["over"], r["lost"], r["tx"],
                                        " ".join("%02x:%s" % m for m in r["msgs"]) or "none",
                                        [v for t, v in r["msgs"] if t == 0x13] or "NEVER RECEIVED"))
    q0, q1 = CX._arq(post.get("actl") or ""), CX._arq(B.mon(A, "ctl", read_secs=10) or "")
    if q0 and q1:
        ctx.log("  A's ARQ across the registry window: %s  pending=%d"
                % (" ".join("%s=%+d" % (k, q1[k] - q0[k]) for k in ("sent", "acked", "resends", "failed")), q1["pending"]))
    else:
        ctx.log("  A's ARQ across the registry window: no arq: line read (at DONE %s, now %s)"
                % ("ok" if q0 else "UNREAD", "ok" if q1 else "UNREAD"))


def _hold_fixed(ctx, J):
    """#155 (HW 2026-12-08): hold the joiner on the bench channel after a join. -> True when it is.
    The join re-arms the JOINER's hopping and no one else's: the net's plan is filed on its channel in use, and a filed
    plan is the hopset (bandplan_wire.inc.c, g_hop_mode = 1), while the preflight's `hop clear` left Freq Hop on. So
    from the end of its linger it hops the plan's channels against a master the preflight holds on BENCH_KHZ, and hears
    none of the master's traffic: run 20261208T024651Z, its last delivered message was the handover's own chunk for
    7 minutes, while the master's group tries and ARQ copy of the registry (to-joiner=1, failed=1) went out on 440000.
    In the field both radios hop the plan; here the run keeps the bench state the preflight promised, with the
    preflight's own guard (benchctl.fh_clear_home), before the registry is due (25 s after the finish). Its log line
    says whether the join had re-armed it ("FH: ARMED ... CLEARING"). The registry's delivery while BOTH hop — the
    field — is the hop=1 arm (_at_done)."""
    return B.fh_clear_home(B.RadioMon(J), ctx.log, "post-join joiner", J)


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
    if args.get("hop") == "1" and (cut or refuse):
        ctx.log("  ⛔ hop=1 with %s — the field arm needs a join that finishes" % ("cut=%s" % cut if cut else "refuse=%s" % refuse))
        return 1
    # a refusal changes nothing on B (wrongcode, dupid) — only clash wipes it, so only clash needs B put back
    restore = args.get("restore", "1") != "0" and who == "rx" and refuse in (None, "clash")
    via = args.get("via", "tx")
    if via not in ("tx", "rx") or (via == "rx" and (mi is None or refuse or cut)):
        ctx.log("  ⛔ via=%s — tx or rx; via=rx only with a further member joining (who=m<i>), no refuse= or cut=" % via); return 1
    A = B.RX_ID if via == "rx" else B.TX_ID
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
    a0["pb"] = parse_pb(B.mon(A, "pb", read_secs=10) or "")     # #156: A's roster before the join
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
    taped = args.get("tape") == "1"
    if taped:                                  # #145: arm before the joiner joins, so the whole exchange is on the ring
        t = B.mon(J, "sct tape rxbad", read_secs=6) or ""
        ctx.log("  joiner `sct tape rxbad`: %s" % ("ARMED" if "ARMED-ON-BAD-RECEIVE" in t else "⛔ not armed: " + " ".join(t.split())[:80]))
    if args.get("hackrf") == "1" and cut:
        ctx.log("  ⛔ hackrf=1 with cut=%s — the capture is timed from the master's match, a cut run is timed from the PLAN step" % cut)
        return 1
    listen = args.get("listen", "0") == "1"
    hop = args.get("hop", "0") == "1"           # #155: the field arm (run() refuses it with cut= or refuse=)
    probe = probe_cmds(args.get("probe"))
    if probe is None or (probe and (listen or cut)):
        ctx.log("  ⛔ probe=%s — read-only commands only (%s, or rf r <reg>; '1' = %s), with listen=0 (a console listen holds the"
                " joiner's console) and no cut=" % (args.get("probe"), ", ".join(PROBE_READONLY), PROBE_DEFAULT))
        return 1
    ex = _exchange(ctx, A, J, lambda code: code, beacon, finish, rxsecs, cut=cut, listen=listen,
                   hrf=args.get("hackrf") == "1", probe=probe, hop=hop)
    if taped:                                  # saved whatever the outcome: the failed join is the one it is for
        import _common as C
        C.save_rx_tape(ctx, "joiner_tape.txt", "joiner (sct tape rxbad)", sid=J)
    if ex is None:
        return 1
    wa, wj, at, post = ex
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
    jnet = _joiner_reg(ctx, J, net1)
    a_toj = _net(A)
    ctx.log("  joiner registry: %s next %s (A's %s next %s); A's pages to a joiner %s -> %s"
            % (jnet and jnet["members"], jnet and jnet["next"], net1 and net1["members"], net1 and net1["next"],
               net0 and net0.get("to_joiner"), a_toj and a_toj.get("to_joiner")))
    fails += joiner_reg_verdict(net1, jnet, held=bool(post.get("held")), hop=hop)
    _reg_window(ctx, A, J, post)
    pb1 = parse_pb(B.mon(A, "pb", read_secs=10) or "")
    ctx.log("  A's roster: %s before, %s at its DONE, %s after (idx -> DMR ID)" % (a0.get("pb"), post.get("a_pb"), pb1))
    fails += roster_verdict(a0.get("pb"), post.get("a_pb"), when="at A's DONE")
    fails += roster_verdict(a0.get("pb"), pb1)
    if hop:                                    # the field arm ends: both back where the preflight put them, before vbert
        for sid, tag in ((A, "post-join master"), (J, "post-join joiner")):
            if not B.fh_clear_home(B.RadioMon(sid), ctx.log, tag, sid):
                fails.append("hop=1: the %s did not come back to the bench channel" % tag.split()[-1])
    for f in fails:
        ctx.log("  ❌ %s" % f)
    if fails:
        return 1
    ctx.log("  ✅ joined: member %d (DMR ID %d) holds A's key, plan and member list; A changed nothing of its own"
            % (net0["next"], jid))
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


def _probe(ctx, sid, tag, cmds, phase):
    """#145 probe=: run the read-only `cmds` on one radio, saved as probe_<phase>_<tag>.txt. A status read taken while the
    radio is keyed (MODE ... TX) is TX state, not the receive being probed: it is taken again, up to 5 times, 3 s apart."""
    out = []
    for c in cmds:
        t = ""
        for _ in range(5):
            try:
                t = B.mon(sid, c, read_secs=6) or ""
            except B.BenchError as e:
                t = "(no answer: %s)" % e
            if c in ("st", "status") and PROBE_KEYED.search(t):
                time.sleep(3.0); continue
            break
        out.append("## %s\n%s" % (c, t.strip()))
    txt = "\n".join(out) + "\n"
    open(ctx.artifact("probe_%s_%s.txt" % (phase, tag)), "w").write(txt)
    st = next((" ".join(s.split()[2:]) for s in out if s.split()[1:2] in (["st"], ["status"])), "")
    ctx.log("  probe %s %s: %s" % (phase, tag, st[:250] or "(no status read)"))
    return txt


def _at_done(ctx, A, J, wa, wj, post, hop=False):
    """#155/#156: the reads that must land AT the finish, from the wizards' poll — not after it (the registry is due 25 s
    after the master's finish, the joiner's linger ends at 20 s, and the master's cleared roster refills from the other
    members' next airings). Each runs once, at the first DONE read of its radio:
    - the joiner: held on the bench channel (_hold_fixed), timed from the first DONE read of either wizard
      (post["held"], post_join_held), then its receive log restarted — it holds 20 s after a pairing, so without this
      it would not record the registry's window (`ctl rxlog`, read after the registry wait);
    - the master: its roster (post["a_pb"]) — the read that tells a kept roster from a cleared one (#156) — and its
      `ctl` (post["actl"]), the baseline its ARQ is differenced from across the registry's window.
    hop=True (the field arm): the joiner is NOT held — its `hop` is read (post["jfh"]) and it keeps the plan the join
    armed — and the master, at its first DONE read, reloads its stored plan (`plan load stored`, post["afh"]); post["held"]
    is decided once both are read (both_hopping): None until then."""
    now = time.time()
    if (wa and wa["step"] == "DONE" or wj and wj["step"] == "DONE") and "t0" not in post:
        post["t0"] = now
    if wj and wj["step"] == "DONE" and "held" not in post:
        if hop:                                # the field: it keeps hopping the plan the join armed
            post["jfh"] = _fh_read(J)
            post["held"] = None
            what = "left HOPPING (hop=1): its FH reads %s" % (post["jfh"],)
        else:
            ok = _hold_fixed(ctx, J)
            secs = time.time() - post["t0"]
            post["held"] = post_join_held(ok, secs)
            what = "%s %.0f s after the first DONE read (by %d s, or the registry window is the joiner's hopping)" % (
                "HELD" if post["held"] else "NOT HELD IN TIME", secs, HOLD_BY_S)
        rr = B.mon(J, "ctl rxlog reset", read_secs=6) or ""
        ctx.log("  post-join: the joiner %s; its receive log %s"
                % (what, "restarted" if "recording" in rr else "DID NOT RESTART (%s)" % " ".join(rr.split())[:60]))
    if wa and wa["step"] == "DONE" and "a_pb" not in post:
        post["a_pb"] = parse_pb(B.mon(A, "pb", read_secs=10) or "")
        post["actl"] = B.mon(A, "ctl", read_secs=10) or ""
        ctx.log("  post-join: A's roster at its DONE (%.0f s after the first DONE read): %s"
                % (time.time() - post["t0"], post["a_pb"]))
        if hop:                                # the field: the master back on the net's plan, as a boot leaves it
            r = " ".join((B.mon(A, "plan load stored", read_secs=10) or "").split())
            post["a_fh_secs"] = time.time() - now            # the reload itself, before the reads that verify it
            post["afh"] = _fh_read(A)
            ctx.log("  post-join: A `plan load stored` %.0f s after its first DONE read (%s): its FH reads %s"
                    % (post["a_fh_secs"], r[:50] or "<no reply>", post["afh"]))
    if hop and post.get("held") is None and "jfh" in post and "afh" in post:
        post["held"] = both_hopping(post["afh"], post["jfh"], post["a_fh_secs"])
        ctx.log("  post-join (hop=1): %s" % ("BOTH HOP one plan — the field case" if post["held"] else
                                             "NOT both on one plan in time (master %s, joiner %s): the registry check "
                                             "is UNVERIFIED" % (post["afh"], post["jfh"])))


PWIRE_KEYS = ("rx", "refused", "badframe", "dup", "tx", "txfail")
BULK_RE = re.compile(r"bulk rx: armed=\d+[^\n]*")


def pwire_delta_line(after, before):
    """Pure (--selftest): one radio's `pair wire` over this run, from two pairota.pwire_parse reads -> a log line.
    The counters are since boot, so the line carries DELTAS (R-M1) and the policy's state as read at the end. A counter
    that went DOWN means the radio restarted inside the run (cut=, or a crash): no delta exists, and the line says so
    rather than print a negative count or a raw total. An unreadable read on either side is '?', never 0 (R-C5)."""
    if not (isinstance(after, dict) and isinstance(before, dict)):
        return "UNREADABLE (%s)" % ("before" if not isinstance(before, dict) else "after")
    keys = [k for k in PWIRE_KEYS if k in after and k in before]
    if any(after[k] < before[k] for k in keys):
        return "RESTARTED in the run (counters went down: no delta) — at the end %s" % " ".join(
            "%s=%s" % (k, after[k]) for k in keys)
    d = " ".join("%s=%s" % (k, after[k] - before[k] if k in keys else "?") for k in PWIRE_KEYS)
    st = " ".join("%s=%s" % (k, after.get(k, "?")) for k in ("phase", "last", "fail", "sasok"))
    return "%s   state: %s" % (d, st)


def _exchange(ctx, A, J, typed, beacon, finish, rxsecs, cut=None, listen=True, hrf=False, probe=None, hop=False):
    """One invitation, as the operators run it: A `pair invite` (a code), the joiner `pair join <typed(code)>` and listens,
    A `pair beacon`; then wait for BOTH wizards to end (DONE or FAIL; the joiner's console is inside its listen until it
    ends). -> (A's wizard, the joiner's, the cut's record or None, post: _at_done's reads — {} when cut), or None when
    A gave no code (nothing was armed).
    cut=joiner|master|key: the joiner does NOT listen on its console (its background RX service receives, as on the front
    panel), its wizard is polled, and at its PLAN step the `cut` radio is reset; the reset radio's wizard then ends IDLE."""
    import _common as C
    import pairota as PO
    # the plan handover's evidence (#141): both radios' `ctl` before the invite, differenced after the wizards end
    actl0 = B.mon(A, "ctl", read_secs=10) or ""; jctl0 = B.mon(J, "ctl", read_secs=10) or ""
    # ...and their `pair wire` counters, since boot: the end-of-run line is the DELTA (R-M1). A joiner whose tx= read 2
    # at the end of a failed join had sent nothing in it — both were a previous join's.
    pw0 = {A: PO.pwire_parse(B.mon(A, "pair", read_secs=6) or ""), J: PO.pwire_parse(B.mon(J, "pair", read_secs=6) or "")}
    t = B.mon(A, "pair invite", read_secs=10, idle_gap=4.0) or ""
    m = INVITE.search(t)
    if not m:
        ctx.log("  ⛔ no INVITE CODE from `pair invite`: %s" % " ".join(t.split())[:160]); return None
    code = m.group(1); jcode = typed(code)
    ctx.log("  A pair invite -> code %s; the joiner types %s" % (code, jcode))
    j = B.mon(J, "pair join %s" % jcode, read_secs=8) or ""
    ctx.log("  joiner pair join %s -> %s" % (jcode, " ".join(j.split())[:70]))
    rvk = rendezvous_khz(j) if hrf else None
    if hrf and not rvk:
        ctx.log("  ⚠ hackrf=1: `pair join` named no rendezvous channel — no capture")
    hcap, hdone = None, not rvk
    box = {}; th = None
    if not listen:
        ctx.log("  the joiner is NOT in a console listen (listen=0): its background service receives, its wizard is polled")
    if not cut and listen:
        th = threading.Thread(target=lambda: box.update(rx=B.mon(J, "dmr2 rx d%d data" % rxsecs, read_secs=rxsecs + 20,
                                                                  idle_gap=8.0) or ""), daemon=True)
        th.start()
    time.sleep(6.0)
    tb = B.mon(A, "pair beacon %d" % beacon, read_secs=15, idle_gap=4.0) or ""
    ctx.log("  A pair beacon %d s: %s" % (beacon, " ".join(tb.split())[:100]))
    t_end = time.time() + finish; wa = wj = None; at = None
    pconf, pdur = None, {}                 # probe=: when the joiner first read CONFIRM; the during reads, per radio
    post = {}                              # _at_done: the reads taken at the finish itself (#155/#156)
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
        if not hdone and hrf_due(wa):
            hdone = True
            ctx.log("  HackRF: the master's wizard reads %s matched=%s — recording %d kHz for 150 s" % (wa["step"], wa.get("matched"), rvk))
            hcap = PO._hrf_begin(ctx, {"chan": str(rvk), "hsecs": "150"}, A, J)
        if th is None or not th.is_alive():
            wj = PO._wiz(J)
        if probe and not pdur and wj and wj["step"] == "CONFIRM":
            pconf = pconf or time.time()
            if time.time() - pconf >= PROBE_WAIT_S:          # it has keyed at least once: the damaged receive
                pdur = {"J": _probe(ctx, J, "joiner", probe, "during"), "A": _probe(ctx, A, "master", probe, "during")}
        if not cut:
            _at_done(ctx, A, J, wa, wj, post, hop=hop)
        if ended(wa, cut == "master" and at) and ended(wj, cut == "joiner" and at):
            break
        # from the PLAN on, the finish is near: read it within ~3 s, so _at_done lands inside the linger (#155)
        near = any(w and w["step"] in ("PLAN", "DONE") for w in (wa, wj))
        time.sleep(1.0 if near else 5.0)
    if probe:
        if not pdur:
            ctx.log("  probe: no DURING read — the joiner never sat in CONFIRM for %d s" % PROBE_WAIT_S)
        else:                                                # after: both wizards ended, the receive whole again
            for key, sid, tag in (("J", J, "joiner"), ("A", A, "master")):
                d = probe_diff(pdur[key], _probe(ctx, sid, tag, probe, "after"))
                ctx.log("  probe %s during->after: %s" % (tag, "; ".join(d) if d else "NO field differs"))
    if th is not None:
        th.join(timeout=5)
    ctx.log("  wizards: A %s | joiner %s" % (wa, wj))
    if hcap:
        PO._hrf_end(ctx, hcap)
    elif hrf and rvk:
        ctx.log("  HackRF: never started — the master's wizard never matched the REPLY")
    for tag, sid, name in (("A", A, "master"), ("joiner", J, "joiner")):
        txt = B.mon(sid, "pair", read_secs=6) or ""
        # `ctl bulk` (bare = show, read-only): the key blob's units — armed, parked, missing. A joiner that took an
        # OFFER whose blob never completed (each repeat a PENDING dup=) and one that never took an OFFER both end
        # found=0 NOPEER; this read tells them apart.
        blk = B.mon(sid, "ctl bulk", read_secs=6) or ""
        open(ctx.artifact("pair_%s.txt" % name), "w").write(txt + "\n" + blk)   # whole: the log lines are the summary
        ctx.log("  %s pair wire THIS RUN: %s   (whole replies: pair_%s.txt)" % (tag, pwire_delta_line(PO.pwire_parse(txt),
                                                                                                   pw0[sid]), name))
        mb = BULK_RE.search(blk)
        ctx.log("  %s %s" % (tag, mb.group(0)[:220] if mb else "bulk rx: UNREAD (no `bulk rx:` line)"))
    if not at:                                           # a reset radio's counters restarted: no delta to take
        _ho_evidence(ctx, A, J, actl0, jctl0)
    return wa, wj, at, post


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
    v = verdict(a0, dict(a0), dict(j1, digest=None), net0, net1, 77)
    check(len(v) == 1 and "did not read" in v[0] and "UNVERIFIED" in v[0],
          "★ R-C5: the joiner's digest unread fails as UNVERIFIED, not as another plan (%s)" % v)
    v = verdict(a0, dict(a0, digest=None), j1, net0, net1, 77)
    check(any("did not read" in f for f in v), "★ R-C5: A's own digest unread fails too — no comparison skipped (%s)" % v)
    # _plan_text: a reply lost once is read again; one never answered stays without a digest
    replies = ["", "plan v5.2 own\ndigest=00112233aabbccdd  (must MATCH)"]
    _mon, _sleep = B.mon, time.sleep
    try:
        B.mon = lambda sid, cmd, read_secs=0, **k: replies.pop(0) if replies else ""
        time.sleep = lambda s: None
        check(DIG_RE.search(_plan_text("x")) is not None and not replies, "★ #127 a `plan` reply lost to a drop is read again")
        check(DIG_RE.search(_plan_text("x")) is None, "a `plan` never answered stays unread (3 tries, then None)")
        # ...and _state reads `plan` through it (the read the 2026-12-08 verdict lost)
        q = {"plan": ["", "plan v5.2 own  slave T5\ndigest=00112233aabbccdd  (must MATCH)"]}
        B.mon = lambda sid, cmd, read_secs=0, **k: q[cmd].pop(0) if q.get(cmd) else ""
        check(_state("x")["digest"] == "00112233aabbccdd", "★ #127 _state re-reads a `plan` reply lost to a drop")
    finally:
        B.mon, time.sleep = _mon, _sleep
    # the precondition
    a = {"kcv": "kcv:11", "master": True, "net": {"ready": True, "why": "ready", "members": {0: 10, 1: 20}, "next": 2}}
    jb = {"kcv": "kcv:11", "nid": {"idx": 1, "dmrid": 20, "granted": False}}
    check(precondition("rx", a, jb, 1, "kcv:11") is None, "precondition: the bench pair on the bench seed may run")
    check(precondition("rx", a, jb, 1, "kcv:99") is not None, "★ precondition: restore=1 off the bench seed is refused")
    check(precondition("rx", a, jb, 0, "kcv:99") is None, "precondition: restore=0 off the bench seed may run")
    # #155: the joiner's registry against A's
    n1 = {"next": 4, "members": {0: 10, 1: 20, 2: 30, 3: 40}}
    check(joiner_reg_verdict(n1, dict(n1)) == [], "#155 the joiner holding A's registry passes")
    check(joiner_reg_verdict(n1, {"next": 4, "members": {3: 40}}) != [],
          "★ #155 the joiner holding only itself fails (2026-12-08: members=1 while A had 4)")
    check(joiner_reg_verdict(n1, {"next": 3, "members": dict(n1["members"])}) != [], "★ #155 another next fails")
    v = joiner_reg_verdict(n1, None)
    check(len(v) == 1 and "UNVERIFIED" in v[0], "★ R-C5: the joiner's registry unread fails as UNVERIFIED (%s)" % v)
    check(joiner_reg_verdict(None, dict(n1)) != [], "★ R-C5: A's registry unread fails too")
    v = joiner_reg_verdict(n1, dict(n1), held=False)
    check(len(v) == 1 and "UNVERIFIED" in v[0] and "hopping" in v[0],
          "★ #155 a joiner not held on the bench channel is UNVERIFIED even when its registry matches (%s)" % v)
    check(joiner_reg_verdict(n1, {"next": 4, "members": {3: 40}}, held=False) != [],
          "★ #155 ...and when it does not (never scored as the delivery's miss)")
    check(joiner_reg_verdict(n1, dict(n1), held=True) == [], "#155 held and matching passes")
    pn = parse_net("net: members=4 next=4 kcv=0xf1ef03be invite: ready\n[0] 10 R-x\n[1] 20\n[2] 30\n[3] 40 (this radio)\n"
                   "admits=1 refused=0 saves=1\n  pages tx=5/rx=0 bad=0 to-joiner=1 merged=0 full=0 conflicts=0\n")
    check(pn and pn["to_joiner"] == 1 and pn["members"] == n1["members"], "#155 parse_net reads to-joiner= (%s)" % pn)
    # #156: A's roster across a join
    pbt = ("pb roster 3/32  present=2  heard=41  learned=3\n  adverts tx=2 rx=1 bad=0 full=0 join-early=0\n"
           "  idx 0  HERE  id 2310505  rssi +12dB  R-AAAA  [air]  heard 0h ago (expected)\n"
           "  idx 4  gone  id --  rssi +0dB  idx 4\n  idx 13  HERE  id 16757381  rssi -3dB  R-BBBB  [stored]\n")
    pbp = parse_pb(pbt)
    check(pbp == {0: 2310505, 4: None, 13: 16757381}, "#156 parse_pb reads every row (%s)" % pbp)
    check(parse_pb("pb roster 0/32  present=0\n  (empty — nothing authenticated has been heard yet)\n") == {},
          "#156 an empty roster is {} (read), not None")
    check(parse_pb("") is None and parse_pb("ERR") is None, "★ R-C5 #156 no reply is None (unread), never an empty roster")
    check(roster_verdict(pbp, {**pbp, 18: 2310599}) == [], "#156 a roster that grew passes")
    v = roster_verdict(pbp, {})
    check(len(v) == 1 and "#156" in v[0] and "[0, 13]" in v[0],
          "★ #156 a cleared roster fails, naming the lost members (2026-12-08: every join cleared the master's) (%s)" % v)
    check(roster_verdict(pbp, {0: 2310505, 4: None}) != [], "★ #156 one lost member fails")
    check(roster_verdict(pbp, {0: 2310505, 13: 16757381}) == [], "#156 an unnamed row (id --) is not required after")
    check(roster_verdict(None, pbp) != [] and "UNVERIFIED" in roster_verdict(pbp, None)[0],
          "★ R-C5 #156 an unread roster fails as UNVERIFIED")
    v = roster_verdict({}, {5: 2310505})
    check(len(v) == 1 and "UNVERIFIED" in v[0], "★ R-C5 #156 a roster empty before the join is UNVERIFIED, not kept (%s)" % v)
    check(roster_verdict({4: None}, {}) != [], "★ R-C5 #156 ...and one holding only unnamed rows")
    v = roster_verdict(pbp, {}, when="at A's DONE")
    check(len(v) == 1 and "at A's DONE" in v[0], "#156 the verdict names the read it judged (%s)" % v)
    v = roster_verdict(pbp, None, when="at A's DONE")
    check(len(v) == 1 and "UNVERIFIED" in v[0] and "at A's DONE" in v[0], "★ R-C5 #156 the at-DONE read unread fails (%s)" % v)
    # #155: the post-join hold counts only when it landed before the registry was due
    check(post_join_held(True, 6.0), "#155 a hold 6 s after the first DONE read counts")
    check(post_join_held(True, float(HOLD_BY_S)), "#155 a hold at the bound counts")
    check(not post_join_held(True, 125.0),
          "★ #155 a hold 125 s after the finish (after a console listen, HW 2026-12-08) does NOT count")
    check(not post_join_held(False, 6.0), "★ #155 a hold that failed does not count, however early")
    check(not post_join_held(True, None), "★ R-C5 #155 a hold with no first-DONE time does not count")
    rxl = ("ctl rxlog\r\nrx log: 5 entries, recording\r\n"
           "  -61.12 OVER 1.98s lc=1 slot=4 hdr=1 blk=7 bulk=0 flag=0 drop=0 cc=0 cl=0\r\n"
           "  -60.80 MSG type=13 len=40 src=3c rows=7 par=0 -> ok hdr+0.32s\r\n"
           "  -33.00 TX 1.10s type=21 bursts=6/6 key=40ms unkey=16ms rearm=32ms\r\n"
           "  -20.05 LOST got=3/8 src=3c seen=0013\r\n"
           "  -12.00 MSG type=40 len=12 src=3c rows=4 par=0 -> refused hdr+0.10s\r\n")
    r = parse_rxlog(rxl)
    check(r == {"n": 5, "state": "recording", "over": 1, "lost": 1, "tx": 1, "msgs": [(0x13, "ok"), (0x40, "refused")]},
          "#155 a receive log parses: overs, lost, own TX, each message's type and verdict (%s)" % r)
    r = parse_rxlog("rx log: 0 entries, held (a pairing ended)\r\n")
    check(r is not None and r["state"] == "held" and r["msgs"] == [], "#155 a held, empty log reads as held (%s)" % r)
    check(parse_rxlog("") is None and parse_rxlog("ERR unknown") is None, "★ R-C5 #155 no rx log reply is None, never empty")
    # _joiner_reg: polls until the joiner's registry matches; gives up at the wait
    _net0, _sleep, _time = globals()["_net"], time.sleep, time.time
    try:
        seq = [{"next": 4, "members": {3: 40}}, {"next": 4, "members": {3: 40}}, dict(n1)]
        globals()["_net"] = lambda sid: seq.pop(0) if seq else None
        time.sleep = lambda s: None
        got = _joiner_reg(None, "j", n1, wait_s=60)
        check(got == n1 and not seq, "★ #155 _joiner_reg reads again until the registry arrives (%s)" % got)
        clock = [0.0]
        def _tick():
            clock[0] += 10.0; return clock[0]
        time.time = _tick
        globals()["_net"] = lambda sid: {"next": 4, "members": {3: 40}}
        got = _joiner_reg(None, "j", n1, wait_s=30)
        check(got == {"next": 4, "members": {3: 40}}, "_joiner_reg gives up at the wait with the last read")
    finally:
        globals()["_net"], time.sleep, time.time = _net0, _sleep, _time
    # _at_done (#155/#156): each read once, at its radio's FIRST DONE read; the hold timed from the first DONE of either
    _mon0, _hold0, _time = B.mon, globals()["_hold_fixed"], time.time
    try:
        calls, clock = [], [100.0]
        class _Ctx:
            def log(self, m): pass
        B.mon = lambda sid, cmd, **kw: calls.append((sid, cmd)) or {"pb": "pb roster 1/32\n  idx 1  HERE  id 20  rssi +3dB\n",
                                                                     "ctl rxlog reset": "rx log: reset, recording\n"}.get(cmd, "")
        globals()["_hold_fixed"] = lambda ctx, J: calls.append((J, "HOLD")) or True
        time.time = lambda: clock[0]
        post, D, P = {}, {"step": "DONE"}, {"step": "PLAN"}
        _at_done(_Ctx(), "a", "j", P, P, post)
        check(post == {} and calls == [], "_at_done: nothing before a DONE (%s)" % calls)
        _at_done(_Ctx(), "a", "j", D, P, post)                 # A finishes first: its roster now, the clock starts
        check(post.get("a_pb") == {1: 20} and post.get("t0") == 100.0 and "held" not in post,
              "★ #156 A's roster is read at A's first DONE (%s)" % post)
        clock[0] = 104.0
        _at_done(_Ctx(), "a", "j", D, D, post)                 # the joiner 4 s later: held, its log restarted
        check(post.get("held") is True and ("j", "HOLD") in calls and ("j", "ctl rxlog reset") in calls,
              "★ #155 the joiner is held and its receive log restarted at its DONE, 4 s on (%s)" % post)
        ncalls = len(calls); clock[0] = 140.0
        _at_done(_Ctx(), "a", "j", D, D, post)
        check(len(calls) == ncalls and post["t0"] == 100.0, "★ _at_done runs each read once, never again (%s)" % calls[ncalls:])
        post, calls[:] = {}, []
        _at_done(_Ctx(), "a", "j", D, None, post)               # a console listen: the joiner's wizard not read
        clock[0] = 225.0
        _at_done(_Ctx(), "a", "j", D, D, post)                 # ...until the listen ends, 125 s after A's finish
        check(post.get("held") is False, "★ #155 a joiner first read DONE 125 s after the finish is NOT held (%s)" % post)
    finally:
        B.mon, globals()["_hold_fixed"], time.time = _mon0, _hold0, _time
    # #155 hop=1 (the field arm): the `hop` parse, the both-hopping rule, and _at_done's reads
    HOP_ON = ("hop\r\nhop RANGE N=3520 slot=0 ctr=0   [400000..479960 @40000Hz x2000] [136000..173975 @25000Hz x1520]  "
              "bands=U+V  band-change=live  fh=on  edge-in=1647ms\r\n> ")
    HOP_OFF = "hop\r\nhop LIST N=0 slot=0 ctr=0  ch:  band-change=live  fh=on\r\n> "
    PLAN = "plan v106.0  ch 17 own  MASTER T106\r\ndigest=00112233AABBCCDD  (must MATCH)\r\n> "
    DG = "00112233aabbccdd"
    on = ("RANGE", 3520, True, DG)
    check(fh_state(HOP_ON, PLAN) == on, "#155 hop=1: a hopping radio's `hop` + `plan` parse (%s)" % (fh_state(HOP_ON, PLAN),))
    check(fh_state(HOP_OFF, PLAN) == ("LIST", 0, True, DG), "#155 hop=1: a cleared radio's `hop` parses as N=0")
    check(fh_state("hop RANGE N=3520 slot=0 fh=off", PLAN) == ("RANGE", 3520, False, DG), "#155 hop=1: FH off parses as off")
    check(fh_state(HOP_ON, "") == ("RANGE", 3520, True, None), "#155 hop=1: an unread `plan` leaves the digest None")
    check(fh_state("", PLAN) is None and fh_state("ERR busy", PLAN) is None, "★ R-C5 #155 hop=1: no `hop` reply is None, never fixed")
    check(both_hopping(on, on, 6.0), "#155 hop=1: both on one plan, the master's reload 6 s in, counts")
    # the run's `pair wire` line: deltas over the run, the policy's own fail (not txfail), a restart said as one
    import pairota as PO
    # every look-alike key carries a DIFFERENT value from the one it shadows (R-M5's rule for probe values)
    W = ("pair wire: rx=%d refused=7 badframe=0 tx=%d txfail=3 dup=%d ho-restart=0 oldver=0 parked=2 chan=440000 "
         "take=off takes=2 back=2 to-fm=0 switch-fail=4 air=13891ms phase=IDLE last=ACCEPT fail=1 sasok=1 role=9\n")
    b4, af = PO.pwire_parse(W % (15, 2, 5)), PO.pwire_parse(W % (17, 2, 7))
    check(af and af.get("fail") == 1 and af.get("txfail") == 3 and af.get("dup") == 7 and af.get("phase") == "IDLE",
          "★ R-C5 pwire_parse: fail= is the policy's own (1), not txfail=3 or switch-fail=4 printed before it; "
          "dup= read (%s)" % (af,))
    ln = pwire_delta_line(af, b4)
    check(ln.startswith("rx=2 refused=0 badframe=0 dup=2 tx=0 txfail=0"),
          "★ R-M1 pwire_delta_line: a joiner that heard 2 frames and sent nothing reads rx=2 tx=0, not its totals (%s)" % ln)
    check("RESTARTED" in pwire_delta_line(PO.pwire_parse(W % (1, 0, 0)), b4),
          "★ pwire_delta_line: counters that went down are a restart, never a negative delta")
    check(pwire_delta_line(None, b4).startswith("UNREADABLE") and pwire_delta_line(af, None).startswith("UNREADABLE"),
          "★ R-C5 pwire_delta_line: an unreadable read on either side is said, never zeros")
    # `ctl bulk`'s status line, in the firmware's field order (ctlb_bulk_show), found inside a reply with its echo
    BK = ("ctl bulk\r\nbulk rx: armed=2 hdr=3 hdrflag=0 hdrbad=0 parked=197 dup=489 crcbad=8 tail=0 moved=0 lone=0 "
          "conflict=0 flag=0 span_ms=40812 missing [131]\r\n> ")
    mb = BULK_RE.search(BK)
    check(mb and mb.group(0).startswith("bulk rx: armed=2") and "parked=197" in mb.group(0) and "missing [131]" in mb.group(0)
          and "\n" not in mb.group(0), "★ BULK_RE: the whole `bulk rx:` line, one line, missing units included (%r)" % (mb and mb.group(0)))
    check(not BULK_RE.search("ctl bulk\r\nERR busy\r\n"), "★ R-C5 BULK_RE: no status line is no match (said as UNREAD)")
    check(not both_hopping(("LIST", 0, True, DG), on, 6.0), "★ #155 hop=1: a master still fixed does NOT count")
    check(not both_hopping(on, ("LIST", 0, True, DG), 6.0), "★ #155 hop=1: a fixed joiner does NOT count")
    check(not both_hopping(on, ("RANGE", 1520, True, DG), 6.0), "★ #155 hop=1: two hopsets do NOT count")
    check(not both_hopping(on, ("RANGE", 3520, True, "ffeeddccbbaa9988"), 6.0),
          "★ #155 hop=1: two plans of one size (a stored plan that is not the one handed over) do NOT count")
    check(not both_hopping(("RANGE", 3520, True, None), ("RANGE", 3520, True, None), 6.0),
          "★ R-C5 #155 hop=1: digests unread on both radios do NOT count as equal")
    check(not both_hopping(("RANGE", 3520, False, DG), on, 6.0), "★ #155 hop=1: FH off on the master does NOT count")
    check(not both_hopping(on, on, 30.0), "★ #155 hop=1: a reload after the registry was due does NOT count")
    check(not (both_hopping(None, on, 6.0) or both_hopping(on, None, 6.0) or both_hopping(on, on, None)),
          "★ R-C5 #155 hop=1: an unread state never counts")
    v = joiner_reg_verdict(n1, dict(n1), held=False, hop=True)
    check(v != [] and "hop=1" in v[0] and "UNVERIFIED" in v[0], "★ #155 hop=1 not both hopping: UNVERIFIED, never a pass (%s)" % v)
    check(joiner_reg_verdict(n1, dict(n1), held=True, hop=True) == [], "#155 hop=1 both hopping and matching passes")
    check(joiner_reg_verdict(n1, {"next": 4, "members": {3: 40}}, held=True, hop=True) != [],
          "★ #155 hop=1 both hopping and the joiner missing the registry FAILS")
    _mon0, _hold0, _time = B.mon, globals()["_hold_fixed"], time.time
    try:
        calls, clock, amode = [], [100.0], {"hop": HOP_OFF, "load": "plan loaded from flash\r\n"}
        def _m(sid, cmd, **kw):
            calls.append((sid, cmd))
            if cmd == "plan load stored":
                clock[0] += 2.0
                if "loaded" in amode["load"]:
                    amode["hop"] = HOP_ON
                return amode["load"]
            if cmd == "hop":
                return HOP_ON if sid == "j" else amode["hop"]
            if cmd == "plan":
                return PLAN
            return {"pb": "pb roster 1/32\n  idx 1  HERE  id 20  rssi +3dB\n",
                    "ctl rxlog reset": "rx log: reset, recording\n"}.get(cmd, "")
        B.mon = _m
        globals()["_hold_fixed"] = lambda ctx, J: calls.append((J, "HOLD")) or True
        time.time = lambda: clock[0]
        post, D, P = {}, {"step": "DONE"}, {"step": "PLAN"}
        _at_done(_Ctx(), "a", "j", P, D, post, hop=True)             # the joiner finishes first, as on HW
        check(("j", "HOLD") not in calls and ("j", "hop") in calls and post.get("jfh") == on
              and post.get("held") is None and ("j", "ctl rxlog reset") in calls,
              "★ #155 hop=1: the joiner is NOT held — its FH read, its log restarted, the verdict waits for A (%s)" % post)
        clock[0] = 115.0
        _at_done(_Ctx(), "a", "j", D, D, post, hop=True)             # the master 15 s later
        check(("a", "plan load stored") in calls and post.get("afh") == on and post.get("held") is True,
              "★ #155 hop=1: A reloads its stored plan at its DONE; both hop: the field case (%s)" % post)
        check(("a", "plan load stored") in calls and calls.index(("a", "ctl")) < calls.index(("a", "plan load stored")),
              "#155 hop=1: A's ARQ baseline is read before its reload (%s)" % calls)
        ncalls = len(calls)
        _at_done(_Ctx(), "a", "j", D, D, post, hop=True)
        check(len(calls) == ncalls, "★ hop=1: _at_done runs each read once (%s)" % calls[ncalls:])
        post, calls[:], amode["hop"], amode["load"] = {}, [], HOP_OFF, "no stored plan\r\n"
        _at_done(_Ctx(), "a", "j", D, D, post, hop=True)             # A's reload left it fixed
        check(post.get("held") is False, "★ #155 hop=1: a master whose reload left it fixed is NOT the field case (%s)" % post)
    finally:
        B.mon, globals()["_hold_fixed"], time.time = _mon0, _hold0, _time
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
    pj = "pair join 123456 -> joining: rendezvous 440000 kHz Cc 1 Slot 1 (the inviter's beacon)"
    check(rendezvous_khz(pj) == 440000, "rendezvous_khz reads the pairing channel from `pair join`")
    check(rendezvous_khz("pair join 123456 -> REFUSED: no key") is None and rendezvous_khz(None) is None,
          "rendezvous_khz: no rendezvous named, no channel")
    check(int(re.search(r"(\d{5,7})", pj).group(1)) != 440000, "★ R-C3: the first number in the line (the code) is not the channel")
    check(hrf_due({"step": "PLAN", "matched": 1}) and hrf_due({"step": "CONFIRM", "matched": 0})
          and hrf_due({"step": "FAIL", "matched": 1}), "hrf_due: the master has matched the REPLY")
    check(not hrf_due({"step": "LISTEN", "matched": 0}) and not hrf_due(None),
          "hrf_due: not while it still offers, nor on an unread wizard")
    check((lambda w: bool(w))({"step": "LISTEN", "matched": 0}), "★ R-C3: 'any wizard read' would start at the first OFFER")
    # probe= (#145): reads only — `pa safe` acts and `rf w` writes, so either refuses the WHOLE probe; '1' is the default set
    check(probe_cmds(None) == [] and probe_cmds("") == [], "probe_cmds: not asked -> []")
    check(probe_cmds("1") == PROBE_DEFAULT.split(";") and probe_cmds("st; rf r 1f") == ["st", "rf r 1f"],
          "probe_cmds: the default set and a custom read list")
    for bad in ("pa safe", "st;rf w 30 40", "rf r 1f 2", "rf r 123", "st;", "dmr2 rx d5"):
        check(probe_cmds(bad) is None or (bad == "st;" and probe_cmds(bad) == ["st"]),
              "probe_cmds: %r is not a read list" % bad)
    # the diff reads each field in its own command's section: 0x1F moved, RSSI moved, PLL did not; a field one read lacks
    dur = ("## st\nMODE: DMR  RX  carrier=no\nSTATUS: AT1846S id=1846 PLL=1 RSSI=0x5a00(hi=90)\n  regs: 0x30=4026(mute=0)"
           " 0x1F=9eb2 0x3A=40c4 0x44=06ff\n## rf r 05\nreg 05 = 8763\n")
    aft = dur.replace("0x1F=9eb2", "0x1F=9af3").replace("RSSI=0x5a00", "RSSI=0x3000").replace("reg 05 = 8763\n", "")
    d = probe_diff(dur, aft)
    check("st:0x1F 9eb2->9af3" in d and "st:RSSI 0x5a00->0x3000" in d and "rf r 05:reg 05 8763->-" in d
          and not any(x.startswith("st:PLL") or x.startswith("st:0x30") for x in d), "probe_diff: %s" % d)
    check(probe_diff(dur, dur) == [], "probe_diff: one read against itself differs nowhere")
    check(PROBE_KEYED.search("MODE: DMR  TX  carrier=no") and not PROBE_KEYED.search("MODE: DMR  RX  carrier=YES"),
          "a keyed status read is recognised (and retried), a receiving one is not")
    print("joinota selftest: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__" and "--selftest" in sys.argv:
    sys.exit(_selftest())
