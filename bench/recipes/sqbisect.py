"""sqbisect — WHICH step of dmr_rx_enter makes the 0x6c SQ_LEVEL reading move? Non-keying.

Why: what is read at SQ_LEVEL 0x6c is a LATCHED value, not a noise floor (measured down four independent paths). All
n=100 samples inside one run are identical; two full runs minutes apart with NOTHING between them are byte-identical;
the value moves only when a MODE ENTRY happens. Stock's calibration (five-percentile descent over 100 sorted samples)
presumes a distribution and so cannot be implemented against a latch; before any calibration work, the step that makes
the reading live must be found. voice_paths.inc.c narrows it: the 0x6c only commits as part of the whole arm, so the
trigger is some other step in that sequence, not the carrier pulse.

METHOD, one trial per prefix length n:
  1. `dmr2 stop`                  tear down to a defined state
  2. `sq measure 8`               read the latch  -> BEFORE
  3. `dmr2 rxprefix <n>`          run the first n steps of the RX arm, then stop
  4. `sq measure 8`               read the latch  -> AFTER
  BEFORE != AFTER  =>  the commit happens at or before step n.
The smallest n that moves it is the committing step; n-1 not moving it is the other half of the
proof, which is why the sweep reports every trial rather than only the first hit.

Note: reads are qualified, not trusted. `sq measure` substitutes stock's 0x40 sentinel on a failed read; the firmware
COUNTS those ("failed 0x6c reads: N of M") and raises E_SCT_READ so benchctl marks the run suspect. This recipe
refuses to compare a pair where either side had a failed read: a latch that "moved" from one bad parse to another is
not evidence.

Note: n=8 samples, not 100: the aim is ONE reading of a latch, and 100 identical samples of it is exactly
what established that it IS a latch. The firmware's floor for `sq measure` is 8.

Non-keying: `dmr2 rxprefix` walks the RECEIVE arm only — no PA step, no TX step, no WORK_MODE-to-TX.
Leaves the radio half-armed by construction; the recipe ends with `dmr2 stop`. Exit 1 only when the table length
cannot be read.

Args: [who=rx|tx (default rx)] [steps=<comma list, default a coarse sweep>] [freq=440000]
"""
import re

import benchctl as B

RX_REQUIRED = False

VAL = re.compile(r"(?:max)=0x([0-9a-fA-F]+)")
BAD = re.compile(r"failed 0x6c reads:\s*(\d+)\s+of\s+(\d+)")
RAN = re.compile(r"ran\s+(\d+)\s+of a requested\s+(\d+)")


def _read_latch(ctx, sid, tag):
    """-> (value, ok). ok=False when any sample came from a failed read (stock's 0x40 sentinel)."""
    r = B.mon(sid, "sq measure 8", read_secs=40, idle_gap=20.0) or ""
    flat = " ".join(r.split())
    m, b = VAL.search(flat), BAD.search(flat)
    val = int(m.group(1), 16) if m else None
    bad = int(b.group(1)) if b else None
    if bad is None:
        ctx.log("    %s: no 'failed 0x6c reads' line — an older build? UNQUALIFIED" % tag)
        return val, False
    if bad:
        ctx.log("    %s: 0x%04x  ⚠ %s of %s samples were FAILED READS — not a value" % (tag, val or 0, bad, b.group(2)))
        return val, False
    ctx.log("    %s: 0x%04x  (0 failed reads)" % (tag, val if val is not None else 0))
    return val, True


def run(ctx, args):
    who = args.get("who", "rx")
    sid = B.RX_ID if who == "rx" else B.TX_ID
    freq = args.get("freq", "440000")
    steps = [int(x) for x in (args.get("steps") or "1,2,4,8,12,16,20,24,28,32").split(",") if x.strip()]

    ctx.log("sqbisect on %s (%s) — which dmr_rx_enter step commits 0x6c?" % (who, sid))
    # Do not put `rf full` here: it BREAKS the 0x6c query (every read comes back as the 0x40 failed-read sentinel,
    # 8 of 8 on every trial), which is also why it is not in sqmeasure's prep. Establish the good state the way that
    # is known to work, a full RX mode entry, and let the per-trial `dmr2 stop` be the only teardown. `freq` is
    # accepted for the record but NOT applied: this measures a latch, not a signal, and a retune is exactly the kind
    # of extra step that breaks the reading.
    B.mon(sid, "dmr2 rx d2", read_secs=45, idle_gap=20.0)
    ctx.log("  seeded with a full RX mode entry (freq arg %s recorded, NOT applied — see the note)" % freq)

    # how long is the table? ask for far more steps than it can have and read back what ran.
    r = B.mon(sid, "dmr2 rxprefix 999", read_secs=60, idle_gap=25.0) or ""
    m = RAN.search(" ".join(r.split()))
    total = int(m.group(1)) if m else None
    ctx.log("  dmr_rx_enter is %s step(s) long" % (total if total is not None else "UNKNOWN — parse failed"))
    if total is None:
        ctx.log("  ⛔ cannot bisect without the table length (an older build?)")
        return 1

    hits, trials = [], 0
    for n in [s for s in steps if s <= total]:
        trials += 1
        ctx.log("  --- prefix n=%d ---" % n)
        # Re-seed every trial, not once at the start: a hit (e.g. n=20 dragging the latch to 0x7fff) would leave every
        # later trial starting there, unable to show a move, so trials after the first hit would not be independent.
        # A full `dmr2 rx` before each one restores the same starting value, so every trial asks the same question.
        B.mon(sid, "dmr2 rx d2", read_secs=45, idle_gap=20.0)
        B.mon(sid, "dmr2 stop", read_secs=30)
        before, ok1 = _read_latch(ctx, sid, "before")
        B.mon(sid, "dmr2 rxprefix %d" % n, read_secs=60, idle_gap=25.0)
        after, ok2 = _read_latch(ctx, sid, "after ")
        if not (ok1 and ok2):
            ctx.log("    => SKIPPED: a failed read on one side. A latch that 'moved' between two bad"
                    " parses is not evidence.")
            continue
        moved = (before != after)
        ctx.log("    => %s" % ("MOVED 0x%04x -> 0x%04x" % (before, after) if moved else "unchanged"))
        if moved:
            hits.append(n)

    ctx.log("")
    ctx.log("-- DONE --")
    if not hits:
        ctx.log("  NO prefix moved the latch, across %d trial(s) up to n=%d." % (trials, total))
        ctx.log("  That does NOT mean the arm never commits it — it means the commit is NOT a step of")
        ctx.log("  dmr_rx_enter. Look at what `dmr2 rx` does AROUND the table (mode set, service start,")
        ctx.log("  the listen loop itself) rather than inside it.")
    else:
        ctx.log("  smallest prefix that MOVED the latch: n=%d" % min(hits))
        ctx.log("  ⇒ the committing step is at index %d of dmr_rx_enter (1-based, ST_IF not counted)."
                % min(hits))
        ctx.log("  ⚠ n=%d is the SMALLEST TESTED hit, not necessarily the smallest that exists — the"
                % min(hits))
        ctx.log("     sweep is coarse. Re-run with steps=<the gap> to narrow it before naming a field.")
    B.mon(sid, "dmr2 stop", read_secs=30)
    ctx.record(rx_required=False, kind="sqbisect", relayed=1, sub_frames=0, rx_answered=True,
               table_steps=total, trials=trials, first_hit=(min(hits) if hits else -1))
    return 0
