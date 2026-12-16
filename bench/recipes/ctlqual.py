"""ctlqual — does the AUTHENTICATED CONTROL PLANE work radio-to-radio? Calls, phone book, time sync.

Why: everything above the DMR transport (the control-message transport, private calls, time sync and the phone book)
is built, host-tested and gated, and needs measuring between two radios. A hand-rolled harness is not an option: it
can leave a radio keying the PA unattended and score calls that never happened (R-B1).

ONE RECIPE, THREE PHASES — not three recipes. Every phase is the SAME round trip (baseline the
receiver's counters, act on the transmitter, settle, re-read, report the delta) and differs only in
which message type it exercises. Three copies of that would be three places for the provenance rules
to drift apart.

THE PRECONDITION IS A REFUSAL, NOT A WARNING. Both radios must carry the SAME root seed. Two radios with different
seeds transmit and receive perfectly and authenticate nothing, which looks exactly like a broken control plane
(provision.py's docstring makes the same point about voice). So the seed check value is compared first and a mismatch
ABORTS. A run that cannot distinguish "the feature is broken" from "the radios were never paired" is not a
measurement.

TX safety / licensing: this recipe KEYS THE PA. Every message it sends is an AUTHENTICATED,
ENCRYPTED control burst, so it falls under the charter's dummy-load requirement exactly as encrypted
voice does: this is not "just signalling". Each phase emits at most a few bursts (CTLB_MAX_BLOCKS is
8 plus a header, and ctlb_tx_message is the ONE function in the tree that keys for a control message),
so the PA-hot time per phase is well under a second. Teardown hangs up on both radios.

READING THE OUTPUT
  · Deltas, never absolutes. A counter that was already 3 says nothing; +1 across the act does.
  · A radio that does not answer is scored INVALID, never 0: absence is not zero.
  · `call` reports which ADDRESSING each over used. private=0 group=N means the roster was cold and
    the fallback carried the call; that is a legitimate pass, but it is a DIFFERENT result from
    private=N and the two must never be conflated.

Args: what=call|pb|ts|tsnet|tsauto|tsstage|plan|plannet|ping|tsramp|tsback|arq|flag|conover|apclock|aplaw|tsair|bulk|voice|all (default all)
        bulk [levels=p6,vlow n=3 pair=tx,rx seeds=0 airings=2 len=1584] = #129: a 1,584-B blob aired `airings` times per trial,
          both directions between the two radios of pair= (any bench tags, e.g. tx,m3), each level (p<n> = n/8 of Very
          Low) and each pattern seed; blocks lost per airing and WHICH units are missing (#139), complete within the
          airings, parked blocks checked against the pattern; control (armed, nothing keyed) first and last. seeds=0,7:
          a unit missing at the same index under both seeds is a position on the air, one that moves is the bytes.
          len=40 makes each airing a SHORT over (5 units: preambles, header, 5 blocks + the CRC tail, ~11 bursts — the
          size of a plan-handover message, #145): whether its HEADER is heard is then the question (`header heard`)
        rxctx [n=10 level=p6 len=40 arms=idle,pair,pairlisten,listen,idle pair=tx,m2] = #145: the same short bulk overs
          from the first radio, scored by the second's RECEIVE LOG (`ctl rxlog`: bursts the chip passed up, header heard)
          while it is idle | armed to join (`pair join`, no master) | armed and inside a console listen (`dmr2 rx ... data`,
          as joinota's joiner) | only in the listen | aftertx: the receiver first airs a 13.6 s bulk over (a REPLY airing's
          size, same level), and each short over follows ~1.5 s after it ends. A nothing-keyed control first. Needs `ctl
          rxlog reset` (6ffffd82+)
        tsair = both parked, slave asks 4x, HackRF records the master's replies (capqual, CRC-32 per message,
          served/aired/taken)
        apclock = Auto Power holds its level on a clock fault (control, peer skewed, own clock bad, control)
        aplaw = Auto Power does not ratchet (A control peer listening, B the peer DEAF for 6 probes: the level stays
          within last-known-good+1, C control-last: answered again)
        conover = `id` sent DURING a background over on TX must be answered, n trials, controls first+last
        tsramp/arq/flag = each ramp or refusal PROVOKED, control first and last
        tsback [secs=540] = master deaf for secs, the slave's background no-reply backoff must DOUBLE (3 give-ups,
          giveups 1 2 3)
        tsstage = each radio asks 3x alternating, logs both radios' per-stage stamps
        tsnet = the master moves ahead, the slave follows; tsauto [boot=1 [hackrf=1 hsecs=60 lna= vga=]] = the same
          with NOBODY asking; hackrf=1 records the boot window on air
        plan [plan_edit=0 = push the master's CURRENT plan unchanged: a restore]. An edit run ends by putting EVERY member
          back on the master's plan as read before the test (_plan_net_set: the master re-enters it, every member back on
          one channel, Send to Net, up to 3 sends, every member's plan + version checked). The edit's own send airs on the
          bench channel (the preflight clears FH) unless plan='plan load stored' puts the whole net on its hop plan first:
          then it airs while the net HOPS, as on a hand radio. rx alone is judged; every member's plan after the send + what
          it heard of it is logged beside rx (`MEMBER m2 HAS THE MASTER'S PLAN  heard adv +1 chunk +1 applied +1`), with
          the receive logs on a miss (#178)
        plannet ranges=400000/40000/2000,136000/25000/1520 band=live = the same, for the plan given (base_kHz/step_Hz/count,
          DECIMAL; `/off` after a range that is off): set the whole net's plan from the master — the repair for a net left
          split. cap1=<APC, HEX> (#175): send 1 airs with the master's DAC capped there (`rf apccap`; 00 = PA drive off,
          which still LEAKS on this bench), so each member loses the advert or the chunk at random — the case a Send to
          Net's chunk naming its own plan is for. Sends 2-4 are not capped, so the net is still set. After a send some
          member did not wholly hear (adv +0 or chunk +0), every radio's receive log since the push is logged, the
          master's first (#176): which overs the one that missed was passed, beside those that heard the same airing
        voice = the RX-state CONTROL arm, a 4 s voice key
      settle=6 (seconds to wait for the far end)
      n=5 (ping: Radio Checks per direction; a detuned-peer NO REPLY control runs first and last). Each radio's `ctl`
           is read once before and once after the checks: CMAC rejects, flagged headers and transport v2's repairs
           (rows refused by their CRC, messages rebuilt from parity) are logged as deltas. A check is scored on its
           responder's reply only, by the responder's net index (`cfg show`): in a net of more than two every member
           answers a group PING, and another member's reply is logged, never counted. Each radio's receive log
           (`ctl rxlog`) is read after every check and tallied BY SENDER (messages, rebuilt from parity, refused, lost),
           cross-checked against the `ctl` rebuilt count
      hackrf=1 (ping) watch every Radio Check ON AIR with the HackRF: one capture per check (hsecs=30) over ONE
           band's hop set (hackbase=145000 hackstep=25000 hacknch=32), logged as messages "t= bursts= on kHz x n": the
           ping is the first message, an aired reply the next ~1.7 s later. The counters say a reply was SENT; this says
           it was AIRED, and on which channel. Gain = the responder's (benchlib.gain_for).
      pwr=<vlow|low|mid|high|turbo> (fix BOTH radios' data-burst level for the run; restored to auto)
      freq=<kHz DECIMAL> (run with BOTH radios on this channel, verified; restored to 440000, verified)
      tape=1 (ping: record BOTH radios' HPI wire across each check and log the decoded frame timelines;
             plannet: rx's SCT wire, `sct tape rxbad` — frozen just after its first over with bursts but no header — saved
             as rx_tape.txt whatever the outcome (#171); decode: tape_decode.py)
      tape=<member,…> (plannet: those members' SCT wire instead — role tags as benchctl names them (rx, m2, m3; never tx,
             the master that airs), each saved as <tag>_tape.txt however the sends end (#171: m2 heard no burst of the
             chunk after a decoded advert, a case rx's tape cannot show))
      plan='<cmd>;<cmd>' (an FH plan / `hop band` on EVERY member first, each member's clock aligned over the air to the master)
      txapc=<vlow|low|...>|link|<hex> (cap BOTH radios' APC for the run; `link` = each radio's own measured level;
               restored after).
               txapc_who=tx|rx|both (cap only that radio: sweep ONE leg; default both).
               Note: at Low the bench OVERLOADS the receivers (a stock D878 is clean on 3/12 data messages at Low vs
               6/6 at link), so a Radio Check figure at Low measures overload, not the link.
"""
import os, re, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    import benchctl as B
    import benchlib as BL   # hexarg for every numeric monitor argument (module scope: _arq_once/_flag_step)
except ImportError:          # the build host runs `--selftest` (pure verdict + mirror) without the bench host's modules
    if "--selftest" not in sys.argv:
        raise
    B = BL = None

RX_REQUIRED = True        # a control message with nobody to receive it proves nothing


# THE ONE TIME-SYNC ASK, AND ITS OWN REPLY. `rtc sync req` answers `queued`, or `REFUSED — time sync needs DMR mode` /
# `FAILED (no seed)` (timesync_wire.inc.c tsw_cmd), in which case NOTHING will ever air: a radio on an FM channel is
# never asked, and ignoring the answer scores it as one that did not reply. A refused ask raises AskRefused and
# _run_phases ends that phase NOT RUN, naming the radio and its reason.
class AskRefused(RuntimeError):
    """A time-sync ask the radio refused to queue — the phase is NOT RUN (never 'no reply')."""


def ts_req_verdict(reply):
    """-> 'queued' | 'refused' | 'unread' for one `rtc sync req` reply (pure; --selftest feeds it the firmware's lines)."""
    t = " ".join((reply or "").split())
    if "queued" in t:
        return "queued"
    if "REFUSED" in t or "FAILED" in t:
        return "refused"
    return "unread"


def ts_req_check(sid, reply):
    """Raise AskRefused when `reply` says the ask was not queued; an UNREAD reply passes (the phase's own counters judge
    it, as before — a missing read is not a refusal). Returns the reply."""
    if ts_req_verdict(reply) == "refused":
        t = " ".join((reply or "").split())
        m = re.search(r"(REFUSED[^\n]*?|FAILED[^\n]*?)(?: >|$)", t)
        raise AskRefused("%s refused the time-sync ask: %s" % (sid, (m.group(1) if m else t)[:80]))
    return reply


def _ts_req(sid, read_secs=14):
    return ts_req_check(sid, B.mon(sid, "rtc sync req", read_secs=read_secs))


# Time sync runs on through the modes that exercise it (ts/tsnet/tsauto/tsair/apclock...). The plan modes only key the
# master's Send to Net, and every radio's background ask/reply airs on that same channel: 2026-12-10 19:50Z (s_p111c
# plannet) m2 keyed a time ask 1.7 s before send 1's advert, m3 answered it, and the master's own answer aired between send 1 and
# send 2 (its `ctl` history ... 2/35/10 2/35/12 1/29/41 1/29/10 ...). A plan run therefore pauses it on every radio, as
# every recipe that does not exercise time sync does (benchctl.ts_quiet; the teardown resumes it).
TS_PAUSED_WHATS = ("plan", "plannet")
KEEP_TIMESYNC = lambda args: args.get("what", "all") not in TS_PAUSED_WHATS

# THE CALL PHASE USES EACH RADIO'S OWN NET INDEX (`call me role`): encrypted control refuses an index that is not this
# radio's own (granted, or in a net of two its v3 role — two radios on one index mint the same (type, idx, counter): a
# two-time pad), so a bench override index would make every CALL refuse to send. (An index must also be below
# AESFH_REG_IDX_END = 0xFFFE or receivers do not accept the sender.)
MY_IDX = re.compile(r"my idx=(\d+) \(the net index\)")

CTL_OK  = re.compile(r"rx ok=(\d+)")
CTL_REJ = re.compile(r"reject=(\d+)")
# THE BAND PLAN SYNCS ITSELF: the radios have the functionality to sync with each other, so nothing is configured by
# hand. bandplan_wire.inc.c counts what happened, so this is judged by COUNTER, never by parsing prose:
#   applied   a pushed plan was AUTHENTICATED, reassembled and INSTALLED  <- the thing to prove
#   rejected  aesfh_ctrl_open failed, or the blob was malformed/rolled back
#   mismatch  a peer advertised the SAME version with a DIFFERENT digest
BPW_APPLIED  = re.compile(r"applied=(\d+)")
BPW_REJECTED = re.compile(r"rejected=(\d+)")
BPW_ADVRX    = re.compile(r"adv tx=\d+/rx=(\d+)")
BPW_ADVTX    = re.compile(r"adv tx=(\d+)/rx=\d+")
BPW_CHUNKTX  = re.compile(r"chunk tx=(\d+)/rx=\d+")
# THE SENDER'S OWN BRANCH COUNTERS. ctlb_tx_message() has THREE failure exits and only two of them
# bump anything (ctl_burst_tx.inc.c: refused; one returns 0 SILENTLY when sent != want). So
# "push FAILED" alone cannot say which fired. These separate them:
#   refused>0            g_tx_active (keying over a live over) or a bad length
#   bursts>0, msgs==0    it DID transmit, but sent != want — a partial/short burst run
#   all zero             never reached the burst layer at all (e.g. no seed)
CTLB_TX = re.compile(r"tx:\s*msgs=(\d+)\s+bursts=(\d+)\s+naks=(\d+)\s+aborts=(\d+)\s+refused=(\d+)")
# THE TRAIN, TIMED (ctl_msg.inc.c `last train:`). key= is enter+tx_key; each bursts(ms)
# entry is the gap to that burst's ACK — ~60 means the SCT paced us at the slot rate (its ACK to a
# 0x43 is withheld until the burst is taken), single digits mean it did not; unkey= is tx_unkey+leave.
# The train is 5 preambles + header + blocks, in that order, so the entry count says how far it got.
# sct-rdy43= counts inbound `20 43` (the SCT's ready-for-next) seen by any reader — the OTHER
# witness of pacing, independent of the ACK timing.
CTLB_TRAIN = re.compile(r"last train:\s*key=(\d+)ms\s+bursts\(ms\)=((?:\s+\d+)+|\s+none)\s+unkey=(\d+)ms")
CTLB_RDY43 = re.compile(r"sct-rdy43=(\d+)")
# THE SCT'S OWN REASON. A burst NAK is the SCT REJECTING A FIELD, and the errcode names which
# rejection. Benign codes are already excluded upstream (sct.inc.c: ec != 0x01 && ec != 0x0A), so a
# NAK here is real. Decode with iocap_names.ack_code() — the codes live in capture_legend.json, never
# in a tool.
SCT_EC = re.compile(r"sct-naks=(\d+)\s+last-ec=0x([0-9a-fA-F]+)")
# WHERE IS EACH RADIO ACTUALLY TUNED, ACROSS THE PUSH? ctlb_tx_message transmits on `c.khz = g_cur_khz`, the sender's
# CURRENT frequency, and the receiver hears on its own. If those differ the RX parks zero bursts and every counter
# above reads exactly as it does when the sender is broken, which is the ambiguity this resolves. `plan add` executes
# `g_hop_mode = 1; g_hop_ctr = 0;` (bandplan_store.inc.c), so the TEST ITSELF can arm hopping on the master. Same
# regex earsetup uses: one way to read a live frequency, not two.
LIVEFRQ = re.compile(r"LIVE:\s*freq=(\d+)kHz")
# IS THE RECEIVER EVEN READING THE BUS WHILE THE SENDER IS UP? parked=0 has three very
# different causes and these separate them — the mapping is dmr2 stat's own, quoted from its source:
#   cd-calls == 0                     the tick never reached chan_d_recv at all
#   cd-calls > 0, notready ~= calls   HPI_RDY never asserts: the SCT has nothing to say
#   cd-calls > 0, notready low        we ARE reading; the fault is downstream
# svc-state names why the service stood off (ran / sctcap / tx-active / console-owns / hpi-down /
# not-armed); "console-owns" would mean the recipe's OWN probe displaced it.
RXSVC = re.compile(r"svc-ticks=(\d+)\s+svc-state=(\S+)\s+armed=(\d+)")
RXCD  = re.compile(r"cd-calls=(\d+)\s+cd-notready=(\d+)\s+cd-nohdr=(\d+)")
# DID THE RECEIVER'S DEMODULATOR SEE ANYTHING AT ALL? This is the question that decides
# whether the SCT's RX CONFIGURATION is even worth investigating. Ladder, cheapest first:
#   rx-events +0                  the SCT reported NO event — not even a carrier. RF never arrived,
#                                 or arrived unrecognisably. Receiver config is IRRELEVANT.
#   rx-events >0, slot-found +0   it saw carrier and NEVER FRAME-SYNCED. Our burst is not a
#                                 recognisable DMR burst to it — a sync/format problem, still not config.
#   slot-found >0                 it synced. NOW the delivery path / report mask is the live question.
# Parsed from the SAME `dmr2 stat` text already captured before/after — no extra console read, which
# would hold g_bus and starve the service being measured.
SYNC  = re.compile(r"slot-found=(\d+)\s+trans=(\d+)\s+rx-events=(\d+)\s+last-ev=0x([0-9a-fA-F]+)")
# THE RECEIVER'S OWN BURST LAYER. applied=0 AND rejected=0 together mean the message never reached
# the plan handler — a rejection would have counted. These say whether it reached the RADIO at all:
#   msgs      whole control messages reassembled and authenticated
#   notours   bursts heard but addressed elsewhere
#   trunc     a reassembly that ran out of room
# Note: the label is `burst:`, NOT `rx:` (ctl_msg.inc.c): the line is "ctl: rx ok=", so a match on "rx:" would
# silently print NOTHING of the RX-side report.
#   parked   DATA bursts (header/blocks) HEARD on 0x77/TYPE 0x30 and stashed — preambles and LC are
#            NOT counted here (they are not parked); if this is 0 the RX never heard a data burst
#   drop     stash full, a burst discarded
#   msgs     whole messages reassembled + authenticated
CTLB_RX = re.compile(r"burst:\s*parked=(\d+)\s+drop=(\d+)\s+trunc=(\d+)\s+notours=(\d+)\s+msgs=(\d+)")
PLAN_BODY    = re.compile(r"(ranges=\d+\s+hopset\s+N=\d+.*?)\s+digest=", re.S)
# #111: a net master's edit is a DRAFT until `plan push` (Send to Net) airs it; `plan show` prints it LAST, in tokens of its
# own, and counts the drafts sent (bandplan_store.inc.c plan_show)
PLAN_DRAFT   = re.compile(r"DRAFT NOT SENT: draft-n=(\d+) draft-N=(\d+)")
PLAN_DSENT   = re.compile(r"drafts-sent=(\d+)")
# The edit test's restore target: the LIVE plan the master held before the test, read from its `plan show` — the header
# (`ranges=N  hopset N=…  VALID|INVALID …  band=live|overs`, printed first) and its `[i]` range lines. A held draft prints
# `draft i:` lines (bandplan_store.inc.c plan_show_ranges), so it can never be read as the live plan.
PLAN_HDR     = re.compile(r"ranges=(\d+)\s+hopset\s+N=\d+\s+(?:VALID|INVALID)[^\n]*?band=(live|overs)")
PLAN_RANGE   = re.compile(r"^\s*\[(\d+)\]\s+(ON|off)\s+(\d+)\.\.\d+\s+kHz\s+@(\d+)\s+Hz\s+x(\d+)", re.M)
PLAN_VER     = re.compile(r"plan v(\d+)\.(\d+)")


def plan_ranges(text):
    """Pure (--selftest): one `plan show` -> (band, ((on, base_kHz, step_Hz, count), ...)) for the LIVE plan, or None when
    the header is missing or the `[i]` lines are not exactly 0..ranges-1 (a truncated read is no plan, never a short one)."""
    h = PLAN_HDR.search(text or "")
    if not h:
        return None
    rows = PLAN_RANGE.findall(text[h.end():])
    if [int(r[0]) for r in rows] != list(range(int(h.group(1)))):
        return None
    return h.group(2), tuple((r[1] == "ON", int(r[2]), int(r[3]), int(r[4])) for r in rows)


def plan_restore_cmds(spec):
    """Pure (--selftest): the master's console edits that rebuild `spec` (plan_ranges' result) from nothing — every range
    added (`plan add` takes DECIMAL), each one that was off switched off, and the band change set explicitly."""
    band, rows = spec
    return (["plan clear"] + ["plan add %d %d %d" % (b, s, c) for _, b, s, c in rows]
            + ["plan off %d" % i for i, r in enumerate(rows) if not r[0]] + ["hop band %s" % band])


def plan_spec(ranges, band):
    """Pure (--selftest): `what=plannet`'s ranges= / band= -> plan_ranges' shape, or None when either does not parse."""
    if band not in ("live", "overs") or not ranges:
        return None
    rows = []
    for part in ranges.split(","):
        f = part.strip().split("/")
        if len(f) not in (3, 4) or (len(f) == 4 and f[3] != "off") or not all(x.isdigit() and int(x) > 0 for x in f[:3]):
            return None
        rows.append((len(f) == 3, int(f[0]), int(f[1]), int(f[2])))
    return band, tuple(rows)


def plan_spec_arg(spec):
    """Pure (--selftest): plan_spec's inverse — the ranges= that sets `spec` again."""
    return ",".join("%d/%d/%d%s" % (b, s, c, "" if on else "/off") for on, b, s, c in spec[1])


def plan_spec_str(spec):
    """One plan, for the log: `band=live [0] ON 400000 kHz @40000 Hz x2000 ...`."""
    return "band=%s %s" % (spec[0], " ".join("[%d] %s %d kHz @%d Hz x%d" % (i, "ON" if on else "off", b, s, c)
                                              for i, (on, b, s, c) in enumerate(spec[1])))


# Every member is required to hold the master's plan (2026-12-11). From 2026-12-10 m2 was only REPORTED (operator: "A/B on
# tx, rx, m3"): it had missed the master's Send to Net on 8 airings running, the call-end re-arm defect (#171). With #171
# validated on hardware, m2 took every restore send of s_p111g first time, and the report-only list was removed with it
# (R-S4: a throwaway knob does not outlive its task).


def plan_net_verdict(reads, want):
    """Pure (--selftest): reads = {serial: `plan show`}, want = plan_ranges' result -> (ok, {serial: (version, matches,
    draft held)}). ok only when EVERY member read, every one holds `want` exactly, none holds an unsent draft, and all are at
    ONE version: equal ranges at two versions are two digests (the slave-ahead split), and members that agree with each
    other on the wrong plan (the test plan) are not restored."""
    st = {}
    for sid, t in reads.items():
        v = PLAN_VER.search(t or "")
        st[sid] = ("%s.%s" % v.groups() if v else None, plan_ranges(t) == want, PLAN_DRAFT.search(t or "") is not None)
    ok = (bool(st) and all(v and m and not d for v, m, d in st.values()) and len({v for v, _, _ in st.values()}) == 1)
    return ok, st


# THE MEMBER'S SIDE OF A SEND TO NET (#175): `plan show`'s sync line — the adverts and chunks this radio HEARD, the plans it
# applied and, on a #175 build, the chunks that named their own plan because the advert was missed. _plan_net_sends logs
# every member's DELTA per send (R-M1), so which half of a Send reached a member, and which half installed the plan, is in
# run.log. The wire cannot say it: wire.log keeps a reply over 512 B as its first 48 bytes (mon_client _WireLog) and
# `plan show` is ~830 B, so only a radio whose reply arrives in pieces (the Pi's) could be read there.
PLAN_SYNC  = re.compile(r"sync: adv tx=\d+/rx=(\d+)\s+chunk tx=\d+/rx=(\d+)\s+applied=(\d+)[^\n]*")
PLAN_NAMED = re.compile(r"\bnamed=(\d+)")


def cap1_arg(v):
    """Pure (--selftest): plannet's cap1= -> (ok, APC or None). Absent/empty = no cap; else 1-2 HEX digits (the console's
    own `rf apccap` notation, R-M5). Anything else is refused, never read as no cap."""
    if v is None or v == "":
        return True, None
    return (True, int(v, 16)) if re.fullmatch(r"[0-9A-Fa-f]{1,2}", v) else (False, None)


def plan_sync(text):
    """Pure (--selftest): one `plan show` -> (adverts heard, chunks heard, plans applied, chunks that named their plan) from
    its sync line — named None on a build before #175 — or None when the line is not there: a truncated or failed read is
    no reading, never zeros."""
    m = PLAN_SYNC.search(text or "")
    if not m:
        return None
    n = PLAN_NAMED.search(m.group(0))                       # on the sync line only
    return int(m.group(1)), int(m.group(2)), int(m.group(3)), (int(n.group(1)) if n else None)


def plan_sync_delta(before, after):
    """Pure (--selftest): two plan_sync readings of ONE member -> `adv +1 chunk +1 applied +1 named +0` (`named ?` when
    either build does not count it), or `unread` when either reading is missing — never a delta against nothing."""
    if before is None or after is None:
        return "unread"
    d = "adv %+d chunk %+d applied %+d" % tuple(a - b for a, b in zip(after[:3], before[:3]))
    return d + (" named ?" if before[3] is None or after[3] is None else " named %+d" % (after[3] - before[3]))


def plan_sync_missed(before, after):
    """Pure (--selftest): two plan_sync readings of ONE member across one send -> True when the member heard no advert or
    no chunk of it. A missing reading is no evidence of a miss (False), never a miss."""
    if before is None or after is None:
        return False
    return after[0] <= before[0] or after[1] <= before[1]


def plan_member_state(text, body_master):
    """Pure (--selftest): one member's `plan show` after a send + the master's plan content (PLAN_BODY, whitespace-folded)
    -> 'HAS' (the same content), 'OTHER' (another plan) or 'UNREAD' (either side did not read whole). The edit test judges
    rx; this reports every member beside it, so a send that reached rx and stranded another member is seen (#178). An
    unread side is never 'HAS' (R-C5)."""
    m = PLAN_BODY.search(text or "")
    if not m or not body_master:
        return "UNREAD"
    return "HAS" if " ".join(m.group(1).split()) == body_master else "OTHER"


def channel_apart(f, ta, tb):
    """Pure (--selftest): a radio's live channel f against the master's, read just before (ta) and just after (tb) it
    -> True (apart), False (together) or None (not judged). On a hopping net the reads are seconds apart and an 8 s dwell
    edge can fall between them: s_h178a HOP-1 (2026-12-12) flagged m2/m3 "not on TX's channel" from reads either side
    of the 15:16:48 edge. A master that moved between its two reads means the read straddled an edge, so it is not
    judged; an unanswered read is not judged either. Never a false 'apart' (R-C5)."""
    if f is None or ta is None or tb is None or ta != tb:
        return None
    return f != ta


CHAN_NOTE = {False: "", True: "   ⛔ NOT ON TX's CHANNEL", None: "   (not judged: a read missing or across a dwell edge)"}


# One receive-log entry (ctl_msg.inc.c rxo_print): its age in seconds before the read, "(open)" for the over still being
# received, its kind, and the rest of its line. Ages print as whole.centiseconds (rxo_put_s).
RXO_ENTRY = re.compile(r"(?m)^[ \t]*-[ \t]*(\d+)\.(\d\d) (\(open\) )?(OVER|MSG|LOST|TX) (.*?)[ \t\r]*$")
_RXO_ZERO = re.compile(r" (?:slot|bulk|flag|drop)=0\b")


def rxlog_window(text, secs):
    """Pure (--selftest): one `ctl rxlog` reply + a window in seconds -> its entries no older than the window, oldest first,
    one string each (an over's zero slot / bulk / flag / drop counts dropped; an over that brought no burst, header or
    block — a carrier blip — shortened to `blip`), or None when the reply has no `rx log:` head: an unread log is never
    an empty window."""
    if not text or "rx log:" not in text:
        return None
    out = []
    for m in RXO_ENTRY.finditer(text):
        age = int(m.group(1)) + int(m.group(2)) / 100.0
        if age > secs:
            continue
        kind, rest = m.group(4), m.group(5)
        if kind == "OVER":
            rest = _RXO_ZERO.sub("", rest)
            if re.search(r"\blc=0 hdr=0 blk=0\b", rest):
                kind, rest = "blip", re.sub(r"\blc=0 hdr=0 blk=0 ", "", rest)
        out.append((age, "-%.2f %s%s %s" % (age, m.group(3) or "", kind, rest)))
    return [s for _, s in sorted(out, key=lambda e: -e[0])]
PB_RX   = re.compile(r"adverts tx=\d+ rx=(\d+)")
PB_N    = re.compile(r"pb roster (\d+)/")
TS_SRV  = re.compile(r"served=(\d+)")
TS_RESP = re.compile(r"\bresps=(\d+)")   # the ASKER accepted a reply (echo + MAC verified)
TS_BAD  = re.compile(r"\bbad=(\d+)")
TS_APP  = re.compile(r"\bapplied=(\d+)")   # \b: " UNAPPLIED(no fine rtc)=" sits right beside it
TS_UNAP = re.compile(r"UNAPPLIED\(no fine rtc\)=(\d+)")
CALL_PH = re.compile(r"call:\s*([A-Z\-]+)")
# RADIO CHECK: `ctl ping show` (ping_wire.inc.c png_cmd). State + one line per reply + counters.
PNG_STATE = re.compile(r"radio check:\s*(WAITING|DONE|FAILED|never run)\s+replies=(\d+)\s+of=(\d+)\s+step=(\S+)")
PNG_REPLY = re.compile(r"idx=(\d+) name=(.*?) rtt_ms=(\d+) we_rel=([+-]?\d+) they_rel=([+-]?\d+) level=(\w+)")   # a name may hold spaces
PNG_PRX   = re.compile(r"pings_rx=(\d+)")
PNG_PTX   = re.compile(r"replies_tx=(\d+)")   # never "pong" in a parsed line: mon_client drops it
PNG_BAD   = re.compile(r"\bbad=(\d+)")
ADDR    = re.compile(r"private=(\d+)\s+group=(\d+)")


def _num(rx, text, default=None):
    """A counter, or None when the radio did not answer — the difference is the whole point."""
    if not text:
        return None
    m = rx.search(text)
    return int(m.group(1)) if m else default


def _read(sid, cmd, rx, secs=8):
    return _num(rx, B.mon(sid, cmd, read_secs=secs) or "")


def _delta(ctx, name, before, after):
    """Report a counter change, and refuse to call an unanswered read a zero."""
    if before is None or after is None:
        ctx.log("     %-22s INVALID — the radio did not answer (before=%s after=%s)"
                % (name, before, after))
        return None
    ctx.log("     %-22s %d -> %d   (%+d)" % (name, before, after, after - before))
    return after - before


def _preflight(ctx):
    """Both radios present, and — the one that actually matters — carrying the SAME seed."""
    seeds = {}
    for sid in (B.TX_ID, B.RX_ID):
        if B.resolve(sid) is None:
            ctx.log("  %s NOT ENUMERATED — cannot qualify a two-radio feature." % sid)
            return None
        out = B.mon(sid, "cfg show", read_secs=8) or ""
        import _common as C                       # the ONE seed check-value reader
        seeds[sid] = C.seed_id(out)
        ctx.log("  %s seed=%s" % (sid, seeds[sid]))
    if None in seeds.values():
        ctx.log("  ⛔ could not read a seed fingerprint from both radios — ABORT (a control plane "
                "without a seed authenticates nothing, and every phase below would read as broken).")
        return None
    if len(set(seeds.values())) != 1:
        ctx.log("  ⛔ THE SEEDS DIFFER. Every message would fail authentication and every phase would "
                "report a broken feature. ABORT — run `benchctl run provision who=both` first.")
        return None
    ctx.log("  seeds MATCH — the control plane can authenticate.")
    return True


def _rx_snap():
    """Every RX-side counter that says what the receiver saw. ONE read of `dmr2 stat` and one of
    `ctl`, nothing more, because each console command holds g_bus for its whole span and a
    probe that starves the service under test is measuring itself."""
    st = B.mon(B.RX_ID, "dmr2 stat", read_secs=20) or ""
    ct = B.mon(B.RX_ID, "ctl", read_secs=10) or ""
    m_svc, m_cd, m_sy, m_rb = RXSVC.search(st), RXCD.search(st), SYNC.search(st), CTLB_RX.search(ct)
    return {
        "svc": (int(m_svc.group(1)), m_svc.group(2), m_svc.group(3)) if m_svc else None,
        "cd":  tuple(int(x) for x in m_cd.groups()) if m_cd else None,
        "sy":  (int(m_sy.group(1)), int(m_sy.group(2)), int(m_sy.group(3)), m_sy.group(4)) if m_sy else None,
        "rb":  tuple(int(x) for x in m_rb.groups()) if m_rb else None,
    }


def _tx_train(ctx, ct, rdy0=None):
    """Log the last train's timing from a `ctl` read; returns the rdy43 count for a later delta."""
    m = CTLB_TRAIN.search(ct)
    r = CTLB_RDY43.search(ct)
    rdy = int(r.group(1)) if r else None
    if not m:
        ctx.log("     TX last train          UNREADABLE — `ctl` did not print a `last train:` line")
        return rdy
    gaps = [int(x) for x in m.group(2).split()] if "none" not in m.group(2) else []
    ctx.log("     TX last train          key=%sms  %d burst(s), gaps ms: %s  unkey=%sms"
            % (m.group(1), len(gaps), " ".join(str(g) for g in gaps) or "none", m.group(3)))
    if gaps:
        paced = sum(1 for g in gaps if 40 <= g <= 90)
        ctx.log("     ⇒ %d of %d gaps in the 40-90 ms slot window: %s"
                % (paced, len(gaps),
                   "the SCT PACED the train at the slot rate" if paced >= len(gaps) - 1 else
                   "the train was NOT slot-paced — bursts were taken faster than they can be aired"))
    if rdy is not None and rdy0 is not None:
        ctx.log("     TX sct-rdy43           %d->%d(%+d)   (inbound `20 43` ready-for-next frames)"
                % (rdy0, rdy, rdy - rdy0))
    return rdy


def _rx_report(ctx, a, b):
    """The receiver's story across an act, as a LADDER from the antenna inward. Each rung names the
    layer that stopped the message, so the verdict says WHERE to look, not just that it failed.
    Shared by every phase so the two cannot drift — the plan phase used to carry a private copy."""
    if a["svc"] and b["svc"]:
        ctx.log("     RX service             ticks %d->%d(%+d)  state %s->%s  armed %s->%s"
                % (a["svc"][0], b["svc"][0], b["svc"][0]-a["svc"][0], a["svc"][1], b["svc"][1],
                   a["svc"][2], b["svc"][2]))
    if a["sy"] and b["sy"]:
        d_sf, d_tr, d_ev = b["sy"][0]-a["sy"][0], b["sy"][1]-a["sy"][1], b["sy"][2]-a["sy"][2]
        ctx.log("     RX demod               slot-found %+d  trans %+d  rx-events %+d  last-ev 0x%s->0x%s"
                % (d_sf, d_tr, d_ev, a["sy"][3], b["sy"][3]))
        if d_ev == 0:
            ctx.log("     ⇒ THE DEMODULATOR SAW NOTHING — not even a carrier event. The RF either never"
                    " arrived or arrived unrecognisably. The SCT's RX CONFIGURATION and the report"
                    " mask are IRRELEVANT to this: there is nothing for them to report.")
        elif d_sf == 0:
            ctx.log("     ⇒ CARRIER SEEN, NEVER FRAME-SYNCED (rx-events moved, slot-found did not). The"
                    " receiver heard energy and could not lock to it, so our control burst is not a"
                    " recognisable DMR burst to the demodulator — a SYNC/FORMAT problem, upstream of"
                    " any delivery config.")
        else:
            ctx.log("     ⇒ IT FRAME-SYNCED (slot-found moved) and still delivered nothing. NOW the"
                    " delivery path and the report mask (sct_send_report_mask_3c) are the live"
                    " question — that is the only branch where RX configuration is the suspect.")
    else:
        ctx.log("     RX demod               UNREADABLE — `dmr2 stat` did not answer in the expected shape")
    if a["cd"] and b["cd"]:
        d = tuple(y - x for x, y in zip(a["cd"], b["cd"]))
        ctx.log("     RX bus reads           cd-calls %d->%d(%+d)  notready %+d  nohdr %+d"
                % (a["cd"][0], b["cd"][0], d[0], d[1], d[2]))
        if d[0] == 0:
            ctx.log("     ⇒ THE RECEIVER NEVER READ THE BUS during the act. chan_d_recv was not called"
                    " at all, so no burst-path fix can matter — the service is not looking."
                    " Check svc-state above: `console-owns` would mean OUR probe displaced it.")
        elif d[1] >= d[0]:
            ctx.log("     ⇒ THE RECEIVER READ, AND HPI_RDY NEVER ASSERTED (notready ~= calls): the SCT"
                    " had nothing to hand up.")
    if a["rb"] and b["rb"]:
        nm = ("parked", "drop", "trunc", "notours", "msgs")
        ctx.log("     RX burst layer         %s"
                % "  ".join("%s %d->%d(%+d)" % (n, x, y, y - x) for n, x, y in zip(nm, a["rb"], b["rb"])))


def _phase_voice(ctx, settle):
    """THE CONTROL ARM. Same receiver, same state (the boot-armed background service, NOT a `dmr2 rx` listen loop),
    same channel, but a VOICE key from the same transmitter, which every ear test and every dmr2rx run says this
    hardware acquires. If the RX counters move here and not in the control-burst phases, the difference is the SIGNAL
    (data call vs voice call); if they do not move here either, the RX SERVICE STATE is deaf and no transport change
    can fix it. (A stock-shaped, slot-paced 9-burst train can leave the receiver at rx-events +0 exactly as an unpaced
    4-burst one: varying only the transmitter is a one-armed experiment.)"""
    secs = 4
    ctx.log("── VOICE CONTROL ARM: `dmr2 tx d%d` from the TX, RX left in its background service ──" % secs)
    snap0 = _rx_snap()
    rdy0 = _tx_train(ctx, B.mon(B.TX_ID, "ctl", read_secs=10) or "")
    ctx.log("   TX keys a %d s VOICE call — KEYS THE PA (encrypted: dummy loads)" % secs)
    r = B.mon(B.TX_ID, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
    m = re.search(r"delivered=(\d+)\s+relayed=(\d+)\s+keyed=(\d+)ms", r)
    ctx.log("     TX voice               %s" % (("delivered=%s relayed=%s keyed=%sms" % m.groups())
                                                  if m else "(no epilogue read)"))
    time.sleep(settle)
    _tx_train(ctx, B.mon(B.TX_ID, "ctl", read_secs=10) or "", rdy0)
    snap1 = _rx_snap()
    _rx_report(ctx, snap0, snap1)
    ok = bool(m) and int(m.group(2)) > 0
    ctx.log("   => %s" % ("the transmitter sustained a voice call (relayed>0); read the RX lines above "
                          "against the control-burst phase — same receiver, same state."
                          if ok else "the TX did NOT sustain (relayed=0) — this control arm is VOID."))
    return ok


def _phase_call(ctx, settle):
    ctx.log("── CALL: place, ring, hang up ──")
    mt = MY_IDX.search(B.mon(B.TX_ID, "call me role", read_secs=6) or "")
    mr = MY_IDX.search(B.mon(B.RX_ID, "call me role", read_secs=6) or "")
    if not mt or not mr or mt.group(1) == mr.group(1):
        ctx.log("   => VOID — the two radios' role indices are unreadable or equal (TX %s, RX %s): pair them first "
                "(each needs its own v3 role)" % (mt and mt.group(1), mr and mr.group(1)))
        return False
    RX_IDX = int(mr.group(1))
    B.mon(B.TX_ID, "call end", read_secs=6)          # a clean start, not a leftover ring
    B.mon(B.RX_ID, "call end", read_secs=6)

    rx_before = _read(B.RX_ID, "ctl", CTL_OK)
    rj_before = _read(B.RX_ID, "ctl", CTL_REJ)

    snap0 = _rx_snap()
    rdy0 = _tx_train(ctx, B.mon(B.TX_ID, "ctl", read_secs=10) or "")
    ctx.log("   TX places a call to idx %x — KEYS THE PA" % RX_IDX)
    B.mon(B.TX_ID, "call to 0x%x" % RX_IDX, read_secs=14)
    time.sleep(settle)
    _tx_train(ctx, B.mon(B.TX_ID, "ctl", read_secs=10) or "", rdy0)
    snap1 = _rx_snap()
    _rx_report(ctx, snap0, snap1)

    d_ok = _delta(ctx, "RX authenticated msgs", rx_before, _read(B.RX_ID, "ctl", CTL_OK))
    _delta(ctx, "RX rejected msgs", rj_before, _read(B.RX_ID, "ctl", CTL_REJ))

    rxs = B.mon(B.RX_ID, "call", read_secs=8) or ""
    txs = B.mon(B.TX_ID, "call", read_secs=8) or ""
    m = CALL_PH.search(rxs)
    ctx.log("     RX call phase          %s   (want IN-RING)" % (m.group(1) if m else "NO ANSWER"))
    a = ADDR.search(txs)
    if a:
        ctx.log("     TX addressing          private=%s group=%s  %s"
                % (a.group(1), a.group(2),
                   "(roster cold — the group fallback carried it; a PASS, but not the same result)"
                   if a.group(1) == "0" else "(peer addressed from the roster)"))

    B.mon(B.TX_ID, "call end", read_secs=8)
    B.mon(B.RX_ID, "call end", read_secs=8)
    ok = (d_ok is not None and d_ok > 0 and m is not None and m.group(1) == "IN-RING")
    ctx.log("   => %s" % ("the ring reached the far end and authenticated." if ok else
                          "NOT DEMONSTRATED — see the counters above."))
    return ok


def _phase_pb(ctx, settle):
    ctx.log("── PHONE BOOK: NAME_ADVERT round trip ──")
    before_rx = _read(B.RX_ID, "pb", PB_RX)
    before_n = _read(B.RX_ID, "pb", PB_N)

    ctx.log("   TX announces itself (`pb advert`) — KEYS THE PA")
    B.mon(B.TX_ID, "pb advert", read_secs=14)
    time.sleep(settle)

    d_adv = _delta(ctx, "RX adverts accepted", before_rx, _read(B.RX_ID, "pb", PB_RX))
    _delta(ctx, "RX roster entries", before_n, _read(B.RX_ID, "pb", PB_N))
    roster = B.mon(B.RX_ID, "pb", read_secs=10) or ""
    for ln in roster.replace("\r", "\n").split("\n"):
        if ln.strip().startswith("idx "):
            ctx.log("     %s" % ln.strip())
    ok = d_adv is not None and d_adv > 0
    ctx.log("   => %s" % ("the advert was accepted; the far end can now NAME this radio's calls."
                          if ok else "NOT DEMONSTRATED — no advert was accepted."))
    return ok


def _phase_ts(ctx, settle):
    ctx.log("── TIME SYNC: request, serve, apply ──")
    # a coarse radio cannot apply a sub-second correction; say so up front rather than in the verdict
    for sid in (B.TX_ID, B.RX_ID):
        r = B.mon(sid, "rtc", read_secs=8) or ""
        ctx.log("     %s clock: %s" % (sid, "FINE (sub-second)" if "[FINE]" in r
                                       else "WHOLE SECONDS ONLY — corrections under 1 s cannot apply"))
    srv_before = _read(B.RX_ID, "rtc sync", TS_SRV)
    resp_before = _read(B.TX_ID, "rtc sync", TS_RESP)
    bad_before = _read(B.TX_ID, "rtc sync", TS_BAD)
    app_before = _read(B.TX_ID, "rtc sync", TS_APP)
    una_before = _read(B.TX_ID, "rtc sync", TS_UNAP)

    ctx.log("   TX asks the net for the time (`rtc sync req`) — KEYS THE PA")
    _ts_req(B.TX_ID, read_secs=14)
    time.sleep(settle)

    d_srv = _delta(ctx, "RX requests served", srv_before, _read(B.RX_ID, "rtc sync", TS_SRV))
    d_resp = _delta(ctx, "TX replies AUTHENTICATED", resp_before, _read(B.TX_ID, "rtc sync", TS_RESP))
    d_bad = _delta(ctx, "TX replies refused", bad_before, _read(B.TX_ID, "rtc sync", TS_BAD))
    _delta(ctx, "TX corrections applied", app_before, _read(B.TX_ID, "rtc sync", TS_APP))
    d_una = _delta(ctx, "TX UNAPPLIED", una_before, _read(B.TX_ID, "rtc sync", TS_UNAP))
    if d_una:
        ctx.log("     ⚠ UNAPPLIED ROSE. That should not happen on a [FINE] radio — the "
                "policy accepted a correction the clock could not take. Check `rtc` for psc=0.")
    # "served" alone is not a time sync: a responder answering with CMAC tag bytes as its echo has every reply refused
    # by the asker. A time sync is demonstrated when the ASKER ACCEPTS the reply, so that is what is scored.
    # "AUTHENTICATED" is not "APPLIED": g_ts_resps counts a reply that passed the CMAC + echo check, and the step POLICY
    # (ts_decide) can still refuse it (two hand-set bench radios are both stratum 255 and the asker logs `REJ
    # stratum`). The policy's decision is printed so the two cannot be conflated.
    dec = re.search(r"decisions:([^\n]*)", B.mon(B.TX_ID, "rtc sync", read_secs=8) or "")
    ctx.log("   TX step-policy decisions (since boot): %s" % ((dec.group(1).strip() or "none") if dec else "?"))
    ok = d_srv is not None and d_srv > 0 and d_resp is not None and d_resp > 0
    ctx.log("   => %s" % ("the request was answered AND the reply AUTHENTICATED at the asker (whether it was APPLIED "
                          "is the step policy's call — see the decisions above)." if ok else
                          "NOT DEMONSTRATED — served %s, authenticated %s, refused %s." % (d_srv, d_resp, d_bad)))
    return ok


# A CONSOLE COMMAND MUST SURVIVE A BACKGROUND OVER: console bytes that arrive while a background time-sync over airs
# sit intact in the RX ring (`usb` rx-drops=0) and must not then be eaten a byte at a time by hw_leave_dmr_tx ->
# hw_pump_one's slot pacing (io_abort_requested consuming one byte per pass). FIRING case: `rtc sync req` only QUEUES
# the TIMEREQ job; the console thread's idle loop keys it as a background over (~1.2 s), and `id` is sent ~0.3 s into
# that airing. It must come back answered. The over is PROVEN to have aired (`ctl xch` time-req sent +1) or the trial
# is VOID: a pass with no over proves nothing.
# NON-FIRING control, first and last (R-P3): a plain `id` with no over must always answer.
XCH_TREQ_SENT = re.compile(r"time-req\s+\S+\s+queued=\d+\s+sent=(\d+)")


def _treq_sent(sid):
    """time-req `sent` from `ctl xch`, read ONCE. On a faulty build this read is itself eaten inside an over (8 of 10
    come back empty), so an empty read is a RECURRENCE and is reported as one; it is never re-asked until it happens to
    answer."""
    m = XCH_TREQ_SENT.search(B.mon(sid, "ctl xch", read_secs=8) or "")
    return int(m.group(1)) if m else None


def _treq_idle(sid, secs=30):
    """Wait until the TX's time-req job is idle — the non-firing control needs NO over in flight (a TIMEREQ ladder
    still climbing would make the control a firing case)."""
    t0 = time.time()
    while time.time() - t0 < secs:
        if re.search(r"time-req\s+idle\b", B.mon(sid, "ctl xch", read_secs=8) or ""):
            return True
        time.sleep(2)
    return False


def _phase_conover(ctx, settle, n=5):
    from mon_client import Mon
    sid = B.TX_ID
    ctx.log("── CONSOLE vs BACKGROUND OVER on %s: `id` sent during a background time-sync airing ──" % sid)

    def _id_answers(m, tag):
        r = m.cmd("id", read_secs=6) or ""
        ok = "build " in r and getattr(m, "last_prompt", False)
        ctx.log("     %-14s id -> %s" % (tag, "ANSWERED" if ok else "LOST: %r" % " ".join(r.split())[:90]))
        return ok

    def _control(tag):
        if not _treq_idle(sid):
            ctx.log("     %-14s ⚠ time-req job never went idle — the control cannot be run without an over" % tag)
            return False
        time.sleep(2)                               # past the job's last airing
        m = Mon(B.port_wait(sid))
        try:
            return _id_answers(m, tag)
        finally:
            m.close()

    ok_first = _control("control-first")
    fired = answered = void = lost_reads = 0
    for i in range(1, n + 1):
        s0 = _treq_sent(sid)
        m = Mon(B.port_wait(sid))
        try:
            ts_req_check(sid, m.cmd("rtc sync req", read_secs=6))   # queues the job (or says why not)
            time.sleep(0.3)                         # inside the ~1.2 s airing
            got = _id_answers(m, "over %d/%d" % (i, n))
        finally:
            m.close()
        time.sleep(settle)                          # let the reply come home before the next trial
        s1 = _treq_sent(sid)
        if s0 is None or s1 is None:
            lost_reads += 1
            ctx.log("       ⛔ the `ctl xch` read itself got no answer (%s -> %s) — the console-eaten-by-an-over defect RECURRING, not a void" % (s0, s1))
            continue
        if s1 <= s0:
            void += 1
            ctx.log("       ⚠ VOID: no background over aired (time-req sent %s -> %s)" % (s0, s1))
            continue
        fired += 1
        answered += 1 if got else 0
    ok_last = _control("control-last")
    ctx.log("   => fired %d, answered %d/%d, void %d, lost proof reads %d; controls first/last %s/%s"
            % (fired, answered, fired, void, lost_reads, ok_first, ok_last))
    ok = ok_first and ok_last and fired > 0 and answered == fired and lost_reads == 0
    ctx.log("   => %s" % ("every command sent during a background over was ANSWERED." if ok else
                          "NOT DEMONSTRATED — a command was lost during an over, a control failed, or no over fired."))
    return ok


# THE MASTER IS THE NET'S TIME AUTHORITY, end to end on two radios. The plan master (pairing's initiator)
# is moved AHEAD by TSNET_ADJ_MS; the slave asks until the policy steps it (3 agreeing exchanges), then must read
# IN STEP (TRIM or IN-STEP) against the master. The master's OWN ask is both CONTROLS, first and last (R-P3): it must be refused
# ("REJ we-are-master" — the authority takes time from nobody), and the estimate it records is the independent
# second view of the slave's clock (R-P1): after the step it must be close too (TS_VIEW_TOL_MS).
TSNET_ADJ_MS = 90000
# A GATED MIRROR of TS_TRIM_MS in firmware/monitor/src/network/timesync_policy.inc.c (the ONE source, R-S1): a literal
# here would pass offsets the firmware itself steps. `ctlqual.py --selftest` (run by the build) fails when the two
# differ.
# There is NO DEADBAND: 50 ms is the bound under which the slave applies its estimate AT ONCE, from the one exchange
# (verdict TRIM), or, when nothing could move (a call up, Time Sync Off / a bench pause, an exact 0), reads IN-STEP.
# Either verdict means "in step with the master"; at and above it the three-agreeing-estimates step (ACCEPT) is
# unchanged. (A deadband that leaves an estimate under it in place lets a follower sit 30-49 ms off its master.)
TS_TRIM_MS = 50
TS_IN_STEP = ("TRIM", "IN-STEP")    # the slave's two in-step verdicts (timesync_wire.inc.c tsw_action_name)
TS_VIEW_TOL_MS = 2 * TS_TRIM_MS   # the MASTER's estimate (the second view): the estimator's measured scatter
TS_LAST = re.compile(r"last: off=(-?\d+)ms")
TS_TIME = re.compile(r"time: ([^\r\n]*?)\s+rank=(\d+)")
TS_DEC = re.compile(r"decisions:([^\n]*)")
TS_ACT = re.compile(r"from idx=\d+ rank=\d+[^\n]*?-> ([^\n]+)")
TS_AGE = re.compile(r"last is (\d+) s old; asks since=(\d+)")


def _ts_parse(r):
    """One `rtc sync` reply -> its fields; read=False when the radio did not answer (every count then None, R-M1)."""
    t = TS_TIME.search(r or ""); o = TS_LAST.search(r or ""); d = TS_DEC.search(r or "")
    a = TS_ACT.search(r or ""); g = TS_AGE.search(r or "")
    m = _TSCNT.search(" ".join((r or "").split()))
    dec = {}
    for k, v in re.findall(r"([A-Za-z][A-Za-z -]*?)=(\d+)", d.group(1) if d else ""):
        dec[k.strip()] = int(v)
    return {"read": bool(t), "status": t.group(1).strip() if t else "?", "rank": int(t.group(2)) if t else None,
            "off": int(o.group(1)) if o else None, "dec": dec if d else None,
            "applied": _num(TS_APP, r), "action": a.group(1).strip() if a else None,
            "age": int(g.group(1)) if g else None, "since": int(g.group(2)) if g else None,
            "resps": int(m.group(2)) if m else None}


def _ts_state(sid):
    d = _ts_parse(B.mon(sid, "rtc sync", read_secs=8) or "")
    # "dec" stays None when the reply had no `decisions:` line (cut short): normalising it to {} would make _rej's "is
    # not None" dead, so a truncated baseline would read REJ = 0 and the since-boot total then pass as fresh refusals.
    # The log sites iterate (s["dec"] or {}).
    return d


def _rej(st):
    """The master's `REJ we-are-master` count, or None when `rtc sync` was not read (a missing reply read as 0 would
    let the since-boot total pass as a fresh refusal)."""
    return st["dec"].get("REJ we-are-master", 0) if st["read"] and st["dec"] is not None else None


# WHERE does the role-dependent part of the round trip sit? Each radio asks in turn; after every
# ask both radios' per-stage stamps are logged (`stages-ask:` on the asker, `stages-srv:` on the responder) beside the
# asker's `last:` line. Every stage is a DURATION on that radio's own clock, so they compare across roles directly.
TS_STAGE = re.compile(r"(stages-(?:ask|srv):[^\n]*)")
TS_LASTLINE = re.compile(r"(last[^\n]*off=[^\n]*)")


def _phase_tsstage(ctx, settle, n=3):
    ctx.log("── PER-STAGE TIME-SYNC STAMPS: each radio asks %d times, alternating ──" % n)
    for i in range(1, n + 1):
        for asker, resp in ((B.TX_ID, B.RX_ID), (B.RX_ID, B.TX_ID)):
            _ts_req(asker, read_secs=14); time.sleep(settle)
            ra = B.mon(asker, "rtc sync", read_secs=8) or ""
            rr = B.mon(resp, "rtc sync", read_secs=8) or ""
            sa = [m for m in TS_STAGE.findall(ra) if m.startswith("stages-ask")]
            sr = [m for m in TS_STAGE.findall(rr) if m.startswith("stages-srv")]
            la = TS_LASTLINE.search(ra)
            ctx.log("   #%d asker %s: %s" % (i, asker, sa[0] if sa else "stages-ask: NONE (no reply recorded)"))
            ctx.log("        %s" % (la.group(1).strip() if la else "last: ?"))
            ctx.log("      responder %s: %s" % (resp, sr[0] if sr else "stages-srv: NONE (no request recorded)"))
    return True


TSNET_REPLY_S = 30   # bound on waiting for the master's own ask to be answered (power-ladder retries)


def tsnet_verdict(o):
    """The tsnet verdict, as a pure function of what was READ (host-tested by --selftest). Returns
    (verdict, reasons): VOID when a baseline was not read or the net was not in step before the test (the premise),
    FAIL when the mechanism did not do its job, PASS only when every leg holds. DB = TS_TRIM_MS (the firmware's).
      1 baselines read          rej0 (master REJ), app0 (slave applied), resps0 (slave replies)
      2 control-first           master REJ +1, its estimate FRESH (asks since=0) and inside VIEW_TOL
      3 the step                slave applied +1 by the exchange that measured +TSNET_ADJ_MS (action ACCEPT,
                                |off - ADJ| < 2 DB)
      4 the slave follows       a slave exchange completed AFTER the step (resps +1 since it, asks since=0, younger
                                than the step), |off| < DB, status SYNC
      5 control-last            as 2
      6 agreement               |slave off + master off| < VIEW_TOL: two opposite views of ONE offset cancel — judged
                                only when the slave's follow exchange moved nothing (IN-STEP). When it was a
                                TRIM the slave APPLIED that estimate, so the master's later view (leg 5) is of the
                                trimmed clock: the two are no longer views of one offset, and leg 5 is the second view
    DB (the firmware's TS_TRIM_MS) judges the SLAVE's own estimate — it is the threshold the slave decides by. The
    MASTER's estimate is the independent second view and is held to VIEW_TOL = 2 DB, the estimator's measured scatter:
    pair sums +-20 ms (n=6, other units); pair sums -37 / +59 ms and a single master view of -75 ms (n=2 pairs) on the
    bench pair. A 50 ms bar on the master's view would VOID a net the slave itself reads as in step.
      7 host clock (R-P1)       both radios MOVED ~ +ADJ against the host's clock across the test (a delta, so it holds
                                whether or not they started on UTC): the slave FOLLOWED, the master was not pulled back"""
    DB = TS_TRIM_MS; VT = TS_VIEW_TOL_MS; why = []
    for k in ("rej0", "app0", "resps0"):
        if o.get(k) is None:
            return "VOID", ["baseline %s not read — a since-boot total cannot stand in for a delta (R-M1)" % k]
    # an UNREAD read is VOID, not FAIL (the docstring's promise; R-D6): the slave's reply count at the step (the follow
    # leg's baseline) and both host-clock probes (_rx_probe's regex can miss)
    if (o.get("step") or {}).get("applied_d", 0) >= 1 and "resps_at_step" in o and o["resps_at_step"] is None:
        return "VOID", ["the slave's reply count at the step was not read — the follow leg has no baseline (R-M1)"]
    for k in ("host0", "host"):
        hv = o.get(k) or {}
        if hv.get("master") is None or hv.get("slave") is None:
            return "VOID", ["host clock probe %s not read (master %s, slave %s)" % (k, hv.get("master"), hv.get("slave"))]
    # the step leg UNREAD (every ask's `applied` missed) is VOID, not "the slave never stepped"
    st0 = o.get("step") or {}
    if st0.get("applied_d", 0) < 1 and st0.get("read", 1) == 0:
        return "VOID", ["the slave's applied counter was not read on any ask — the step leg has no reading (R-D6)"]
    c1 = o.get("c1") or {}
    if c1.get("off") is None or abs(c1["off"]) >= VT or c1.get("since") != 0:
        return "VOID", ["the net was not in step before the test (master view off=%s since=%s)"
                        % (c1.get("off"), c1.get("since"))]
    # an UNREAD leg is VOID, not FAIL: a None delta (rej/resps_d), since or off is a read that
    # failed (_ts_state's regex missed / the console dropped the reply), not the mechanism failing. The follow leg is
    # judged only when the slave stepped (no step -> its own FAIL above stands and f is empty).
    if c1.get("rej") is None:
        return "VOID", ["control-first: the master's REJ delta was not read (R-M1)"]
    f0 = o.get("follow") or {}
    if (o.get("step") or {}).get("applied_d", 0) >= 1 and f0 and (f0.get("resps_d") is None or f0.get("since") is None):
        return "VOID", ["the slave's state after the step was not read (resps +%s since=%s)" % (f0.get("resps_d"),
                                                                                             f0.get("since"))]
    c20 = o.get("c2") or {}
    if c20.get("rej") is None or c20.get("since") is None or c20.get("off") is None:
        return "VOID", ["control-last: not read (REJ +%s since=%s off=%s)" % (c20.get("rej"), c20.get("since"),
                                                                             c20.get("off"))]
    if (c1.get("rej") or 0) < 1:
        why.append("control-first: the master did not refuse to follow (REJ +%s)" % c1.get("rej"))
    st = o.get("step") or {}
    if st.get("applied_d", 0) < 1:
        why.append("the slave never stepped (applied +%s)" % st.get("applied_d"))
    elif st.get("action") != "ACCEPT" or st.get("off") is None or abs(st["off"] - TSNET_ADJ_MS) >= 2 * DB:
        why.append("the step was not the +%d ms one (action %s off %s)" % (TSNET_ADJ_MS, st.get("action"), st.get("off")))
    f = o.get("follow") or {}
    if (f.get("resps_d") or 0) < 1 or f.get("since") != 0 or f.get("age") is None or f.get("age") > f.get("t_since_step", -1):
        why.append("no slave exchange completed after the step (resps +%s since=%s age=%s s, step %s s ago) — the "
                   "estimate shown is the one that caused it" % (f.get("resps_d"), f.get("since"), f.get("age"),
                                                                  f.get("t_since_step")))
    # "SYNC R<n> <name>", not startswith("SYNC"), which "SYNCING" (still waiting) also matches
    elif f.get("off") is None or abs(f["off"]) >= DB or not str(f.get("status", "")).startswith("SYNC R"):
        why.append("after the step the slave reads off=%s status=%s" % (f.get("off"), f.get("status")))
    c2 = o.get("c2") or {}
    if (c2.get("rej") or 0) < 1 or c2.get("since") != 0 or c2.get("off") is None or abs(c2["off"]) >= VT:
        why.append("control-last: REJ +%s since=%s master view off=%s" % (c2.get("rej"), c2.get("since"), c2.get("off")))
    elif f.get("off") is not None and f.get("action") != "TRIM" and abs(f["off"] + c2["off"]) >= VT:
        why.append("the two views disagree: slave %s + master %s" % (f["off"], c2["off"]))
    h, h0 = o.get("host") or {}, o.get("host0") or {}
    for who in ("master", "slave"):
        v, v0 = h.get(who), h0.get(who)
        mv = None if (v is None or v0 is None) else v - v0
        if mv is None or abs(mv - TSNET_ADJ_MS / 1000.0) > TSNET_HOST_TOL_S:
            why.append("host clock: %s moved %s s against the host, want ~+%d" % (who, mv, TSNET_ADJ_MS // 1000))
    return ("FAIL", why) if why else ("PASS", [])


TSNET_FOLLOW_ASKS = 3     # post-step slave asks tried, each bounded by TSNET_REPLY_S


def _await_reply(state_fn, r_before, bound_s, sleep_fn=time.sleep, now_fn=time.time):
    """ONE wait for "THIS ask's reply has been processed": poll the slave's state until its responses counter is past
    r_before and no ask is outstanding (asks since=0), or bound_s passes; return the last state read.
    Why: a single read `settle` s after `rtc sync req` lands before the reply, so every read shows the PREVIOUS ask's
    decision (asks 1-3 read CONFIRMING with ACCEPT unchanged, the ACCEPT, the 3rd agreeing correction TS_CONFIRM,
    surfacing one read late and already overwritten by the next reply's verdict), and the run scores NOT DEMONSTRATED
    while the host clocks show the slave followed +90 s. The step and the follow loop use this same wait."""
    t_end = now_fn() + bound_s
    while True:
        s = dict(state_fn())
        s["answered"] = bool(s.get("resps") is not None and r_before is not None and s["resps"] > r_before
                             and s.get("since") == 0)
        if s["answered"] or now_fn() >= t_end:
            return s          # answered=False: the bound passed, so action/off are the PREVIOUS reply's (never a new one)
        sleep_fn(3)
TSNET_HOST_TOL_S = 5.0   # the host clock probe's own spread: read latency ~0.1-1 s, a remote radio more (_rx_probe)


TSNET_PRESYNC_ASKS = 6    # slave asks allowed to bring the net into step before the test (3 agreeing + ACCEPT + in step)
TS_RATE_S = 61            # mirror of timesync_policy.inc.c TS_RATE_MS (60000) + 1 s: one applied step per minute


def _tsnet_presync(ctx, slave, settle, _ask=None, _state=None, _sleep=None, _now=None):
    """THE NET IN STEP BEFORE THE TEST. A previous run's teardown puts both clocks back on host UTC with a whole-second
    `rtc set` (benchctl.rtc_set_utc), which leaves the PAIR apart by the two consoles' latency difference (+728 / +739
    ms measured, one radio on a remote host) while the bench holds background sync paused, so back-to-back tsnet runs
    would VOID each other ("the net was not in step"). The slave asks (bounded) until it reads IN STEP (TS_IN_STEP): the over-the-air
    sync puts the pair in step, exactly as it does once background sync resumes. A step applied here starts
    TS_RATE_MS: the test's own +90 s step must not be rate-limited, so the remainder is waited out (a TRIM takes no
    rate limit, so only an ACCEPT is waited for). Returns what it saw."""
    _ask = _ask or (lambda: _ts_req(slave, read_secs=14))
    _state = _state or (lambda: _ts_state(slave))
    _sleep = _sleep or time.sleep; _now = _now or time.time
    out = {"asks": 0, "action": None, "accepted_at": None}
    for k in range(1, TSNET_PRESYNC_ASKS + 1):
        r_before = _state()["resps"]
        _ask(); _sleep(settle)
        st = _await_reply(_state, r_before, TSNET_REPLY_S, sleep_fn=_sleep, now_fn=_now)
        out["asks"] = k
        if not st.get("answered"):                  # the reply never came within the bound: a stale state is no decision
            ctx.log("   pre-sync ask %d: no reply within %d s (last read: off=%s -> %s)" % (k, TSNET_REPLY_S, st.get("off"),
                                                                                     st.get("action")))
            continue
        out["action"] = st.get("action")
        ctx.log("   pre-sync ask %d: off=%s ms  -> %s" % (k, st.get("off"), st.get("action")))
        if st.get("action") == "ACCEPT":
            out["accepted_at"] = _now()
        if st.get("action") in TS_IN_STEP:
            break
    if out["accepted_at"] is not None:
        wait = TS_RATE_S - (_now() - out["accepted_at"])
        if wait > 0:
            ctx.log("   pre-sync stepped the slave: waiting %d s so the test's step is not rate-limited (TS_RATE_MS)" % wait)
            _sleep(wait)
    return out


def _phase_tsnet(ctx, settle, tries=5):
    ctx.log("── THE MASTER IS THE TIME AUTHORITY: master ahead %d ms, the slave follows ──" % TSNET_ADJ_MS)
    st = {sid: _ts_state(sid) for sid in (B.TX_ID, B.RX_ID)}
    for sid in (B.TX_ID, B.RX_ID):
        ctx.log("     %s time: %s (rank %s)" % (sid, st[sid]["status"], st[sid]["rank"]))
    masters = [sid for sid in (B.TX_ID, B.RX_ID) if st[sid]["status"].startswith("MASTER")]
    if len(masters) != 1:
        ctx.log("   => NOT RUN — exactly ONE radio must be the plan master (found %s). Pair them first "
                "(`pairota`), or `plan force` on one." % (masters or "none"))
        return False
    master = masters[0]; slave = B.RX_ID if master == B.TX_ID else B.TX_ID
    obs = {}

    def master_asks(tag):
        return _master_ask(ctx, master, settle, tag)

    obs["presync"] = _tsnet_presync(ctx, slave, settle)
    obs["rej0"], obs["c1"] = master_asks("control-first")
    s0 = _ts_state(slave)
    obs["app0"], obs["resps0"] = s0["applied"], s0["resps"]
    obs["host0"] = {"master": _rx_probe(master)["clk_off"], "slave": _rx_probe(slave)["clk_off"]}
    ctx.log("   the master's clock moves AHEAD %d ms (`rtc adj`)" % TSNET_ADJ_MS)
    B.mon(master, "rtc adj %d" % TSNET_ADJ_MS, read_secs=8)
    obs["step"] = {"applied_d": 0, "read": 0}; t_step = None
    if obs["app0"] is not None:
        for i in range(1, tries + 1):
            r_before = _ts_state(slave)["resps"]
            _ts_req(slave, read_secs=14); time.sleep(settle)
            s = _await_reply(lambda: _ts_state(slave), r_before, TSNET_REPLY_S)   # this ask's own reply
            if s["applied"] is not None:
                obs["step"]["read"] += 1           # an ask whose state was READ (else: no verdict)
            ctx.log("   slave ask %d: off=%s ms  status=%s  -> %s  decisions: %s" % (i, s["off"], s["status"], s["action"],
                    ", ".join("%s=%d" % kv for kv in (s["dec"] or {}).items())))
            if s["applied"] is not None and s["applied"] > obs["app0"]:
                t_step = time.time()
                obs["step"] = {"applied_d": s["applied"] - obs["app0"], "action": s["action"], "off": s["off"], "ask": i}
                break
            time.sleep(max(0, 15 - settle))
    # 4: a slave exchange that COMPLETED after the step — bounded wait for its reply, as the master's
    f = {}
    if t_step is not None:
        r_at_step = _ts_state(slave)["resps"]
        obs["resps_at_step"] = r_at_step               # None -> the verdict VOIDs, never a FAIL label
        # up to TSNET_FOLLOW_ASKS asks, each waited for (bounded): an ask whose whole power ladder goes unanswered
        # (`noreply`) is the bench link losing one exchange (noreply=1), and the slave's own scheduler asks again; one
        # lost exchange must not stand in for "the slave did not follow".
        for k in range(1, TSNET_FOLLOW_ASKS + 1):
            _ts_req(slave, read_secs=14); time.sleep(settle)
            s = _await_reply(lambda: _ts_state(slave), r_at_step, TSNET_REPLY_S)  # a reply since the step
            f = {"resps_d": (s["resps"] - r_at_step) if (s["resps"] is not None and r_at_step is not None) else None,
                 "since": s["since"], "age": s["age"], "off": s["off"], "status": s["status"],
                 "action": s["action"],       # TRIM = the slave applied this estimate (verdict leg 6)
                 "t_since_step": int(time.time() - t_step), "asks": k}
            ctx.log("   slave after the step (ask %d): off=%s ms  status=%s  replies since the step +%s  (last is %s s "
                    "old, asks since=%s)" % (k, f["off"], f["status"], f["resps_d"], f["age"], f["since"]))
            if (f["resps_d"] or 0) >= 1 and f["since"] == 0:
                break
    obs["follow"] = f
    _, obs["c2"] = master_asks("control-last")
    obs["host"] = {"master": _rx_probe(master)["clk_off"], "slave": _rx_probe(slave)["clk_off"]}
    ctx.log("   host-clock view (R-P1): master %s -> %s s, slave %s -> %s s against the host (want both to MOVE ~+%d: "
            "the slave followed, nobody pulled back)" % (obs["host0"]["master"], obs["host"]["master"],
                                                         obs["host0"]["slave"], obs["host"]["slave"], TSNET_ADJ_MS // 1000))
    v, why = tsnet_verdict(obs)
    ctx.log("   => %s" % ("PASS — the slave FOLLOWED the master (stepped by the +%d ms exchange, then a fresh exchange "
                          "reads %s ms); the master refused to follow anyone, first and last, and the host clock agrees."
                          % (TSNET_ADJ_MS, f.get("off")) if v == "PASS" else
                          "%s — %s" % ("VOID" if v == "VOID" else "NOT DEMONSTRATED", "; ".join(why))))
    return v == "PASS"


# THE NET KEEPS ITSELF IN STEP, UNASKED. The master moves ahead and NOBODY types `rtc sync req`:
# the slave's background scheduler (15 s pacing while confirming, each ask a BACKGROUND job that waits for a quiet
# channel) must step it by itself. This recipe only READS the slave's console (no keying) until it does. The master's
# own ask is the control (REJ we-are-master) and the independent view of the result (R-P1); the slave's `ctl xch`
# time-req waited= proves the quiet gate operated (R-P6). boot=1: reboot the slave; it must sync with no one asking.
TSAUTO_WAIT_S = 150
XCH_TREQ = re.compile(r"time-req \w+.*?sent=(\d+).*?deferred=(\d+).*?waited=(\d+)")


def _xch_treq(sid):
    m = XCH_TREQ.search(B.mon(sid, "ctl xch", read_secs=6) or "")
    return tuple(int(x) for x in m.groups()) if m else (None, None, None)


def _bg_sent(sid):
    m = re.search(r"background sent=(\d+)", B.mon(sid, "rtc sync", read_secs=8) or "")
    return int(m.group(1)) if m else None


def _ctl_rx(sid):
    """The control-plane receive counters of `ctl` on one radio, as one line (ok/reject/auth, parked, msgs)."""
    t = B.mon(sid, "ctl", read_secs=8) or ""
    a = re.search(r"rx ok=(\d+) reject=(\d+) \(auth=(\d+)", t)
    b = re.search(r"burst: parked=(\d+) drop=(\d+) trunc=(\d+) notours=(\d+) msgs=(\d+)", t)
    return ("ok=%s reject=%s auth=%s" % a.groups() if a else "ok=? reject=? auth=?") + \
           ("  parked=%s drop=%s msgs=%s" % (b.group(1), b.group(2), b.group(5)) if b else "  parked=?")


def _boot_air(ctx, cap, iq, hsecs):
    """Decode the boot-window HackRF capture: every data message AS AIRED, with its source, destination, block count
    and the ETSI CRC-32 over its blocks. A request aired with a BAD CRC is the slave transmitting garbage; one aired
    CLEAN but refused by the master is the master's receive side."""
    import oraclecap as OC
    try:
        cap.wait(timeout=hsecs + 60)
    except Exception:
        ctx.procs.kill(cap)   # kills the process group and the in-container capture (benchctl.kill_proc)
    txt = OC._hackrf_decode(ctx, iq)
    msgs = OC.dsd_messages(txt)
    ctx.log("   AIRED in the %d s boot window (HackRF, independent of both radios): %d data message(s)" % (hsecs, len(msgs)))
    for i, (h, blks) in enumerate(msgs):
        src = int.from_bytes(h[5:8], "big"); dst = int.from_bytes(h[2:5], "big")
        ok = OC.dmr_crc32_ok(b"".join(blks))
        ctx.log("     #%d  src=%d -> dst=%d  blocks=%d  CRC-32 %s" % (i + 1, src, dst, len(blks),
                "OK" if ok else ("BAD" if ok is not None else "n/a")))
    try:
        os.remove(iq)                                      # ~480 MB per minute at 4 Msps; the decode is kept
    except OSError:
        pass


_TSCNT = re.compile(r"reqs=(\d+) resps=(\d+) served=(\d+) bad=(\d+) txfail=(\d+) retries=(\d+) noreply=(\d+)")


def _ts_counts(sid):
    """One radio's time-sync exchange counters from `rtc sync` (since boot): asks / replies / served / bad /
    txfail / retries / noreply — the legs of the exchange, so a failed boot sync names WHICH leg broke."""
    m = _TSCNT.search(" ".join((B.mon(sid, "rtc sync", read_secs=8) or "").split()))
    return dict(zip(("reqs", "resps", "served", "bad", "txfail", "retries", "noreply"),
                    (int(x) for x in m.groups()))) if m else None


_RXP = {k: re.compile(r"\b%s=(\S+)" % k) for k in ("khz", "armed", "svc-rssi-hi", "carr-arm", "svc-state", "keeparm")}


def _rx_probe(sid):
    """One radio's receiver as `dmr2 stat` reports it: the tuned channel (g_cur_khz, which rf_hop_fast updates),
    armed, peak RSSI and carrier-arm count — so 'on another channel', 'not listening' and 'listening, heard nothing'
    can be told apart. Reads only; keys nothing."""
    t = " ".join((B.mon(sid, "dmr2 stat", read_secs=10) or "").split())
    d = {k: (lambda m: m.group(1) if m else None)(r.search(t)) for k, r in _RXP.items()}
    # the radio's clock against the host's UTC (read latency ~0.1-1 s, remote radio more): a skew of seconds against
    # the 8 s dwell is what puts two radios on different hop channels
    h0 = time.time(); m = re.search(r"rtc = (\d+(?:\.\d+)?) s", B.mon(sid, "rtc", read_secs=6) or ""); h1 = time.time()
    d["clk_off"] = None if not m else float(m.group(1)) - (h0 + h1) / 2.0
    return d


def _master_ask(ctx, master, settle, tag):
    """THE ONE master control ask (tsnet + tsauto): the ask is a background job that climbs the power ladder (up to 7
    tries), so its reply can land well after a fixed `settle`. WAIT FOR THE REPLY (a fresh estimate), bounded by
    TSNET_REPLY_S. -> (baseline REJ or None, {rej, off, since}); rej None = unread."""
    d0 = _rej(_ts_state(master))
    _ts_req(master, read_secs=14); time.sleep(settle)
    t_end = time.time() + TSNET_REPLY_S
    while True:
        m = _ts_state(master); r = _rej(m)
        rej = None if (r is None or d0 is None) else r - d0
        if (rej or 0) >= 1 and m["since"] == 0 or time.time() >= t_end:
            break
        time.sleep(3)
    ctx.log("   %s: the MASTER asks -> REJ we-are-master +%s, its estimate of the slave off=%s ms (asks since=%s)"
            % (tag, rej, m["off"], m["since"]))
    return d0, {"rej": rej, "off": m["off"], "since": m["since"]}


def _phase_tsauto(ctx, settle, boot=False, hackrf=False, hsecs=60, lna=None, vga=None):
    ctx.log("── THE NET KEEPS ITSELF IN STEP: master ahead %d ms, NOBODY asks ──" % TSNET_ADJ_MS)
    st = {sid: _ts_state(sid) for sid in (B.TX_ID, B.RX_ID)}
    masters = [sid for sid in (B.TX_ID, B.RX_ID) if st[sid]["status"].startswith("MASTER")]
    if len(masters) != 1:
        ctx.log("   => NOT RUN — exactly ONE radio must be the plan master (found %s)." % (masters or "none"))
        return False
    master = masters[0]; slave = B.RX_ID if master == B.TX_ID else B.TX_ID
    ctx.log("     master %s, slave %s (%s)" % (master, slave, st[slave]["status"]))
    if boot:
        ctx.log("   reboot the slave: it must sync to the master with nobody asking")
        # what the MASTER receives across the slave's boot asks: its control-plane rx counters now
        # (authenticated ok / refused auth / bursts parked / messages reassembled), and again after the wait.
        mrx0 = _ctl_rx(master); mts0 = _ts_counts(master)
        ctx.log("   master rx before: %s" % mrx0)
        # hackrf=1: record the channel from just before the reset, so each boot-time request is seen AS AIRED
        # (the validated HackRF -> gr_demod -> dsd-fme chain, oraclecap's), independent of either radio's receiver.
        cap = iq = None
        if hackrf:
            import benchlib as BL, oraclecap as OC
            iq = ctx.artifact("boot_hackrf.iq")
            # the per-radio gain in benchlib is measured at NORMAL power; at txapc=link the radios are weaker and
            # l24/g16 can decode only one radio's reply, never the other's request, so the gain is overridable.
            g_lna, g_vga = BL.gain_for(slave)
            cap = OC._hackrf_start(ctx, iq, hsecs, lna or g_lna, vga or g_vga)
            time.sleep(2)
        # BOTH RADIOS HOP, AS IN THE PRODUCT. The reset re-arms the SLAVE's saved plan (its boot ask is queued 2.2 s into
        # boot, long before the host can reach it), so a master left parked on the bench channel by the preflight can
        # never hear it (a slave on 443.640 MHz, rx ok=0, master served +0). The master's stored plan is re-armed too
        # (`plan load`, the boot path; the teardown reloads it again).
        r = " ".join((B.mon(master, "plan load stored", read_secs=10) or "").split())  # `stored` = the boot path
        h = re.search(r"hop\s+(RANGE|LIST)\s+N=(\d+)", B.mon(master, "hop", read_secs=10) or "")
        ctx.log("   master hop plan re-armed for the boot test: %s -> hop N=%s" % (r[:50], h.group(2) if h else "?"))
        if not (h and int(h.group(2)) > 0):
            ctx.log("   ⛔ the master has no stored hop plan — the slave's re-armed plan cannot be matched; NOT RUN")
            return False
        import _common as C
        if not C.link_check(ctx, master):   # the run's txapc=link cap was looked up on the bench channel; the master now hops
            ctx.log("   ⛔ txapc=link is not measured for the stored hop plan; NOT RUN (pass a calibrated level, txapc=vlow)")
            return False
        if hackrf:
            ctx.log("   ⚠ hackrf=1 records ONE channel while both radios hop: only airings on that dwell are seen")
        B.mon(slave, "reset", read_secs=4)                 # benchctl saves its fault ring first
        time.sleep(25)
    else:
        ctx.log("   the master's clock moves AHEAD %d ms (`rtc adj`); from here nobody asks" % TSNET_ADJ_MS)
        B.mon(master, "rtc adj %d" % TSNET_ADJ_MS, read_secs=8)
    # after a REBOOT every counter restarts at 0, and the boot sync may already have run during the settle (a boot run
    # can sync inside the 25 s settle and be scored NOT DEMONSTRATED against a baseline taken AFTER it). So after a
    # reboot the baseline is the reboot itself: zero.
    app0 = 0 if boot else _ts_state(slave)["applied"]
    if app0 is None:                                   # an unread baseline voids the phase (R-M1)
        ctx.log("   => VOID — the slave's `applied` baseline was not read; a since-boot total is not a step")
        return False
    bg0 = 0 if boot else _bg_sent(slave)
    if bg0 is None:                                    # an unread baseline voids the phase (as app0)
        ctx.log("   => VOID — the slave's `background sent` baseline was not read; a since-boot total is not a run's asks")
        return False
    xs0 = (0, 0, 0) if boot else _xch_treq(slave)
    # WAIT FOR THE SLAVE'S OWN PROMISE, not a fixed time. A slave already IN STEP re-checks only at its Auto Sync period
    # (10 min default), so a fixed 150 s wait fails a run that is behaving exactly as designed. The recipe reads "next
    # in N s" and allows that plus the time a step takes (3 exchanges x 15 s) and a margin.
    nx = re.search(r"next in (\d+) s", B.mon(slave, "rtc sync", read_secs=8) or "")
    budget = max(TSAUTO_WAIT_S, (int(nx.group(1)) if nx else 0) + TSAUTO_WAIT_S)
    ctx.log("   the slave says its next check is in %s s; waiting up to %d s" % (nx.group(1) if nx else "?", budget))
    t0 = time.time(); stepped = None; synced = None; chan_tally = {}
    while time.time() - t0 < budget:
        if not (boot and time.time() - t0 < 1):     # after a reboot, look at once: it may have synced in the settle
            time.sleep(10 if time.time() - t0 < 60 or budget <= TSAUTO_WAIT_S else 30)
        s = _ts_state(slave)
        ctx.log("   +%3.0f s slave: %s  applied=%s  decisions: %s" % (time.time() - t0, s["status"], s["applied"],
                ", ".join("%s=%d" % kv for kv in (s["dec"] or {}).items())))
        if boot:                                    # both receivers side by side (read back to back, < 2 s)
            ps, pm = _rx_probe(slave), _rx_probe(master)
            same = ps["khz"] is not None and ps["khz"] == pm["khz"]
            chan_tally[same] = chan_tally.get(same, 0) + 1
            rel = None if ps["clk_off"] is None or pm["clk_off"] is None else ps["clk_off"] - pm["clk_off"]
            ctx.log("          slave  khz=%s armed=%s state=%s rssi-hi=%s carr-arm=%s | master khz=%s  %s   clocks vs UTC: "
                    "slave %s s, master %s s, slave-master %s s"
                    % (ps["khz"], ps["armed"], ps["svc-state"], ps["svc-rssi-hi"], ps["carr-arm"], pm["khz"],
                       "SAME" if same else "DIFFERENT",
                       "?" if ps["clk_off"] is None else "%+.2f" % ps["clk_off"],
                       "?" if pm["clk_off"] is None else "%+.2f" % pm["clk_off"],
                       "?" if rel is None else "%+.2f" % rel))
        if stepped is None and (s["applied"] or 0) > app0:
            stepped = time.time() - t0
        # a REAL sync is "SYNC R<n> <name>", not startswith("SYNC"), which "SYNCING" also matches: a slave still waiting
        # for its first reply would be scored synced and the loop stop at the first look, so a slower-but-answered boot
        # ask would read exactly like a lost one (R-C5).
        if boot and synced is None and s["status"].startswith("SYNC R"):
            synced = time.time() - t0 + 25          # measured from the reboot, not from the end of the settle
        if (stepped if not boot else synced) is not None:
            break
    bg1 = _bg_sent(slave)
    if bg1 is None:
        ctx.log("   => VOID — the slave's `background sent` was not read after the wait"); return False
    bg = bg1 - bg0
    xs1 = _xch_treq(slave)
    waited = (xs1[2] - xs0[2]) if None not in (xs0[2], xs1[2]) else None
    ctx.log("   slave background asks this run: %d   time-req job waited=+%s (the quiet gate)" % (bg, waited))
    if boot:
        fa = re.search(r"first at (\d+) ms", B.mon(slave, "rtc sync", read_secs=8) or "")
        ctx.log("   the first background ask after boot was requested at %s ms of uptime" % (fa.group(1) if fa else "?"))
        # the capture: synced when (from the reboot), the slave's keyer view of its last ask and of what made
        # the channel busy, and the master's rx counters after — so a slow boot sync names its cause.
        ctx.log("   synced %s" % ("at %.0f s after the reboot" % synced if synced is not None else "NOT within the budget"))
        xr = B.mon(slave, "ctl xch", read_secs=8) or ""
        for ln in xr.splitlines():
            t = " ".join(ln.split())
            if t.startswith(("time-req", "last send at", "busy by reason")):
                ctx.log("   slave xch: %s" % t)
        ctx.log("   master rx after:  %s" % _ctl_rx(master))
        # WHICH LEG BROKE. wire.log truncates long replies, so a failed boot sync could not be read back from it. The
        # slave's counters are since its reboot (= this run); the master's are deltas.
        ctx.log("   channel samples: SAME %d  DIFFERENT %d (a sample on a dwell boundary can read DIFFERENT by timing)"
                % (chan_tally.get(True, 0), chan_tally.get(False, 0)))
        sts, mts1 = _ts_counts(slave), _ts_counts(master)
        ctx.log("   slave since boot: %s   slave rx: %s" % (sts, _ctl_rx(slave)))
        ctx.log("   master served +%s (its own asks/replies unchanged by design)" % (
                None if not (mts0 and mts1) else mts1["served"] - mts0["served"]))
        if sts and mts0 and mts1:
            srv = mts1["served"] - mts0["served"]
            leg = ("the master HEARD NONE of the asks (served +0): the slave->master leg" if srv == 0 else
                   "the master answered %d ask(s) but the slave took NONE (resps=0, bad=%d): the master->slave leg"
                   % (srv, sts["bad"]) if sts["resps"] == 0 else
                   "replies reached the slave (resps=%d) — it is the DECISION, not the link" % sts["resps"])
            ctx.log("   => leg: %s" % leg)
        if cap is not None:
            _boot_air(ctx, cap, iq, hsecs)
    # the SAME master ask as tsnet (wait for the reply, not one fixed settle) and the same bar: the master's view is the
    # second, independent estimate, held to VIEW_TOL = 2 x TS_TRIM_MS (-75 ms measured there while the slave read in
    # step); the slave's 50 ms would fail nets tsnet passes.
    d0, mv = _master_ask(ctx, master, settle, "control")
    if d0 is None or mv["rej"] is None:
        ctx.log("   => VOID — the master's `rtc sync` (REJ we-are-master) was not read"); return False
    m = mv; rej = mv["rej"]; VT = TS_VIEW_TOL_MS
    done = (synced if boot else stepped)
    ok = (done is not None and bg >= 1 and rej >= 1 and m["off"] is not None and abs(m["off"]) < VT)
    ctx.log("   => %s" % (("the slave %s BY ITSELF after %.0f s (%d background ask(s), none typed); the master's view "
                           "agrees inside VIEW_TOL (%s ms) and it refused to follow anyone."
                           % ("synced after its reboot" if boot else "stepped", done, bg, m["off"])) if ok else
                          "NOT DEMONSTRATED — done=%s background=%d master off=%s rej=%s" % (done, bg, m["off"], rej)))
    return ok


PING_DONE_S = 50        # the power ramp: 4 steps x PNG_STEP_MS (9 s) = 36 s worst case, + margin; POLLED
PING_DETUNE_KHZ = 1000            # the control's detune: channel + 1 MHz (relative, not an absolute 441000, which
                                  #   is the channel itself when a phase runs ON 441.000)
HOME_KHZ = 440000                 # the bench channel


def _tape_timeline(ctx, path, tag):
    """Decode the responder's HPI tape into a timeline: every frame EXCEPT the steady poll traffic,
    with its time from the start of the tape. The question it answers: do our own writes (a service re-arm:
    PROCESS_MODE 0x1a / WORK_MODE 0x18 / VOCODER_SEL 0x10 ...) land between the PING's preambles and its
    header/blocks (inbound 0x77 data bursts)? Reframing is _common.hpi_frames — the ONE reframer."""
    import _common as C, collections
    txt = open(path).read()
    rows = [re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$", ln)
            for ln in txt.replace("\r", "\n").split("\n")]
    rows = [m for m in rows if m]
    t_at, t = {}, 0
    for m in rows:
        t += int(m.group(2)); t_at[int(m.group(1))] = t
    fr = C.hpi_frames(txt)
    cnt = collections.Counter((d, ty, fi) for d, ty, fi, _v, _i in fr)
    common = {k for k, n in cnt.items() if n > 40}          # the poll loop — hundreds per second
    ctx.log("     %s  tape: %d frames; steady (>40, hidden): %s" % (tag, len(fr),
            " ".join("%s:%02x/%02x x%d" % (k[0], k[1], k[2], cnt[k]) for k in sorted(common))))
    shown = 0
    for d, ty, fi, v, i in fr:
        if (d, ty, fi) in common:
            continue
        ctx.log("       %8.1f ms  %s %02x/%02x %s" % (t_at.get(i, 0) / 1000.0, d, ty, fi, v[:24]))
        shown += 1
        if shown >= 120:
            ctx.log("       ... (truncated — full tape in %s)" % os.path.basename(path)); break


def _pick_reply(reps, ridx):
    """Pure (--selftest): the pinger's reply list (PNG_REPLY tuples, idx first) -> (the intended responder's reply or None,
    [every other member's]). In a net of more than two every member answers a group PING (#144, 2026-12-08: the deaf-peer
    control "failed" on a third member's reply while the detuned responder heard nothing), so a check is the RESPONDER's reply,
    by its own net index — never the first in the list. ridx None (its index unread) -> (None, reps): no attribution."""
    if ridx is None:
        return None, list(reps)
    mine = [r for r in reps if int(r[0]) == ridx]
    return (mine[0] if mine else None), [r for r in reps if int(r[0]) != ridx]


def _net_idx(sid):
    """One radio's own net index from `cfg show`'s NET line (joinota.parse_nid, the one reader), or None when unread."""
    import joinota as JO
    n = JO.parse_nid(B.mon(sid, "cfg show", read_secs=8) or "")
    return n["idx"] if n else None


def _ping_once(ctx, pinger, responder, tag, tape=False, ridx=None):
    """One Radio Check from `pinger`, scored on the reply from `responder` (net index ridx, _pick_reply). Returns
    (replied, rtt_ms, we, they) or None if unreadable or unattributable.

    Note: neither radio may hold a console command during the window. Delivery (ctlm_deliver) and the PONG
    (png_service) run from the console thread's IDLE loop (the front-panel path, boot-armed, no listen
    command. So `ctl ping` only ARMS and returns; the window is a plain sleep; the result is read after."""
    prx0 = _read(responder, "ctl ping show", PNG_PRX)
    ptx0 = _read(responder, "ctl ping show", PNG_PTX)
    if tape:   # fill-once from here, on BOTH radios: the responder's PING reception AND the pinger's PONG
        #        reception — a run once lost a LOW PONG on the pinger, which a responder-only tape cannot see
        for who, sid in (("responder", responder), ("pinger", pinger)):
            ctx.log("     %s  %s tape: %s" % (tag, who, " ".join((B.mon(sid, "sct tape on", read_secs=4) or "").split())[:60]))
    air = _air_start(ctx, tag, responder) if _PING_AIR[0] else None
    arm = B.mon(pinger, "ctl ping", read_secs=4) or ""
    if air:
        ctx.log("     %s  armed %.1f s into the air capture" % (tag, time.time() - air[2]))
    if "armed" not in arm:
        if air: _air_report(ctx, tag, air)
        ctx.log("     %s  ctl ping NOT ARMED: %s" % (tag, " ".join(arm.split())[:100]))
        return None
    # POLL until DONE: the power ramp takes 1-4 steps. Each poll is one short console command; between
    # them the radio's idle loop (where delivery and the ramp run) is free.
    end = time.time() + PING_DONE_S
    out, st = "", None
    while time.time() < end:
        time.sleep(5)
        out = B.mon(pinger, "ctl ping show", read_secs=8) or ""
        st = PNG_STATE.search(out)
        if st and st.group(1) in ("DONE", "FAILED"):
            break
    if air:
        _air_report(ctx, tag, air)
    cl = [l.strip() for l in out.replace("\r", "\n").split("\n") if "reqs=" in l]
    ctx.log("     %s  pinger: %s" % (tag, cl[0] if cl else "counter line MISSING"))
    d_prx = _delta(ctx, "%s responder pings_rx" % tag, prx0, _read(responder, "ctl ping show", PNG_PRX))
    d_ptx = _delta(ctx, "%s responder replies_tx" % tag, ptx0, _read(responder, "ctl ping show", PNG_PTX))
    if tape:
        import svcwire   # its _tape_dump is the tested page-walker (P1: reuse, not a copy)
        for who, sid in (("responder", responder), ("pinger", pinger)):
            path = os.path.join(ctx.dir, "tape_%s_%s.txt" % (re.sub(r"[^A-Za-z0-9]+", "_", tag), who))
            svcwire._tape_dump(B, sid, ctx, path)
            _tape_timeline(ctx, path, "%s [%s]" % (tag, who))
    # the RSSI SAMPLING behind each side's number: every 0x1B read + burst arrival of the last control
    # message each radio received (the PONG on the pinger, the PING on the responder), ms from its first burst.
    for who, sid in (("pinger (heard the reply)", pinger), ("responder (heard the ping)", responder)):
        rt = B.mon(sid, "ctl rssi", read_secs=6) or ""
        for ln in rt.replace("\r", "\n").split("\n"):
            ln = ln.strip()
            if ln.startswith(("ctl rssi:", "bursts at ms:", "reads (ms:raw/src):")):
                ctx.log("       rssi %s %s" % (who, ln))
    if not st:
        ctx.log("     %s  `ctl ping show` UNREADABLE — INVALID, not NO REPLY" % tag)
        return None
    reps = PNG_REPLY.findall(out)
    if st.group(1) != "DONE":
        ctx.log("     %s  state=%s (expected DONE within %d s)" % (tag, st.group(1), PING_DONE_S))
    mine, others = _pick_reply(reps, ridx)
    for o in (others if ridx is not None else []):
        ctx.log("     %s  (another member answered too: idx=%s %s at %s rtt=%s ms — not this check's responder)"
                % (tag, o[0], o[1], o[5], o[2]))
    if ridx is None and reps:
        ctx.log("     %s  the responder's net index is UNREAD — %d reply(ies) cannot be attributed: INVALID" % (tag, len(reps)))
        return None
    if not mine:
        ctx.log("     %s  NO REPLY from the responder   (responder heard %s, answered %s)" % (tag, d_prx, d_ptx))
        return (False, None, None, None)
    idx, name, rtt, we, they, lvl = mine
    ctx.log("     %s  REPLY from idx=%s %s  at %s  rtt=%s ms  we=%s dB  they=%s dB (above each receiver's RSSI cal anchor)  (%s/%s answered, last step %s)"
            % (tag, idx, name, lvl, rtt, we, they, st.group(2), st.group(3), st.group(4)))
    return (True, int(rtt), int(we), int(they), lvl)


class OffChannel(RuntimeError):
    """A radio could not be put back on the channel — every later measurement would be off-channel."""


def _retune_verified(ctx, sid, khz, tag, tries=3):
    """THE ONE DETUNE/RESTORE. Tune `sid` to `khz` and PROVE it: the reply says LOCKED and a fresh `cfg` read-back
    shows LIVE freq == khz. Retried; still wrong -> OffChannel, which ends the run LOUDLY.
    Why: a restore whose command is lost (`440000 ? unknown`) prints "NOT LOCKED" and carries on, leaving a radio on the
    detune frequency through later runs, each "restoring" it to where it already was, with their total loss scored as
    overload."""
    for i in range(tries):
        back = B.mon(sid, "rf freq %d" % khz, read_secs=8) or ""     # DECIMAL kHz (parse_dec)
        live = _read(sid, "cfg", LIVEFRQ)
        if "LOCKED" in back and live == khz:
            ctx.log("     %s  %s tuned to %d kHz: LOCKED, read back %d" % (tag, sid, khz, live))
            return
        ctx.log("     %s  %s tune to %d kHz try %d: %s, read back %s" % (tag, sid, khz, i + 1,
                "LOCKED" if "LOCKED" in back else "NOT LOCKED (" + " ".join(back.split())[:50] + ")", live))
    raise OffChannel("%s could not be put on %d kHz — refusing to measure off-channel" % (sid, khz))


# the reply leg ON AIR (hackrf=1 on what=ping): one capture per Radio Check over ONE band's hop set, set by run().
# None, or (base_kHz, step_Hz, nch, secs). The radios' counters say a reply was SENT; only the air says it was AIRED.
_PING_AIR = [None]
PING_AIR_GAP_MS = 300.0   # bursts closer than this are one message (a message's bursts are 60 ms apart)


def _air_messages(stdout, base, step):
    """burst_timing channel-mode lines -> messages [(t0_ms, bursts, {kHz: n})], split where the air is quiet > GAP."""
    msgs = []
    for ln in (stdout or "").splitlines():
        p = ln.split()
        if len(p) < 5 or p[0] != "CH":
            continue
        t, k = float(p[1]), base + int(p[3]) * step // 1000
        if msgs and t - msgs[-1][3] <= PING_AIR_GAP_MS:
            msgs[-1][1] += 1; msgs[-1][2][k] = msgs[-1][2].get(k, 0) + 1; msgs[-1][3] = t
        else:
            msgs.append([t, 1, {k: 1}, t])
    return [(m[0], m[1], m[2]) for m in msgs]


def _air_start(ctx, tag, responder):
    import subprocess as _sp, benchlib as BL, _common as C   # C: the run-owned capture (hackrf_rx)
    base, step, nch, secs = _PING_AIR[0]
    rate, ifo = 4000000, 250000
    iq = ctx.artifact("ping_air.iq"); lna, vga = BL.gain_for(responder)   # the REPLY is the leg under test
    cap = C.hackrf_rx(ctx, ["toolbox", "run", "hackrf_transfer", "-r", iq, "-f", str(base * 1000 - ifo), "-s", str(rate),
                     "-n", str(rate * secs), "-l", str(lna), "-g", str(vga), "-a", "0"], secs + 30,
                    cwd=B.HOME, stdout=_sp.PIPE, stderr=_sp.STDOUT)
    time.sleep(1.0)
    return (cap, iq, time.time())


def _air_report(ctx, tag, h):
    import subprocess as _sp
    cap, iq, t0 = h
    base, step, nch, secs = _PING_AIR[0]
    try: cap.wait(timeout=secs + 30)
    except Exception: ctx.procs.kill(cap)   # kills the process group and the in-container capture (benchctl.kill_proc)
    r = _sp.run(["toolbox", "run", "python3", "burst_timing.py", iq, "--rate", "4e6", "--ifo", "250000",
                 "--channels", str(step), "--nch", str(nch)],
                cwd=B.HOME, capture_output=True, text=True, timeout=900)
    msgs = _air_messages(r.stdout, base, step)
    ctx.log("       AIR %s (%d kHz band, %d ch): %d message(s)%s" % (tag, base, nch, len(msgs), "" if msgs else
            " — " + " ".join(((r.stdout or "") + (r.stderr or "")).split())[-160:]))
    for t, n, ch in msgs:
        ctx.log("         t=%7.0f ms  bursts=%2d  on %s" % (t, n, " ".join("%dx%d" % (k, c) for k, c in sorted(ch.items()))))
    try: os.remove(iq)
    except OSError: pass


_FH_PLAN = [False]   # set by run() when plan= is given: the radios HOP, so "one fixed channel" cannot hold


def _channel_check(ctx, tag):
    """Both radios on the SAME frequency, read back — else the run is off-channel and every result is VOID.
    Under plan= (FH) the radios hop and an idle Between-overs searcher legitimately sits on the other candidate, so the
    two channels are LOGGED, not required."""
    a, b = _read(B.TX_ID, "cfg", LIVEFRQ), _read(B.RX_ID, "cfg", LIVEFRQ)
    if _FH_PLAN[0]:
        ctx.log("   channel check %s (FH plan): TX %s kHz, RX %s kHz" % (tag, a, b))
        return a
    if a is None or b is None or a != b:
        raise OffChannel("%s: radios not on one channel (TX %s kHz, RX %s kHz)" % (tag, a, b))
    ctx.log("   channel check %s: both radios on %d kHz" % (tag, a))
    return a


def _ping_control(ctx, pinger, responder, tag, ridx=None):
    """The NON-FIRING case: detune the responder so it cannot hear, ping, and require NO REPLY FROM IT (index ridx) — then
    restore. A Radio Check that 'replies' with the peer deaf is fabricating its answer. Another member's reply is not
    the responder's and does not fail it (_pick_reply).
    Under plan= (FH) a detune is undone by the next hop, so this control cannot be made here: it returns "n/a" and the
    stored-plan arms run before and after the batch are the controls."""
    if _FH_PLAN[0]:
        ctx.log("   %s: n/a under an FH plan (a detune is undone by the next hop) — run a stored-plan arm first and last" % tag)
        return "n/a"
    f0 = _channel_check(ctx, tag)                   # the CHANNEL — never the responder's own (maybe detuned) freq
    _retune_verified(ctx, responder, f0 + PING_DETUNE_KHZ, tag + " detune")
    try:
        r = _ping_once(ctx, pinger, responder, tag + " (peer detuned)", ridx=ridx)
    finally:
        _retune_verified(ctx, responder, f0, tag + " restore")
    if r is None:
        return None
    ok = not r[0]
    ctx.log("   => control %s" % ("PASSED — a deaf peer gives NO REPLY" if ok else
                                  "⛔ FAILED — a reply arrived from the peer that could not hear the ping"))
    return ok


# one recorded entry, as the harness receives it: "-42.30 OVER 0.00s …" — the age has NO unit (rxo_print: "  -" + seconds
# + ' '), the leading spaces are stripped in transit; "-0.30 (open) OVER" is not an entry
RXLOG_ENT = re.compile(r"^[ \t]*-\d+\.\d+ (?:OVER|MSG|LOST|TX)\b.*$", re.M)
RXLOG_ANY = re.compile(r"^[ \t]*-\d", re.M)   # any line that looks like an entry: the cross-check on RXLOG_ENT
RXLOG_LOST = re.compile(r"LOST got=(\d+)/(\d+) src=([0-9a-fA-F]+)")


def _rxlog_new(text, n_prev):
    """Pure (--selftest): one `ctl rxlog` reply + the entry count the last read saw -> (n_now, [the entry lines recorded
    since], missed), or None when it did not read, recording is held, or an entry-like line did not parse (UNPARSED is
    not "missed": 2026-12-08 s_p161b read 175 entries as missed because the age has no unit). The header's count is
    every entry since the last reset; the log keeps the newest RXO_N (48) in write order, so the new ones are the last
    n_now - n_prev — any beyond what it still holds are `missed`, counted, never guessed. joinota's regexes (one reader)."""
    import joinota as JO
    m = JO.RXLOG_HEAD.search(text or "")
    if not m or m.group(2) != "recording":
        return None
    n = int(m.group(1))
    new = (n - n_prev) & 0xFFFF                      # the firmware's count is a uint16_t
    body = text[m.end():]
    ents = RXLOG_ENT.findall(body)
    if len(ents) != len(RXLOG_ANY.findall(body)) - body.count(" (open) "):
        return None                                  # a line shaped like an entry that the entry pattern did not take
    take = min(new, len(ents))
    return n, (ents[len(ents) - take:] if take else []), new - take


def _rxlog_tally(lines, tally):
    """Pure (--selftest): receive-log entry lines -> tally {sender's DMR ID low byte: [messages, rebuilt from parity,
    refused, lost half-built]} (MSG and LOST lines; OVER/TX lines carry no sender)."""
    import joinota as JO
    for ln in lines:
        mm = JO.RXLOG_MSG.search(ln)
        if mm:
            t = tally.setdefault(int(mm.group(3), 16), [0, 0, 0, 0])
            t[0] += 1; t[1] += int(mm.group(5)) != 0; t[2] += mm.group(6) == "refused"
            continue
        lm = RXLOG_LOST.search(ln)
        if lm:
            tally.setdefault(int(lm.group(3), 16), [0, 0, 0, 0])[3] += 1
    return tally


def _rxlog_step(ctx, sid, st):
    """Read one radio's receive log and add the entries since the last read to st = {"n", "tally", "missed", "unread"}."""
    r = _rxlog_new(B.mon(sid, "ctl rxlog", read_secs=15, idle_gap=4.0) or "", st["n"])
    if r is None:
        st["unread"] += 1
        return
    st["n"], lines, miss = r
    st["missed"] += miss
    _rxlog_tally(lines, st["tally"])


def _sender_names():
    """{DMR ID low byte: tag} for the bench's members (tx, rx, m<index>), from the site's DMR IDs; a byte two members
    share is "?" — an attribution the receive log cannot make."""
    out = {}
    for sid in [B.TX_ID, B.RX_ID] + list(B.MORE_IDS):
        d = BL.member_dmr_id(sid)
        if d is None:
            continue
        tag = "tx" if sid == B.TX_ID else "rx" if sid == B.RX_ID else "m%s" % BL.member_index(sid)
        out[d & 0xFF] = "?" if (d & 0xFF) in out else tag
    return out


def _phase_ping(ctx, settle, n=5, tape=False):
    """Radio Check, both directions, n each, bracketed by a detuned-peer control FIRST and LAST."""
    ctx.log("── RADIO CHECK: authenticated PING -> PONG, n=%d each way ──" % n)
    _channel_check(ctx, "start")
    # each radio's own net index, read once: a check is scored on its responder's reply only (_pick_reply)
    nidx = {sid: _net_idx(sid) for sid in (B.TX_ID, B.RX_ID)}
    ctx.log("   net index: %s" % "  ".join("%s=%s" % (sid, "UNREAD" if v is None else v) for sid, v in nidx.items()))
    c_first = _ping_control(ctx, B.TX_ID, B.RX_ID, "control-first", ridx=nidx[B.RX_ID])
    # the DATA-GRADE quality of the same traffic: every PING/PONG is an authenticated control message, so a CMAC reject
    # on either radio across the checks is a corrupted delivery (overload's signature), counted beside the RSSI the
    # checks report. Deltas over the checks only (R-M1).
    # ONE `ctl` read per radio per side (R-M2): the quality line and the transport line are two readings of it
    c0 = {sid: _ctl_text(sid) for sid in (B.TX_ID, B.RX_ID)}
    q0 = {sid: _flagparse(c0[sid]) for sid in (B.TX_ID, B.RX_ID)}
    # #146 S5e: the receive log (`ctl rxlog`) names each message's SENDER and whether parity rebuilt it — the `ctl`
    # counters cannot, and in a net of four three senders reach each radio. Reset here (it is held after any pairing),
    # then read after every check: one check is ~7 entries, the log keeps 48.
    rlog = {}
    for sid in (B.TX_ID, B.RX_ID):
        rr = B.mon(sid, "ctl rxlog reset", read_secs=6) or ""
        rlog[sid] = {"n": 0, "tally": {}, "missed": 0, "unread": 0 if "reset, recording" in rr else 1}
    tally = {}
    for pinger, responder in ((B.TX_ID, B.RX_ID), (B.RX_ID, B.TX_ID)):
        key = "%s->%s" % (pinger, responder)
        rs = []
        for i in range(n):
            rs.append(_ping_once(ctx, pinger, responder, "%s #%d" % (key, i + 1), tape, ridx=nidx[responder]))
            for sid in (B.TX_ID, B.RX_ID):
                _rxlog_step(ctx, sid, rlog[sid])
        tally[key] = rs
    c1 = {sid: _ctl_text(sid) for sid in (B.TX_ID, B.RX_ID)}
    q1 = {sid: _flagparse(c1[sid]) for sid in (B.TX_ID, B.RX_ID)}
    import pairota as PO   # the ONE `ctl` counter table (CTLN_RE) and its delta, as joinota reads it (R-S5)
    for sid in (B.TX_ID, B.RX_ID):
        if q0[sid] and q1[sid]:
            ctx.log("   %s over the checks: authenticated %+d  CMAC-rejected %+d  flagged headers %+d"
                    % (sid, q1[sid][1] - q0[sid][1], q1[sid][2] - q0[sid][2], q1[sid][0] - q0[sid][0]))
        else:
            ctx.log("   %s over the checks: quality counters UNREADABLE" % sid)
        # #146 S5e: transport v2's repairs over the same checks — rows refused by their CRC (rows_bad) and messages
        # rebuilt from parity (rebuilt) FIRE on a damaged link and stay +0 on a clean one; on a v1.2.0 radio the v2
        # fields are absent and read "?" (not zero)
        ctx.log("   %s transport over the checks: %s" % (sid, PO._ctl_delta(c0[sid], c1[sid])))
        st, names = rlog[sid], _sender_names()
        ctx.log("   %s received, by sender (rxlog): %s   (missed %d, unread or UNPARSED reads %d)"
                % (sid, "  ".join("%s(%02x) msgs=%d rebuilt=%d refused=%d lost=%d" % ((names.get(b, "?"), b) + tuple(v))
                                  for b, v in sorted(st["tally"].items())) or "none", st["missed"], st["unread"]))
        r0, r1 = (PO.CTLN_RE["rebuilt"].search(t_ or "") for t_ in (c0[sid], c1[sid]))
        if r0 and r1 and not st["missed"] and not st["unread"]:
            dr, lr = int(r1.group(1)) - int(r0.group(1)), sum(v[1] for v in st["tally"].values())
            ctx.log("   %s rebuilt: rxlog %d vs `ctl` %+d — %s" % (sid, lr, dr, "agree" if lr == dr else
                    "DIFFER (a message rebuilt but never delivered, or delivered outside the log): read the rxlog"))
        # a CMAC refusal over the checks: WHO sent the last one and whether parity rebuilt it (`rejbuf`, its header is in
        # the clear) — a net member's PING/PONG with par=1 is a v2 decode that mixed rows; another index or key is not ours
        a0, a1 = (PO.CTLN_RE["rej_auth"].search(t_ or "") for t_ in (c0[sid], c1[sid]))
        if a0 and a1 and int(a1.group(1)) > int(a0.group(1)):
            rb = _rejparse(c1[sid])
            ctx.log("   %s last CMAC refusal: %s" % (sid, ("T=0x%02x idx=%d ctr=%d len=%d of %d bytes, k=%d par=%d"
                    % (rb["type"], rb["idx"], rb["ctr"], rb["plen"], rb["n"], rb["k"], rb["par"])) if rb else "rejbuf UNREAD"))
    c_last = _ping_control(ctx, B.TX_ID, B.RX_ID, "control-last", ridx=nidx[B.RX_ID])
    ok = (c_first is True or c_first == "n/a") and (c_last is True or c_last == "n/a")
    for key, rs in tally.items():
        valid = [r for r in rs if r is not None]
        hit = [r for r in valid if r[0]]
        ctx.log("   %s: %d/%d replied (%d invalid)" % (key, len(hit), len(valid), len(rs) - len(valid)))
        if hit:
            rt = sorted(r[1] for r in hit)
            ctx.log("       rtt ms min/median/max %d/%d/%d   we dB %s   they dB %s   level %s"
                    % (rt[0], rt[len(rt) // 2], rt[-1], sorted(r[2] for r in hit), sorted(r[3] for r in hit),
                       [r[4] for r in hit]))
        ok = ok and len(valid) == len(rs) and len(hit) == len(valid)
    ctx.log("   => %s" % _ping_verdict(ok, c_first, c_last))
    return ok


def _ping_verdict(ok, c_first, c_last):
    """Pure (--selftest): the ping phase's closing line. It claims only the controls that RAN: under an FH plan both are
    "n/a" (_ping_control), and 2026-12-08 s_p161b's plan arm still printed "the deaf-peer control said NO REPLY"."""
    if not ok:
        return "NOT DEMONSTRATED — see the per-ping lines above."
    ran = [c for c in (c_first, c_last) if c is True]
    if len(ran) == 2:
        return "Radio Check works both ways, and the deaf-peer control said NO REPLY (first and last)."
    if ran:
        return "Radio Check works both ways; the deaf-peer control said NO REPLY once, the other was n/a."
    return ("Radio Check works both ways; NO deaf-peer control ran here (n/a under the FH plan) — the stored-plan arms "
            "before and after this one are its controls.")


# ══ THE POWER RAMPS, PROVOKED ON HARDWARE, each with its non-firing control, first AND last.
# A ramp only runs when an exchange FAILS, so each firing case makes one side deaf on purpose:
#   tsramp  the master is detuned (PING_DETUNE_KHZ, the Radio Check control's method) -> the slave's time request
#           must air once per level, Very Low..Turbo (`ctl xch` time-req levels=01234), then give up (noreply +1).
#           Control: master on channel -> answered on the FIRST airing (levels=0).
#   arq     the receiver's DAC is capped at ARQ_MUTE_APC (0 = PA drive off) so its ACKs are (mostly) not heard ->
#           the sender resends one level up each time and the receiver ACKs each repeated copy one level higher.
#           Note: even at DAC 0 the receiver LEAKS enough that an ACK sometimes gets through (sends 1 2 3, ACKs 1 2,
#           delivered on the 3rd): the PA cap cannot force the ramp to Turbo on this bench. So the PASS is the
#           MECHANISM, not the full length: >= 2 sends each one level up from Very Low, and >= 2 ACKs each one level up
#           from Very Low (R-P6).
#           Control: no cap -> ACKed after ONE send, ACK at Very Low.
# Levels in the firmware's records are level+1 for data overs (0 = the voice setting) and plain 0..4 in `ctl xch`.
TS_NOREPLY = re.compile(r"noreply=(\d+)")
XCH_TREQ_LV = re.compile(r"time-req \w+.*?levels=(\S+)")
# `ctl`'s data-key history: one "code/APC/type" token per over (code = level+1, 1..5 = Very Low..Turbo; APC decimal;
# type hex), or " none". The first field of each token is what the ramp checks read (ctl_msg.inc.c, its print).
DKEY_HIST = re.compile(r"history \(code dec/APC dec/type hex, oldest first, of (\d+) since boot\):((?: \d+/\d+/[0-9A-Fa-f]+)*)")
ARQ_RE = re.compile(r"arq: sent=(\d+) acked=(\d+) resends=(\d+) failed=(\d+)")
ARQ_MUTE_APC = 0x00               # DAC 0 = PA drive OFF (dac0_apc). Note: at 0x20 a radio still hears the ACK
ARQ_WAIT_S = 5 * 7.5 + 20          # stock's 5 attempts x 7.5 s timer, + the last over and margin


def _dkeys(sid):
    """(data overs since boot, [level+1 of the last few, oldest first]) from `ctl` — None when unanswered."""
    m = DKEY_HIST.search(B.mon(sid, "ctl", read_secs=8) or "")
    return (int(m.group(1)), [int(t.split("/")[0]) for t in m.group(2).split()]) if m else (None, None)


def _arq(sid):
    m = ARQ_RE.search(B.mon(sid, "ctl", read_secs=8) or "")
    return tuple(int(x) for x in m.groups()) if m else None


def _dmrid(sid):
    m = re.search(r"src ID\s+(\d+)", B.mon(sid, "dmrid", read_secs=6) or "")
    return int(m.group(1)) if m else None


def _tsramp_once(ctx, asker, peer, tag, deaf, judge=True):
    f0 = _channel_check(ctx, tag)
    nr0 = _read(asker, "rtc sync", TS_NOREPLY)
    if deaf:
        _retune_verified(ctx, peer, f0 + PING_DETUNE_KHZ, tag + " detune")
    try:
        _ts_req(asker, read_secs=14)
        time.sleep(40 if deaf else 12)                                  # 5 tries x (air + 4 s wait) + margin
    finally:
        if deaf:
            _retune_verified(ctx, peer, f0, tag + " restore")
    m = XCH_TREQ_LV.search(B.mon(asker, "ctl xch", read_secs=6) or "")
    lv = m.group(1) if m else "?"
    nr = _read(asker, "rtc sync", TS_NOREPLY)
    ctx.log("     %s  time-req levels=%s  noreply %s -> %s" % (tag, lv, nr0, nr))
    if not judge:                      # the caller judges by its own criterion; levels= is information only
        return None
    if deaf:
        ok = lv == "01234" and nr is not None and nr0 is not None and nr == nr0 + 1
        ctx.log("   => %s" % ("RAMP FIRED: one airing per level, Very Low..Turbo, then gave up" if ok else
                              "⛔ the ramp did NOT run as designed (want levels=01234, noreply +1)"))
    else:
        ok = lv == "0" and nr == nr0
        ctx.log("   => control %s" % ("PASSED — answered on the first (Very Low) airing, no ramp" if ok else
                                      "⛔ FAILED — want levels=0 and no give-up"))
    return ok


# THE NO-REPLY BACKOFF, PROVOKED: the master stays detuned for `secs` while the slave's BACKGROUND scheduler runs (the
# bench pauses it; resumed here for the asker only, paused again after). Every give-up is timestamped from `rtc sync`
# (noreply=, giveups=). Firing: >= 3 give-ups, giveups counting 1 2 3, and the second gap ~TS_BG_BACKOFF_MS (120 s)
# LONGER than the first (the wait doubled; a flat backoff makes the gaps equal). Control first and last: master on
# channel -> answered, giveups=0 (the reply also resets it after the deaf window).
TS_GIVEUPS = re.compile(r"giveups=(\d+)")
TS_BACKOFF_S = 120                 # = TS_BG_BACKOFF_MS in timesync_wire.inc.c


def _tsback_deaf(ctx, asker, peer, secs):
    f0 = _channel_check(ctx, "backoff")
    # put back the state FOUND, not `rtc sync off`: this is a KEEP_TIMESYNC run, so the harness never paused sync and
    # its teardown does not resume it; an `rtc sync off` here would leave the asker with background time sync OFF.
    was = re.search(r"time sync: (on|off)", " ".join((B.mon(asker, "rtc sync", read_secs=8) or "").split()))
    was_on = (was.group(1) == "on") if was else True
    r = " ".join((B.mon(asker, "rtc sync on", read_secs=8) or "").split())
    ctx.log("     asker `rtc sync on`: %s" % r[:80])
    _retune_verified(ctx, peer, f0 + PING_DETUNE_KHZ, "backoff detune")
    events = []                    # (t, noreply, giveups) at each give-up
    ok_rs = False
    try:
        nr_last = _read(asker, "rtc sync", TS_NOREPLY)
        t0 = time.time()
        _ts_req(asker, read_secs=14)
        while time.time() - t0 < secs:
            time.sleep(10)
            out = B.mon(asker, "rtc sync", read_secs=8) or ""
            nr, gu = _num(TS_NOREPLY, out), _num(TS_GIVEUPS, out)
            if nr is not None and nr_last is not None and nr != nr_last:
                events.append((time.time() - t0, nr, gu))
                ctx.log("     +%4.0f s  give-up: noreply=%s giveups=%s" % (time.time() - t0, nr, gu))
            if nr is not None:
                nr_last = nr
    finally:
        _retune_verified(ctx, peer, f0, "backoff restore")
        if not was_on:
            B.mon(asker, "rtc sync off", read_secs=8)
        rs = " ".join((B.mon(asker, "rtc sync", read_secs=8) or "").split())
        ok_rs = ("time sync: on" in rs) == was_on
        ctx.log("     asker time sync restored to %s: %s" % ("on" if was_on else "off", "ok" if ok_rs else "⛔ NOT CONFIRMED (%s)" % rs[:60]))
    gaps = [b[0] - a[0] for a, b in zip(events, events[1:])]
    gus = [e[2] for e in events]
    ctx.log("     give-ups at %s s, gaps %s s, giveups %s" % ([round(e[0]) for e in events], [round(g) for g in gaps], gus))
    ok = (len(events) >= 3 and gus[:3] == [1, 2, 3]
          and abs((gaps[1] - gaps[0]) - TS_BACKOFF_S) <= 25)
    ctx.log("   => %s" % ("BACKOFF DOUBLED: the second wait is ~%d s longer than the first" % TS_BACKOFF_S if ok else
                          "⛔ the backoff did NOT double as designed (want >= 3 give-ups, giveups 1 2 3, gap2-gap1 ~%d s)"
                          % TS_BACKOFF_S))
    return ok and ok_rs              # a run that leaves the asker's sync changed is not a pass


def _tsback_control(ctx, asker, tag):
    """The backoff's NON-firing case: the master answers -> no give-up and giveups=0. Which airing was answered is
    tsramp's question, not this one's (a control-first can be answered on the 2nd airing, levels=01: a
    first-airing miss at close range, no give-up; judging it by tsramp's levels=0 fails a control that held)."""
    nr0 = _read(asker, "rtc sync", TS_NOREPLY)
    _tsramp_once(ctx, asker, B.TX_ID, tag, False, judge=False)     # logs levels= (information only here)
    out = B.mon(asker, "rtc sync", read_secs=8) or ""
    nr, gu = _num(TS_NOREPLY, out), _num(TS_GIVEUPS, out)
    ok = nr0 is not None and nr == nr0 and gu == 0
    ctx.log("     %s  noreply %s -> %s, giveups=%s => %s" % (tag, nr0, nr, gu,
            "control PASSED — answered, no give-up, giveups=0" if ok else "⛔ control FAILED"))
    return ok


def _phase_tsback(ctx, settle, secs):
    ctx.log("── TIME-SYNC NO-REPLY BACKOFF: the master stays deaf for %d s (control first and last) ──" % secs)
    asker, peer = B.RX_ID, B.TX_ID
    r = [_tsback_control(ctx, asker, "control-first"),
         _tsback_deaf(ctx, asker, peer, secs),
         _tsback_control(ctx, asker, "control-last")]
    return all(x is True for x in r)


def _phase_tsramp(ctx, settle):
    ctx.log("── TIME-SYNC RETRY RAMP: the slave asks a deaf master (control first and last) ──")
    asker, peer = B.RX_ID, B.TX_ID
    r = [_tsramp_once(ctx, asker, peer, "control-first", False),
         _tsramp_once(ctx, asker, peer, "master deaf", True),
         _tsramp_once(ctx, asker, peer, "control-last", False)]
    return all(x is True for x in r)


# the run's own APC cap per radio (txapc=, applied in run()). The arq mute and the flag threshold walk put back THIS,
# echo-checked, not `rf apccap ff`, which would silently lift a run-level txapc= cap for every phase after them (a
# "link-level" run keying at full power from there on).
_RUN_CAP = {}


def _cap_restore(ctx, sid, tag):
    want = _RUN_CAP.get(sid) or "ff"
    back = B.mon(sid, "rf apccap %s" % BL.hexarg(int(str(want), 16)), read_secs=6) or ""  # RAW-APC-OK: restores the run's own cap (txapc=) or none
    ok = ("cap=0x%02x" % (int(str(want), 16) & 0xFF)) in back.lower()
    ctx.log("     %s  %s APC cap restored to %s %s: %s" % (tag, sid, "the run's txapc" if sid in _RUN_CAP else "none", BL.apc_fmt(want),
                                                    "OK" if ok else "⚠ " + " ".join(back.split())[:60]))
    return ok


def _arq_once(ctx, sender, receiver, tag, mute):
    dst = _dmrid(receiver)
    if not dst:
        ctx.log("     %s  receiver DMR ID unreadable — VOID" % tag); return None
    a0 = _arq(sender); r0 = _arq(receiver)
    n0s, _ = _dkeys(sender); n0r, _ = _dkeys(receiver)
    if mute:
        B.mon(receiver, "rf apccap %s" % BL.hexarg(ARQ_MUTE_APC), read_secs=6)  # RAW-APC-OK: mutes the receiver's ACK TX to force ARQ retries, not a power level
    try:
        B.mon(sender, "ctl send 4 %d" % dst, read_secs=14)            # individual + ARQ (DECIMAL dmrid)
        time.sleep(ARQ_WAIT_S if mute else 15)
    finally:
        if mute:
            _cap_restore(ctx, receiver, tag)                         # not `ff`: the run's own cap
    a1 = _arq(sender); r1 = _arq(receiver)
    n1s, hs = _dkeys(sender); n1r, hr = _dkeys(receiver)
    if None in (a0, a1, n0s, n1s, n0r, n1r):
        ctx.log("     %s  a radio did not answer — VOID" % tag); return None
    ks, kr = n1s - n0s, n1r - n0r
    sent_lv = hs[-ks:] if 0 < ks <= len(hs) else hs
    ack_lv = hr[-kr:] if 0 < kr <= len(hr) else hr
    d = [y - x for x, y in zip(a0, a1)]
    ctx.log("     %s  sender arq +sent=%d +acked=%d +resends=%d +failed=%d   data overs %d at %s   |   receiver "
            "data overs (its ACKs) %d at %s" % (tag, d[0], d[1], d[2], d[3], ks, sent_lv, kr, ack_lv))
    if mute:
        climb = lambda lv: len(lv) >= 2 and lv == list(range(1, len(lv) + 1))   # 1 2 3 ... = Very Low, then +1 each
        ok = climb(sent_lv) and climb(ack_lv)
        full = sent_lv == [1, 2, 3, 4, 5] and d[3] == 1
        ctx.log("   => %s" % (("RAMP FIRED: each resend one level up (%s), each repeated copy ACKed one level higher (%s)%s"
                               % (sent_lv, ack_lv, " — the full ramp to Turbo, then gave up" if full else
                                  " — an ACK got through before Turbo (the muted DAC leaks; see above)"))
                              if ok else "⛔ not the ramp (want sends 1 2 ... and ACKs 1 2 ..., each at least two long)"))
    else:
        ok = d[1] == 1 and d[2] == 0 and sent_lv == [1] and ack_lv == [1]
        ctx.log("   => control %s" % ("PASSED — ACKed after ONE send, the ACK at Very Low" if ok else
                                      "⛔ FAILED — want one send at Very Low, ACKed, ACK at Very Low"))
    return ok


def _phase_arq(ctx, settle):
    ctx.log("── ARQ RESEND RAMP + ACK CLIMB: the receiver's ACKs cannot be heard (control first/last) ──")
    sender, receiver = B.RX_ID, B.TX_ID            # the receiver is the one whose DAC is silent at ARQ_MUTE_APC
    r = [_arq_once(ctx, sender, receiver, "control-first", False),
         _arq_once(ctx, sender, receiver, "ACKs muted", True),
         _arq_once(ctx, sender, receiver, "control-last", False)]
    return all(x is True for x in r)


# A FLAGGED HEADER IS REFUSED, AS STOCK. The SCT sets FP bit 6 on a data header it failed to decode,
# which only happens at the EDGE of reception — so the firing case walks the SENDER's DAC down through that edge
# (FLAG_STEPS) and counts, on the receiver, headers refused for the flag (`hdrflag=`) beside what authenticated
# (ok) and what was refused at the trust boundary (reject). The non-firing control is the same sends uncapped.
# Refusal proven = hdrflag rose, and no reject rose with it (a flagged header never reached the CMAC as junk).
# Note: a firing case that never sees the edge proves nothing either way: it is reported NOT PROVOKED, not a pass.
HDRFLAG = re.compile(r"hdrflag=(\d+)")
CTLOK = re.compile(r"rx ok=(\d+) reject=(\d+)")
FLAG_STEPS = (0x30, 0x2c, 0x2a, 0x28, 0x26)
FLAG_SENDS = 4


def _ctl_text(sid):
    """One radio's `ctl` reply ('' when unread)."""
    return B.mon(sid, "ctl", read_secs=8) or ""


def _flagparse(t):
    """Pure (--selftest): `ctl` text -> (flagged headers, authenticated, CMAC-rejected), or None when either line is absent."""
    h = HDRFLAG.search(t or ""); o = CTLOK.search(t or "")
    return (int(h.group(1)), int(o.group(1)), int(o.group(2))) if h and o else None


def _flagstat(sid):
    return _flagparse(_ctl_text(sid))


REJBUF = re.compile(r"rejbuf\[(\d+)\] k=(\d+) par=(\d+):((?: [0-9a-fA-F]{2})*)")


def _rejparse(t):
    """Pure (--selftest): `ctl`'s rejbuf line (the last CMAC-refused message, ctl_msg.inc.c) -> {n, k, par, type, idx, ctr,
    plen} from its clear header (TYPE FLAGS idx16 ctr32 LEN, little-endian: control.c put16/put32), or None when the
    line is absent or holds fewer than the 9 header bytes."""
    m = REJBUF.search(t or "")
    if not m:
        return None
    b = [int(x, 16) for x in m.group(4).split()]
    if len(b) < 9:
        return None
    return {"n": int(m.group(1)), "k": int(m.group(2)), "par": int(m.group(3)), "type": b[0], "idx": b[2] | (b[3] << 8),
            "ctr": b[4] | (b[5] << 8) | (b[6] << 16) | (b[7] << 24), "plen": b[8]}


def _flag_step(ctx, sender, receiver, cap):
    s0 = _flagstat(receiver)
    if cap is not None:
        B.mon(sender, "rf apccap %s" % BL.hexarg(cap), read_secs=6)  # RAW-APC-OK: one sender's threshold walk to provoke flagged headers, not a radio-vs-radio power
    try:
        for _ in range(FLAG_SENDS):
            B.mon(sender, "ctl send 4", read_secs=14)                   # a GROUP one-shot (Low under Auto)
            time.sleep(3)
    finally:
        if cap is not None:
            _cap_restore(ctx, sender, "flag")                        # not `ff`: the run's own cap
    s1 = _flagstat(receiver)
    if s0 is None or s1 is None:
        ctx.log("     cap %s  receiver unanswered — VOID" % ("none" if cap is None else "0x%02x" % cap)); return None
    d = [b - a for a, b in zip(s0, s1)]
    ctx.log("     cap %-5s %d sends -> receiver hdrflag %+d  ok %+d  reject %+d"
            % ("none" if cap is None else "0x%02x" % cap, FLAG_SENDS, d[0], d[1], d[2]))
    return d


def _phase_flag(ctx, settle):
    ctx.log("── FLAGGED HEADERS REFUSED: the sender walks down through the edge of reception ──")
    sender, receiver = B.RX_ID, B.TX_ID
    c0 = _flag_step(ctx, sender, receiver, None)
    steps = [_flag_step(ctx, sender, receiver, cap) for cap in FLAG_STEPS]
    c1 = _flag_step(ctx, sender, receiver, None)
    if None in (c0, c1) or any(x is None for x in steps):
        ctx.log("   => VOID — a radio did not answer"); return None
    ctl_ok = c0[0] == 0 and c1[0] == 0
    fired = sum(x[0] for x in steps)
    junk = sum(x[2] for x in steps)
    ctx.log("   => controls (uncapped, first and last): hdrflag %+d / %+d — %s" %
            (c0[0], c1[0], "PASSED" if ctl_ok else "⛔ flags at full power: the edge is not what we think"))
    if not fired:
        ctx.log("   => NOT PROVOKED — no header arrived flagged at any step; the refusal is still host-proven only")
        return None
    ctx.log("   => %s — %d flagged header(s) refused; trust-boundary rejects across the walk %+d" %
            ("REFUSAL FIRED on hardware" if junk == 0 else "⚠ FIRED, but rejects rose too", fired, junk))
    return ctl_ok and junk == 0


def _phase_plan(ctx, settle, edit=True):
    """The plan-sync phase (body: _phase_plan_body). An EDIT run restores the net in a finally: a signal or a raise
    after `plan clear` / `plan add` must not skip the restore and leave the split it exists to repair. The restore target
    is the master's LIVE plan read HERE, before anything is edited: since #111 a sent draft is SAVED on the master, so its
    stored plan is the test plan by the time the restore runs and cannot be the way back."""
    ok = None
    want = None
    if edit:
        import benchctl as B
        want = plan_ranges(B.mon(B.TX_ID, "plan show", read_secs=20) or "")
        if want is None:
            ctx.log("   ⛔ NOT RUN: the master's plan did not read whole (header + every range) — without it the edit test"
                    " could not put the net back. Nothing edited, nothing keyed.")
            return False
        ctx.log("   restore target (the master's plan before the test): %s" % plan_spec_str(want))
    try:
        ok = _phase_plan_body(ctx, settle, edit)
    except BaseException as e:
        # a STOP signal (benchctl already ran make_safe) must not run a restore that KEYS THE PA for minutes: with
        #   benchctl's own teardown that outruns STOP_TEARDOWN_S. Reload the stored plan on both radios (no keying) and
        #   say the net needs the full restore.
        if type(e).__name__ == "BenchSignal" and edit:
            # the keyed restore is skipped FIRST: a radio that dropped off USB (the likely STOP) raises BenchError out
            #   of B.mon here, before `edit = False`, and the finally would run the keyed restore anyway
            edit = False
            import benchctl as B
            for sid in (B.TX_ID, B.RX_ID):
                try:
                    r = " ".join((B.mon(sid, "plan load stored", read_secs=10) or "").split())
                except Exception as e2:
                    r = "UNREAD (%s)" % e2
                ctx.log("   STOPPED: %s plan load stored -> %s" % (sid, r[:80]))
            ctx.log("   ⚠ VOID: the run was stopped during the plan edit — the net was NOT re-sent; run `ctlqual what=plannet"
                    " ranges=%s band=%s` before trusting the members agree" % (plan_spec_arg(want), want[0]))
        raise
    finally:
        if edit and not _plan_net_set(ctx, settle, want, "restoring the net to the master's plan before the test"):
            ok = False
    return ok


def _phase_plan_body(ctx, settle, edit=True):
    """Push the BAND PLAN over the paired link and prove the far end installed it.

    This replaces configuring the hop set twice over USB (what earsetup does). `plan push` is the product's own
    mechanism; if it works, a band plan is set ONCE on the master and the net follows.

    Note: IT TRANSMITS: `plan push` sends AUTHENTICATED, ENCRYPTED config chunks over DMR data bursts,
    so it falls under the dummy-load rule exactly as voice does. A handful of bursts; PA-hot well
    under a second, same as the other phases.

    MASTERSHIP IS THE PRECONDITION. With both radios reporting `slave (master=0)` nobody holds authority, nothing
    ever pushes, and the two plans drift apart save by save. One radio must CLAIM master before a push means
    anything."""
    ctx.log("── PLAN SYNC: master claims, pushes; far end must APPLY ──")

    tx_plan = B.mon(B.TX_ID, "plan show", read_secs=20) or ""
    rx_plan_before = B.mon(B.RX_ID, "plan show", read_secs=20) or ""
    bt, br = PLAN_BODY.search(tx_plan), PLAN_BODY.search(rx_plan_before)
    body_tx = " ".join(bt.group(1).split()) if bt else None
    body_rx0 = " ".join(br.group(1).split()) if br else None
    ctx.log("     TX plan content        %s" % body_tx)
    ctx.log("     RX plan content BEFORE %s" % body_rx0)

    # Note: `plan master` is the STATUS QUERY, NOT the claim (bandplan_store.inc.c prints id/term/role and the usage,
    # and returns); `force` is the verb (ms_force). With `plan master` the radio still says `slave` and `plan push`
    # emits NOTHING. `force` is local-only, which is correct for a two-radio bench and must not be described as an
    # over-the-air REQ/GRANT handover.
    m = B.mon(B.TX_ID, "plan force", read_secs=10) or ""
    ctx.log("     TX `plan force`        %s" % " ".join(m.split())[:90])
    if "MASTER" not in m.upper():
        ctx.log("     ⛔ mastership NOT claimed — a push from a slave carries nothing. Phase aborted.")
        return False

    # Give the push something to carry: a push of a plan the far end already holds installs nothing and proves nothing
    # (INCONCLUSIVE). So the MASTER EDITS ITS OWN PLAN first, the real product flow: edit once on the master, the net
    # follows. `plan add <base_kHz> <step_Hz> <count>` is the built-in editor verb.
    # Note: differ from the RECEIVER, not from the master's own previous plan: toggling against the master's plan can
    # choose what the RX already holds, making the push a no-op again. The thing that must differ is TX vs RX.
    want_n = 6 if "x6" not in (body_rx0 or "") else 8
    if not edit:
        # plan_edit=0: RESTORE, not test: push the master's CURRENT plan unchanged (a re-forced master after a stock
        # flash wiped its config holds the radios' plan at a newer term; the slave takes it because the version is
        # newer). Content may equal the RX's: the version is what moves.
        ctx.log("     plan_edit=0: pushing the master's CURRENT plan unchanged")
        # PERSIST the forced term on the master BEFORE pushing: benchctl's teardown reloads the STORED plan, so an
        # unsaved force leaves the master at its old term while the slave adopts the new one (master v1.3, slave v2.2:
        # the follower ahead of the master).
        sv = B.mon(B.TX_ID, "plan save", read_secs=12) or ""
        ctx.log("     TX `plan save`         %s" % " ".join(sv.split())[:80])
    else:
        B.mon(B.TX_ID, "plan clear", read_secs=12)
        # Note: notation. `plan add` parses with parse_dec (bandplan_store.inc.c), NOT parse_num: its args are DECIMAL
        # and a `d` prefix would be wrong. Sibling verbs differ (`hop range` next door takes parse_num), so check at the
        # call site rather than assume (R-M5).
        ed = B.mon(B.TX_ID, "plan add %d %d %d" % (440000, 25000, want_n), read_secs=12) or ""
        ctx.log("     TX edits its plan      -> N=%d  %s" % (want_n, " ".join(ed.split())[:70]))
    tx_plan = B.mon(B.TX_ID, "plan show", read_secs=20) or ""
    bt2 = PLAN_BODY.search(tx_plan)
    # #111: a paired master's edit is a DRAFT: the live plan (the one it hops, the one the slave holds) stays as it was
    #   until `plan push` airs the draft on it; only then does the master switch. Edited live at once, the master left
    #   the slave's hop set before its push and the push aired where the slave was not listening.
    dr = PLAN_DRAFT.search(tx_plan) if edit else None
    ds0 = PLAN_DSENT.search(tx_plan)
    ds0 = int(ds0.group(1)) if ds0 else None
    body_live = " ".join(bt2.group(1).split()) if bt2 else None
    if dr:
        ctx.log("     TX holds the edit as a DRAFT (draft-n=%s draft-N=%s, drafts-sent=%s); live plan %s"
                % (dr.group(1), dr.group(2), ds0, "UNCHANGED" if body_live == body_tx else "CHANGED"))
        if body_live != body_tx or int(dr.group(2)) != want_n:
            ctx.log("     ⛔ the draft is not what was edited, or the edit reached the LIVE plan before the send"
                    " (#111): live %s, draft-N=%s, want N=%d" % (body_live, dr.group(2), want_n))
            return False
        # body_tx stays the master's LIVE plan; it is read again after the push, when the draft should have become it
    else:
        if edit:
            ctx.log("     TX holds NO draft — the edit went live at once (a lone master, or a build before #111)")
        body_tx = body_live if body_live else body_tx
    ctx.log("     TX plan content NOW    %s" % body_tx)

    # #178: every member, not rx alone — Send to Net is for the whole net, and this is the one test that sends while it hops
    tags = {s_: t_ for t_, s_ in B.bench_ids()}
    others = [s_ for _, s_ in B.bench_ids() if s_ not in (B.TX_ID, B.RX_ID)]
    sync0 = {s_: plan_sync(B.mon(s_, "plan show", read_secs=20) or "") for s_ in [B.RX_ID] + others}
    ap_before = _read(B.RX_ID, "plan", BPW_APPLIED)
    rj_before = _read(B.RX_ID, "plan", BPW_REJECTED)
    ar_before = _read(B.RX_ID, "plan", BPW_ADVRX)
    # READ THE SENDER TOO. Without the TX side, "never transmitted" and "transmitted but not heard" are the same zero on
    # the RX: opposite findings with opposite next steps. `plan push` can return an EMPTY string (the handler prints on
    # BOTH its success and failure paths, so empty means the console read timed out, not that nothing happened: a push
    # KEYS THE PA and a console command holds g_bus for its whole span).
    at_before = _read(B.TX_ID, "plan", BPW_ADVTX)
    ck_before = _read(B.TX_ID, "plan", BPW_CHUNKTX)
    ct0 = B.mon(B.TX_ID, "ctl", read_secs=10) or ""
    tb = CTLB_TX.search(ct0)
    tx0 = tuple(int(x) for x in tb.groups()) if tb else None
    rdy0 = int(CTLB_RDY43.search(ct0).group(1)) if CTLB_RDY43.search(ct0) else None
    se = SCT_EC.search(B.mon(B.TX_ID, "dmr2 stat", read_secs=20) or "")
    sct0 = (int(se.group(1)), se.group(2)) if se else None
    snap0 = _rx_snap()
    # #178: on a hopping net the send reaches only the members on the master's channel at that instant. Each radio's
    # read sits between two of TX's, so a dwell edge between the reads is seen (channel_apart), not called "apart".
    ftx0 = _read(B.TX_ID, "cfg", LIVEFRQ)
    frx0 = _read(B.RX_ID, "cfg", LIVEFRQ)
    ftx_ = _read(B.TX_ID, "cfg", LIVEFRQ)
    rx_apart0 = channel_apart(frx0, ftx0, ftx_)
    ctx.log("     LIVE freq BEFORE       TX=%s kHz   RX=%s kHz%s" % (ftx0, frx0, CHAN_NOTE[rx_apart0]))
    for s_ in others:
        f_ = _read(s_, "cfg", LIVEFRQ)
        ftb = _read(B.TX_ID, "cfg", LIVEFRQ)
        ctx.log("     LIVE freq BEFORE       %s=%s kHz   (TX %s -> %s)%s"
                % (tags.get(s_, s_), f_, ftx_, ftb, CHAN_NOTE[channel_apart(f_, ftx_, ftb)]))
        ftx_ = ftb

    t_push = time.time()   # #178: a member's receive log after a miss is windowed from here
    if True:   # EVERY push needs its advert (chunks without one are dropped by the slave: no g_bpw_ver)
        # The slave takes CFG_CHUNKs only for a version an ADVERT announced (bpw_rx_ctl: ver != g_bpw_ver -> ignored):
        # a bare push is heard + authenticated and applies 0 for exactly that reason. Advert first.
        ctx.log("   TX adverts the plan version — KEYS THE PA")
        av = B.mon(B.TX_ID, "plan advert", read_secs=45, idle_gap=10) or ""
        ctx.log("     TX `plan advert`       %s" % " ".join(av.split())[:90])
        time.sleep(settle)
    ctx.log("   TX pushes the plan — KEYS THE PA")
    pu = B.mon(B.TX_ID, "plan push", read_secs=45, idle_gap=10) or ""
    ctx.log("     TX `plan push`         %s"
            % (" ".join(pu.split())[:90] if pu.strip() else "(NO CONSOLE ANSWER — see adv-tx below)"))
    time.sleep(settle)

    d_at = _delta(ctx, "TX adverts SENT", at_before, _read(B.TX_ID, "plan", BPW_ADVTX))
    d_ck = _delta(ctx, "TX plan CHUNKS sent", ck_before, _read(B.TX_ID, "plan", BPW_CHUNKTX))
    ct1 = B.mon(B.TX_ID, "ctl", read_secs=10) or ""
    tb2 = CTLB_TX.search(ct1)
    tx1 = tuple(int(x) for x in tb2.groups()) if tb2 else None
    _tx_train(ctx, ct1, rdy0)
    if tx0 and tx1:
        names = ("msgs", "bursts", "naks", "aborts", "refused")
        ctx.log("     TX burst layer         %s"
                % "  ".join("%s %d->%d(%+d)" % (n, a, b, b - a)
                            for n, a, b in zip(names, tx0, tx1)))
        d_msgs, d_bursts, d_ref = tx1[0] - tx0[0], tx1[1] - tx0[1], tx1[4] - tx0[4]
        if d_ref:
            ctx.log("     ⇒ ctlb_tx_message REFUSED: g_tx_active (keying over a live over) or a bad"
                    " length. Nothing was transmitted.")
        elif d_bursts and not d_msgs:
            ctx.log("     ⇒ IT DID TRANSMIT but sent != want — a SHORT burst run. That exit at"
                    " ctl_burst_tx.inc.c:111 returns 0 WITHOUT a counter, which is why the failure"
                    " was indistinguishable from never sending.")
        elif not d_bursts and not d_ref:
            ctx.log("     ⇒ the burst layer was NEVER REACHED — bpw_push() bailed before bpw_send(),"
                    " i.e. at ctlm_seed_present().")
    else:
        ctx.log("     TX burst layer         UNREADABLE — `ctl` did not answer in the expected shape")
    se2 = SCT_EC.search(B.mon(B.TX_ID, "dmr2 stat", read_secs=20) or "")
    sct1 = (int(se2.group(1)), se2.group(2)) if se2 else None
    if sct0 and sct1:
        ctx.log("     TX SCT naks            %d -> %d  (%+d)   last-ec=0x%s"
                % (sct0[0], sct1[0], sct1[0] - sct0[0], sct1[1]))
        try:
            import iocap_names
            nm, benign = iocap_names.ack_code(int(sct1[1], 16))
            ctx.log("     SCT errcode 0x%s       %s%s" % (sct1[1], nm, "  (BENIGN)" if benign else ""))
        except Exception as e:
            ctx.log("     SCT errcode 0x%s       (not decoded: %s)" % (sct1[1], e))
    snap1 = _rx_snap()
    _rx_report(ctx, snap0, snap1)
    # The pushed plan hops too, so RX's read sits between two of TX's here as well: s_r179a HOP-5 (2026-12-13) printed
    # "TX=440125 RX=440000 APART" from a bare compare, with RX holding the master's plan and the net set after it.
    ftx1 = _read(B.TX_ID, "cfg", LIVEFRQ)
    frx1 = _read(B.RX_ID, "cfg", LIVEFRQ)
    ftx2 = _read(B.TX_ID, "cfg", LIVEFRQ)
    ctx.log("     LIVE freq AFTER        TX=%s kHz   RX=%s kHz%s"
            % (ftx1, frx1, CHAN_NOTE[channel_apart(frx1, ftx1, ftx2)]))
    if rx_apart0 is True:
        ctx.log("     ⇒ THE TWO ENDS WERE ON DIFFERENT CHANNELS WHEN THE PUSH WENT OUT (%s vs %s kHz)."
                " ctlb_tx_message airs on the sender's g_cur_khz, so the receiver could not have"
                " heard it. parked=0 is then EXPECTED and says nothing about the burst path."
                % (ftx0, frx0))
    d_ap = _delta(ctx, "RX plans APPLIED", ap_before, _read(B.RX_ID, "plan", BPW_APPLIED))
    d_rj = _delta(ctx, "RX plans rejected", rj_before, _read(B.RX_ID, "plan", BPW_REJECTED))
    _delta(ctx, "RX adverts received", ar_before, _read(B.RX_ID, "plan", BPW_ADVRX))

    rx_plan_after = B.mon(B.RX_ID, "plan show", read_secs=20) or ""
    ba = PLAN_BODY.search(rx_plan_after)
    body_rx1 = " ".join(ba.group(1).split()) if ba else None
    ctx.log("     RX plan content AFTER  %s" % body_rx1)
    if dr:
        # #111: after the airing the master SWITCHED: the draft is its live plan, no draft is held, one more was sent
        tx_after = B.mon(B.TX_ID, "plan show", read_secs=20) or ""
        bt3, ds1 = PLAN_BODY.search(tx_after), PLAN_DSENT.search(tx_after)
        body_tx = " ".join(bt3.group(1).split()) if bt3 else None
        ds1 = int(ds1.group(1)) if ds1 else None
        held = PLAN_DRAFT.search(tx_after) is not None
        switched = (not held and body_tx is not None and re.search(r"\bN=%d\b" % want_n, body_tx) is not None
                    and ds0 is not None and ds1 == ds0 + 1)
        ctx.log("     TX plan content AFTER  %s   (draft held=%s, drafts-sent %s->%s)" % (body_tx, held, ds0, ds1))
        if not switched:
            ctx.log("     ⛔ the master did NOT switch to the draft it sent (#111) — held=%s, drafts-sent %s->%s"
                    % (held, ds0, ds1))
            return False
        ctx.log("     ⇒ #111: the master held the edit until the push aired it, then switched to it")

    # #178: what EVERY member holds after the send, and what it heard of it (rx is judged below; the rest are reported). With
    #   plan_edit=0 the members already held this content, so only `heard` says whether they took the send.
    mmiss = []
    for s_ in [B.RX_ID] + others:
        txt = rx_plan_after if s_ == B.RX_ID else (B.mon(s_, "plan show", read_secs=20) or "")
        st_ = plan_member_state(txt, body_tx)
        ctx.log("     MEMBER %s %s  heard %s" % (tags.get(s_, s_), {"HAS": "HAS THE MASTER'S PLAN", "OTHER": "OTHER PLAN — MISSED",
                "UNREAD": "UNREAD"}[st_], plan_sync_delta(sync0.get(s_), plan_sync(txt))))
        if st_ == "OTHER" or (edit and st_ != "HAS"):
            mmiss.append(s_)
    if mmiss:
        _plan_send_rxlogs(ctx, 1, t_push, [B.TX_ID, B.RX_ID] + others, tags, mmiss, head="the edit's send")
    # CONTENT, not the digest. bandplan_store computes the digest over bp_version() too, so two
    #   radios holding the SAME hopset at different save counts have DIFFERENT digests by design.
    same = (body_tx is not None and body_tx == body_rx1)
    ok = (d_ap is not None and d_ap > 0 and (d_rj or 0) == 0 and same)
    if ok:
        ctx.log("   => the far end AUTHENTICATED and INSTALLED the pushed plan; contents now agree.")
    elif (d_ck or 0) > 0 or (tx0 and tx1 and (tx1[0] - tx0[0]) > 0):
        # THE SENDER AIRED IT. `plan push` moves the CHUNK counter, not the ADVERT counter (those are `plan advert`):
        # reading adv-tx would announce "never sent" while chunks and burst-msgs had both moved. Judge by what the
        # ACTION moves.
        rb0, rb1 = snap0.get("rb"), snap1.get("rb")
        seen = (rb1[4] - rb0[4]) if (rb0 and rb1) else None
        heard = (rb1[0] - rb0[0]) if (rb0 and rb1) else None
        if seen:
            ctx.log("   => SENT AND HEARD, BUT NOT INSTALLED: the RX reassembled and authenticated %d"
                    " message(s) yet applied 0. The plan handler rejected the CONTENT (version not"
                    " newer, or the digest did not verify) — look at bpw_rx_ctl, not the radio link."
                    % seen)
        else:
            if heard:
                ctx.log("   => HEARD BUT NOT REASSEMBLED: the RX PARKED %d burst(s) and built 0"
                        " messages. The bursts arrive; reassembly or authentication drops them —"
                        " ctl_burst_rx / ctlm_deliver, NOT the radio link." % heard)
            else:
                ctx.log("   => SENT BUT NEVER HEARD: the sender aired it (chunks/msgs moved, 0 NAKs)"
                        " and the RX parked ZERO bursts. Nothing reached the receiver's burst path at"
                        " all — this is RECEPTION (is the RX even in DMR RX, and on this channel, at"
                        " the instant the TX keys?), one layer below the band plan.")
        ok = False
    elif tx0 and tx1 and (tx1[1] - tx0[1]) > 0 and (tx1[0] - tx0[0]) == 0:
        # the burst layer is the direct evidence and decides: an ADVERT-counter headline would announce "the
        # transmitter never sent" while the burst layer shows bursts +1 / naks +1, i.e. it DID transmit and the SCT
        # rejected it.
        ctx.log("   => IT TRANSMITTED AND THE SCT REJECTED IT. bursts moved, msgs did not: the burst"
                " run stopped short of `want`, so bpw_push() saw a failed send and gave up. This is a"
                " SENDER-SIDE SCT rejection, not reception, range or authentication.")
        ok = False
    elif (d_at or 0) == 0 and not pu.strip().endswith("chunks"):
        ctx.log("   => THE TRANSMITTER NEVER SENT. adv-tx did not move and no burst was aired.")
        ok = False
    elif d_ap == 0 and body_rx0 == body_tx:
        ctx.log("   => INCONCLUSIVE: applied did not move, but the RX ALREADY held this exact plan, so"
                " there was nothing to install. Change the master's plan and re-run to force a push.")
        ok = None
    elif (d_at or 0) == 0:
        ctx.log("   => THE TRANSMITTER NEVER SENT. adv-tx did not move, so this is NOT a reception or"
                " range problem — bpw_push() did not put anything on the air. Look at the sender.")
    else:
        ctx.log("   => SENT BUT NOT INSTALLED: adv-tx moved and the far end did not apply. That is a"
                " reception / authentication question, NOT a sender one.")
    return ok


# The data level of each Send to Net airing in _plan_net_set: None = the run's own (Auto, or the run's pwr=), else a
# `ctl pwr` level on the master for that airing only. A member that already holds the plan ignores later airings, so each
# airing only has to reach the members still behind — and the bench has a member that loses at each end of the range:
#   TOO STRONG at Low: 2026-12-10 19:21-19:22Z (control 3810604c, CONTROL-FIRST 2/3) all three restore airings at Auto =
#     Low (`ctl` history 2/35/10, 2/35/12): rx lost one message of each pair while m2 and m3 took it; at 19:50Z rx took
#     its first Very Low airing (send 2). Low is where this bench has recorded close-range overload (#215, #242) — that it
#     is the cause HERE is not proven.
#   TOO WEAK at Very Low: 2026-12-10 19:50-19:52Z (s_p111c plannet) m2 on 440.000 heard both Very Low airings with EVERY
#     block flagged failed by the chip and no header (9/9, 18/18, `ctl rxlog`), and took the advert of both Auto = Low ones
#     (it lost their chunk). tx -> m3 is the bench's weak path as well (#143).
# So: the product's level first (18:54Z, 19:15Z: all four on their first send at it), then Very Low, then Mid (above
# Auto's Low), then the run's own again — never one level twice running.
PLAN_SET_LEVELS = (None, "vlow", "mid", None)
PLAN_SET_SENDS = len(PLAN_SET_LEVELS)   # Send to Net airings before the net is called NOT set; each follows all members back onto one channel
_RUN_PWR = [None]                        # the run's own `ctl pwr` (pwr=, set in run()); None = Auto. What a send's level change puts back


def plan_set_level(k):
    """The data level of _plan_net_set's send k (1-based): None = the run's own level, else a `ctl pwr` level name."""
    return PLAN_SET_LEVELS[(k - 1) % len(PLAN_SET_LEVELS)]


def _plan_send_level(ctx, lvl, tag):
    """Put the master's data level for one Send to Net airing: `ctl pwr <lvl>`, or back to the run's own (lvl None).
    Echo-checked; the reply names the mode (FIXED / AUTO). -> True when the master answered as asked."""
    import benchctl as B
    want = lvl or _RUN_PWR[0]
    r = " ".join((B.mon(B.TX_ID, "ctl pwr %s" % (want or "auto"), read_secs=6) or "").split())
    ok = ("FIXED" in r) if want else ("AUTO" in r)
    ctx.log("     %s: TX ctl pwr %s -> %s" % (tag, want or "auto", r[:70] if ok else "⚠ " + (r[:70] or "(no console answer)")))
    return ok


def _plan_net_set(ctx, settle, want, why, tape_sids=(), base=None, cap1=None):
    """THE ONE way this recipe puts the WHOLE NET on a plan (the edit test's restore, and `what=plannet`): the master takes
    mastership, re-enters `want` (plan_restore_cmds — a DRAFT on a #111 master, live at once on an older build) and saves
    it where a save is its own step (an older build; a #111 master refuses: its Send saves). Then, up to PLAN_SET_SENDS
    times: EVERY member back onto one channel (benchctl.fh_clear_home — FH off in RAM, retuned to the bench channel),
    `plan push` (Send to Net: the advert and the chunks) at the send's data level (plan_set_level: the run's own, Very Low,
    Mid, the run's own; put back after each airing), and every member's `plan show` judged by plan_net_verdict, with what
    each one HEARD of that send logged beside it (`send k/n heard:`, plan_sync_delta — #175).
    Every member on one channel is what makes this work on BOTH builds: an older master re-lands onto its edit at once
    (plan_edit: g_hop_mode = 1 + a re-land), so its push aired off the slaves' channel — #111's own defect, and why all
    three control-build restores of 2026-12-10 failed (`plan load stored` re-armed the master's FH; the slave sat on the
    bench channel). The teardown then reloads each radio's STORED plan, which is now `want` on every member.
    It TRANSMITS (R-B5)."""
    import benchctl as B
    import _common as C
    ctx.log("   %s — KEYS THE PA" % why)
    ctx.log("     target: %s" % plan_spec_str(want))
    steps = [("plan force", ("MASTER",))] + [(c, {"plan clear": ("plan cleared",), "plan add": ("added as slot",),
                                                  "hop band": ("band change edited",)}.get(" ".join(c.split()[:2]), ()))
                                             for c in plan_restore_cmds(want)]
    steps.append(("plan save", ("plan saved", "DRAFT for the net")))
    for cmd, wants in steps:
        r = B.mon(B.TX_ID, cmd, read_secs=12) or ""
        ctx.log("     TX `%s`%s %s" % (cmd, " " * max(1, 24 - len(cmd)), " ".join(r.split())[:80]))
        if wants and not any(w in r for w in wants):
            ctx.log("     ⛔ VOID: `%s` did not answer %s — the net is NOT set (nothing sent)"
                    % (cmd, " or ".join(repr(w) for w in wants)))
            return False
    members = C.members()
    tags = {s_: t_ for t_, s_ in B.bench_ids()}
    if not tape_sids:
        return _plan_net_sends(ctx, settle, want, members, tags, base, cap1)
    # tape_sids (plannet tape=, #171): those members' SCT wire across the sends, frozen just after a member's first over
    # with bursts but no header (the chunk lost right after a decoded advert) — the shared helpers joinota/pairota use
    # (R-S5). Each is saved on its own: one member's failed dump must not lose the others'.
    def _save(sid):
        lbl = tags.get(sid, sid)
        C.save_rx_tape(ctx, "%s_tape.txt" % lbl, "%s (sct tape rxbad)" % lbl, sid=sid)
    return taped_call(lambda: [C.arm_rx_tape(ctx, sid, tags.get(sid, sid)) for sid in tape_sids],
                      lambda: each_logged(tape_sids, _save,
                                          lambda sid, e: ctx.log("     ⛔ %s tape NOT saved: %s" % (tags.get(sid, sid), e))),
                      lambda: _plan_net_sends(ctx, settle, want, members, tags, base, cap1))


def each_logged(items, fn, log):
    """Pure (--selftest): fn(item) for every item; one that raises is logged (log(item, exc)) and the rest still run — a
    member whose tape dump fails must not lose the other members' tapes (#171). Returns how many raised."""
    bad = 0
    for it in items:
        try:
            fn(it)
        except Exception as e:          # noqa: BLE001 — logged, and the next item still runs
            log(it, e); bad += 1
    return bad


def tape_members(spec, tags):
    """Pure (--selftest): plannet's tape= -> the serials to tape. "0"/"" none; "1" rx (the default receiver); else a comma
    list of role tags as benchctl names them. None for a bad spec: an unknown tag, a repeat, or tx (the master airs the
    sends; its tape would hold its own transmit traffic, not a reception)."""
    spec = (spec or "").strip()
    if spec in ("", "0"):
        return []
    want = ["rx"] if spec == "1" else [w.strip() for w in spec.split(",")]
    by_tag = {t: s for s, t in tags.items()}
    if len(set(want)) != len(want) or any(w == "tx" or w not in by_tag for w in want):
        return None
    return [by_tag[w] for w in want]


def taped_call(arm, save, fn):
    """Pure (--selftest): arm a tape, run fn, and save the tape however fn ends — a run that raised or went VOID is the
    one the tape is for (#171)."""
    arm()
    try:
        return fn()
    finally:
        save()


def _plan_send_rxlogs(ctx, k, t_push, members, tags, missed, head=None):
    """#176: a send that some member did not wholly hear -> every radio's receive log (`ctl rxlog`) since the push, the
    master's first (its own overs: type, bursts, key / un-key / re-arm), then each member's — the one that missed beside
    the ones that heard the same airing. The log is read here because later airings (the next sends, the run's restore)
    and a carrier blip every few seconds push a send out of its 48 entries well before the run ends. A radio whose log
    does not read is said, never left out — and a read that fails is only an instrument lost: it never ends the run."""
    import benchctl as B
    ctx.log("     %s rxlog — %s missed the advert or the chunk; each radio's receive log since the push:"
            % (head or "send %d/%d" % (k, PLAN_SET_SENDS), ", ".join(tags.get(s_, s_) for s_ in missed)))
    for s_ in [B.TX_ID] + [m for m in members if m != B.TX_ID]:
        try:
            r = B.mon(s_, "ctl rxlog", read_secs=15, idle_gap=4.0) or ""
        except Exception as e:      # a dropped port (#127): say it, and go on to the next radio and the next send
            ctx.log("       %s rxlog: NOT READ (%s)" % (tags.get(s_, s_), " ".join(str(e).split())[:60]))
            continue
        ents = rxlog_window(r, time.time() - t_push + 2.0)
        ctx.log("       %s rxlog: %s" % (tags.get(s_, s_), "UNREAD (no `rx log:` head in the reply)" if ents is None
                                         else " | ".join(ents) or "(no entry since the push)"))


def _plan_net_sends(ctx, settle, want, members, tags, base=None, cap1=None):
    """_plan_net_set's send loop (split out so a tape armed around it is saved however it ends). base = {serial: `plan show`}
    read before the edit (plannet's BEFORE reads); a member without one is read here — the first send's sync deltas are
    taken against it. cap1 = the master's APC cap for send 1 only (plannet cap1=), put back after that airing."""
    import benchctl as B
    st = {}
    last = {s_: plan_sync((base or {}).get(s_)) for s_ in members}
    for s_ in members:
        if last[s_] is None:
            last[s_] = plan_sync(B.mon(s_, "plan show", read_secs=20) or "")
    for k in range(1, PLAN_SET_SENDS + 1):
        for s_ in members:
            if not B.fh_clear_home(B.RadioMon(s_), ctx.log, "plan-set " + tags.get(s_, s_), s_):
                ctx.log("     ⛔ VOID: %s would not come back onto one channel — the net is NOT set" % tags.get(s_, s_))
                return False
        lvl = plan_set_level(k)
        lvl_name = lvl or "the run's level (%s)" % (_RUN_PWR[0] or "Auto")
        # a level that did not take is said and the send goes anyway: it is one more airing at the run's level
        if lvl and not _plan_send_level(ctx, lvl, "send %d/%d" % (k, PLAN_SET_SENDS)):
            lvl_name = "the run's level — ctl pwr %s did NOT take" % lvl
        capped = cap1 is not None and k == 1
        try:
            if capped:
                r = B.mon(B.TX_ID, "rf apccap %s" % BL.hexarg(cap1), read_secs=6) or ""  # RAW-APC-OK: plannet cap1= starves send 1 on purpose (#175), not a power level
                took = ("cap=0x%02x" % cap1) in r.lower()
                ctx.log("     send 1/%d: TX rf apccap %s -> %s" % (PLAN_SET_SENDS, BL.apc_fmt(cap1),
                        "capped for this send" if took else "⚠ did NOT take — this send is NOT capped: " + " ".join(r.split())[:60]))
            t_push = time.time()   # #176: the receive logs read after a miss are windowed from here
            pu = B.mon(B.TX_ID, "plan push", read_secs=45, idle_gap=10) or ""
            ctx.log("     send %d/%d at %s: TX `plan push` %s" % (k, PLAN_SET_SENDS, lvl_name,
                                                                  " ".join(pu.split())[:60] or "(no console answer)"))
            time.sleep(settle)     # the service keys the request: the level is put back only once it has aired
        finally:
            if lvl:
                _plan_send_level(ctx, None, "send %d/%d" % (k, PLAN_SET_SENDS))
            if capped:
                _cap_restore(ctx, B.TX_ID, "send 1/%d" % PLAN_SET_SENDS)     # the run's own cap (txapc=) or none
        reads = {s_: B.mon(s_, "plan show", read_secs=20) or "" for s_ in members}
        ok, st = plan_net_verdict(reads, want)
        ctx.log("     send %d/%d: %s" % (k, PLAN_SET_SENDS, "  ".join(
            "%s v%s %s%s" % (tags.get(s_, s_), v or "?", "ok" if m else "OTHER PLAN", " +DRAFT" if d else "")
            for s_, (v, m, d) in st.items())))
        now = {s_: plan_sync(reads[s_]) for s_ in members}
        ctx.log("     send %d/%d heard: %s" % (k, PLAN_SET_SENDS, "  ".join(          # the master airs; it hears nothing
            "%s %s" % (tags.get(s_, s_), plan_sync_delta(last[s_], now[s_])) for s_ in members if s_ != B.TX_ID)))
        missed = [s_ for s_ in members if s_ != B.TX_ID and plan_sync_missed(last[s_], now[s_])]
        if missed:
            _plan_send_rxlogs(ctx, k, t_push, members, tags, missed)
        last = now                     # an unread member reads `unread` next send too: never a delta across two sends
        if ok:
            ctx.log("     net set: all %d members hold v%s %s"
                    % (len(st), next(iter(st.values()))[0], plan_spec_str(want)))
            return True
    ctx.log("     ⛔ NET NOT SET after %d sends — the members are left on different plans (above); the next run's preflight"
            " will say so" % PLAN_SET_SENDS)
    return False


def _phase_plannet(ctx, settle, ranges, band, tape="0", cap1=""):
    """`what=plannet`: put the whole net on the plan given (ranges= base_kHz/step_Hz/count[/off],… band=live|overs) the
    product's way — the master edits, Send to Net airs it — through _plan_net_set, the edit test's own restore. The repair
    for a net left split by an interrupted run (#111)."""
    want = plan_spec(ranges, band)
    if want is None:
        ctx.log("   => NOT RUN — ranges= must be base_kHz/step_Hz/count[/off] joined by commas (DECIMAL) and band= live or"
                " overs (got ranges=%r band=%r): nothing keyed" % (ranges, band))
        return False
    import benchctl as B
    import _common as C
    tags = {s_: t_ for t_, s_ in B.bench_ids()}
    cap_ok, cap = cap1_arg(cap1)
    if not cap_ok:
        ctx.log("   => NOT RUN — cap1= must be an APC in HEX, 1-2 digits (got %r): nothing keyed" % cap1)
        return False
    sids = tape_members(tape, tags)
    if sids is None:
        ctx.log("   => NOT RUN — tape= must be 0, 1 (rx) or a comma list of this bench's receiving members %s (got %r):"
                " nothing keyed" % (sorted(t for t in tags.values() if t != "tx"), tape))
        return False
    ctx.log("── PLAN NET: the master sets the net's plan (edit + Send to Net) ──")
    before = {}
    for s_ in C.members():
        t = before[s_] = B.mon(s_, "plan show", read_secs=20) or ""
        v, cur = PLAN_VER.search(t), plan_ranges(t)
        ctx.log("     %s BEFORE v%s %s" % (tags.get(s_, s_), ".".join(v.groups()) if v else "?",
                                          plan_spec_str(cur) if cur else "(unread)"))
    return _plan_net_set(ctx, settle, want, "setting the net's plan from the master", tape_sids=sids, base=before,
                         cap1=cap)


def run(ctx, args):
    what = args.get("what", "all")
    settle = int(args.get("settle", "6"))
    n = int(args.get("n", "5"))

    tape = args.get("tape", "0") == "1"

    def _phase_tsauto_a(c, st):        # carries boot=; named so the results line reads `_phase_tsauto_a`
        return _phase_tsauto(c, st, boot=args.get("boot", "0") == "1",
                             hackrf=args.get("hackrf", "0") == "1", hsecs=int(args.get("hsecs", "60")),
                             lna=args.get("lna"), vga=args.get("vga"))

    if args.get("hackrf", "0") == "1" and what == "ping":
        _PING_AIR[0] = (int(args.get("hackbase", "145000")), int(args.get("hackstep", "25000")),
                        int(args.get("hacknch", "32")), int(args.get("hsecs", "30")))

    def _phase_ping_n(c, st):          # carries n; named so the results line reads `_phase_ping_n`
        return _phase_ping(c, st, n, tape)

    def _phase_tsair_g(c, st):         # carries lna=/vga=; named so the results line reads `_phase_tsair_g`
        return _phase_tsair(c, st, lna=args.get("lna"), vga=args.get("vga"), slave_pwr=args.get("slave_pwr"))

    def _phase_plan_e(c, st):          # carries plan_edit= (0 = push the current plan unchanged, the restore)
        return _phase_plan(c, st, edit=args.get("plan_edit", "1") not in ("0", ""))

    def _phase_plannet_r(c, st):       # carries ranges= / band=; named so the results line reads `_phase_plannet_r`
        return _phase_plannet(c, st, args.get("ranges", ""), args.get("band", "live"), args.get("tape", "0"),
                              args.get("cap1", ""))

    def _phase_tsback_s(c, st):        # carries secs=; named so the results line reads `_phase_tsback_s`
        return _phase_tsback(c, st, int(args.get("secs", "540")))

    def _phase_conover_n(c, st):       # carries n; named so the results line reads `_phase_conover_n`
        return _phase_conover(c, st, n)

    def _phase_bulk_l(c, st):          # carries n= (default 3 here) and levels=; named so the results line reads `_phase_bulk_l`
        bl = bulk_len(args.get("len", str(BULK_LEN)))
        if bl is None:
            c.log("   => NOT RUN — len= must be 8..1600 B in whole 8-B units (got %r): nothing keyed" % args.get("len"))
            return False
        return _phase_bulk(c, st, int(args.get("n", "3")), args.get("levels", "p6,vlow"), args.get("pair", "tx,rx"),
                           args.get("seeds", "0"), int(args.get("airings", "2")), blen=bl)
    def _phase_rxctx_l(c, st):         # carries n=/level=/len=/arms=/pair=; named so the results line reads `_phase_rxctx_l`
        bl, ar = bulk_len(args.get("len", "40")), rxctx_arms(args.get("arms", "idle,pair,pairlisten,listen,idle"))
        lv = args.get("level", "p6")
        try:
            af = float(args.get("after", RXCTX_AFTER_S))
        except ValueError:
            af = -1.0
        if bl is None or ar is None or not re.fullmatch(r"p[5-8]|vlow|low|mid|high|turbo", lv) or not 5.0 <= af <= 30.0:
            c.log("   => NOT RUN — len= (8..1600, whole units), arms= (%s), level= (p5..p8|vlow..turbo) or after= (5..30 s) "
                  "refused: nothing keyed" % ",".join(RXCTX_ARMS)); return False
        return _phase_rxctx(c, st, int(args.get("n", "10")), lv, bl, ar, args.get("pair", "tx,m2"), after=af)
    phases = {"call": [_phase_call], "pb": [_phase_pb], "ts": [_phase_ts], "tsnet": [_phase_tsnet], "tsstage": [_phase_tsstage],
              "tsauto": [_phase_tsauto_a],
              "plan": [_phase_plan_e], "voice": [_phase_voice],
              "plannet": [_phase_plannet_r],                           # #111: set the whole net's plan from the master
              "ping": [_phase_ping_n],
              "tsramp": [_phase_tsramp], "arq": [_phase_arq],        # the ramps, provoked
              "tsback": [_phase_tsback_s],                             # the no-reply backoff doubles
              "flag": [_phase_flag],                                  # flagged-header refusal
              "conover": [_phase_conover_n],                           # console vs background over
              "apclock": [_phase_apclock],                             # Auto Power holds on a clock fault
              "aplaw": [_phase_aplaw],                                 # Auto Power does not ratchet (peer deaf)
              "tsair": [_phase_tsair_g],                                 # the reply leg on air (HackRF SOP)
              "bulk": [_phase_bulk_l],                                 # #129: long-train loss per airing
              "rxctx": [_phase_rxctx_l],                               # #145: the joiner's state vs what it hears
              "all": [_phase_call, _phase_pb, _phase_ts, _phase_plan]}.get(what)
    if phases is None:
        ctx.log("what= must be call, pb, ts, tsnet, tsstage, tsauto, plan, plannet, ping, tsramp, tsback, arq, flag, conover, apclock, aplaw, tsair, bulk, voice (the control arm) or all "
                "(got %r)" % what)
        return 1

    ctx.log("=== control-plane qualification (what=%s) ===" % what)
    if not _preflight(ctx):
        return 1

    # Baseline the fault ring so a fault RAISED BY THIS RUN is distinguishable from one already there.
    for sid in (B.TX_ID, B.RX_ID):
        B.mon(sid, "fault", read_secs=10)

    import _common as C                  # the one APC-cap implementation (paircap, oraclecap)
    capped = []
    # txapc_who=tx|rx|both (default both): cap ONE radio's APC to sweep a single LEG; the radios' cal differs (one
    # radio's Low = APC 35, another's = 59), so one hex on both is two different levels.
    who = args.get("txapc_who", "both")
    if who not in ("tx", "rx", "both"):
        ctx.log("txapc_who= must be tx, rx or both (got %r)" % who)
        return 1
    cap_sids = {"tx": (B.TX_ID,), "rx": (B.RX_ID,), "both": (B.TX_ID, B.RX_ID)}[who]
    _RUN_CAP.clear()
    for sid in cap_sids:                 # BOTH transmit here (request + reply), each at its OWN measured level
        ok_, applied = C.txapc_cap(ctx, args.get("txapc"), sid)
        if not ok_:
            for s in capped:
                C.txapc_restore(ctx, s)
            return 1
        if applied:
            capped.append(sid)
            _RUN_CAP[sid] = applied          # what a phase's temporary cap must restore
    # pwr=<vlow|low|mid|high|turbo> holds EVERY data burst on BOTH radios at that level for the run (`ctl pwr`,
    # session-only); with txapc= it pins the aired APC to min(level, cap). Restored to auto after.
    # freq=<kHz, DECIMAL>: run the phases with BOTH radios on this channel (the verified retune), restored to HOME_KHZ
    # on every exit path: an A/B on frequency with the SAME traffic (a radio's relock misses can run 1/1/2/7 on one
    # channel and 2/0/0/0 on another in the same levels).
    # plan='<cmd>;<cmd>…': the SAME phases under an FH plan / band-change setting (e.g. a two-band plan + `hop band
    # overs`) on EVERY member, then each member's clock aligned over the air; control traffic under Between overs is the
    # question (an idle searcher sits on the other candidate half the time). Teardown reloads the stored plan.
    # #178: every member, not tx + rx: the others sat FH-cleared on the bench channel (the preflight's), so a send the
    #   net heard while hopping could never reach them — `plan='plan load stored'` is the whole net hopping its plan.
    if args.get("plan"):
        _FH_PLAN[0] = True
        for sid in B.bench_serials():
            for _c in [c.strip() for c in args["plan"].split(";") if c.strip()]:
                r = B.mon(sid, _c, read_secs=8)
                ctx.log("  %s %s -> %s" % (sid, _c, " ".join((r or "").split())[:70]))
        for sid in B.bench_serials():
            if sid != B.TX_ID:
                C.align_time_ota(ctx, slave=sid)
    run_khz = int(args["freq"]) if args.get("freq") else None
    if run_khz:
        for sid in (B.TX_ID, B.RX_ID):
            _retune_verified(ctx, sid, run_khz, "freq=")
    pwr = args.get("pwr")
    _RUN_PWR[0] = pwr or None       # what _plan_net_set's per-send level change puts back
    if pwr:
        for sid in (B.TX_ID, B.RX_ID):
            r = B.mon(sid, "ctl pwr %s" % pwr, read_secs=6) or ""
            ctx.log("   %s ctl pwr %s -> %s" % (sid, pwr, " ".join(r.split())[:70]))
            if "FIXED" not in r:
                ctx.log("   ⛔ could not fix the data-burst level — refusing to run (a sweep point at the wrong level "
                        "is a wrong number, not a missing one)")
                for s_ in (B.TX_ID, B.RX_ID):
                    B.mon(s_, "ctl pwr auto", read_secs=6)
                for s_ in capped:
                    C.txapc_restore(ctx, s_)
                return 1
    try:
        return _run_phases(ctx, phases, settle)
    finally:
        for s in capped:
            C.txapc_restore(ctx, s)
        if run_khz:
            for sid in (B.TX_ID, B.RX_ID):
                _retune_verified(ctx, sid, HOME_KHZ, "freq= restore")
        if args.get("pwr"):
            for sid in (B.TX_ID, B.RX_ID):
                r = B.mon(sid, "ctl pwr auto", read_secs=6) or ""
                ctx.log("   %s ctl pwr restored: %s" % (sid, "auto" if "AUTO" in r else "⚠ " + " ".join(r.split())[:60]))


# AUTO POWER HOLDS ON A CLOCK FAULT, PROVOKED. The TX radio runs Auto; every arm starts it the SAME way (`txpwr fixed
# <APC_START>` then `txpwr auto`, so no arm inherits the last arm's climb) and brings ONE probe forward (`txpwr check`),
# then reads the counter deltas (R-M1) that say what the law did with it:
#   A control-first  clocks agree, no evidence -> probe aired, the law ran NORMALLY: a reply, or a no-reply that HELD
#                                                 without a clock/skew mark (the non-firing case)
#   B skew           the peer 4 h AHEAD; its   -> probe aired, NO reply (the peer counts our PING stale: the
#                    Radio Check (minted from      independent view, R-P1), held-skew +1, the level NOT raised
#                    that clock) is the evidence   ...then the peer back on UTC and REBOOTED (see below)
#   C own clock bad  TX 6.4 years behind       -> NO probe airs, held-clock +1
#   D control-last   clocks agree, B's mark    -> as A. D waits AP_SKEW_HOLD_MS out first: inside it a no-reply is
#                    aged out                      CORRECTLY held, which is B's case, not a control
# Why B skews FORWARD: the control counter is max(prev+1, clock x 2) in RAM, so a LIVE clock stepped BACK keeps minting
# the old, fresh-looking counter: no evidence (prober stale +0); and after a skew-back + reboot no evidence arrives in
# 75 s either (unexplained). Stepped FORWARD the counter follows the clock, so the peer's own PINGs arrive 4 h in the
# future = stale at the prober = the evidence.
# Why B then reboots the peer: that counter stays 4 h ahead after its clock is put back (prev+1 wins), so every
# message it sent would be refused as stale for the next 4 h. The counter is RAM; the reboot clears it. Nothing is
# poisoned on the prober: stale refusals and out-of-window time sync never touch the replay high-water.
# Why every arm restarts: no arm may inherit the last arm's climb. Auto always STARTS AT VERY LOW (txpower.h), so
# APC_START does not pick the arm's level, it only resets the loop. ONE no-reply is HELD (the law confirms before it
# moves), so a control arm passes on a reply OR a no-reply that held without a clock/skew mark; the hold counters
# (held-skew / held-clock) separate B and C from a control.
# The no-reply-WITHOUT-evidence-climbs case is the host's control arm (pingtshost t_autopower_clock).
APC_SKEW_S = 4 * 3600           # > AESFH_CTR_FRESH_S (2 h) apart, < the 24 h step bound; FORWARD (see above)
APC_START = "vlow"              # the fixed level each arm passes through to reset Auto (Auto itself starts at Very Low)
APC_MARK_S = 5 * 120 + 30       # AP_SKEW_HOLD_MS (5 x AP_PERIOD_MS = 600 s) + margin — the evidence's lifetime
APC_BAD_S = -200732066          # 6.4 years behind (a wiped clock): before the build, so IMPLAUSIBLE
_TXPWR = re.compile(r"probes=(\d+) ok=(\d+) noreply=(\d+) up=(\d+) down=(\d+) held-clock=(\d+) held-skew=(\d+)")


def _txpwr(sid):
    t = " ".join((B.mon(sid, "txpwr", read_secs=8) or "").split())
    m = _TXPWR.search(t); lv = re.search(r"txpwr: (AUTO|fixed)\s+voice level=(\S+)", t)
    if not m or not lv:
        return None
    k = ("probes", "ok", "noreply", "up", "down", "hclock", "hskew")
    d = dict(zip(k, (int(x) for x in m.groups()))); d["mode"], d["level"] = lv.group(1), lv.group(2)
    return d


def _ctl_evidence(sid):
    """(stale, ts-oow, auth) from `ctl` — the receive side's clock evidence and its CMAC refusals."""
    t = B.mon(sid, "ctl", read_secs=8) or ""
    g = lambda pat: (lambda m: int(m.group(1)) if m else None)(re.search(pat, t))
    return g(r"stale=(\d+)"), g(r"ts-oow=(\d+)"), g(r"\(auth=(\d+)")


def _png_waiting(sid):
    return "WAITING" in (B.mon(sid, "ctl ping show", read_secs=6) or "")


def _ap_probe(ctx, tag, prober, peer, expect_air, wait_s=45):
    """One probe from a fresh Auto start at APC_START; returns the counter deltas once it closed (or was withheld)."""
    t_end = time.time() + 60                       # nothing of the previous arm still in flight
    while time.time() < t_end and _png_waiting(prober):
        time.sleep(4)
    B.mon(prober, "txpwr fixed %s" % APC_START, read_secs=6); B.mon(prober, "txpwr auto", read_secs=6); time.sleep(1)
    a0 = _txpwr(prober); e0 = _ctl_evidence(peer); p0 = _ctl_evidence(prober)
    if a0 is None:
        ctx.log("   %s: ⛔ could not read `txpwr` on %s" % (tag, prober)); return None
    B.mon(prober, "txpwr check", read_secs=6)
    t_end = time.time() + wait_s; a1 = a0
    while time.time() < t_end:
        time.sleep(5)
        a1 = _txpwr(prober) or a1
        if (a1["ok"] + a1["noreply"] > a0["ok"] + a0["noreply"]) if expect_air else (a1["hclock"] > a0["hclock"]):
            break
    if not expect_air:                 # a withheld arm must not air LATE either: give the would-be probe its window
        time.sleep(15); a1 = _txpwr(prober) or a1
    e1 = _ctl_evidence(peer); p1 = _ctl_evidence(prober)
    dd = lambda x, y, i: None if x[i] is None or y[i] is None else y[i] - x[i]
    d = {k: a1[k] - a0[k] for k in ("probes", "ok", "noreply", "up", "down", "hclock", "hskew")}
    d["level0"], d["level1"] = a0["level"], a1["level"]
    d["peer_stale"], d["auth"] = dd(e0, e1, 0), dd(p0, p1, 2)
    ctx.log("   %s: probes +%d ok +%d noreply +%d up +%d down +%d held-clock +%d held-skew +%d  level %s -> %s  "
            "peer stale +%s  prober auth-rej +%s" % (tag, d["probes"], d["ok"], d["noreply"], d["up"], d["down"],
            d["hclock"], d["hskew"], d["level0"], d["level1"], d["peer_stale"], d["auth"]))
    return d


# AUTO POWER MUST NOT RATCHET (power levels stepping up to Turbo with the radios near each other). A law that reads
# every no-reply as "too weak" and steps up one, with no way back down from inside its window, walks Auto to TURBO in
# four probes on a deaf, absent or overloaded peer, and it stays there. The prober (TX) is reset to Auto, then every
# probe is FORCED (`txpwr check`) and read back:
#   A control-first  the peer listening   -> answered; the level is wherever the replies put it (the non-firing case)
#   B FIRING         the peer DEAF (detuned PING_DETUNE_KHZ, the Radio Check control's method) BEFORE Auto is reset, so
#                    nothing is answered from the loop's start; APL_DEAF probes, every one unanswered. A ratcheting law
#                    climbs one level per no-reply with no last-known-good (VLO -> TURBO in four); the law stays within
#                    start + 1 (Very Low + 1 = Low)
#   C control-last   the peer back        -> answered again (the detune was the only cause) and the level must end at or
#                    below Low: a ratcheting law HOLDS the TURBO that B left (LOW..TURBO all read inside its +35..+80
#                    window); the law never climbed, and would seek down if it had
# Note: the detune must come BEFORE the Auto reset: reset first, A's replies give a ratcheting law a last-known-good and
#    it only ALTERNATES VLO<->LOW, so the two laws read the same and the arm measures nothing (R-P1). The climb needs a
#    loop that has never been answered.
APL_DEAF = 6                       # > PWR_TURBO - PWR_VLOW + 1: a ratcheting law reaches TURBO from Very Low in 4
APL_LEVELS = ("vlow", "low", "mid", "high", "turbo")   # txpower.h PWR_NAME, the order Auto steps


def _ap_force(ctx, tag, prober, wait_s=60):
    """One FORCED Auto Power probe: wait out any check in flight, `txpwr check`, wait for it to close. -> dict or None."""
    t_end = time.time() + 60
    while time.time() < t_end and _png_waiting(prober):
        time.sleep(3)
    a0 = _txpwr(prober)
    if a0 is None:
        ctx.log("     %s: ⛔ `txpwr` unreadable on %s" % (tag, prober)); return None
    B.mon(prober, "txpwr check", read_secs=6)
    t_end = time.time() + wait_s; a1 = a0
    while time.time() < t_end:
        time.sleep(4)
        a1 = _txpwr(prober) or a1
        if a1["ok"] + a1["noreply"] > a0["ok"] + a0["noreply"]:
            break
    t = " ".join((B.mon(prober, "txpwr", read_secs=8) or "").split())
    they = re.search(r"last-they=(\S+)", t); none_run = re.search(r"none-run=(\d+)", t); steps = re.search(r"steps=(\S+)", t)
    heard = re.search(r"heard=(\S+)", t)
    d = {k: a1[k] - a0[k] for k in ("probes", "ok", "noreply", "up", "down")}
    d["level0"], d["level1"] = a0["level"].lower(), a1["level"].lower()
    ctx.log("     %s: probe ok +%d noreply +%d  level %s -> %s  last-they=%s none-run=%s steps=%s heard=%s" % (
            tag, d["ok"], d["noreply"], d["level0"], d["level1"], they.group(1) if they else "?",
            none_run.group(1) if none_run else "-", steps.group(1) if steps else "-", heard.group(1) if heard else "-"))
    return d


def _phase_aplaw(ctx, settle):
    ctx.log("── AUTO POWER DOES NOT RATCHET (A control, B the peer DEAF x%d, C control-last) ──" % APL_DEAF)
    prober, peer = B.TX_ID, B.RX_ID
    a = _txpwr(prober)
    if a is None:
        ctx.log("   => NOT RUN — `txpwr` unreadable on %s" % prober); return False
    prior = a["level"].lower() if a["mode"] == "fixed" else None
    ctx.log("   %s Tx Power before: %s %s" % (prober, a["mode"], a["level"]))
    f0 = _channel_check(ctx, "aplaw start")
    A = Bk = C = None
    try:
        B.mon(prober, "txpwr fixed vlow", read_secs=6); B.mon(prober, "txpwr auto", read_secs=6); time.sleep(1)
        A = [_ap_force(ctx, "A%d control (peer listening)" % i, prober) for i in range(3)]
        _retune_verified(ctx, peer, f0 + PING_DETUNE_KHZ, "B detune")
        try:
            B.mon(prober, "txpwr fixed vlow", read_secs=6); B.mon(prober, "txpwr auto", read_secs=6); time.sleep(1)
            ctx.log("     B: Auto reset with the peer already deaf — nothing answered since the loop began")
            Bk = [_ap_force(ctx, "B%d FIRING (peer deaf)" % i, prober) for i in range(APL_DEAF)]
        finally:
            _retune_verified(ctx, peer, f0, "B restore")
        C = [_ap_force(ctx, "C%d control-last (peer back)" % i, prober) for i in range(3)]
    finally:
        r = B.mon(prober, "txpwr fixed %s" % prior if prior else "txpwr auto", read_secs=6) or ""
        ctx.log("   %s Tx Power restored -> %s" % (prober, " ".join(r.split())[:60]))
    lv = lambda name: APL_LEVELS.index(name) if name in APL_LEVELS else None
    if not A or not Bk or not C or any(x is None for x in A + Bk + C):
        ctx.log("   => INVALID — a probe could not be read"); return False
    b_start = lv(Bk[0]["level0"]); b_max = max(lv(x["level1"]) for x in Bk); c_end = lv(C[-1]["level1"])
    okA = sum(x["ok"] for x in A) >= 2
    deaf = all(x["ok"] == 0 for x in Bk) and sum(x["noreply"] for x in Bk) == len(Bk)
    okB = deaf and b_start is not None and b_max is not None and b_max <= b_start + 1
    okC = sum(x["ok"] for x in C) >= 1 and c_end is not None and c_end <= APL_LEVELS.index("low")
    ctx.log("   B: Auto began at %s with the peer deaf, highest = %s (the old law: one up per no-reply, turbo by B3)" % (
            APL_LEVELS[b_start] if b_start is not None else "?", APL_LEVELS[b_max] if b_max is not None else "?"))
    ctx.log("   C: the peer back — level %s -> %s (the old law holds what B left; the current law ends at or below low)" % (
            C[0]["level0"], C[-1]["level1"]))
    if not deaf:
        ctx.log("   B: ⛔ the deaf arm was ANSWERED — the detune did not take; B measures nothing")
    ctx.log("   => A %s  B %s  C %s" % tuple("PASS" if x else "FAIL" for x in (okA, okB, okC)))
    return okA and okB and okC


def _phase_apclock(ctx, settle):
    import _common as C
    ctx.log("── AUTO POWER HOLDS ON A CLOCK FAULT (A control, B peer 4 h ahead, C own clock bad, D control) ──")
    prober, peer = B.TX_ID, B.RX_ID
    a = _txpwr(prober)
    if a is None:
        ctx.log("   => NOT RUN — `txpwr` unreadable on %s (a build without the clock hold?)" % prober); return False
    prior = a["level"].lower() if a["mode"] == "fixed" else None
    ctx.log("   %s Tx Power before: %s %s" % (prober, a["mode"], a["level"]))
    res = {}
    try:
        res["A"] = _ap_probe(ctx, "A control-first", prober, peer, True)
        ev0 = _ctl_evidence(prober)
        B.rtc_set_utc(peer, APC_SKEW_S)
        ctx.log("   B: %s clock -> UTC%+d s; its Radio Check (minted from that clock) is the evidence" % (peer, APC_SKEW_S))
        try:
            B.mon(peer, "ctl ping", read_secs=14)
            t_end = time.time() + 45                   # the ramp runs <= 36 s: wait it OUT before the probe
            while time.time() < t_end and _png_waiting(peer):
                time.sleep(4)
            ev = _ctl_evidence(prober)
            marked = all(x is not None for x in ev[:2] + ev0[:2]) and (ev[0] > ev0[0] or ev[1] > ev0[1])
            ctx.log("   B: evidence at %s: stale +%s ts-oow +%s%s" % (prober,
                    None if ev[0] is None or ev0[0] is None else ev[0] - ev0[0],
                    None if ev[1] is None or ev0[1] is None else ev[1] - ev0[1],
                    "" if marked else " — ⛔ NONE arrived: arm B cannot test the hold"))
            res["B"] = _ap_probe(ctx, "B peer 4 h ahead", prober, peer, True) if marked else None
        finally:
            B.rtc_set_utc(peer, 0)
            ctx.log("   B: %s back on UTC; REBOOT to drop its 4 h-ahead control counter" % peer)
            C.reboot(peer, ctx)
        B.rtc_set_utc(prober, APC_BAD_S)
        ctx.log("   C: %s clock -> UTC%+d s" % (prober, APC_BAD_S))
        res["C"] = _ap_probe(ctx, "C own clock bad", prober, peer, False)
        B.rtc_set_utc(prober, 0)
        ctx.log("   D: waiting %d s for B's skew mark to age out (AP_SKEW_HOLD_MS, ping_wire.inc.c)" % APC_MARK_S)
        time.sleep(APC_MARK_S)
        res["D"] = _ap_probe(ctx, "D control-last", prober, peer, True)
    finally:
        B.rtc_set_utc(peer, 0); B.rtc_set_utc(prober, 0)
        r = B.mon(prober, "txpwr fixed %s" % prior if prior else "txpwr auto", read_secs=6) or ""
        ctx.log("   %s Tx Power restored -> %s" % (prober, " ".join(r.split())[:60]))
    A, Bk, Cc, D = (res.get(k) for k in "ABCD")
    ok_ctl = lambda x: (x is not None and x["probes"] == 1 and x["hskew"] == 0 and x["hclock"] == 0
                        and (x["ok"] == 1 or x["noreply"] == 1))   # a lone no-reply HOLDS (up 0): not a hold-by-evidence
    okA, okD = ok_ctl(A), ok_ctl(D)
    okB = (Bk is not None and Bk["probes"] == 1 and Bk["noreply"] == 1 and Bk["hskew"] == 1 and Bk["up"] == 0
           and Bk["level1"] == Bk["level0"])
    okC = Cc is not None and Cc["probes"] == 0 and Cc["hclock"] >= 1 and Cc["up"] == 0 and Cc["level1"] == Cc["level0"]
    ctx.log("   => A %s  B %s  C %s  D %s" % tuple("PASS" if x else "FAIL" for x in (okA, okB, okC, okD)))
    if Bk is not None and not Bk.get("peer_stale"):
        ctx.log("   ⚠ B: the peer did not count our PING stale — the no-reply is not independently attributed to the clock")
    return okA and okB and okC and okD


# THE REPLY LEG, ON AIR: the HackRF capture SOP applied to the time-sync exchange. A master can SERVE a reply to every
# attempt while the slave takes 1-2 of 3-7 (same channel, armed, carrier seen, TinySA: TX power + frequency clean
# 400-480 MHz), after a reboot and on ~30 % of asks in steady state. The counters cannot say whether each reply AIRED
# intact; the air can. Both radios PARKED on the bench channel (the preflight cleared FH; the HackRF sees one
# channel), the slave asks APAIR_ASKS times, the HackRF records it at the MASTER's gain (benchlib.GAIN: the reply is
# the leg under test) with the IF offset, capqual must pass BEFORE the decode is trusted (a clipped/noise-floor
# capture is VOID), and every decoded data message is attributed by its source DMR ID and checked with the ETSI
# CRC-32. Verdict per leg: master served / AIRED with CRC OK / the slave took.
APAIR_ASKS = 4
APAIR_SPACING_S = 14     # > the 4 s reply wait x (ramp tries a reply ends early) — one ask's ramp finishes first


def _dmr_id(sid):
    m = re.search(r"dmrid (\d+)", B.mon(sid, "name", read_secs=6) or "")
    return int(m.group(1)) if m else None


def _phase_tsair(ctx, settle, lna=None, vga=None, slave_pwr=None):
    import subprocess, benchlib as BL, oraclecap as OC
    ctx.log("── THE REPLY LEG ON AIR: slave asks %d x, both parked on %d kHz, HackRF records the master's replies ──"
            % (APAIR_ASKS, B.BENCH_KHZ))
    st = {sid: _ts_state(sid) for sid in (B.TX_ID, B.RX_ID)}
    masters = [sid for sid in (B.TX_ID, B.RX_ID) if st[sid]["status"].startswith("MASTER")]
    if len(masters) != 1:
        ctx.log("   => NOT RUN — exactly ONE radio must be the plan master (found %s)." % (masters or "none"))
        return False
    master = masters[0]; slave = B.RX_ID if master == B.TX_ID else B.TX_ID
    ids = {master: _dmr_id(master), slave: _dmr_id(slave)}
    for sid in (master, slave):
        p = _rx_probe(sid)
        ctx.log("   %s (%s) dmrid=%s khz=%s armed=%s" % (sid, "master" if sid == master else "slave", ids[sid], p["khz"], p["armed"]))
    if None in ids.values():
        ctx.log("   => NOT RUN — a DMR ID did not read (`name`)"); return False
    # slave_pwr=: the capture is judged on its STRONGEST signal, and a slave beside the HackRF can be >=16 dB above the
    # master (clipping even at l0/g26, 0.18 %) while the master's replies sit near the noise floor. The asks need not be
    # loud (VLO asks reach the master 10/12), so the slave alone drops to this data level for the capture; run()'s
    # finally restores `ctl pwr auto` on both.
    if slave_pwr:
        r = " ".join((B.mon(slave, "ctl pwr %s" % slave_pwr, read_secs=6) or "").split())
        ctx.log("   slave data level for the capture: %s" % r[:70])
        if "FIXED" not in r:
            ctx.log("   => NOT RUN — the slave's data level would not fix"); return False
    s0, m0, r0 = _ts_counts(slave), _ts_counts(master), _ctl_rx(slave)
    mr0 = _ctl_rx(master)         # the MASTER's receive side: did it get the asks it did not answer, and refuse them?
    # the capture also holds the SLAVE's asks, and a slave beside the HackRF can clip it at the master's gain (0.374 %),
    # so lna=/vga= override, as tsauto's
    g_lna, g_vga = BL.gain_for(master)
    lna, vga = lna or g_lna, vga or g_vga
    secs = APAIR_ASKS * APAIR_SPACING_S + 10
    iq = ctx.artifact("tsair_hackrf.iq")
    cap = OC._hackrf_start(ctx, iq, secs, lna, vga)
    time.sleep(2)
    for i in range(APAIR_ASKS):
        _ts_req(slave, read_secs=6)
        time.sleep(APAIR_SPACING_S - 1)
    try:
        cap.wait(timeout=secs + 60)
    except Exception:
        ctx.procs.kill(cap)   # kills the process group and the in-container capture (benchctl.kill_proc)
    s1, m1, r1 = _ts_counts(slave), _ts_counts(master), _ctl_rx(slave)
    mr1 = _ctl_rx(master)
    ctx.log("   master rx before %s / after %s" % (mr0, mr1))
    served = None if not (m0 and m1) else m1["served"] - m0["served"]
    took = None if not (s0 and s1) else s1["resps"] - s0["resps"]
    asked = None if not (s0 and s1) else s1["reqs"] - s0["reqs"]
    ctx.log("   counters: slave asked +%s (airings +%s), master served +%s, slave took +%s   slave rx before %s / after %s"
            % (asked, None if not (s0 and s1) else s1["retries"] - s0["retries"], served, took, r0, r1))
    # ── SOP: the capture must qualify before ANY decode is believed ──
    if not OC.capqual(ctx, iq):
        ctx.log("   => VOID — the capture did not qualify (gain/IF/clip); nothing below may be read as a radio result")
        # Delete on every path, VOID included: kept 528 MB IQs fill the bench disk, and the next run's capqual then
        # fails for lack of space.
        try:
            os.remove(iq)
        except OSError:
            pass
        return False
    txt = OC._hackrf_decode(ctx, iq)
    msgs = OC.dsd_messages(txt)
    per = {}
    for h, blks in msgs:
        src = int.from_bytes(h[5:8], "big")
        ok = OC.dmr_crc32_ok(b"".join(blks))
        k = per.setdefault(src, {"n": 0, "ok": 0, "bad": 0})
        k["n"] += 1; k["ok" if ok else "bad"] += 1 if ok is not None else 0
    for src, k in sorted(per.items()):
        who = "MASTER" if src == ids[master] else "slave" if src == ids[slave] else "other"
        ctx.log("   AIRED by %s (src %d): %d message(s), CRC-32 OK %d, FAIL %d" % (who, src, k["n"], k["ok"], k["bad"]))
    aired_ok = per.get(ids[master], {}).get("ok", 0)
    # WHEN on air: the decode gives ORDER (src per message), burst_timing gives TIME (per burst). Messages are bursts <
    # PING_AIR_GAP_MS apart; zipped in order they say how long after the MASTER's last airing each unanswered slave ask
    # arrived (a master can skip ~half of the slave's INTACT first airings).
    order = ["M" if int.from_bytes(h[5:8], "big") == ids[master] else "S" for h, _ in msgs]
    bt = subprocess.run(["toolbox", "run", "python3", "burst_timing.py", iq, "--rate", "4e6", "--ifo", str(OC.IFO),
                         "--channels", "25000", "--nch", "1"],
                        cwd=B.HOME, capture_output=True, text=True, timeout=900)
    airm = _air_messages(bt.stdout, B.BENCH_KHZ, 25000)
    if len(airm) != len(order):
        ctx.log("   timing: %d on-air message(s) vs %d decoded — cannot pair them, no timeline" % (len(airm), len(order)))
    else:
        last_m = None; line = []
        for (t0, nb, _), who in zip(airm, order):
            if who == "M":
                last_m = t0; line.append("M@%.0f" % t0)
            else:
                line.append("S@%.0f%s" % (t0, "" if last_m is None else "(+%.0f after M)" % (t0 - last_m)))
        ctx.log("   timeline (ms in capture): " + "  ".join(line))
        for i, who in enumerate(order):
            if who == "S":
                nxt = order[i + 1] if i + 1 < len(order) else None
                gap = (airm[i + 1][0] - airm[i][0]) if nxt else None
                ctx.log("     ask @%.0f ms -> %s" % (airm[i][0], "answered %.0f ms later" % gap if nxt == "M" else
                        "NOT answered (next on air: %s)" % ("slave retry %.0f ms later" % gap if nxt == "S" else "nothing")))
    try:
        os.remove(iq)
    except OSError:
        pass
    if served is None or took is None:
        ctx.log("   => INCONCLUSIVE — counters unreadable"); return False
    # a loss is an UNANSWERED ASK. The slave stops an ask at its first taken reply, so a later reply to the same ask
    # (aired, CRC OK, not awaited) is NOT a loss: "aired 5, took 4" with 4/4 asks answered is a clean run.
    unanswered = max(0, (asked or 0) - took)
    if unanswered == 0:
        ctx.log("   => every ask answered (%d/%d); master aired %d intact (CRC OK) for %d served — no loss this run"
                % (took, asked, aired_ok, served))
    elif aired_ok == 0:
        ctx.log("   => %d ask(s) unanswered and NO intact reply aired (served %d): the TRANSMIT side" % (unanswered, served))
    elif served < asked and took >= served:
        ctx.log("   => %d ask(s) unanswered and the MASTER never replied to them (served %d of %d asks; the slave took every "
                "reply that aired): the slave->master leg — compare the slave's airings above (CRC) with what was served"
                % (unanswered, served, asked))
    elif aired_ok >= served:
        ctx.log("   => %d ask(s) unanswered although EVERY served reply aired intact (%d/%d CRC OK) and was not taken: the "
                "slave's RECEIVE path lost good replies — firmware RX, not the air" % (unanswered, aired_ok, served))
    else:
        ctx.log("   => %d ask(s) unanswered; %d of %d served replies aired intact — some replies never aired intact (TX), "
                "and the rest is unresolved by this capture" % (unanswered, aired_ok, served))
    return True


# BULK TRANSPORT LOSS (#129 S2a). The hybrid pairing airs an ML-KEM-1024 key or ciphertext (1,568 B + a 16-B trailer)
# as ~160 rate-1/2 blocks after its frame, where a control message is at most 8; whether a long train survives decides
# how many airings a pairing needs. Each trial arms the receiver's bulk park (`ctl bulk rx`), airs the test blob TWICE
# from the sender (`ctl bulk tx <len> <level>`: a bulk-only over, a known pattern), and reads the park after each
# airing: what the FIRST airing delivered, and whether the two together hold every block (the park accumulates, as the
# pairing will). Every parked unit is checked against the pattern (`bad` = a block whose CRC-16 passed but is wrong — it
# must stay 0; `crcbad` = blocks the CRC rejected).
# Both directions, each level (`levels=p6,vlow`: p<n> = n/8 of Very Low, the pairing ladder's window 0), n trials each,
# interleaved. The control, first and last: the receiver armed through the same window with NOTHING keyed must park
# nothing (an instrument that counts without a sender is no instrument). The plan's gate: a pairing-power level
# completes within 2 airings in every trial.
BULK_LEN = 1584
_BULK_TX = re.compile(r"bulk tx: ok=(\d+) over_ms=(\d+) key_ms=(\d+) unkey_ms=(\d+) rearm_ms=(\d+) naks=\+(\d+) "
                      r"pl1=0x([0-9a-fA-F]+)(?: khz=(\d+))?")
_BULK_RX = re.compile(r"bulk rx: armed=(\d) hdr=(\d+) hdrflag=(\d+) hdrbad=(\d+) parked=(\d+) dup=(\d+) crcbad=(\d+) "
                      r"tail=(\d+) moved=(\d+) lone=(\d+) conflict=(\d+) flag=(\d+) span_ms=(\d+)")
# #160: units= counts the 32 parity units too (230 for a key blob); complete = any data-units' count parked, none bad (what
# a pairing rebuilds); data= = the data units parked as aired (absent on older firmware, where complete meant data whole)
_BULK_BLK = re.compile(r"units=(\d+)/(\d+) missing=(\d+) bad=(\d+) complete=(\d)(?: data=(\d+)/(\d+))?")
# #139: WHICH units the armed park lacks (ctl_bulk.inc.c, ctlb_bulk_list: "N units [a,b,...]"); absent on older firmware
_BULK_LACK = re.compile(r"armed park lacks (\d+) units?(?: \[([0-9,.]*)\])?")
_BULK_KEYS = ("armed", "hdr", "hdrflag", "hdrbad", "parked", "dup", "crcbad", "tail", "moved", "lone", "conflict", "flag",
              "span")


def bulk_parse(text):
    """The receiver's `ctl bulk` report as a dict, or None when it did not answer with one."""
    a = _BULK_RX.search(text or "")
    if not a:
        return None
    d = dict(zip(_BULK_KEYS, (int(x) for x in a.groups())))
    b = _BULK_BLK.search(text)
    if b:
        d.update(zip(("got", "want", "missing", "bad", "complete"), (int(x) for x in b.groups()[:5])))
        if b.group(6) is not None:
            d["dgot"], d["dwant"] = int(b.group(6)), int(b.group(7))
    k = _BULK_LACK.search(text)
    if k:
        d["lack"] = int(k.group(1))
        d["lacklist"] = [int(x) for x in (k.group(2) or "").split(",") if x.isdigit()]
    return d


def bulk_len(v):
    """len= as an int in the firmware's range (8..1600 B, whole 8-B units), or None: a refused length keys nothing."""
    try:
        n = int(str(v), 10)
    except (TypeError, ValueError):
        return None
    return n if 8 <= n <= 1600 and n % 8 == 0 else None


def _bulk_trial(ctx, tx, rx, lvl, tag, airings=2, key=True, seed=0, blen=BULK_LEN):
    """One trial: arm, `airings` overs (or the same window unkeyed), read after each. Returns [(tx, rx)] or None.
    seed= picks the measurement pattern on both radios (0 = the pattern every earlier run used): a unit lost every airing
    that stays at its index under another seed is a position on the air; one that moves is the bytes (#139)."""
    r = B.mon(rx, "ctl bulk rx %d %d" % (blen, seed), read_secs=8) or ""
    if "ARMED" not in r:
        ctx.log("     %s  receiver did not arm — VOID: %s" % (tag, " ".join(r.split())[:80]))
        return None
    out = []
    try:
        if not key:                                       # the arena refuses the RF tape while the park holds it
            t = B.mon(rx, "rf tape", read_secs=6) or ""
            ctx.log("     %s  `rf tape` while armed: %s" % (tag, "REFUSED (ok)" if "refused" in t else "⛔ " + " ".join(t.split())[:70]))
            if "refused" not in t:
                return None
        for a in range(airings):
            m = None
            if key:
                # the over is ~12 s of SILENCE on the console between "KEYING" and the result line: the read must outlast
                # it (idle_gap), or it ends early, the result is lost, and the next command lands mid-over — a console
                # byte aborts an over (#240). Measured 2026-12-04: every trial VOID until this.
                # a short over (len=40: ~1 s) is silent for ~1 s, so its read waits 6 s, not a long over's 40
                m = _BULK_TX.search(B.mon(tx, "ctl bulk tx %d %s %d" % (blen, lvl, seed), read_secs=60,
                                          idle_gap=40 if blen > 400 else 6) or "")
            else:
                time.sleep(16 if blen > 400 else 3)       # one over's length, nothing keyed
            time.sleep(2)
            d = bulk_parse(B.mon(rx, "ctl bulk", read_secs=8))
            if d is None or (key and m is None):
                ctx.log("     %s  airing %d: a radio did not answer — VOID" % (tag, a + 1))
                return None
            out.append((m, d))
            ctx.log("     %s  airing %d: %s  ->  units %d/%d missing %d  bad %d  crcbad %d  tail %d  moved %d lone %d  dup %d  "
                    "hdr %d (flag %d)  span %d ms%s"
                    % (tag, a + 1,
                       ("tx ok=%s %s ms naks+%s @%s kHz" % (m.group(1), m.group(2), m.group(6), m.group(8) or "?")) if m else "nothing keyed",
                       d.get("got", -1), d.get("want", -1), d.get("missing", -1), d.get("bad", -1), d["crcbad"], d["tail"],
                       d["moved"], d["lone"], d["dup"], d["hdr"], d["hdrflag"], d["span"],
                       ("  COMPLETE" + ("  (by parity: data %d/%d as aired)" % (d["dgot"], d["dwant"])
                                        if d.get("dwant") and d["dgot"] < d["dwant"] else "")) if d.get("complete") else
                       ("  lacks %s" % d["lacklist"] if d.get("lacklist") else "")))
    finally:
        B.mon(rx, "ctl bulk off", read_secs=6)
    return out


def _phase_bulk(ctx, settle, n=3, levels="p6,vlow", pair="tx,rx", seeds="0", airings=2, blen=BULK_LEN):
    """pair= names the two bench radios (tx,rx by default; e.g. tx,m3 for #139's join leg); both directions run.
    seeds= the measurement patterns to cycle through (0 = the original); airings= the overs per trial."""
    import _common as C
    lv = [x.strip() for x in levels.split(",") if x.strip()]
    tags = [x.strip() for x in pair.split(",") if x.strip()]
    sids = [C.by_tag(t) for t in tags]
    if len(tags) != 2 or None in sids or sids[0] == sids[1]:
        ctx.log("   => NOT RUN — pair= must name two different bench radios (got %r)" % pair); return False
    sd = [int(x) for x in seeds.split(",") if x.strip().isdigit()] or [0]
    a, b = sids
    ctx.log("── BULK TRANSPORT LOSS: %d-B blob, %d airings per trial, levels %s, seeds %s, %s<->%s, n=%d per level per "
            "direction per seed ──" % (blen, airings, "/".join(lv), sd, tags[0], tags[1], n))
    c0 = _bulk_trial(ctx, a, b, None, "control-first", key=False, blen=blen)
    rows = []                                             # (dir, level, airing-1 got, want, flag, bad, complete-in-2)
    for i in range(n):
        for l in lv:
          for seed in sd:
            for tx, rx, dname in ((a, b, "%s->%s" % (tags[0], tags[1])), (b, a, "%s->%s" % (tags[1], tags[0]))):
                t = _bulk_trial(ctx, tx, rx, l, "%s %s s%d #%d" % (dname, l, seed, i + 1), airings=airings, seed=seed,
                                blen=blen)
                if t is None:
                    rows.append((dname, l, None)); continue
                d1, d2 = t[0][1], t[-1][1]
                rows.append((dname, l, (d1.get("got", 0), d1.get("want", 0), d2["crcbad"], d2.get("bad", 0),
                                        d1.get("complete", 0), d2.get("complete", 0), d2["moved"] + d2["lone"],
                                        d2["conflict"], 1 if d1["hdr"] > d1["hdrflag"] else 0)))
    c1 = _bulk_trial(ctx, a, b, None, "control-last", key=False, blen=blen)
    ctl_ok = all(c is not None and all(d["hdr"] == 0 and d["parked"] == 0 and d["crcbad"] == 0 for _, d in c) for c in (c0, c1))
    ctx.log("   => controls (armed, nothing keyed, first and last): %s" %
            ("PASSED — nothing parked" if ctl_ok else "⛔ FAILED — the park moved with no sender (or a control was VOID)"))
    gate = True
    for l in lv:
        for dname in ("%s->%s" % (tags[0], tags[1]), "%s->%s" % (tags[1], tags[0])):
            rs = [r[2] for r in rows if r[0] == dname and r[1] == l]
            ok = [r for r in rs if r is not None]
            if not ok:
                ctx.log("   %-7s %-5s VOID (no trial answered)" % (dname, l)); gate = False; continue
            lost1 = [w - g for g, w, *_ in ok]
            ctx.log("   %-7s %-5s n=%d/%d  airing 1: header heard %d/%d, complete %d/%d, units lost %s (of %d)  |  after "
                    "all: complete %d/%d  |  CRC-rejected %d, wrong-but-parked %d, placed without their header %d, "
                    "conflicts %d"
                    % (dname, l, len(ok), len(rs), sum(r[8] for r in ok), len(ok), sum(r[4] for r in ok), len(ok), lost1,
                       ok[0][1], sum(r[5] for r in ok), len(ok), sum(r[2] for r in ok), sum(r[3] for r in ok),
                       sum(r[6] for r in ok), sum(r[7] for r in ok)))
            if l.startswith("p") and not (len(ok) == len(rs) and all(r[5] for r in ok)):
                gate = False
            if any(r[3] for r in ok):
                ctx.log("   ⛔ %s %s: a parked unit differs from the pattern — a CRC-16 passed a wrong block" % (dname, l))
    ctx.log("   => GATE (every pairing-power trial complete within %d airings): %s" % (airings, "MET" if gate else "NOT MET"))
    return ctl_ok and all(r[2] is not None for r in rows)


# ── #145 THE JOIN CONTEXT, A/B ─────────────────────────────────────────────────────────────────────────────────────────
# Isolated, the inviter's 40-B overs reached the joiner 32 of 40 (`bulk len=40`, 2026-12-06 22:19Z); inside three joins ~1 of 33 of
# the master's overs after the joiner's REPLY reached its pairing code. A join differs from the survey in two ways on the
# joiner: it is armed to pair (park on the rendezvous, Cc/slot take-over, the key-blob park in the arena), and its console
# is inside a receive listen (joinota's `dmr2 rx d<secs> data`). Each arm isolates them; the receiver's receive log scores
# every over the same way in every arm (the `ctl bulk` park is refused while a pairing holds the arena, so it cannot be the
# instrument here).
RXCTX_ARMS = ("idle", "pair", "pairlisten", "listen", "aftertx")
RXCTX_LONG = 1584                                         # aftertx: the receiver's own over first, a REPLY airing's size
RXCTX_AFTER_S = 15.5                                      # ...and the sender's over this long after it began (~1.5 s after it ends)
# after= moves the sender's command earlier: below ~13.6 s the sender's key bracket holds it until the long over ends and it
# keys at once, as a master does in a join (2026-12-07: 0.00-0.32 s after the joiner's REPLY, n=7). The TURNAROUND each
# short over really had is read from the SENDER's own receive log (turnaround_gaps), not inferred from the command time.
RXCTX_CODE = "123456"                                     # a join code no master offers: the joiner arms and waits
_RXO_OVER = re.compile(r"-\s*(\d+)\.(\d+) (\(open\) )?OVER (\d+)\.(\d+)s lc=(\d+) slot=(\d+) hdr=(\d+) blk=(\d+) "
                       r"bulk=(\d+) flag=(\d+) drop=(\d+) cc=(\d+) cl=(\d+)")
_RXO_TX = re.compile(r"-\s*\d+\.\d+ TX \d+\.\d+s type=([0-9a-fA-F]{2})")
_RENDEZVOUS = re.compile(r"rendezvous (\d+) kHz.*?Cc (\d+) Slot (\d+)")
_CC_LIVE = re.compile(r"colour code (\d+)")


def rxlog_overs(text):
    """The receive log's OVER entries (ctl_burst_rx.inc.c, rxo_print), the one still being received included — the last
    over of a block is still open when the log is read, because only the next burst closes it."""
    out = []
    for m in _RXO_OVER.finditer(text or ""):
        g = m.groups()
        out.append({"open": bool(g[2]), "dur": int(g[3]) + int(g[4]) / 100.0, "lc": int(g[5]), "slot": int(g[6]),
                    "hdr": int(g[7]), "blk": int(g[8]), "bulk": int(g[9]), "flag": int(g[10]), "drop": int(g[11]),
                    "cc": int(g[12]), "cl": int(g[13])})
    return out


_RXO_T_OVER = re.compile(r"-\s*(\d+\.\d+) (?:\(open\) )?OVER (\d+\.\d+)s lc=(\d+)")
_RXO_T_TX = re.compile(r"-\s*(\d+\.\d+) TX (\d+\.\d+)s type=")


def turnaround_gaps(text, min_lc=100):
    """The sender's receive log -> for each of its own TXs that followed a LONG over it heard (lc >= min_lc), the seconds
    between that over's last burst and its own key (TX start - (OVER start + duration)); a TX with no long over ending in
    the 5 s before it gives nothing. Entry times are printed as seconds ago (`-t`)."""
    ov = [(-float(a), float(d)) for a, d, lc in _RXO_T_OVER.findall(text or "") if int(lc) >= min_lc]
    out = []
    for a, _ in _RXO_T_TX.findall(text or ""):
        t = -float(a)
        ends = [s + d for s, d in ov if s + d <= t + 0.05 and t - (s + d) < 5.0]
        if ends:
            out.append(round(t - max(ends), 2))
    return out


def rxctx_arms(v):
    """arms= as a list of known arm names, or None (an unknown arm keys nothing)."""
    a = [x.strip() for x in str(v or "").split(",") if x.strip()]
    return a if a and all(x in RXCTX_ARMS for x in a) else None


def _rxctx_block(ctx, tx, rx, arm, n, level, blen, tag, after=RXCTX_AFTER_S):
    """One block: the receiver into `arm`'s state, n short bulk overs from tx, the receiver's log read after.
    -> dict or None (VOID)."""
    pairing, listen = arm in ("pair", "pairlisten"), arm in ("pairlisten", "listen")
    if pairing:
        j = B.mon(rx, "pair join %s" % RXCTX_CODE, read_secs=8) or ""
        rv = _RENDEZVOUS.search(j)
        if not rv:
            ctx.log("     %s  `pair join` did not arm (no rendezvous line) — VOID: %s" % (tag, " ".join(j.split())[:90]))
            B.mon(rx, "pair cancel", read_secs=8); return None
    else:
        r = B.mon(rx, "ctl rxlog reset", read_secs=6) or ""
        if "rx log: reset" not in r:
            ctx.log("     %s  `ctl rxlog reset` not answered (firmware before 6ffffd82's successor?) — VOID" % tag)
            return None
    if arm == "aftertx" and "rx log: reset" not in (B.mon(tx, "ctl rxlog reset", read_secs=6) or ""):
        ctx.log("     %s  the sender's `ctl rxlog reset` not answered — its turnaround cannot be read — VOID" % tag)
        return None
    box, th = {}, None
    if listen:
        secs = n * 11 + 15
        th = threading.Thread(target=lambda: box.update(rx=B.mon(rx, "dmr2 rx d%d data" % secs, read_secs=secs + 20,
                                                                  idle_gap=8.0) or ""), daemon=True)
        th.start()
        time.sleep(4.0)
    sent, khz, own = 0, None, 0
    try:
        for _ in range(n):
            if arm == "aftertx":     # the receiver's own long over, then the sender's short one just after it ends
                ob = {}
                ot = threading.Thread(target=lambda: ob.update(r=B.mon(rx, "ctl bulk tx %d %s 0" % (RXCTX_LONG, level),
                                                                       read_secs=40, idle_gap=16) or ""), daemon=True)
                ot.start(); time.sleep(after)
            m = _BULK_TX.search(B.mon(tx, "ctl bulk tx %d %s 0" % (blen, level), read_secs=30, idle_gap=6) or "")
            if arm == "aftertx":
                ot.join(timeout=45)
                own += 1 if (_BULK_TX.search(ob.get("r", "")) or [None, None])[1] == "1" else 0
            if m and m.group(1) == "1":
                sent += 1; khz = m.group(8) or khz
            time.sleep(2.0)
        if th is not None:
            th.join(timeout=n * 11 + 60)
        log = B.mon(rx, "ctl rxlog", read_secs=10) or ""
        gaps = sorted(turnaround_gaps(B.mon(tx, "ctl rxlog", read_secs=10) or "")) if arm == "aftertx" else []
    finally:
        if pairing:
            B.mon(rx, "pair cancel", read_secs=8)
    if pairing and khz and rv.group(1) != khz:
        ctx.log("     %s  the sender keyed %s kHz, the joiner listened on %s — VOID" % (tag, khz, rv.group(1))); return None
    ov = [o for o in rxlog_overs(log) if o["lc"] or o["cc"]]
    d = {"sent": sent, "overs": len(ov), "hdr": sum(1 for o in ov if o["hdr"] >= 1),
         "full": sum(1 for o in ov if o["hdr"] >= 1 and o["blk"] >= 6), "lc": [o["lc"] for o in ov],
         "slot": sum(o["slot"] for o in ov), "own_tx": len(_RXO_TX.findall(log)),
         "rv": (rv.group(1), rv.group(2), rv.group(3)) if pairing else None, "own_long": own, "gaps": gaps}
    if arm == "aftertx" and own != n:
        ctx.log("     %s  the receiver aired %d of its %d long overs — VOID" % (tag, own, n)); return None
    ctx.log("     %s  sent %d/%d  overs logged %d  header %d  whole %d  bursts %s  slot-refused %d  own TX %d%s"
            % (tag, sent, n, d["overs"], d["hdr"], d["full"], d["lc"], d["slot"], d["own_tx"],
               ("  rendezvous %s kHz Cc %s Slot %s" % d["rv"]) if pairing else ""))
    if arm == "aftertx":
        ctx.log("     %s  turnaround (the sender keyed this long after the receiver's long over ended, its own log): %s"
                % (tag, ("%d of %d read, min %.2f s, median %.2f s, max %.2f s  %s" % (len(gaps), n, gaps[0],
                    gaps[len(gaps) // 2], gaps[-1], gaps)) if gaps else "NONE READ"))
    return d


def _phase_rxctx(ctx, settle, n=10, level="p6", blen=40, arms=("idle", "pair", "pairlisten", "listen", "idle"),
                 pair="tx,m2", after=RXCTX_AFTER_S):
    """#145: does the joiner's state (armed to pair, inside a console listen) change what it hears of short overs?"""
    import _common as C
    tags = [x.strip() for x in pair.split(",") if x.strip()]
    sids = [C.by_tag(t) for t in tags]
    if len(tags) != 2 or None in sids or sids[0] == sids[1]:
        ctx.log("   => NOT RUN — pair= must name two different bench radios (got %r)" % pair); return False
    tx, rx = sids
    cc = _CC_LIVE.search(B.mon(tx, "dmr2 cc", read_secs=6) or "")
    ctx.log("── JOIN CONTEXT A/B: %d x %d-B overs at %s per block, %s -> %s, arms %s; sender colour code %s ──"
            % (n, blen, level, tags[0], tags[1], "/".join(arms), cc.group(1) if cc else "?"))
    # the control: the receiver reset and listening, nothing keyed — a log that fills without a sender is no instrument
    B.mon(rx, "ctl rxlog reset", read_secs=6); time.sleep(20)
    c0 = [o for o in rxlog_overs(B.mon(rx, "ctl rxlog", read_secs=10) or "") if o["lc"]]
    ctx.log("   control (nothing keyed, 20 s): %d overs with bursts %s" % (len(c0), "— PASSED" if not c0 else "⛔ FAILED"))
    res = []
    for i, arm in enumerate(arms):
        res.append((arm, _rxctx_block(ctx, tx, rx, arm, n, level, blen, "%s #%d" % (arm, i + 1), after=after)))
    ctx.log("   %-11s %-8s %-8s %-8s %s" % ("arm", "overs", "header", "whole", "bursts per over (median)"))
    for arm in RXCTX_ARMS:
        ok = [d for a, d in res if a == arm and d is not None]
        if not ok:
            continue
        sent = sum(d["sent"] for d in ok); lcs = sorted(x for d in ok for x in d["lc"])
        ctx.log("   %-11s %3d/%-4d %3d/%-4d %3d/%-4d %s" % (arm, sum(d["overs"] for d in ok), sent, sum(d["hdr"] for d in ok),
                sent, sum(d["full"] for d in ok), sent, lcs[len(lcs) // 2] if lcs else "-"))
    return not c0 and all(d is not None and d["sent"] == n for _, d in res)


def _run_phases(ctx, phases, settle):
    results = []
    for fn in phases:
        ctx.log("")
        try:
            results.append((fn.__name__, fn(ctx, settle)))
        except AskRefused as e:                    # nothing was asked, so nothing may be scored as "no reply"
            ctx.log("   ⛔ %s NOT RUN — %s" % (fn.__name__, e))
            results.append((fn.__name__ + " NOT RUN", False))
        finally:
            # never leave a radio ringing, whatever happened above
            B.mon(B.TX_ID, "call end", read_secs=6)
            B.mon(B.RX_ID, "call end", read_secs=6)
            if fn is _phase_call:
                # give each radio its control index back (the v3 role): a `call me 0x11/0x12` that outlives the run
                # would send every later control message, ping and time-sync under the bench index
                B.mon(B.TX_ID, "call me role", read_secs=6)
                B.mon(B.RX_ID, "call me role", read_secs=6)

    ctx.log("")
    # Report the CAUSE, not a count. `fault` gives the COUNT, which says a fault happened and nothing about what.
    # `fault list` dumps the RING, and the firmware already decodes every field of it (devcheck.inc.c):
    #     <ms>ms  E-XXXX  aa/bb  0xEC  <fault_name>  <- <function>:<line>  st=TX-KEYED|not-keyed
    # i.e. the code, its meaning, the context bytes, the SCT errcode, THE CALLER, and whether the PA was keyed.
    ctx.log("=== faults raised during this run (DECODED — code, meaning, caller) ===")
    for sid in (B.TX_ID, B.RX_ID):
        f = (B.mon(sid, "fault list", read_secs=20) or "").replace("\r", "\n")
        lines = [l.rstrip() for l in f.split("\n") if "E-" in l and "ms" in l]
        if not lines:
            ctx.log("  %s: no faults in the ring" % sid)
            continue
        ctx.log("  %s: %d fault(s) — a measurement taken while faults are non-zero is SUSPECT"
                % (sid, len(lines)))
        for l in lines[:12]:
            ctx.log("      %s" % l.strip()[:150])
        # A short reading for the codes we have actually seen on this bench. The authority is
        # fault_name() in the firmware (printed above); this only adds what to DO about it.
        hint = {"0302": "AT1846S PLL UNLOCKED — the synth did not lock after a tune. Expected during"
                        " a hop/retune storm; persistent = a tune the RF driver never completed.",
                "0301": "AT1846S chip-id readback wrong — the RF bus itself is suspect, not the tune.",
                "0201": "an SCT FIELD WAS REJECTED — read the 0xEC errcode above; that is the SCT's"
                        " own reason and decodes via capture_legend.json.",
                "0202": "SCT boot reported no loaded bank — the baseband image, not our command.",
                "0501": "PA RUNAWAY interlock fired — TX safety, investigate before any further keying."}
        for code, why in hint.items():
            if any(("E-" + code) in l for l in lines):
                ctx.log("      ⇒ E-%s: %s" % (code, why))
        # Note: there is no `devfail` console command: an unknown command is answered and IGNORED (the probe would
        # look healthy and report nothing; check_recipe_commands catches it). Device failures are folded into
        # `fault [list|clear]`, which is read above.

    good = [n for n, ok in results if ok]
    ctx.log("")
    ctx.log("=== %d/%d phase(s) demonstrated: %s ===" % (len(good), len(results),
                                                         ", ".join(good) or "none"))
    ctx.log("⚠ n=1 per phase. This says the path WORKS, not how reliably — re-run before drawing a "
            "conclusion about intermittency.")
    return 0 if len(good) == len(results) else 1


def _cap1_sends_selftest(two):
    """--selftest helper: drive _plan_net_sends against a fake benchctl that records every console command. rx misses
    send 1 (an older version), so the loop needs send 2. -> True when the cap order holds in every case."""
    global B, BL
    held = sys.modules.get("benchctl"), B, time.sleep, BL
    ok = True
    if BL is None:              # the build host: the real benchlib from the repository (hexarg / apc_fmt), never a copy
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
        import benchlib as BL

    class Fake:
        TX_ID = "tx"

        def __init__(self, raise_push=False):
            self.cmds, self.pushes, self.raise_push = [], 0, raise_push

        def fh_clear_home(self, *_a):
            return True

        def RadioMon(self, sid):
            return sid

        def mon(self, sid, cmd, **_kw):
            self.cmds.append((sid, cmd))
            if cmd == "plan push":
                self.pushes += 1
                if self.raise_push:
                    raise RuntimeError("the port dropped")
                return "plan send requested"
            if cmd.startswith(cap_):
                return "apc cap=0x%02x" % int(cmd.split()[-1], 16)
            if cmd == "plan show":
                v = "v217.1" if self.pushes >= 2 or sid == "tx" else "v216.1"
                return two.replace("v102.0", v)
            if cmd.startswith("ctl pwr"):
                return "data level FIXED" if "auto" not in cmd else "data level AUTO"
            return ""

    class Ctx:
        def log(self, *_a):
            pass
    want = plan_ranges(two)
    cap_ = "rf apccap"   # RAW-APC-OK: the fake bench below RECOGNISES the command (and checks its order); it sends nothing
    try:
        time.sleep = lambda _s: None
        for cap1, raise_push in ((0x00, False), (None, False), (0x00, True)):
            f = Fake(raise_push)
            sys.modules["benchctl"] = B = f
            try:
                _plan_net_sends(Ctx(), 0, want, ["tx", "rx"], {"tx": "tx", "rx": "rx"}, None, cap1)
            except RuntimeError:
                pass
            seq = [c for sid, c in f.cmds if sid == "tx" and (c == "plan push" or c.startswith(cap_))]
            if cap1 is None:
                good = seq == ["plan push", "plan push"]
            elif raise_push:
                good = seq == [cap_ + " 0x0", "plan push", cap_ + " 0xff"]
            else:
                good = seq == [cap_ + " 0x0", "plan push", cap_ + " 0xff", "plan push"]
            if not good:
                print("  _plan_net_sends cap1=%r%s: master's sequence %r" % (cap1, " (push raises)" if raise_push else "",
                                                                          seq)); ok = False
    finally:
        if held[0] is None:
            sys.modules.pop("benchctl", None)
        else:
            sys.modules["benchctl"] = held[0]
        B, time.sleep, BL = held[1], held[2], held[3]
    return ok


def _rxlog_sends_selftest(two):
    """--selftest helper (#176): drive _plan_net_sends against a fake benchctl in which rx misses the chunk of send 1 (and
    takes send 2) — once with its log read dropping the port — hears all of send 1, or cannot be read. -> True when the receive logs are read after, and only after, a
    send some member did not wholly hear: every radio's, the master's first, before the next push, and only the entries
    inside the send's window are logged."""
    global B
    held = sys.modules.get("benchctl"), B, time.sleep
    ok = True
    sync = "  sync: adv tx=0/rx=%d  chunk tx=0/rx=%d  applied=0 rejected=0 other-net=0 named=0  pair-handover=0\n"
    rxlog = ("rx log: 9 entries, recording\n  -99.00 MSG type=10 len=40 src=9c rows=5 par=0 -> ok hdr+0.25s\n"
             "  -1.00 OVER 1.40s lc=16 slot=0 hdr=1 blk=9 bulk=0 flag=0 drop=0 cc=1 cl=1\n")

    class Fake:
        TX_ID = "tx"

        def __init__(self, case):
            self.cmds, self.pushes, self.case = [], 0, case

        def fh_clear_home(self, *_a):
            return True

        def RadioMon(self, sid):
            return sid

        def mon(self, sid, cmd, **_kw):
            self.cmds.append((sid, cmd))
            if cmd == "plan push":
                self.pushes += 1
                return "plan send requested"
            if cmd == "ctl rxlog":
                if self.case == "raise" and sid == "rx":
                    raise RuntimeError("the port dropped")
                return rxlog
            if cmd == "plan show":
                if sid == "tx":
                    return two.replace("v102.0", "v217.1") + sync % (0, 0)
                p = self.pushes
                if self.case == "unread" and p == 1:
                    return ""
                got = p >= 2 or (p == 1 and self.case == "clean")
                adv, chunk = 4 + p, 3 + (p if self.case not in ("chunk", "raise") else max(0, p - 1))
                return two.replace("v102.0", "v217.1" if got else "v216.1") + sync % (adv, chunk)
            return "data level AUTO" if cmd.startswith("ctl pwr") else ""

    class Ctx:
        def __init__(self):
            self.lines = []

        def log(self, s, *_a):
            self.lines.append(s)
    want = plan_ranges(two)
    try:
        time.sleep = lambda _s: None
        for case, expect in (("chunk", ["plan push", ("tx", "ctl rxlog"), ("rx", "ctl rxlog"), "plan push"]),
                             ("raise", ["plan push", ("tx", "ctl rxlog"), ("rx", "ctl rxlog"), "plan push"]),
                             ("clean", ["plan push"]), ("unread", ["plan push", "plan push"])):
            f, cx = Fake(case), Ctx()
            sys.modules["benchctl"] = B = f
            try:
                _plan_net_sends(cx, 0, want, ["tx", "rx"], {"tx": "tx", "rx": "rx"}, None, None)
            except RuntimeError as e:
                cx.lines.append("RAISED OUT OF THE LOOP: %s" % e)
            seq = [c if c == "plan push" else (sid, c) for sid, c in f.cmds if c in ("plan push", "ctl rxlog")]
            logged = [l for l in cx.lines if "rxlog:" in l]
            good = seq == expect and (case != "chunk" or (len(logged) == 2 and all("-1.00 OVER" in l for l in logged)
                                                           and not any("-99.00" in l for l in logged)))
            good = good and (case != "raise" or (any("rx rxlog: NOT READ" in l for l in cx.lines)
                                                 and not any("RAISED" in l for l in cx.lines)))
            if not good:
                print("  _plan_net_sends rxlog (%s): commands %r, logged %r" % (case, seq, logged)); ok = False
    finally:
        if held[0] is None:
            sys.modules.pop("benchctl", None)
        else:
            sys.modules["benchctl"] = held[0]
        B, time.sleep = held[1], held[2]
    return ok


def selftest():
    """The tsnet verdict on synthetic observations (each leg failing in turn must not PASS), the `rtc sync`
    parser on the firmware's own line shapes, and the TS_TRIM_MS mirror against timesync_policy.inc.c."""
    ok = True
    good = {"rej0": 3, "app0": 1, "resps0": 7,
            "c1": {"rej": 1, "off": 12, "since": 0},
            "step": {"applied_d": 1, "action": "ACCEPT", "off": TSNET_ADJ_MS + 18},
            "follow": {"resps_d": 1, "since": 0, "age": 4, "t_since_step": 20, "off": -9, "status": "SYNC R1 R-1A2B"},
            "c2": {"rej": 1, "off": 11, "since": 0},
            "host0": {"master": 0.4, "slave": 0.3}, "host": {"master": 90.5, "slave": 90.2}, "resps_at_step": 7}
    ok &= tsnet_verdict(good)[0] == "PASS"
    import copy
    o = copy.deepcopy(good); o["follow"]["off"] = 40; o["c2"]["off"] = 75      # each inside its bar, but they do not cancel
    if tsnet_verdict(o)[0] != "FAIL":
        print("  tsnet_verdict: views +40/+75 (each in its bar, not cancelling) should FAIL"); ok = False
    # the same two numbers when the slave's follow exchange was a TRIM: it APPLIED its +40, so the master's later
    # +75 is a view of the trimmed clock (inside VIEW_TOL: leg 5) — not a second view of the +40. PASS; IN-STEP still FAILs.
    o["follow"]["action"] = "TRIM"
    if tsnet_verdict(o)[0] != "PASS":
        print("  tsnet_verdict: +40 TRIMmed, then a master view of +75 (< VIEW_TOL) should PASS"); ok = False
    o["follow"]["action"] = "IN-STEP"
    if tsnet_verdict(o)[0] != "FAIL":
        print("  tsnet_verdict: +40 IN-STEP (nothing applied) / +75 must still FAIL (the views do not cancel)"); ok = False
    o["follow"]["action"] = "TRIM"; o["c2"]["off"] = 130
    if tsnet_verdict(o)[0] != "FAIL":
        print("  tsnet_verdict: a TRIM does not excuse a master view of +130 (>= VIEW_TOL)"); ok = False
    o = copy.deepcopy(good); o["c1"]["off"] = -75; o["c2"]["off"] = 19; o["follow"]["off"] = 40   # a real run's values
    if tsnet_verdict(o)[0] != "PASS":
        print("  tsnet_verdict: the measured -75 / +19 / +40 views must PASS (VIEW_TOL, not DB)"); ok = False
    def bad(path, val, want):
        o = copy.deepcopy(good); d = o
        for k in path[:-1]:
            d = d[k]
        d[path[-1]] = val
        return tsnet_verdict(o)[0] == want
    for path, val, want in ((("rej0",), None, "VOID"), (("app0",), None, "VOID"), (("resps0",), None, "VOID"),
                            (("c1", "off"), 400, "VOID"), (("c1", "off"), 100, "VOID"), (("c1", "since"), 2, "VOID"),
                            (("c1", "rej"), 0, "FAIL"), (("step", "applied_d"), 0, "FAIL"),
                            (("step", "off"), 400, "FAIL"), (("step", "action"), "CONFIRMING", "FAIL"),
                            (("follow", "resps_d"), 0, "FAIL"), (("follow", "since"), 1, "FAIL"),
                            (("follow", "age"), 60, "FAIL"),          # the estimate that CAUSED the step
                            (("follow", "status"), "SYNCING", "FAIL"),  # still waiting is not synced
                            (("follow", "off"), 90000, "FAIL"), (("follow", "off"), 50, "FAIL"),   # the SLAVE at DB
                            (("follow", "status"), "CONFIRMING", "FAIL"),
                            (("c2", "rej"), 0, "FAIL"), (("c2", "off"), 300, "FAIL"),
                            (("host", "slave"), 0.4, "FAIL"),         # the master was pulled back / slave never moved
                            (("host", "master"), None, "VOID"),        # an unread probe is VOID
                            (("host0", "slave"), None, "VOID"), (("resps_at_step",), None, "VOID"),
                            # unread legs VOID (not FAIL)
                            (("c1", "rej"), None, "VOID"), (("follow", "resps_d"), None, "VOID"),
                            (("follow", "since"), None, "VOID"), (("c2", "rej"), None, "VOID"),
                            (("c2", "since"), None, "VOID"), (("c2", "off"), None, "VOID"),
                            # no step and no ask READ is VOID; no step on read asks stays FAIL
                            (("step",), {"applied_d": 0, "read": 0}, "VOID"), (("step",), {"applied_d": 0, "read": 3}, "FAIL")):
        r = bad(path, val, want)
        if not r:
            print("  tsnet_verdict: %s=%r should be %s" % ("/".join(path), val, want))
        ok &= r
    t = ("  time: SYNC (master) rank=1\n  reqs=9 resps=7 served=2 bad=0 txfail=0 retries=1 noreply=0 joined=0 giveups=0\n"
         "  last: off=-31ms (cristian -40ms) rtt=812ms hold=20ms air req/resp=300/300ms excess=12ms\n"
         "  from idx=1 rank=0 MASTER -> IN-STEP\n  last is 4 s old; asks since=0 re-asks since=0\n"
         "  decisions: ACCEPT=1 IN-STEP=3 TRIM=5 REJ we-are-master=2\n  applied=1 UNAPPLIED(no fine rtc)=0 trimmed=5")
    p = _ts_parse(t)
    ok &= bool(p["read"] and p["off"] == -31 and p["action"] == "IN-STEP" and p["action"] in TS_IN_STEP and p["age"] == 4
               and p["since"] == 0 and p["resps"] == 7 and p["dec"].get("REJ we-are-master") == 2 and p["applied"] == 1
               and p["dec"].get("IN-STEP") == 3 and p["dec"].get("TRIM") == 5)   # trimmed= is not applied=
    ok &= _ts_parse("")["read"] is False and _ts_parse("")["resps"] is None
    # a reply cut short before `decisions:` is UNREAD for _rej (None), never REJ = 0
    cut = _ts_parse(t.split("  decisions:")[0])
    if not (cut["read"] and cut["dec"] is None and _rej(cut) is None):
        print("  _rej of a reply with no decisions: line = %r (want None)" % (_rej(cut),)); ok = False
    _src = open(os.path.abspath(__file__)).read()
    _ts = re.search(r"def _ts_state\(sid\):(.*?)\n    return d", _src, re.S)
    if not _ts or re.search(r'd\["dec"\]\s*=\s*d\["dec"\]\s*or', _ts.group(1)):
        print("  _ts_state normalises an unread decisions line to {} again"); ok = False
    _ta = re.search(r"def _phase_tsauto\(.*?\n(?=def |PING_DONE_S)", _src, re.S)
    _tb = _ta.group(0) if _ta else ""
    if not ("_master_ask(ctx, master, settle" in _tb and "TS_VIEW_TOL_MS" in _tb and "if bg0 is None:" in _tb
            and "or 0) - bg0" not in _tb):
        print("  tsauto lost the shared master ask / VIEW_TOL / the VOID on an unread background baseline"); ok = False
    fw = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "firmware")
    src = os.path.join(fw, "monitor", "src", "network", "timesync_policy.inc.c")
    # in the repo (firmware sources present) a MISSING source is a failure, not a silent skip; on the bench host
    # (recipes deployed without firmware sources) there is nothing to compare against
    if os.path.isdir(fw) and not os.path.exists(src):
        print("  TS_TRIM_MS mirror: %s is gone — the mirror check cannot run" % src); ok = False
    if os.path.exists(src):                              # the build host: the mirror is checked against THE source
        m = re.search(r"#define\s+TS_TRIM_MS\s+(\d+)", open(src).read())
        if not m or int(m.group(1)) != TS_TRIM_MS:
            print("  TS_TRIM_MS mirror %d != timesync_policy.inc.c %s" % (TS_TRIM_MS, m and m.group(1)))
            ok = False
    # _await_reply: the reply that lands on the 3rd read is the one returned; a reply that never lands returns at
    # the bound (no hang); an unread counter never counts as answered; and BOTH tsnet loops use it (the step loop read
    # once and scored the previous ask's decision)
    seq = [{"resps": 7, "since": 1, "action": "CONFIRMING"}, {"resps": 7, "since": 1, "action": "CONFIRMING"},
           {"resps": 8, "since": 0, "action": "ACCEPT"}, {"resps": 9, "since": 0, "action": "TRIM"}]
    it = iter(seq); clk = [0.0]
    got = _await_reply(lambda: next(it), 7, 30, sleep_fn=lambda d: clk.__setitem__(0, clk[0] + d), now_fn=lambda: clk[0])
    if got.get("action") != "ACCEPT" or got.get("answered") is not True:
        print("  _await_reply returned %r, want the ACCEPT that landed on read 3, answered" % (got,)); ok = False
    clk[0] = 0.0
    got = _await_reply(lambda: {"resps": 7, "since": 1}, 7, 30, sleep_fn=lambda d: clk.__setitem__(0, clk[0] + d),
                       now_fn=lambda: clk[0])
    if clk[0] < 30 or clk[0] > 36 or got.get("answered") is not False:
        print("  _await_reply did not return at its bound UNANSWERED (t=%s, %r)" % (clk[0], got)); ok = False
    clk[0] = 0.0
    got = _await_reply(lambda: {"resps": None, "since": 0}, 7, 30, sleep_fn=lambda d: clk.__setitem__(0, clk[0] + d),
                       now_fn=lambda: clk[0])
    if clk[0] < 30:
        print("  _await_reply took an unread responses counter as an answer"); ok = False
    class _L:
        def log(self, *_a): pass
    # pre-sync: out of step -> CONFIRMING, CONFIRMING, ACCEPT, TRIM; stops when in step and waits out TS_RATE
    seq2 = iter([{"resps": 1, "since": 0}, {"resps": 2, "since": 0, "action": "CONFIRMING", "off": 730},
                 {"resps": 2, "since": 0}, {"resps": 3, "since": 0, "action": "CONFIRMING", "off": 731},
                 {"resps": 3, "since": 0}, {"resps": 4, "since": 0, "action": "ACCEPT", "off": 729},
                 {"resps": 4, "since": 0}, {"resps": 5, "since": 0, "action": "TRIM", "off": 6}]
                + [{"resps": 5, "since": 0, "action": "TRIM", "off": 6}] * 20)
    clk2 = [0.0]; slept = []
    def _sl(d): slept.append(d); clk2[0] += d
    pr = _tsnet_presync(_L(), "x", 6, _ask=lambda: None, _state=lambda: next(seq2), _sleep=_sl, _now=lambda: clk2[0])
    if pr["asks"] != 4 or pr["action"] != "TRIM" or pr["accepted_at"] is None or not any(d > 40 for d in slept):
        print("  _tsnet_presync: %r (want 4 asks, TRIM, the rate-limit remainder waited)" % (pr,)); ok = False
    seq3 = iter([{"resps": 4, "since": 0}] + [{"resps": 4, "since": 1, "action": "ACCEPT", "off": -727}] * 15 +
                [{"resps": 4, "since": 0}, {"resps": 5, "since": 0, "action": "IN-STEP", "off": -8}] +
                [{"resps": 5, "since": 0, "action": "IN-STEP", "off": -8}] * 10)
    clk3 = [0.0]
    pr = _tsnet_presync(_L(), "x", 6, _ask=lambda: None, _state=lambda: next(seq3),
                        _sleep=lambda d: clk3.__setitem__(0, clk3[0] + d), _now=lambda: clk3[0])
    if pr["accepted_at"] is not None or pr["action"] != "IN-STEP":
        print("  _tsnet_presync: an UNANSWERED ask's stale ACCEPT was taken as a step (%r)" % (pr,)); ok = False
    pr = _tsnet_presync(_L(), "x", 6, _ask=lambda: None,
                        _state=iter([{"resps": i // 2, "since": 0, "action": "TRIM", "off": 3} for i in range(2, 40)]).__next__,
                        _sleep=lambda d: None, _now=lambda: 0.0)
    if pr["asks"] != 1:
        print("  _tsnet_presync: already in step should stop after ONE ask (got %r)" % (pr,)); ok = False
    # the OLD verdict name is not an in-step verdict: a build that still prints it is not this firmware
    pr = _tsnet_presync(_L(), "x", 6, _ask=lambda: None,
                        _state=iter([{"resps": i // 2, "since": 0, "action": "DEADBAND", "off": 3} for i in range(2, 40)]).__next__,
                        _sleep=lambda d: None, _now=lambda: 0.0)
    if pr["asks"] != TSNET_PRESYNC_ASKS:
        print("  _tsnet_presync: `DEADBAND` (the older verdict) was taken as in step (got %r)" % (pr,)); ok = False
    if os.path.exists(src):
        m = re.search(r"#define\s+TS_RATE_MS\s+(\d+)u?", open(src).read())
        if not m or TS_RATE_S != int(m.group(1)) // 1000 + 1:
            print("  TS_RATE_S mirror %d != timesync_policy.inc.c TS_RATE_MS %s / 1000 + 1" % (TS_RATE_S, m and m.group(1))); ok = False
    # the ask's own reply, on the firmware's own lines (timesync_wire.inc.c tsw_cmd), and the NOT RUN path.
    for reply, want in (("rtc sync: asking — KEYS THE PA\n  queued (Very Low first, one level up per unanswered try)\n> ", "queued"),
                        ("rtc sync: asking — KEYS THE PA\n  REFUSED — time sync needs DMR mode\n> ", "refused"),
                        ("rtc sync: asking — KEYS THE PA\n  FAILED (no seed)\n> ", "refused"),
                        ("", "unread"), (None, "unread")):
        if ts_req_verdict(reply) != want:
            print("  ts_req_verdict(%r) = %r, want %r" % (reply, ts_req_verdict(reply), want)); ok = False
    try:
        ts_req_check("R-x", "  REFUSED — time sync needs DMR mode\n> "); print("  ts_req_check: a REFUSED ask did not raise"); ok = False
    except AskRefused as e:
        if "needs DMR mode" not in str(e) or "R-x" not in str(e):
            print("  ts_req_check: the refusal must name the radio and its reason (%s)" % e); ok = False
    if ts_req_check("R-x", "") != "":
        print("  ts_req_check: an UNREAD reply is not a refusal — it must pass through"); ok = False
    # FAULT INJECTION: an FM radio through _run_phases must come back NOT RUN, never "no reply",
    # and the phase after it must still run. B is the lab module, absent on the build host: a stub stands in for it.
    global B
    class _FmB:
        TX_ID, RX_ID = "R-tx", "R-rx"
        @staticmethod
        def mon(sid, cmd, read_secs=8):
            return "rtc sync: asking — KEYS THE PA\n  REFUSED — time sync needs DMR mode\n> " if cmd == "rtc sync req" else ""
    logs = []
    class _LL:
        def log(self, msg): logs.append(msg)
    def _phase_fake_ts(c, st):
        _ts_req(_FmB.RX_ID); c.log("no reply within 30 s"); return False
    def _phase_fake_next(c, st):
        return True
    _B0, B = B, _FmB
    try:
        rc = _run_phases(_LL(), [_phase_fake_ts, _phase_fake_next], 0)
    except AskRefused as e:
        rc = "AskRefused escaped _run_phases (%s)" % e
    finally:
        B = _B0
    if not any("_phase_fake_ts NOT RUN" in l and "needs DMR mode" in l for l in logs) or \
            any("no reply" in l for l in logs) or not any("_phase_fake_next" in l for l in logs) or rc != 1:
        print("  _run_phases: an FM radio's refused ask must end the phase NOT RUN (named) and run the next (rc=%r): %r"
              % (rc, [l for l in logs if l][:6])); ok = False
    _tn = re.search(r"def _phase_tsnet\(.*?\n(?=def )", _src, re.S)
    if not _tn or _tn.group(0).count("_await_reply(") < 2:
        print("  _phase_tsnet: both the step loop and the follow loop must wait through _await_reply"); ok = False
    if not _tn or "_tsnet_presync(ctx, slave, settle)" not in _tn.group(0) or \
            _tn.group(0).find("_tsnet_presync(") > _tn.group(0).find('master_asks("control-first")'):
        print("  _phase_tsnet: the net must be brought into step (_tsnet_presync) BEFORE control-first"); ok = False
    # #146 S5e: the ping phase's quality line on transport v2's `ctl` (ctl_msg.inc.c: `hdrflag=` now sits on the rows: line)
    # and a v1 `ctl`; absent lines are None, never zeros. Then the phase itself: ONE `ctl` read per radio per side feeds
    # both the quality line and the transport line (R-M2), and the transport line is pairota's _ctl_delta (R-S5).
    v2ctl = ("ctl: rx ok=31 reject=2 (auth=2 len=0 replay=0 self=0 twin=0) dup=0 noseed=0 lastT=4\n  burst: parked=40 drop=0 "
             "trunc=0 notours=2 msgs=6\n  rows: ok=50 bad=4 dup=7 stray=1 tail=6 | msgs: done=6 rebuilt=2 fail=0 lost=1 | "
             "hdrs=9 retry=3 oldver=0 held=0/0 hdrflag=5 oldver-said=0 | shelf: rows=12 back=1 put=2 late=4\n")
    if _flagparse(v2ctl) != (5, 31, 2):
        print("  _flagparse: the v2 `ctl` misread: %r" % (_flagparse(v2ctl),)); ok = False
    v1ctl = ("ctl: rx ok=7 reject=1 (auth=1 air=1 len=0 replay=0 self=0 twin=0 reclaimed=0 stale=0 last idx=1 T=82 ctr=9 hw=0)"
             " ts-oow=0 dup=0 noseed=0 nospace=0 lastT=82\n  burst: parked=20 drop=0 trunc=0 notours=0 msgs=3\n  reasm: "
             "active=0 want=7 got=7 seen=0x00fe flag=0x0000 hdrs=3 stray=0 overrun=0 badhdr=0 hdrflag=1\n")   # v1.2.0's layout
    if _flagparse(v1ctl) != (1, 7, 1):
        print("  _flagparse: a v1.2.0 `ctl` misread: %r" % (_flagparse(v1ctl),)); ok = False
    if _flagparse("") is not None or _flagparse("ctl: rx ok=3 reject=0\n") is not None:
        print("  _flagparse: an unread or partial `ctl` must be None, never zeros"); ok = False
    rb = _rejparse(v2ctl + "  rejbuf[40] k=5 par=1: 50 00 02 00 78 56 34 12 0c" + " 00" * 31 + "\n")
    if rb != {"n": 40, "k": 5, "par": 1, "type": 0x50, "idx": 2, "ctr": 0x12345678, "plen": 12}:
        print("  _rejparse: the rejbuf header misread (LE idx/ctr): %r" % (rb,)); ok = False
    if _rejparse(v2ctl) is not None or _rejparse("  rejbuf[0] k=0 par=0:\n") is not None:
        print("  _rejparse: no rejbuf line, or one with no header bytes, must be None"); ok = False
    # #146 S5e: the receive log by sender — only the entries since the last read, missed ones counted, "(open)" excluded
    _h = os.path.dirname(os.path.abspath(__file__))            # joinota (the rxlog regexes) imports benchctl: give it
    for _p in (os.path.dirname(_h), os.path.join(os.path.dirname(os.path.dirname(_h)), "tools")):   # the repo layout
        if _p not in sys.path:
            sys.path.append(_p)
    # the first four entry lines are a REAL reply as the harness received it (20261208T160000Z-joinota joiner_rxlog.txt);
    # the MSG/LOST/(open) lines after them follow the same print (rxo_print), sender bytes changed
    rlx = ("rx log: 5 entries, recording\r\n"
           "-42.30 OVER 0.00s lc=0 slot=0 hdr=0 blk=0 bulk=0 flag=0 drop=0 cc=1 cl=0\r\n"
           "-36.28 MSG type=41 len=56 src=9c rows=7 par=0 -> ok hdr+0.44s\r\n"
           "-32.89 TX 0.76s type=ff bursts=6/6 key=152ms unkey=224ms rearm=40ms\r\n"
           "-26.56 MSG type=13 len=48 src=52 rows=6 par=1 -> refused hdr+0.38s\r\n"
           "-1.20 LOST got=1/2 src=85 seen=0000\r\n"
           "-0.30 (open) OVER 0.20s lc=3 slot=0 hdr=1 blk=2 bulk=0 flag=0 drop=0 cc=1 cl=0\r\n")
    try:
        r = _rxlog_new(rlx, 3)
        if not r or r[0] != 5 or len(r[1]) != 2 or r[2] != 0 or "src=52" not in r[1][0] or "LOST" not in r[1][1]:
            print("  _rxlog_new: entries 4-5 of 5 must be the two newest recorded lines, '(open)' excluded: %r" % (r,))
            ok = False
        r = _rxlog_new(rlx.replace("5 entries", "9 entries"), 0)
        if not r or len(r[1]) != 5 or r[2] != 4:
            print("  _rxlog_new: 9 new entries with 5 held -> 5 taken, 4 MISSED (never guessed): %r" % (r,)); ok = False
        r = _rxlog_new(rlx.replace("5 entries", "1 entries"), 65535)
        if not r or len(r[1]) != 2 or r[2] != 0:
            print("  _rxlog_new: the uint16 count wraps (65535 -> 1 = 2 new): %r" % (r,)); ok = False
        for args_, want in (((True, "n/a", "n/a"), "NO deaf-peer control ran"), ((True, True, True), "first and last"),
                            ((True, True, "n/a"), "once, the other was n/a"), ((False, True, True), "NOT DEMONSTRATED")):
            if want not in _ping_verdict(*args_) or (args_[1] == "n/a" and args_[2] == "n/a"
                                                     and "control said NO REPLY" in _ping_verdict(*args_)):
                print("  _ping_verdict%r must say %r: %r" % (args_, want, _ping_verdict(*args_)))
                ok = False
        if _rxlog_new(rlx.replace("-26.56 MSG", "-26.56s MSG"), 0) is not None:
            print("  _rxlog_new: an entry-like line the pattern did not take must read UNPARSED (None), never 'missed'")
            ok = False
        if _rxlog_new(rlx.replace("recording", "held (a pairing ended)"), 0) is not None or _rxlog_new("", 0) is not None:
            print("  _rxlog_new: a held or unread log must read None, never an empty tally"); ok = False
        r0 = _rxlog_new(rlx, 0)
        tl = _rxlog_tally(r0[1], {}) if r0 else "UNREAD/UNPARSED (the real reply's entries did not parse)"
        if tl != {0x9c: [1, 0, 0, 0], 0x52: [1, 1, 1, 0], 0x85: [0, 0, 0, 1]}:
            print("  _rxlog_tally: per sender [msgs, rebuilt, refused, lost] wrong: %r" % (tl,)); ok = False
    except ImportError as e:
        print("  rxlog: joinota (the rxlog regexes) did not import from the repo layout: %s" % e); ok = False
    _pp2 = re.search(r"def _phase_ping\(.*?\n(?=def )", _src, re.S)
    _loop = re.search(r"for i in range\(n\):(.*?)tally\[key\] = rs", _pp2.group(0), re.S) if _pp2 else None
    if not _pp2 or "ctl rxlog reset" not in _pp2.group(0) or _pp2.group(0).count("_rxlog_step(") != 1 \
            or not _loop or "_rxlog_step(" not in _loop.group(1):
        print("  _phase_ping: the receive log must be reset once and read after EVERY check"); ok = False
    # #144: four members answer one group PING — a check is its responder's reply, by net index, never the first listed
    rl = [("2", "R-x", "5744", "+91", "+99", "VLO"), ("0", "R-y", "1700", "+80", "+79", "LOW")]
    if _pick_reply(rl, 0) != (rl[1], [rl[0]]):
        print("  _pick_reply: the responder's reply must be picked by its index, not the list order: %r" % (_pick_reply(rl, 0),))
        ok = False
    if _pick_reply(rl, 1) != (None, rl) or _pick_reply([], 0) != (None, []):
        print("  _pick_reply: another member's reply must never stand in for the responder's"); ok = False
    if _pick_reply(rl, None) != (None, rl):
        print("  _pick_reply: an unread index attributes nothing"); ok = False
    _po = re.search(r"def _ping_once\(.*?\n(?=def )", _src, re.S)
    if not _po or "reps[0]" in _po.group(0) or "_pick_reply(reps, ridx)" not in _po.group(0):
        print("  _ping_once: the check must be scored through _pick_reply, never reps[0]"); ok = False
    _pp = re.search(r"def _phase_ping\(.*?\n(?=def )", _src, re.S)
    _pb = _pp.group(0) if _pp else ""
    if _pb.count("_ctl_text(") != 2 or "_flagstat(" in _pb or "B.mon(sid, \"ctl\"" in _pb:
        print("  _phase_ping: `ctl` must be read exactly once per side (_ctl_text), not again by _flagstat"); ok = False
    if _pb.count("ridx=nidx[") != 3:
        print("  _phase_ping: both controls and every check must name the responder's net index (ridx=nidx[...])"); ok = False
    if "PO._ctl_delta(c0[sid], c1[sid])" not in _pb:
        print("  _phase_ping: the transport line must be pairota's _ctl_delta over the SAME two snapshots"); ok = False
    # the bulk report parser on the firmware's own lines (ctl_bulk.inc.c): an armed park with its blob line, an unarmed
    # one without, and a reply that is not a bulk report at all must read as None (absence is not zero)
    armed = ("bulk rx: armed=1 hdr=8 hdrflag=0 hdrbad=0 parked=198 dup=190 crcbad=3 tail=8 moved=2 lone=1 conflict=0 flag=402 "
             "span_ms=9876\n  blob len=1584 seg0=63/63 seg1=63/63 seg2=63/63 seg3=9/9\n  units=198/198 missing=0 bad=0 complete=1\n")
    d = bulk_parse(armed)
    if not d or d["parked"] != 198 or d["got"] != 198 or d["want"] != 198 or d["complete"] != 1 or d["crcbad"] != 3 or \
            d["span"] != 9876 or d["moved"] != 2 or d["lone"] != 1 or d["tail"] != 8 or d["flag"] != 402:
        print("  bulk_parse: the armed report misread: %r" % (d,)); ok = False
    d = bulk_parse("bulk rx: armed=0 hdr=4 hdrflag=1 hdrbad=0 parked=0 dup=0 crcbad=0 tail=0 moved=0 lone=0 conflict=0 "
                   "flag=0 span_ms=0\n")
    if not d or d["armed"] != 0 or "got" in d or d["hdr"] != 4:
        print("  bulk_parse: the unarmed report misread: %r" % (d,)); ok = False
    d = bulk_parse(armed.replace("span_ms=9876\n", "span_ms=9876\n  armed park lacks 2 units [17,140]\n"))
    if not d or d.get("lack") != 2 or d.get("lacklist") != [17, 140]:
        print("  bulk_parse: #139 the missing-unit line misread: %r" % (d,)); ok = False
    d = bulk_parse(armed.replace("span_ms=9876\n", "span_ms=9876\n  armed park lacks 9 units [1,2,3,4,5,6,7,8,...]\n"))
    if not d or d.get("lack") != 9 or d.get("lacklist") != [1, 2, 3, 4, 5, 6, 7, 8]:
        print("  bulk_parse: #139 a truncated missing list misread: %r" % (d,)); ok = False
    # #160: the parity build's line — units of 230, complete by parity with data short, data= parsed; the old line has no data
    par = armed.replace("seg3=9/9", "seg3=30/41").replace("units=198/198 missing=0 bad=0 complete=1",
                                                          "units=219/230 missing=11 bad=0 complete=1 data=190/198")
    d = bulk_parse(par)
    if not d or d["got"] != 219 or d["want"] != 230 or d["complete"] != 1 or d.get("dgot") != 190 or d.get("dwant") != 198:
        print("  bulk_parse: #160 the parity report misread: %r" % (d,)); ok = False
    if "dgot" in (bulk_parse(armed) or {"dgot": 1}):
        print("  bulk_parse: #160 a report without data= must leave no 'dgot' (older firmware)"); ok = False
    if "lack" in (bulk_parse(armed) or {"lack": 1}):
        print("  bulk_parse: #139 no missing-unit line must leave no 'lack' (older firmware)"); ok = False
    if bulk_parse("ctl: unknown subcommand\n") is not None or bulk_parse(None) is not None:
        print("  bulk_parse: a non-report must be None, never zeros"); ok = False
    m = _BULK_TX.search("bulk tx: ok=1 over_ms=12345 key_ms=40 unkey_ms=120 rearm_ms=32 naks=+0 pl1=0x86 khz=440000")
    if not m or m.group(1) != "1" or m.group(7).lower() != "86" or m.group(8) != "440000":
        print("  _BULK_TX: the transmit line misread"); ok = False
    # len= (#145): a length the firmware refuses, or one that is not whole units, must be refused here — keying nothing
    for good, want in (("40", 40), ("1584", 1584), ("8", 8), ("1600", 1600)):
        if bulk_len(good) != want:
            print("  bulk_len: %r must read %d, got %r" % (good, want, bulk_len(good))); ok = False
    for bad in ("0", "7", "41", "1601", "1608", "x", "", None, "-8", "0x28"):
        if bulk_len(bad) is not None:
            print("  bulk_len: %r must be refused, got %r" % (bad, bulk_len(bad))); ok = False
    # the receive log's reader (#145): the open over counts (the block's last over is still open when read), TX and MSG
    # lines are not overs, and an unknown arm is refused
    rl = ("rx log: 4 entries, recording\n  -12.40 OVER 1.08s lc=12 slot=0 hdr=1 blk=7 bulk=0 flag=0 drop=0 cc=1 cl=1\n"
          "  -11.03 MSG type=50 len=70 src=9c blocks=7 flagged=0 -> pair hdr+0.38s\n"
          "  -9.80 TX 1.08s type=40 bursts=11/11 key=152ms unkey=224ms rearm=40ms\n"
          "  -3.07 (open) OVER 0.64s lc=2 slot=1 hdr=0 blk=1 bulk=0 flag=1 drop=0 cc=0 cl=1\n")
    ov = rxlog_overs(rl)
    if len(ov) != 2 or ov[0]["open"] or not ov[1]["open"] or (ov[0]["lc"], ov[0]["hdr"], ov[0]["blk"]) != (12, 1, 7) \
            or (ov[1]["lc"], ov[1]["slot"], ov[1]["flag"]) != (2, 1, 1) or len(_RXO_TX.findall(rl)) != 1:
        print("  rxlog_overs: misread the receive log: %r" % (ov,)); ok = False
    if rxlog_overs("ctl: unknown subcommand") or rxlog_overs(None):
        print("  rxlog_overs: a non-log must give no overs"); ok = False
    if rxctx_arms("idle,pair,pairlisten,listen,idle") is None or rxctx_arms("idle,aftertx,idle") is None \
            or rxctx_arms("idle,bogus") is not None or rxctx_arms("") is not None:
        print("  rxctx_arms: a known list must pass and an unknown arm must be refused"); ok = False
    # the master's own log from the 2026-12-07 09:01 join (abridged): it keyed 0.00 / 0.06 s after the joiner's REPLY
    jl = ("-334.84 OVER 14.01s lc=222 slot=0 hdr=5 blk=211 bulk=206 flag=140 drop=0 cc=1 cl=1\n"
          "-320.83 TX 1.21s type=50 bursts=13/13 key=152ms unkey=224ms rearm=32ms\n"
          "-318.20 OVER 13.44s lc=221 slot=0 hdr=5 blk=209 bulk=206 flag=138 drop=0 cc=1 cl=0\n"
          "-304.70 TX 1.21s type=50 bursts=13/13 key=160ms unkey=224ms rearm=32ms\n"
          "-303.42 TX 1.15s type=10 bursts=11/11 key=152ms unkey=224ms rearm=32ms\n"
          "-183.10 OVER 1.08s lc=12 slot=0 hdr=1 blk=5 bulk=0 flag=5 drop=0 cc=1 cl=1\n"
          "-180.41 TX 1.15s type=10 bursts=11/11 key=152ms unkey=224ms rearm=32ms\n")
    g = turnaround_gaps(jl)
    if g != [0.0, 0.06, 1.34]:   # -303.42 follows the -318.20 over by 1.34 s; -180.41 follows only a SHORT over: none
        print("  turnaround_gaps: misread the master's log: %r (want [0.0, 0.06, 1.34])" % (g,)); ok = False
    if turnaround_gaps("-10.00 TX 1.00s type=50 bursts=13/13") or turnaround_gaps(None):
        print("  turnaround_gaps: a TX with no long over before it must give nothing"); ok = False
    # #111: the edit test's restore target and its all-member verdict. A member's `plan show` as the console prints it (the
    # 2026-12-08 con_m3 capture: ranges unindented, the spans-bands note, the digest), then a #111 master holding a draft.
    two = ("plan v102.0  ch 17 own  slave T102  ranges=2  hopset N=3520  VALID  band=live\n"
           "[0] ON  400000..479960 kHz  @40000 Hz  x2000  UHF\n"
           "[1] ON  136000..173975 kHz  @25000 Hz  x1520  VHF\n"
           "Note: THIS PLAN SPANS VHF AND UHF. A hop between the bands re-bands in the gap between\n"
           "digest=d1e03241e9bee20e  (must MATCH on every radio in the net)  menu-row computes=2\n"
           "  loaded=3 rejected=0 savefail=0  store=nand  drafts-sent=4\n")
    orig = ("live", ((True, 400000, 40000, 2000), (True, 136000, 25000, 1520)))
    if plan_ranges(two) != orig:
        print("  plan_ranges: misread the two-band plan: %r" % (plan_ranges(two),)); ok = False
    drafted = (two.replace("v102.0", "v215.0").replace("slave", "MASTER")
               + "  DRAFT NOT SENT: draft-n=1 draft-N=8 band=overs — this radio hops the plan above until `plan push`\n"
               "  draft 0: ON  440000..440175 kHz  @25000 Hz  x8  UHF\n")
    if plan_ranges(drafted) != orig:
        print("  plan_ranges: a held draft must not be read as the live plan: %r" % (plan_ranges(drafted),)); ok = False
    if plan_ranges(two.replace("[1] ON  136000..173975 kHz  @25000 Hz  x1520  VHF\n", "")) is not None \
            or plan_ranges("plan: unknown") is not None or plan_ranges(None) is not None:
        print("  plan_ranges: a read missing a range (or no plan at all) must be None, never a shorter plan"); ok = False
    if plan_ranges(two.replace("[1] ON ", "[1] off").replace("band=live", "band=overs")) != \
            ("overs", ((True, 400000, 40000, 2000), (False, 136000, 25000, 1520))):
        print("  plan_ranges: an off range / band=overs misread"); ok = False
    if plan_restore_cmds(orig) != ["plan clear", "plan add 400000 40000 2000", "plan add 136000 25000 1520", "hop band live"]:
        print("  plan_restore_cmds: %r" % (plan_restore_cmds(orig),)); ok = False
    if plan_restore_cmds(("overs", ((False, 440000, 25000, 6),))) != ["plan clear", "plan add 440000 25000 6", "plan off 0",
                                                                     "hop band overs"]:
        print("  plan_restore_cmds: an off range must be switched off and band=overs set"); ok = False
    if plan_spec("400000/40000/2000,136000/25000/1520", "live") != orig or plan_spec_arg(orig) != "400000/40000/2000,136000/25000/1520":
        print("  plan_spec / plan_spec_arg: the two-band plan does not round-trip"); ok = False
    if plan_spec(plan_spec_arg(("overs", ((False, 440000, 25000, 6),))), "overs") != ("overs", ((False, 440000, 25000, 6),)):
        print("  plan_spec: an off range does not round-trip"); ok = False
    if any(plan_spec(r, b) is not None for r, b in (("400000/40000", "live"), ("400000/40000/2000/on", "live"),
                                                    ("400000/40000/0", "live"), ("", "live"), ("400000/40000/2000", "both"),
                                                    ("d400000/40000/2000", "live"))):
        print("  plan_spec: a malformed ranges= / band= must be refused"); ok = False
    # the restore's level schedule: the product's level first, Very Low among the rest, never the same level twice running
    sched = [plan_set_level(k) for k in range(1, PLAN_SET_SENDS + 1)]
    if sched[0] is not None:
        print("  plan_set_level: send 1 must go at the run's own level (Auto), got %r" % (sched[0],)); ok = False
    if "vlow" not in sched or PLAN_SET_SENDS < 3:
        print("  plan_set_level: the restore needs >= 3 sends with Very Low among them, got %r" % (sched,)); ok = False
    if not any(l in ("mid", "high", "turbo") for l in sched):
        print("  plan_set_level: no send above Auto's Low — a member too weak for Low is never reached: %r" % (sched,)); ok = False
    # the run's time sync: paused for the plan modes (background asks air on the Send to Net's channel), kept for the rest
    for wh, keep in (("plan", False), ("plannet", False), ("ts", True), ("tsnet", True), ("tsauto", True), ("all", True),
                     (None, True)):
        kt = KEEP_TIMESYNC   # read as benchctl reads it: a constant, or a function of the run's args
        got = bool(kt({} if wh is None else {"what": wh}) if callable(kt) else kt)
        if got != keep:
            print("  KEEP_TIMESYNC: what=%s must %s time sync, got keep=%s" % (wh, "keep" if keep else "pause", got)); ok = False
    if any(a == b for a, b in zip(sched, sched[1:])):
        print("  plan_set_level: two sends running at one level — a level-dependent loss defeats both: %r" % (sched,)); ok = False
    # plannet tape=1 (#171): armed before the sends, saved after them — on a normal return AND when they raise
    seen = []
    if taped_call(lambda: seen.append("arm"), lambda: seen.append("save"), lambda: seen.append("send") or 7) != 7 \
            or seen != ["arm", "send", "save"]:
        print("  taped_call: must arm, send, save in that order and return the sends' result (got %r)" % (seen,)); ok = False
    seen = []
    try:
        taped_call(lambda: seen.append("arm"), lambda: seen.append("save"), lambda: 1 // 0)
        print("  taped_call: an exception in the sends must propagate"); ok = False
    except ZeroDivisionError:
        pass
    if seen != ["arm", "save"]:
        print("  taped_call: the tape must be saved when the sends raise (got %r)" % (seen,)); ok = False
    # plannet tape= (#171): 1 = rx; a member list in its order; never tx (the master airs), no unknown or repeated tag
    tm = {"S1": "tx", "S2": "rx", "S3": "m2", "S4": "m3"}
    for spec, want in (("0", []), ("", []), ("1", ["S2"]), ("rx,m2", ["S2", "S3"]), ("m2", ["S3"]), ("m3, rx", ["S4", "S2"]),
                       ("tx", None), ("rx,tx", None), ("m9", None), ("m2,m2", None), ("yes", None)):
        if tape_members(spec, tm) != want:
            print("  tape_members(%r): want %r, got %r" % (spec, want, tape_members(spec, tm))); ok = False
    done, logged = [], []
    if each_logged(["a", "b", "c"], lambda i: done.append(i) if i != "b" else 1 // 0, lambda i, e: logged.append(i)) != 1 \
            or done != ["a", "c"] or logged != ["b"]:
        print("  each_logged: a raising item must be logged and the rest still run (done %r, logged %r)" % (done, logged))
        ok = False
    m4 = {"tx": two.replace("v102.0", "v217.1"), "rx": two.replace("v102.0", "v217.1"),
          "m2": two.replace("v102.0", "v217.1"), "m3": two.replace("v102.0", "v217.1")}
    if not plan_net_verdict(m4, orig)[0]:
        print("  plan_net_verdict: four members on the plan at one version must pass"); ok = False
    for why, mut in (("a member one version behind", {"m3": two.replace("v102.0", "v216.1")}),
                     ("a member on the test plan", {"m2": two.replace("v102.0", "v217.1").replace("[1] ON ", "[1] off")}),
                     ("the master still holding a draft", {"tx": drafted.replace("v215.0", "v217.1")}),
                     ("a member that did not answer", {"rx": ""})):
        if plan_net_verdict(dict(m4, **mut), orig)[0]:
            print("  plan_net_verdict: %s must FAIL" % why); ok = False
    if plan_net_verdict(m4, plan_spec("440000/25000/8", "live"))[0] or plan_net_verdict({}, orig)[0]:
        print("  plan_net_verdict: members agreeing on the WRONG plan (or no members) must FAIL"); ok = False
    # plan_sync / plan_sync_delta (#175): the sync line of a #175 build and of one before it; named= read on that line only
    sync_new = ("plan v278.1  ch 17 own  slave T277\r\n  sync: adv tx=0/rx=3  chunk tx=0/rx=4  applied=2 rejected=0"
                " other-net=1 named=1  pair-handover=0\r\n  rtc sync: applied=9 named=7\r\n")
    sync_old = sync_new.replace(" named=1", "")
    for t, want_ in ((sync_new, (3, 4, 2, 1)), (sync_old, (3, 4, 2, None)),
                     (sync_new.replace("chunk tx=0/rx=4  applied=2", "chunk tx=0/"), None),   # cut mid-line: no reading
                     ("", None), (None, None)):
        if plan_sync(t) != want_:
            print("  plan_sync(%r...): want %r, got %r" % ((t or "")[60:110], want_, plan_sync(t))); ok = False
    after = plan_sync(sync_new.replace("rx=4", "rx=5").replace("applied=2", "applied=3").replace("named=1", "named=2"))
    for b4, af, want_ in ((plan_sync(sync_new), after, "adv +0 chunk +1 applied +1 named +1"),
                          (plan_sync(sync_old), after, "adv +0 chunk +1 applied +1 named ?"),
                          (plan_sync(sync_new), plan_sync(sync_new), "adv +0 chunk +0 applied +0 named +0"),
                          (None, after, "unread"), (after, None, "unread")):
        if plan_sync_delta(b4, af) != want_:
            print("  plan_sync_delta: want %r, got %r" % (want_, plan_sync_delta(b4, af))); ok = False
    # _plan_net_sends with cap1= against a fake bench (#175): the cap lands on the master once, BEFORE send 1's push, and
    # its own cap is put back after that airing and before send 2's — also when the push raises; cap1=None never caps
    ok &= _cap1_sends_selftest(two)
    # #176: a send a member did not wholly hear (and only that) reads every radio's receive log, windowed to the send
    for b_, a_, want_m in (((4, 3, 0, 0), (5, 3, 0, 0), True), ((4, 3, 0, 0), (4, 4, 0, 0), True),
                           ((4, 3, 0, 0), (5, 4, 1, 0), False), (None, (5, 4, 1, 0), False), ((4, 3, 0, 0), None, False)):
        if plan_sync_missed(b_, a_) != want_m:
            print("  plan_sync_missed(%r, %r) != %r" % (b_, a_, want_m)); ok = False
    # #178: a member's plan after the edit's send — the same content, another plan, or unread (never HAS on a missing side)
    pm = "plan v3.2 ranges=1  hopset N=6 [on 440000 kHz +25000 Hz x6]  digest=1a2b3c4d\n"
    body_m = " ".join(PLAN_BODY.search(pm).group(1).split())
    for t_, bm_, want_s in ((pm, body_m, "HAS"), (pm.replace("N=6", "N=8").replace("x6", "x8"), body_m, "OTHER"),
                            (pm, None, "UNREAD"), ("", body_m, "UNREAD"), ("", None, "UNREAD"),
                            (pm.replace(" digest=", " "), body_m, "UNREAD")):
        if plan_member_state(t_, bm_) != want_s:
            print("  plan_member_state(%r, %r) != %r" % (t_[:40], bm_, want_s)); ok = False
    # #178: a radio's channel against TX's read either side of it — a dwell edge between the reads is never "apart"
    for f_, ta_, tb_, want_a in ((440000, 440000, 440000, False), (404320, 462640, 462640, True),
                                 (404320, 462640, 404320, None), (462640, 462640, 404320, None),
                                 (None, 440000, 440000, None), (440000, None, 440000, None), (440000, 440000, None, None)):
        if channel_apart(f_, ta_, tb_) is not want_a:
            print("  channel_apart(%r, %r, %r) is not %r" % (f_, ta_, tb_, want_a)); ok = False
    rl = ("rx log: 7 entries, recording\n  -30.10 OVER 1.40s lc=16 slot=0 hdr=1 blk=9 bulk=0 flag=0 drop=0 cc=1 cl=1\n"
          "  -9.86 OVER 0.06s lc=0 slot=0 hdr=0 blk=0 bulk=0 flag=0 drop=0 cc=1 cl=1\n"
          "  -12.00 TX 1.34s type=10 bursts=15/15 key=160ms unkey=224ms rearm=40ms\n"
          "  -8.00 OVER 1.15s lc=17 slot=0 hdr=0 blk=11 bulk=0 flag=3 drop=0 cc=1 cl=1\n"
          "  -7.50 MSG type=12 len=64 src=9c rows=11 par=1 -> ok hdr+0.32s pre\n"
          "  -0.50 (open) OVER 0.06s lc=0 slot=0 hdr=0 blk=0 bulk=0 flag=0 drop=0 cc=1 cl=0\n")
    want_w = ["-12.00 TX 1.34s type=10 bursts=15/15 key=160ms unkey=224ms rearm=40ms", "-9.86 blip 0.06s cc=1 cl=1",
              "-8.00 OVER 1.15s lc=17 hdr=0 blk=11 flag=3 cc=1 cl=1",
              "-7.50 MSG type=12 len=64 src=9c rows=11 par=1 -> ok hdr+0.32s pre", "-0.50 (open) blip 0.06s cc=1 cl=0"]
    for t_, secs, w_ in ((rl, 20.0, want_w), (rl, 0.4, []), ("plan show\n", 20.0, None), ("", 20.0, None)):
        if rxlog_window(t_, secs) != w_:
            print("  rxlog_window(%r…, %s) = %r" % (t_[:20], secs, rxlog_window(t_, secs))); ok = False
    ok &= _rxlog_sends_selftest(two)
    for v, want_ in ((None, (True, None)), ("", (True, None)), ("00", (True, 0)), ("0", (True, 0)), ("3f", (True, 0x3F)),
                     ("FF", (True, 0xFF)), ("100", (False, None)), ("x", (False, None)), ("d16", (False, None)),
                     ("-1", (False, None)), (" 0", (False, None))):
        if cap1_arg(v) != want_:
            print("  cap1_arg(%r): want %r, got %r" % (v, want_, cap1_arg(v))); ok = False
    print("ctlqual selftest:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else 0)
