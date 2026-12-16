#!/usr/bin/env python3
"""check_recipe_parsers — a recipe's regexes and the firmware's console output are a CONTRACT.

A firmware output change can silently break a recipe's parser. When the `rtc` command's output gains a fraction

    rtc = 1757000000 s              ->      rtc = 1757000000.123 s

a pattern that requires an `s` immediately after the digits matches NOTHING, and the recipe reports "could not read
`rtc` from both radios" — a firmware IMPROVEMENT presenting as a dead instrument, and nobody suspects the parser. A
producer changed, a consumer was not checked, and the tool points the reader at the radio instead of at one line of
regex.

TABLE-DRIVEN, so covering another recipe is data rather than a second copy of this file. Every entry names a recipe,
one of its compiled patterns, a sample of what the firmware actually prints, what the pattern must capture from it, and
the literal fragment the firmware must still emit. That last column is what makes this bidirectional: a check that only
proves the recipe parses a string this file made up would pass forever against a stale idea of the format.

WHAT IT ENFORCES
  1. The recipe's own pattern, extracted from the recipe file (not a copy), parses BOTH shapes the firmware emits — fine
     (with fraction) and coarse (without) — and yields the right numbers.
  2. The FIRMWARE still emits those shapes: rtc_hop.inc.c's cmd_rtc must still print the fraction the same way, and must
     still print the [FINE] / [WHOLE SECONDS ONLY] marker the recipe keys its resolution claim on. If the format moves
     again, this fails HERE rather than on the bench.

Testing only (1) would pass forever against a stale idea of the format; testing only (2) would not prove the recipe can
read it. The pair is the check.

WHAT INJECTION SHOWS. It catches a pattern that captures its NEIGHBOUR's number (TS_APP grabbing UNAPPLIED's), a pattern
pointed at the wrong field, a pattern that stops capturing a group, and the FIRMWARE renaming its own output. It does
NOT fire when TS_APP's \b is removed or PB_RX is loosened — and that is correct rather than a gap: the firmware prints
`applied=` BEFORE `UNAPPLIED(`, and `tx=` does not contain `rx=`, so both loosened patterns still return the right value
on the real output. Those guards are cheap insurance against a future reordering, not load-bearing today, and a gate
that failed them would be crying wolf about correct code.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
RECIPE = os.path.join(ROOT, "bench", "recipes", "rtcskew.py")
FIRMWARE = fwsrc.path("rtc_hop.inc.c")

# what the firmware prints today, both branches of cmd_rtc
FINE_OUT = ("rtc = 1757000000.123 s   slot(/30)=58566666\n"
            "  psc=32767 sub-off=0ms refused=0  [FINE]\n")
COARSE_OUT = ("rtc = 1757000000 s   slot(/30)=58566666\n"
              "  psc=0 sub-off=0ms refused=7  [WHOLE SECONDS ONLY]\n")

# a real `dmr2 rx` capture shape (qualify 20261002T092436Z, call 1): a false start, then the delivering
# segment, then the summary
FALSE_START = ("  [SLOT_FOUND -> deliver: 1a=02 (stock's delivering call sends only this)]\n"
               "  [call ended: PM=82 re-hunt  rx-delivered=0 rx-reinjected=0]\n"
               "  [call ended: PM=82 re-hunt  rx-delivered=132 rx-reinjected=127]\n"
               "  rx-delivered=132 rx-decoded=131 rx-reinjected=129 rx-dropped=0 listened=22042ms\n")

# AND NO BARE READER ANYWHERE. A table row only covers the patterns it names; most recipes read the count with an inline
# re.search. Any regex literal that captures `rx-delivered=(\d+)` must be anchored on the summary (followed by
# rx-decoded=) or name the per-segment line (re-hunt) on purpose.
BARE_DLV = re.compile(r'rx-delivered=\(\\d\+\)(?!\\s\+rx-decoded)')
def bare_delivered_readers():
    out = []
    dirs = [os.path.join(ROOT, "bench", "recipes"), os.path.join(ROOT, "bench"), HERE]
    for d in dirs:
        for fn in sorted(os.listdir(d)):
            if not fn.endswith(".py") or fn == os.path.basename(__file__):
                continue
            for i, ln in enumerate(open(os.path.join(d, fn), encoding="utf-8", errors="replace"), 1):
                code = ln.split("#", 1)[0]
                if BARE_DLV.search(code) and "re-hunt" not in code:
                    out.append("%s:%d" % (fn, i))
    return out

# ── the table: (recipe, pattern, sample console output, expected captures, firmware file, fragment)
#    `expected` of None means "must NOT match" — the negative cases are half the value.
CASES = [
 # the ONE seed check-value reader: the one-way `seedkcv=` and an older build's `seedcrc=`, both captured WITH their
 # kind (so builds either side never compare equal), from the firmware's own `cfg show` line
 ("_common.py", "SEEDID", "  LIVE: freq=440000kHz mode=DMR enc=AES cc=1 pwr=Low vlow=44 role=1 seedkcv=0x89ABCDEF\n",
  ("kcv", "89ABCDEF"), "radio_cfg.inc.c", 'puts_(" seedkcv="); puthex32(seed_kcv(g_hseed));'),
 ("_common.py", "SEEDID", "seed restored from flash  seedkcv=0x0123ABCD\n", ("kcv", "0123ABCD"),
  "radio_cfg.inc.c", 'puts_("seed restored from flash  seedkcv="); puthex32(seed_kcv(g_hseed));'),
 ("_common.py", "SEEDID", "  LIVE: freq=440000kHz mode=DMR enc=AES cc=1 pwr=0 keyid=1 seedcrc=0x40c10040\n", ("crc", "40c10040"),
  "radio_cfg.inc.c", 'if(rc_seed_ok(f)){ puts_(" seedkcv="); puthex32(seed_kcv(f->seed)); }'),
 # painterlock counts NEW E-0501 entries by their timestamp (the ring is 16 deep; a line count stays flat once full)
 ("painterlock.py", "FAULT_LINE", "faults this session: 3   last=E-0501\n  newest first:   when        code    context   errcode  meaning  <- caller\n"
  "    123456ms  E-0501  2c/00  0x00     PA ran past the key-down cap\n", ("123456", "0501"),
  "devcheck.inc.c", 'puts_("ms  E-"'),
 # joinota proves the inviter's v3 over counter unchanged across a join: it reads `dmr2 role` (v3lease_store's print)
 ("joinota.py", "OVER_RE", "dmr2 role = 0 (v3 IV_0 bit31) assigned=yes refused=0 over=3825 lease-hi=3840 lease-fail=0\n",
  ("3825", "3840"),
  "v3lease_store.inc.c", 'puts_(" over="); putdec(g_v3ctr.over); puts_(" lease-hi=");'),
 # #114: where a join filed the net's plan — the sync line's counter and each channel's plan line (version, own/base,
 # ranges, hopset size: a plan's identity across a join; its digest is keyed by the key the join changes)
 ("joinota.py", "FILED_RE", "  sync: adv tx=0/rx=1  chunk tx=0/rx=1  applied=1 rejected=0 other-net=0  pair-handover=0 filed-other=1\n",
  ("1",),
  "bandplan_wire.inc.c", 'puts_(" filed-other="); putdec(g_bpw_filed_other);'),
 ("joinota.py", "PLAN_SIG", "plan v21.1  ch 17 own  MASTER T21  ranges=2  hopset N=3520  VALID  band=live\n",
  ("21", "1", "own", "2", "3520"),
  "bandplan_store.inc.c", 'puts_("  ranges="); putdec(g_bp.n);'),
 # the ARQ ramp phase reads the sender's/receiver's ARQ counters and the data-key history (one code/APC/type token per
 # over); a stale history pattern made every ARQ arm read "a radio did not answer" while both radios answered
 # #111: the plan phase proves a paired master's edit is held as a DRAFT until `plan push`, and counts it sent after
 ("ctlqual.py", "PLAN_DRAFT", "  DRAFT NOT SENT: draft-n=1 draft-N=6 band=live — this radio hops the plan above until\n",
  ("1", "6"),
  "bandplan_store.inc.c", 'puts_("  DRAFT NOT SENT: draft-n="); putdec(d->n); puts_(" draft-N="); putdec(on);'),
 ("_common.py", "PLAN_DRAFT_HELD", "  DRAFT NOT SENT: draft-n=2 draft-N=2 band=live — this radio hops the plan above until\n",
  ("2",),
  "bandplan_store.inc.c", 'puts_("  DRAFT NOT SENT: draft-n="); putdec(d->n);'),
 ("ctlqual.py", "PLAN_DSENT", "  store: saves=3 loaded=1 rejected=0 savefail=0  store=nand  drafts-sent=2\n", ("2",),
  "bandplan_store.inc.c", 'puts_("  store=nand  drafts-sent="); putdec(g_bp_drafts_sent);'),
 ("ctlqual.py", "ARQ_RE", "  arq: sent=3 acked=2 resends=1 failed=0 pending=0 left=0 ho-refused=0\n", ("3", "2", "1", "0"),
  "ctl_msg.inc.c",      'puts_("\\n  arq: sent="'),
 ("ctlqual.py", "DKEY_HIST", "  history (code dec/APC dec/type hex, oldest first, of 5 since boot): 1/71/40 2/80/40\n",
  ("5", " 1/71/40 2/80/40"),
  "ctl_msg.inc.c",      'puts_("  history (code dec/APC dec/type hex, oldest first, of "'),
 ("ctlqual.py", "CTL_OK",  "ctl: rx ok=5 reject=0 noseed=0 nospace=0 lastT=3\n", ("5",),
  "ctl_msg.inc.c",      'puts_("ctl: rx ok="'),
 ("ctlqual.py", "CTL_REJ", "ctl: rx ok=5 reject=2 noseed=0 nospace=0 lastT=3\n", ("2",),
  "ctl_msg.inc.c",      'puts_(" reject="'),
 ("ctlqual.py", "PB_N",    "pb roster 3/32  present=2  heard=41\n", ("3",),
  "phonebook.inc.c",    'puts_("pb roster "'),
 ("ctlqual.py", "PB_RX",   "  adverts tx=1 rx=4 bad=0 full=0\n", ("4",),
  "phonebook.inc.c",    'puts_("\\n  adverts tx="'),
 ("ctlqual.py", "TS_SRV",  "time sync: on  stratum=3 agree=1\n  reqs=1 resps=1 served=2 bad=0 txfail=0\n",
  ("2",), "timesync_wire.inc.c", 'puts_(" served="'),
 # THE ONE WORTH THE TABLE ENTRY. " UNAPPLIED(no fine rtc)=" sits immediately beside " applied=", so a loose pattern
 # captures the wrong number — the substring-for-token trap. Both are asserted against the SAME sample so a confusion
 # between them cannot pass.
 ("ctlqual.py", "TS_RESP", "time sync: on  stratum=3 agree=1\n  reqs=1 resps=4 served=2 bad=0 txfail=0\n",
  ("4",), "timesync_wire.inc.c", 'puts_(" resps="'),
 ("ctlqual.py", "TS_BAD",  "time sync: on  stratum=3 agree=1\n  reqs=1 resps=4 served=2 bad=5 txfail=0\n",
  ("5",), "timesync_wire.inc.c", 'puts_(" bad="'),
 ("ctlqual.py", "TS_APP",  "  applied=7 UNAPPLIED(no fine rtc)=0\n", ("7",),
  "timesync_wire.inc.c", 'puts_("\\n  applied="'),
 ("ctlqual.py", "TS_UNAP", "  applied=7 UNAPPLIED(no fine rtc)=3\n", ("3",),
  "timesync_wire.inc.c", 'puts_(" UNAPPLIED(no fine rtc)="'),
 # Radio Check — `ctl ping show` (ping_wire.inc.c png_cmd). A NAME WITH A SPACE is the hard case.
 ("ctlqual.py", "PNG_STATE", "radio check: DONE  replies=1 of=1 step=MID\n", ("DONE", "1", "1", "MID"),
  "ping_wire.inc.c",    'puts_(" step="'),
 ("ctlqual.py", "PNG_REPLY", "  idx=1 name=BASE TWO rtt_ms=2140 we_rel=+22 they_rel=-3 level=LOW\n",   # dB above the cal anchor, signed
  ("1", "BASE TWO", "2140", "+22", "-3", "LOW"), "ping_wire.inc.c", 'puts_(" level="'),
 ("ctlqual.py", "PNG_PRX",   "  reqs=0 pings_tx=0 pings_rx=3 replies_tx=3 replies_ok=0 bad=0 late=0 txfail=0\n", ("3",),
  "ping_wire.inc.c",    'puts_(" pings_rx="'),
 ("ctlqual.py", "PNG_PTX",   "  reqs=0 pings_tx=0 pings_rx=3 replies_tx=2 replies_ok=0 bad=0 late=0 txfail=0\n", ("2",),
  "ping_wire.inc.c",    'puts_(" replies_tx="'),
 ("ctlqual.py", "CALL_PH", "call: IN-RING  peer=34  peer-dmrid=2340102\n", ("IN-RING",),
  "call_wire.inc.c",    'puts_("call: "'),
 ("ctlqual.py", "ADDR",    "  addressed: private=6 group=1\n", ("6", "1"),
  "call_wire.inc.c",    'puts_("\\n  addressed: private="'),
 # walkie's per-call instrument. The boundary line carries SINCE-BOOT totals the recipe differences per call; the two
 # numbers sit side by side, so each is asserted from the same sample (the neighbour-capture trap again).
 ("walkie.py", "CALL_END", "  [call ended: PM=82 re-hunt  rx-delivered=341 rx-reinjected=305]\n",
  ("341", "305"), "mode_dmr.inc.c", 'puts_("  [call ended: PM=82 re-hunt  rx-delivered="'),
 # fhrejoin names the RX's call segments on the burst-FH control's line (segments_note: context, not the verdict), each
 # with its own decrypt figures; a clear call's segment (no decrypt=) must not match, and the pattern never reaches into
 # the next line.
 ("fhrejoin.py", "SEG", "  [call ended: PM=82 re-hunt  rx-delivered=100 rx-reinjected=99 decrypt=300/300 synced=1]\n",
  ("100", "300", "300", "1"), "mode_dmr.inc.c", 'puts_(" decrypt="); putdec(g_vrx.matched); putc_(\'/\'); putdec(g_vrx.sf_total);'),
 ("fhrejoin.py", "SEG", "  [call ended: PM=82 re-hunt  rx-delivered=341 rx-reinjected=305]\n  decrypt=5/9 synced=1\n", None,
  "mode_dmr.inc.c", 'puts_(" synced="); putdec(g_vrx.v3_locked); }'),
 # #173: fhrejoin judges burst FH's rendezvous on the RX's later-visit bursts, read off the `hop burst` counter line ONLY
 # (a build before #173 has no field there: None, never another line's number).
 ("fhrejoin.py", "BFH_RVL", "  since boot: tx-hops=751 rx-hops=752 fw-hops=0 fail=3 rx-lat-max-us=812 rv-later=61\n"
  "  free-wheel: gaps bridged, bursts lost: 1:0\n", ("61",), "mode_dmr.inc.c", 'puts_(" rv-later="); putdec(g_bfh_rv_later);'),
 ("fhrejoin.py", "BFH_RVL", "  since boot: tx-hops=751 rx-hops=752 fail=3\n  note: rv-later=5\n", None,
  "mode_dmr.inc.c", 'puts_("\\n  since boot: tx-hops="); putdec(g_bfh_tx_hops);'),
 ("walkie.py", "CALL_END", "  [call ended: PM=82 re-hunt]\n", None,
  # (the bare `puts_(" rx-reinjected=")` also appears in the listen's epilogue, so a rename of the
  #  BOUNDARY line alone slipped past it on injection — anchor on what follows it there alone: the call's decrypt
  #  verdict, in its one printer dmr_rx_call_end_line.)
  "mode_dmr.inc.c", 'puts_(" rx-reinjected="); putdec(g_dmr_rxreinj);\n    if(g_arm_ctx.enc){ puts_(" decrypt=");'),
 # pin the CLOSING paren, not just the prefix: a row whose fragment is the prefix alone passes while the firmware prints
 # `ms COLD)` and the recipe's `ms\)` matches nothing.
 ("walkie.py", "REARM",    "  (re-arm 38 ms) tail/full so far 4/0\n", ("38",),
  "mode_dmr.inc.c", 'puts_(" ms) tail/full so far ")'),
 ("walkie.py", "OVER",     "\n  ── PTT pressed -> TX over #3 ──\n", ("3",),
  "mode_dmr.inc.c", 'puts_("\\n  ── PTT pressed -> TX over #")'),
 # the audio-gate instrument's per-over snapshot line (walktrace parses it).
 ("walktrace.py", "SNAP", "  walkone snap=cold  gpio PA7=0 PE3=1", ("cold", "gpio PA7=0 PE3=1"),
  "mode_dmr.inc.c", 'puts_("  walkone snap=")'),
 # THE `dmr2 rx` EPILOGUE. ~20 live recipes scrape it; a rename would make them read zeros (or INVALID) with nothing
 # failing. Every compiled consumer pattern below is asserted against the firmware's own print order, from one sample
 # line each.
 ("_common.py",    "SUB",      "\n  rx-delivered=312 rx-decoded=298 rx-reinjected=298 rx-dropped=0 listened=15000ms\n",
  ("312",), "mode_dmr.inc.c", 'puts_("\\n  rx-delivered=")'),
 # A FALSE START COMES FIRST. A call with two SLOT_FOUND segments prints a per-segment "[call ended: ... rx-delivered=0
 # ...]" BEFORE the summary; a first-match parser reads that 0 and scores healthy calls VOID. Every delivered-count
 # reader must take the SUMMARY's number.
 ("_common.py",    "SUB",      FALSE_START, ("132",), "mode_dmr.inc.c", 'puts_("\\n  rx-delivered=")'),
 ("_common.py",    "RX_SUM",   FALSE_START, ("132", "131"), "mode_dmr.inc.c", 'puts_(" rx-decoded=");       putdec(g_dmr_rxdec);'),
 ("e2evoice.py",   "DELIV",    FALSE_START, ("132", "131"), "mode_dmr.inc.c", 'puts_("\\n  rx-delivered=")'),
 ("e2evoice.py",   "DELIV",    "\n  rx-delivered=312 rx-decoded=298 rx-reinjected=298 rx-dropped=0 listened=15000ms\n",
  ("312", "298"), "mode_dmr.inc.c", 'puts_(" rx-decoded=");       putdec(g_dmr_rxdec);'),
 ("fhrejoin.py",   "DELIV",    "\n  rx-delivered=312 rx-decoded=298 rx-reinjected=298\n",
  ("312", "298"), "mode_dmr.inc.c", 'puts_("\\n  rx-delivered=")'),
 ("e2evoice.py",   "DECRYPT",  "  decrypt: matched=168 muted=12 of 180 synced=0 resyncs=1 desyncs=2 reacq=0 freewheel=3 locks=1\n",
  ("168", "12", "180", "0", "1", "2"), "mode_dmr.inc.c", 'puts_("  decrypt: matched=")'),
 ("txtransport.py", "TRANSPORT", "  transport: sf=180 exact=170 drop=2 dup=1 reorder=0 foreign=0 byteerr=7\n",
  ("180", "170", "2", "1", "0", "0", "7"), "mode_dmr.inc.c", 'puts_("  transport: sf=")'),
 ("txtransport.py", "KP",       "  decrypt-correct: kp_ok=171 of 180 sub-frames (bytes0-4 exact)   survivor-bytes=880 of 900\n",
  ("171", "180", "880", "900"), "mode_dmr.inc.c", 'puts_("  decrypt-correct: kp_ok=")'),
 ("txtransport.py", "ACQUIRE",  "    acquire: pi_anchors=1 pi_gaveup=0 pi_phase=15 held_rec=9 held_drop=3 oq_overflow=0 first_sync=13\n",
  ("1", "0"), "mode_dmr.inc.c", 'puts_("    acquire: pi_anchors=")'),
 ("fhrejoin.py",   "NOLOCK",   "    PLL: nolock=1 of 17 hop(s)  lock_us(worst-locked)=90\n",
  ("1", "17"), "mode_dmr.inc.c", 'puts_("    PLL: nolock=")'),
 # pairota's plan reader. `ch N own|base` sits between the version and the role, so the older
 # `v(\d+)\.(\d+)\s+(MASTER|slave)` matches nothing — and its re.S keeps it out of the extractor, so it needs this row.
 # Both roles and both kinds of plan, and the range line the recipe's net check compares.
 ("pairota.py",    "PLAN_RE",  "plan v8.1  ch 17 base  slave T8  ranges=2  hopset N=3520  VALID\n",
  ("8", "1", "slave", "3520"), "bandplan_store.inc.c", 'puts_(g_bpc_own ? " own" : " base");'),
 ("pairota.py",    "PLAN_RE",  "plan v55.3  ch 9 own  MASTER T55  ranges=1  hopset N=2000  VALID\n",
  ("55", "3", "MASTER", "2000"), "bandplan_store.inc.c", 'puts_(g_ms.is_master ? "  MASTER T" : "  slave T");'),
 ("pairota.py",    "RANGE_RE", "  [0] ON  400000..479960 kHz  @40000 Hz  x2000  UHF\n",
  ("ON", "400000", "479960", "40000", "2000"), "bandplan_store.inc.c", 'puts_(" Hz  x"); putdec(p->r[i].count);'),
 # a master's unsent DRAFT (#111) prints its ranges after the live plan's, as `draft i:` — RANGE_RE must not read one as a
 # live range (it is unanchored, so a bracketed `draft[0]` would have matched)
 ("pairota.py",    "RANGE_RE", "  draft 0: ON  400000..479960 kHz  @40000 Hz  x2000  UHF\n",
  None, "bandplan_store.inc.c", 'puts_("  draft "); putdec(i); puts_(": ");'),
 # the pairing's receive log (#145/#165), which `pair` and `ctl rxlog` print (ctl_msg.inc.c rxo_print): its head, one
 # message with its verdict (joinota's parser, which pairota's rxlog_line reuses), and one over — closed and still open
 # — whose header / block / key-blob counts pairota sums. The fragments pin the field ORDER the patterns depend on.
("joinota.py",    "RXLOG_HEAD", "rx log: 5 entries, held (a pairing ended)\n",
  ("5", "held"), "ctl_msg.inc.c", 'puts_(rxo_on() ? "recording" : "held (a pairing ended)");'),
("joinota.py",    "RXLOG_MSG", "  -38.40 MSG type=50 len=63 src=9c rows=8 par=1 -> pair hdr+0.32s\n",
  ("50", "63", "9c", "8", "1", "pair"), "ctl_msg.inc.c",
  'puts_("MSG type="); puthex(v[0], 2); puts_(" len="); putdec(v[1]); puts_(" src="); puthex(v[2], 2);'),
("pairota.py",    "RXLOG_OVER", "  -40.12 OVER 15.80s lc=2 slot=3 hdr=1 blk=12 bulk=230 flag=0 drop=0 cc=0 cl=0\n",
  ("1", "12", "230"), "ctl_msg.inc.c", '{ "lc", "slot", "hdr", "blk", "bulk", "flag", "drop", "cc", "cl" };'),
("pairota.py",    "RXLOG_OVER", "  -1.20 (open) OVER 0.64s lc=1 slot=1 hdr=1 blk=4 bulk=0 flag=0 drop=0 cc=0 cl=0\n",
  ("1", "4", "0"), "ctl_msg.inc.c", 'puts_(" (open) ");'),
("pairota.py",    "RXLOG_OVER", "bulk rx: armed=2 hdr=3 hdrflag=0 hdrbad=0 parked=197 dup=489 crcbad=8\n",
  None, "ctl_bulk.inc.c", 'puts_(" hdr="); putdec(b->hdr);'),
# ctlqual plannet's per-send window on the same log (#176): an entry's age, (open), kind and the rest of its line. The age
# prints as whole.two-digit centiseconds (rxo_put_s) — the window filter reads it as a number, so its shape is pinned.
("ctlqual.py",    "RXO_ENTRY", "  -7.50 MSG type=12 len=64 src=9c rows=11 par=1 -> ok hdr+0.32s pre\n",
  ("7", "50", "MSG", "type=12 len=64 src=9c rows=11 par=1 -> ok hdr+0.32s pre"), "ctl_msg.inc.c",
  "uint32_t c = ms % 1000u / 10u; if (c < 10u) putc_('0');"),
("ctlqual.py",    "RXO_ENTRY", "  -0.50 (open) OVER 0.06s lc=0 slot=0 hdr=0 blk=0 bulk=0 flag=0 drop=0 cc=1 cl=0\n",
  ("0", "50", "(open) ", "OVER", "0.06s lc=0 slot=0 hdr=0 blk=0 bulk=0 flag=0 drop=0 cc=1 cl=0"), "ctl_msg.inc.c",
  'puts_(" (open) ");'),
("ctlqual.py",    "RXO_ENTRY", "  -12.00 TX 1.34s type=10 bursts=15/15 key=160ms unkey=224ms rearm=40ms\n",
  ("12", "00", "TX", "1.34s type=10 bursts=15/15 key=160ms unkey=224ms rearm=40ms"), "ctl_msg.inc.c",
  'puts_("TX "); rxo_put_s('),
# a line that opens with a kind word but carries no age is not an entry: the window filter needs the age (rf.inc.c's `rf`)
("ctlqual.py",    "RXO_ENTRY", "  TX keyed with NO CARRIER = 0\n", None, "rf.inc.c", 'puts_("\\n  TX keyed with NO CARRIER = ");'),
 # joinota's readers: the registry (`plan net`), the identity (`cfg show` NET, a granted one and a pair's), the invite's code
 ("joinota.py",    "NET_HEAD", "net: members=3 next=18 kcv=0x0A1B2C3D invite: ready\n",
  ("3", "18", "0A1B2C3D", "ready"), "net_reg.inc.c", 'puts_(" invite: "); puts_(nreg_why_text(nreg_invite_why()));'),
 ("joinota.py",    "NET_HEAD", "net: members=1 next=2 kcv=0x00000001 PEER-UNKNOWN invite: the other member's DMR ID is not known yet\n",
  ("1", "2", "00000001", " PEER-UNKNOWN", "the other member's DMR ID is not known yet"), "net_reg.inc.c", 'puts_(g_nreg_peer ? " PEER-UNKNOWN" : "");'),
 ("joinota.py",    "NID_RE",   "  NET: idx=18 (granted) dmrid=2310505 (frozen while this key is held; `cfg wipe` lifts it) derived=0\n",
  ("18", "granted", "2310505"), "net_ident.inc.c", 'puts_(g_nid.granted ? " (granted)" : " (the role)");'),
 ("joinota.py",    "NID_RE",   "  NET: idx=1 (the role) dmrid=2310202 (frozen while this key is held; `cfg wipe` lifts it) derived=0\n",
  ("1", "the role", "2310202"), "net_ident.inc.c", 'puts_(" dmrid="); putdec(g_nid.dmr_id);'),
 ("joinota.py",    "INVITE",   "INVITE CODE: 123456\n  the joiner receives THIS net's key\n",
  ("123456",), "pair_wire.inc.c", 'puts_(join ? "INVITE CODE: " : "PAIRING CODE: ");'),
 # #155 the registry pages a master gave a joiner; #156 the master's roster across a join (`pb`)
 ("joinota.py",    "NET_TOJ",  "  pages tx=5/rx=0 bad=0 to-joiner=1 (owed) merged=0 full=0 conflicts=0\n",
  ("1",), "net_reg.inc.c", 'puts_(" to-joiner="); putdec(g_nreg_pg_txj);'),
 ("joinota.py",    "PB_HEAD",  "pb roster 3/32  present=2  heard=41  learned=3\n",
  ("3",), "phonebook.inc.c", 'puts_("pb roster "); putdec(pb_count());'),
 ("joinota.py",    "PB_ROW",   "  idx 13  HERE  id 16757381  rssi -3dB  R-BBBB  [stored]\n",
  ("13", "16757381"), "phonebook.inc.c", 'puts_(e->present ? "  HERE " : "  gone ");'),
 ("joinota.py",    "PB_ROW",   "  idx 4  gone  id --  rssi +0dB  idx 4\n",
  ("4", "--"), "phonebook.inc.c", 'if (e->dmr_id) putdec(e->dmr_id); else puts_("--");'),
 # vbert's slot-in-the-burst line: 12 counts (clean, bit-err, unmatched, muted for slots 0, 1, 2)
 ("vbert.py",      "SLOT",     "vbert slot: 10 2 0 5 11 3 1 0 12 0 0 0\n",
  (" 10 2 0 5 11 3 1 0 12 0 0 0",), "mode_dmr.inc.c", 'puts_("\\nvbert slot:");'),
 # the flash recipe says a FAULT BUILD landed; `id` read as one space-joined line (the recipe joins it)
 ("flash.py",      "FAULT_RE", "build 9a93e79c (20261121.1200Z) <- flashed image; VERIFY this matches after every dfu install "
  "FAULT BUILD (an R-C3 A/B arm, NOT a release): PTT_FAULT_PERMIT_PER_PRESS IDCODE 0x10036414 flashKB 1024",
  ("PTT_FAULT_PERMIT_PER_PRESS",), "cmd_sys.inc.c", 'puts_("FAULT BUILD (an R-C3 A/B arm, NOT a release): "); puts_(BUILD_FAULTS);'),
 ("flash.py",      "FAULT_RE", "build 9a93e79c (20261121.1200Z) <- flashed image; VERIFY this matches after every dfu install "
  "IDCODE 0x10036414 flashKB 1024", None,
  "cmd_sys.inc.c", 'puts_("FAULT BUILD (an R-C3 A/B arm, NOT a release): "); puts_(BUILD_FAULTS);'),
]

def recipe_patterns(path=None):
    """Every `NAME = re.compile(...)` in a recipe, compiled from ITS OWN SOURCE — never a copy. Generic: hardcoding one
    recipe's names would make it silently useless as the table gains recipes ("no compiled X pattern found" for
    patterns that are right there)."""
    src = open(path or RECIPE, encoding="utf-8").read()
    out = {}
    for m in re.finditer(r'^([A-Z][A-Z0-9_]*)\s*=\s*re\.compile\((r?"(?:[^"\\]|\\.)*")\)', src, re.M):
        try:
            out[m.group(1)] = re.compile(eval(m.group(2)))
        except re.error:
            pass
    return out

def main():
    fails = []
    pats = recipe_patterns()
    for n in ("RTC", "FINE"):
        if n not in pats:
            fails.append("rtcskew.py: could not find a compiled %s pattern to test" % n)
    if fails:
        for f in fails: print("FAIL: " + f)
        return 1
    RTC, FINE = pats["RTC"], pats["FINE"]

    # (1) the recipe parses both shapes
    m = RTC.search(FINE_OUT)
    if not m:
        fails.append("the FINE output ('rtc = 1757000000.123 s') does not match — this is the exact "
                     "defect: a fraction after the seconds and the pattern demands 's' right after")
    else:
        if m.group(1) != "1757000000":
            fails.append("FINE: seconds parsed as %r, want '1757000000'" % m.group(1))
        if m.group(2) != "123":
            fails.append("FINE: the FRACTION must be CAPTURED, got %r — parsing the seconds and "
                         "discarding the ms would silently throw away the whole point of the fine reader"
                         % (m.group(2),))
    m = RTC.search(COARSE_OUT)
    if not m:
        fails.append("the COARSE output ('rtc = 1757000000 s') no longer matches — a radio with no "
                     "fine clock must still be readable")
    elif m.group(1) != "1757000000" or m.group(2) is not None:
        fails.append("COARSE: parsed %r/%r, want '1757000000'/None" % (m.group(1), m.group(2)))

    if not FINE.search(FINE_OUT):
        fails.append("the [FINE] marker is not detected — the recipe would then claim millisecond "
                     "resolution from a whole-second reading")
    if FINE.search(COARSE_OUT):
        fails.append("[FINE] matched the COARSE output — the resolution claim would be wrong the "
                     "one time it matters")

    # (2) the firmware still emits that shape
    fw = open(FIRMWARE, encoding="utf-8").read()
    if 'puts_("rtc = ")' not in fw:
        fails.append("rtc_hop.inc.c no longer prints 'rtc = ' — the recipe's anchor is gone")
    if 'puts_(".")' not in fw:
        fails.append("rtc_hop.inc.c no longer prints the sub-second fraction; if that is deliberate, "
                     "rtcskew's resolution claim must be revisited, not just its regex")
    if "[FINE]" not in fw or "[WHOLE SECONDS ONLY]" not in fw:
        fails.append("rtc_hop.inc.c no longer prints the [FINE]/[WHOLE SECONDS ONLY] marker that "
                     "rtcskew uses to decide whether it may claim sub-second resolution")

    # ── the table, covering every other recipe/pattern pair ─────────────────────────────────────
    for recipe, name, sample, expect, fwfile, frag in CASES:
        rp = os.path.join(ROOT, "bench", "recipes", recipe)
        pats = recipe_patterns(rp)
        if name not in pats:
            fails.append("%s: no compiled %s pattern found to test" % (recipe, name))
            continue
        m = pats[name].search(sample)
        if expect is None:
            if m:
                fails.append("%s/%s matched %r and must NOT" % (recipe, name, sample.strip()))
            # Note: NO `continue` HERE. Skipping the firmware-fragment check for negative cases would never look for a
            # fragment attached to a must-NOT-match row (a rename such as walkie's `rx-reinjected=` would sail through).
            # The producer half of the contract holds for negative rows too.
        elif not m:
            fails.append("%s/%s does not match what the firmware prints: %r"
                         % (recipe, name, sample.strip()))
        elif tuple(g for g in m.groups() if g is not None) != expect:
            fails.append("%s/%s captured %r from %r, want %r"
                         % (recipe, name, m.groups(), sample.strip(), expect))
        # THE CLIENT HIDES SOME LINES. mon_client.cmd() drops every reply line that contains "pong" (its ping/pong sync
        # filter), so a parsed field on such a line reads as a radio that "did not answer" (`ctl ping show`'s counter
        # line, pongs_tx= / pongs_ok=, would vanish and a run score INVALID). The line a recipe parses must never
        # contain it.
        for ln in sample.splitlines():
            if "pong" in ln and m and m.group(0) in ln:
                fails.append("%s/%s parses a line containing 'pong' — mon_client DROPS such lines "
                             "(its sync filter), so on a radio this field is never seen: %r"
                             % (recipe, name, ln.strip()))
        if "pong" in frag:
            fails.append("%s: the firmware fragment %s contains 'pong' — mon_client drops that line"
                         % (fwfile, frag))
        fw = open(fwsrc.path(fwfile), encoding="utf-8").read()
        if frag not in fw:
            fails.append("%s no longer contains %s — the format %s/%s parses has MOVED, so the "
                         "recipe would read zeros off a live radio" % (fwfile, frag, recipe, name))

    for where in bare_delivered_readers():
        fails.append("%s reads rx-delivered with a FIRST-MATCH pattern — a false start's per-segment "
                     "line comes first; anchor on the summary: r\"rx-delivered=(\\d+)\\s+rx-decoded=\"" % where)

    for f in fails:
        print("FAIL: " + f)
    if fails:
        print("check_recipe_parsers: %d FAILURE(S)" % len(fails))
        return 1
    print("check_recipe_parsers: PASS — rtcskew reads both `rtc` shapes and %d table case(s) across "
          "the recipes parse what the firmware prints" % len(CASES))
    return 0

def selftest():
    """Break a recipe's pattern and require the gate to see it — in BOTH directions.

    The consumer half (a pattern that stops matching, or captures its neighbour's number) and the
    producer half (the firmware renaming its own output) are separate failure modes, and a gate that
    only tested one would pass forever against a stale idea of the format.

    Note: THIS ONE MUTATES REAL FILES AND RESTORES THEM IN `finally`, unlike its siblings which work on a temp copy. It
    has to: the gate resolves the recipe and firmware paths itself, so a copied tree would not be the tree it reads. The
    window is a few milliseconds and the restore is unconditional — but if this process is killed mid-run, check `git
    status` before trusting the tree."""
    import contextlib, io, shutil, tempfile
    src_recipe = os.path.join(ROOT, "bench", "recipes", "ctlqual.py")
    orig = open(src_recipe, encoding="utf-8").read()
    fwp = fwsrc.path("phonebook.inc.c")
    fworig = open(fwp, encoding="utf-8").read()
    fwp2 = fwsrc.path("mode_dmr.inc.c")
    fworig2 = open(fwp2, encoding="utf-8").read()
    src_e2e = os.path.join(ROOT, "bench", "recipes", "e2evoice.py")
    e2eorig = open(src_e2e, encoding="utf-8").read()
    src_common = os.path.join(ROOT, "bench", "recipes", "_common.py")
    commonorig = open(src_common, encoding="utf-8").read()
    src_sct = os.path.join(ROOT, "bench", "recipes", "sctensure.py")
    sctorig = open(src_sct, encoding="utf-8").read()
    src_pair = os.path.join(ROOT, "bench", "recipes", "pairota.py")
    pairorig = open(src_pair, encoding="utf-8").read()
    fwp3 = fwsrc.path("bandplan_store.inc.c")
    fworig3 = open(fwp3, encoding="utf-8").read()
    bad = 0

    def quiet():
        with contextlib.redirect_stdout(io.StringIO()):
            return main()

    cases = [
        ("a pattern capturing its NEIGHBOUR's number", src_recipe, orig,
         orig.replace('TS_APP  = re.compile(r"\\bapplied=(\\d+)")',
                      'TS_APP  = re.compile(r"APPLIED\\(no fine rtc\\)=(\\d+)")')),
        ("a pattern pointed at the wrong field", src_recipe, orig,
         orig.replace('PB_N    = re.compile(r"pb roster (\\d+)/")',
                      'PB_N    = re.compile(r"present=(\\d+)")')),
        ("the FIRMWARE renaming its own output", fwp, fworig,
         fworig.replace('puts_("pb roster ")', 'puts_("pb book ")')),
        # the fragment of a MUST-NOT-MATCH row (the negative-row `continue` trap).
        ("a negative row's firmware fragment renamed", fwp2, fworig2,
         fworig2.replace('puts_(" rx-reinjected="); putdec(g_dmr_rxreinj);\n    if(g_arm_ctx.enc){ puts_(" decrypt=");',
                         'puts_(" reinj="); putdec(g_dmr_rxreinj);\n    if(g_arm_ctx.enc){ puts_(" decrypt=");', 1)),
        # the `dmr2 rx` epilogue: the producer renames the line ~20 recipes scrape ...
        ("walkie re-arm line loses its closing paren (the `ms COLD)` regression)", fwp2, fworig2,
         fworig2.replace('puts_(" ms) tail/full so far ")', 'puts_(" ms COLD) tail/full so far ")', 1)),
        ("the listen epilogue's rx-delivered= renamed", fwp2, fworig2,
         fworig2.replace('puts_("\\n  rx-delivered=")', 'puts_("\\n  rx-dlv=")', 1)),
        # the false-start class: _common's summary reader made first-match again ...
        ("SUB reverted to a first-match reader", src_common, commonorig,
         commonorig.replace('SUB = re.compile(r"rx-delivered=(\\d+)\\s+rx-decoded=|sub-frames=(\\d+)")',
                            'SUB = re.compile(r"rx-delivered=(\\d+)|sub-frames=(\\d+)")', 1)),
        # ... and an INLINE bare reader in a recipe no table row names (the scan, not the table, must fire)
        ("an inline bare reader in an unlisted recipe", src_sct, sctorig,
         sctorig.replace('r"rx-delivered=(\\d+)\\s+rx-decoded="', 'r"rx-delivered=(\\d+)"', 1)),
        # ... and a consumer's decrypt pattern swaps two fields (matched <-> muted)
        ("e2evoice DECRYPT captures the wrong fields", src_e2e, e2eorig,
         e2eorig.replace('DECRYPT = re.compile(r"decrypt:\\s*matched=(\\d+)\\s+muted=(\\d+)',
                         'DECRYPT = re.compile(r"decrypt:\\s*matched=\\d+\\s+muted=(\\d+)', 1)),
        # pairota's plan reader back to the old shape (flag-less, so it is still extracted and the MATCH is what
        # fails) ...
        ("pairota PLAN_RE back to the pre-Stage-1 shape", src_pair, pairorig,
         pairorig.replace('PLAN_RE = re.compile(r"plan v(\\d+)\\.(\\d+)(?:\\s+ch\\s+\\d+\\s+(?:own|base))?\\s+(MASTER|slave)',
                          'PLAN_RE = re.compile(r"plan v(\\d+)\\.(\\d+)\\s+(MASTER|slave)', 1)),
        # ... and the producer: plan_show renames the base copy
        ("plan_show renames own/base", fwp3, fworig3,
         fworig3.replace('puts_(g_bpc_own ? " own" : " base");', 'puts_(g_bpc_own ? " own" : " copy");', 1)),
    ]
    try:
        if quiet() != 0:
            print("  %-52s -> *** the CURRENT tree already fails ***" % "unmutated"); return 1
        print("  %-52s -> clean" % "unmutated")
        for name, path, back, mutated in cases:
            open(path, "w").write(mutated)
            hit = quiet() != 0
            open(path, "w").write(back)
            print("  %-52s -> %s" % (name, "caught" if hit else "*** NOT CAUGHT ***"))
            if not hit:
                bad += 1
        # the hidden-line rule. The sample text lives in THIS file's CASES, which main() reads from memory, so the fault
        # is injected there: a counter parsed off a line that also says "pong" — the `ctl ping show` shape. Only the
        # pong rule can fire on it.
        saved = list(CASES)
        CASES.append(("ctlqual.py", "PNG_PRX", "  reqs=0 pings_tx=0 pings_rx=3 pongs_tx=3\n", ("3",),
                      "ping_wire.inc.c", 'puts_(" pings_rx="'))
        try:
            hit = quiet() != 0
        finally:
            CASES[:] = saved
        print("  %-52s -> %s" % ("a parsed line that also says 'pong'", "caught" if hit else "*** NOT CAUGHT ***"))
        if not hit:
            bad += 1
    finally:
        open(src_recipe, "w").write(orig)
        open(fwp, "w").write(fworig)
        open(fwp2, "w").write(fworig2)
        open(src_e2e, "w").write(e2eorig)
        open(src_common, "w").write(commonorig)
        open(src_sct, "w").write(sctorig)
        open(src_pair, "w").write(pairorig)
        open(fwp3, "w").write(fworig3)
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    sys.exit(main())
