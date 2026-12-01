"""svcwire — what is on the RX radio's HPI WIRE while the background SERVICE drives, versus
while the CONSOLE drives, across the same over? The byte-level trunk tap.

Why the wire: the counter-side hypotheses are ruled out by measurement: the stash (9 of ~198), the service never
entering DMR (entering ran, rearms=1 armgen=1 sctgen=1, and changed nothing: slot_found +0, delivered +0), and g_bus
ownership (`dmr2 svcbus 1` holds the bus across the 90 ms window as the console does; A/B 0/1/0 with the control first
AND last: no movement). Every one of those instruments was a COUNTER READ FROM THE MCU'S OWN SIDE; this is the wire.

What is known (3 arms with a harness-confirmed key):
    service path:  rx-delivered +0  slot-found +0  rx-events +0
                   cd-calls +1260/+1254/+1740, cd-notready the SAME  =>  100.0%
    console path, same radios, same channel, minutes either side:  delivered=180 and 191
HPI_RDY never goes low across 18 s of back-to-back polling. This is not "delivers 0" (a delivery-config problem):
slot-found +0 AND rx-events +0 mean the SCT never reports even the CARRIER (NEW_EVENT 0x0c), so the stage-1 trigger
of the RX call FSM has nothing to fire on.

Warning: FH contamination. A flash reloads and re-arms the saved FH plan, and a flapping carrier-detect on the tape
(0c 0d 0c 0d 0c 10 0d 0c 0d, never SLOT_FOUND) is exactly what a HOPPING receiver sees. A one-shot `cfg show` channel
check is not a guard against an 8 s dwell (it passes by luck), so this recipe calls C.hop_clear_verify() before any
arm. With FH cleared and proven, a no-carrier listen poisons nothing (poison: 6 of 6 cells delivered 243-244, all
STRICT PASS), and the service deafness survives: console 243-244 vs service +0 with cd-notready 100%.

Warning: `sct tape listen` is the wrong instrument here. It is a passive LISTENER that holds g_bus and sends nothing,
so it cannot coexist with either path under test and can never produce a POSITIVE control: its zero is
uninterpretable (an instrument that reads the same on both outcomes measures nothing).

THE RIGHT INSTRUMENT is `sct tape`, the trunk tap that records EVERY HPI byte, both directions,
underneath the firmware while a path RUNS. It does not hold the bus; it watches whoever does. So:
  console (wrap)  the known-good `dmr2 rx` listen. MUST show inbound CHAN_D 0x01 (deliveries) and
                  SLOT_FOUND 0x7f. This is the POSITIVE CONTROL, and it also proves the tap itself
                  works on this radio in this session.
  boundary (fill) a fill-once tape across a SHORT no-carrier console listen (`dmr2 rx d2`), so
                  entry -> listen -> leave -> hand-back enter() -> the service's first ticks land
                  in ONE window. This is the state the service INHERITS, byte-exact (a console tail
                  ends here: hand-back, a spurious NEW_EVENT 0x0c, `40:18`).
  svc (fill-once) the radio in the SERVICE's steady state; the tape is armed while it ticks, then
                  the TX keys. The first 3000 bytes are whatever the firmware moved on the bus.
                  If the RX loop never touches the bus (RDY high => chan_d_recv returns without
                  a read), the tape shows what ELSE does: t_service's polls, the REPL's idle path.
  svcnotx (fill)  the same, with no transmission. The steady-state bus BASELINE. If svc == svcnotx
                  byte-for-byte, the SCT did not react to the carrier at all.
  console (wrap)  the control again, LAST (R-P3).

THE DISCRIMINATOR. Outbound traffic is what the firmware sends; inbound is what the SCT pushes.
    svc inbound has 0x1b/0x7f/0x01   =>  the SCT IS pushing; the service fails to consume it.
    svc inbound is empty, console's is full, same radio minutes apart  =>  the chip is in a
        different state under the service. Then the OUTBOUND diff between the two arms is the
        list of things one path sends that the other does not: a byte-level answer.
Neither is available from any counter on the MCU's side.

Keys the PA into the standing dummy load for `secs` on three of the five arms. Exit 1 when a radio is off channel, an
arm is VOID or the positive control fails; otherwise the READ lines give the direction (n=1 per arm).

Note: the FSM state is per-listen and the service never resets it. g_dmr_rxtrans gates every transition of the RX call
FSM (0 = hunt, 1 = 40:18 sent, 2 = active). Only rx_run's PROLOGUE zeroes it; dmr_rx_state_reset() does not. uirx's
stats show `trans=2` on every service-arm reading, pre and post: the state the previous console listen left behind.
Every arm prints trans before and after so the tape and the FSM can be read together (the boundary arm tests it).

Args: secs=14  base=440000
"""
import os, re, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C          # noqa: F401 — shared bench conventions

RX_REQUIRED = True

PAGE = 512   # `sct tape dump` pages at 512 and parses its args as HEX — `d` prefix for decimal (R-M5)


def _tape_dump(B, sid, ctx, path):
    """Walk the whole tape out, page by page, and save the console text. Returns the parsed rows."""
    stat = B.mon(sid, "sct tape stat", read_secs=12, idle_gap=5) or ""
    m = re.search(r"records=(\d+)/(\d+)\s+lost=(\d+)", stat)
    n, cap, lost = (int(m.group(1)), int(m.group(2)), int(m.group(3))) if m else (3000, 3000, -1)
    ctx.log("    tape stat: records=%d/%d lost=%d" % (n, cap, lost))
    dump = ""
    for off in range(0, n, PAGE):
        page = B.mon(sid, "sct tape dump d%d d%d" % (off, PAGE), read_secs=120, idle_gap=12) or ""
        dump += page
        if not re.search(r"^\s*\d+\s+\d+\s+[OI]\s+[0-9a-f]{2}", page, re.M):
            ctx.log("    ⚠ page at offset %d returned no records — stopping the walk there" % off)
            break
    open(path, "w").write(dump)
    B.mon(sid, "sct tape off", read_secs=8, idle_gap=4)
    rows = []
    for ln in dump.replace("\r", "\n").split("\n"):
        mm = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$", ln)
        if mm:
            rows.append((int(mm.group(1)), int(mm.group(2)), mm.group(3), int(mm.group(4), 16)))
    ctx.log("    tape saved: %s  (%d records parsed)" % (os.path.basename(path), len(rows)))
    return rows, n, lost


def _frames(rows, direction):
    """STATELESS scan of one direction for HPI frames: sync 84 a9 61, then len_hi len_lo TYPE FIELD.
    A re-framer that walks `i += 5+len` is stateful and desyncs silently on one bad length; this holds no
    state and cannot desync. Returns a list of (type, field)."""
    bs = [b for _i, _dt, d, b in rows if d == direction]
    out = []
    for k in range(len(bs) - 6):
        if bs[k] == 0x84 and bs[k+1] == 0xA9 and bs[k+2] == 0x61:
            out.append((bs[k+5], bs[k+6]))
    return out


NAMES = {0x01: "CHAN_D", 0x1b: "NEW_EVENT", 0x7f: "SLOT_FOUND", 0x17: "ACK", 0x77: "LC77",
         0x27: "CALL_MATCH", 0x76: "FLC", 0x1e: "ENC/BER", 0x43: "DMR_DATA", 0x1a: "PROCESS_MODE",
         0x10: "VOCODER_SEL", 0x18: "WORK_MODE", 0x19: "CARRIER_READY", 0x3e: "VOCODER_IO",
         0x6c: "SQ_LEVEL", 0x1f: "LOCAL_TONE", 0x2c: "MOD_GAIN"}


def _hist(frames):
    h = {}
    for t, f in frames:
        h[(t, f)] = h.get((t, f), 0) + 1
    return h


def _show(ctx, label, rows):
    """Report both directions as histograms. Returns (inbound_hist, outbound_hist)."""
    nin  = sum(1 for _i, _dt, d, _b in rows if d == "I")
    nout = sum(1 for _i, _dt, d, _b in rows if d == "O")
    fi, fo = _frames(rows, "I"), _frames(rows, "O")
    hi, ho = _hist(fi), _hist(fo)
    ctx.log("    %-8s bytes: out=%d in=%d   frames: out=%d in=%d" % (label, nout, nin, len(fo), len(fi)))
    def fmt(h):
        items = sorted(h.items(), key=lambda kv: -kv[1])[:12]
        return "  ".join("t%02x:f%02x%s=%d" % (t, f, ("(" + NAMES[f] + ")") if f in NAMES else "", n)
                         for (t, f), n in items) or "(none)"
    ctx.log("      OUT %s" % fmt(ho))
    ctx.log("      IN  %s" % fmt(hi))
    return hi, ho


def _stat_nums(st):
    g = lambda k: (lambda m: int(m.group(1)) if m else None)(re.search(k + r"=(\d+)", st or ""))
    return {"dlv": g("rx-delivered"), "slot": g("slot-found"), "ev": g("rx-events"),
            "cdc": g("cd-calls"), "cdn": g("cd-notready"), "trans": g("trans")}


def run(ctx, args):
    import benchctl as B

    secs = max(4, min(30, int(args.get("secs", "14"))))
    base = int(args.get("base", "440000"))
    tx, rx = B.TX_ID, B.RX_ID

    ctx.log("svcwire: the RX radio's HPI wire, SERVICE-driven vs CONSOLE-driven, same over")
    ctx.log("  ⚠ KEYS THE PA into the standing dummy load for ~%d s on 3 of the 5 arms." % secs)

    # ── prep: both radios into a known DMR state on the measurement frequency ──────────────────
    for sid in (rx, tx):
        for c, rs, gap in (("dash off", 8, 8), ("rf full", 25, 8),
                           ("rf freq %d" % base, 12, 8), ("rf pwr low", 8, 8), ("sct boot 0", 60, 45)):
            B.mon(sid, c, read_secs=rs, idle_gap=gap)

    # The LIVE read below is not a guard on its own: it reads once, FH hops on an 8 s dwell, so a single read can pass
    # by luck and the radio hop away during the arms. Clear FH first and PROVE it, then keep this as a second check.
    if not C.hop_clear_verify(ctx, want=base):
        ctx.log("  ⛔ VOID: a radio is not on %d kHz even after `hop clear`." % base)
        return 1
    for role, sid in (("tx", tx), ("rx", rx)):
        cfg = B.mon(sid, "cfg show", read_secs=12, idle_gap=5) or ""
        m = re.search(r"LIVE:\s*freq=(\d+)kHz", cfg)
        live = int(m.group(1)) if m else None
        if live is None:
            ctx.log("  ⚠ %s: could not read LIVE freq — cannot prove it is on %d kHz." % (role, base))
        elif live != base:
            ctx.log("  ⛔ VOID: %s is on %d kHz, not %d — FH is hopping it. Run `hopclear` first."
                    % (role, live, base))
            return 1

    res = {}

    def key_tx():
        """Key the TX and return its harness-confirmed relayed count, or None (R-B5: an unkeyed
        window and a silent receiver are byte-identical; `relayed` proves the transmitter RAN)."""
        out = B.mon(tx, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
        m = re.search(r"relayed=(\d+)", out)
        return int(m.group(1)) if m else None

    def console_arm(label):
        """POSITIVE CONTROL: the tape rides under the known-good `dmr2 rx`. wrap = keep the LAST 3000
        bytes, which is the over itself (the ~2 s entry would otherwise fill a fill-once tape)."""
        ctx.log("  ARM %s: `sct tape wrap` under a console `dmr2 rx` listen — the KNOWN-GOOD path" % label)
        pre = _stat_nums(B.mon(rx, "dmr2 stat", read_secs=25, idle_gap=6))
        B.mon(rx, "sct tape wrap", read_secs=10, idle_gap=5)
        box = {}
        def _rx():
            box["rx"] = B.mon(rx, "dmr2 rx d%d" % (secs + 6), read_secs=secs + 40, idle_gap=10.0) or ""
        th = threading.Thread(target=_rx, daemon=True); th.start()
        time.sleep(5.0)
        rel = key_tx()
        th.join(timeout=secs + 50)
        post = _stat_nums(B.mon(rx, "dmr2 stat", read_secs=25, idle_gap=6))
        rows, n, lost = _tape_dump(B, rx, ctx, os.path.join(ctx.dir, "tape_%s.txt" % label))
        d = {k: (post[k] - pre[k]) if (post[k] is not None and pre[k] is not None) else None for k in pre}
        # Note: rx-delivered is PER-LISTEN: rx_run's prologue zeroes it, so the absolute POST value is this listen's
        # count. A pre/post delta would report a listen that delivered 220 as "delivered -6" (220 minus the previous
        # listen's 226). A counter's SPAN is part of its units (R-M1, in the other direction).
        d["dlv"] = post["dlv"]
        ctx.log("    TX relayed=%s   RX: delivered=%s (this listen)  slot-found %+s  rx-events %+s"
                "   trans %s->%s" % (rel, d["dlv"], d["slot"], d["ev"], pre["trans"], post["trans"]))
        hi, ho = _show(ctx, label, rows)
        res[label] = dict(rel=rel, d=d, hi=hi, ho=ho, n=n, lost=lost, trans=(pre["trans"], post["trans"]))

    def boundary_arm(label):
        """THE HAND-OFF, BYTE-EXACT. A fill-once tape armed BEFORE a short console listen with NO
        carrier, so entry -> listen -> leave -> hand-back enter() -> the service's first ticks all
        land in ONE 3000-byte window (the entry alone measures ~1250 bytes). This is the state the
        service INHERITS: hand-back enter(), a spurious NEW_EVENT 0x0c, a `40:18`."""
        ctx.log("  ARM %s: fill-once tape across `dmr2 rx d2` with NO carrier — the hand-off itself" % label)
        pre = _stat_nums(B.mon(rx, "dmr2 stat", read_secs=25, idle_gap=6))
        B.mon(rx, "sct tape", read_secs=10, idle_gap=5)
        B.mon(rx, "dmr2 rx d2", read_secs=45, idle_gap=8)
        time.sleep(4.0)                        # let the service take over and tick a few windows
        post = _stat_nums(B.mon(rx, "dmr2 stat", read_secs=25, idle_gap=6))
        rows, n, lost = _tape_dump(B, rx, ctx, os.path.join(ctx.dir, "tape_%s.txt" % label))
        ctx.log("    trans %s->%s   slot-found %+s  rx-events %+s" % (pre["trans"], post["trans"],
                (post["slot"] or 0) - (pre["slot"] or 0), (post["ev"] or 0) - (pre["ev"] or 0)))
        if lost:
            ctx.log("    ⚠ lost=%d: the window OVERFLOWED — the hand-off tail is cut; shorten the listen." % lost)
        hi, ho = _show(ctx, label, rows)
        res[label] = dict(hi=hi, ho=ho, n=n, lost=lost, trans=(pre["trans"], post["trans"]))

    def svc_arm(label, transmit):
        """THE QUESTION: the tape armed while the SERVICE ticks; no console command touches the RX
        during the over. fill-once = the FIRST 3000 bytes from the arm instant."""
        ctx.log("  ARM %s: `sct tape` (fill-once) in the SERVICE's steady state, %s"
                % (label, "TX keys inside the window" if transmit else "NO transmission (baseline)"))
        st = B.mon(rx, "dmr2 stat", read_secs=25, idle_gap=6) or ""
        pre = _stat_nums(st)
        m_armed = re.search(r"armed=(\d+)", st); m_state = re.search(r"svc-state=(\S+)", st)
        armed = m_armed.group(1) if m_armed else "?"; state = m_state.group(1) if m_state else "?"
        if armed != "1" or state != "ran":
            ctx.log("    ⛔ VOID: RX not armed-and-ticking (armed=%s svc-state=%s) — this is not the"
                    " service's steady state." % (armed, state))
            res[label] = None; return
        B.mon(rx, "sct tape", read_secs=10, idle_gap=5)     # armed; the REPL goes idle; the service ticks
        time.sleep(2.0)
        rel = key_tx() if transmit else None
        if not transmit: time.sleep(secs)
        time.sleep(2.0)
        post = _stat_nums(B.mon(rx, "dmr2 stat", read_secs=25, idle_gap=6))
        rows, n, lost = _tape_dump(B, rx, ctx, os.path.join(ctx.dir, "tape_%s.txt" % label))
        d = {k: (post[k] - pre[k]) if (post[k] is not None and pre[k] is not None) else None for k in pre}
        if transmit and rel is None:
            ctx.log("    ⛔ %s VOID: the TX never reported `relayed=` — the key is not confirmed." % label)
            res[label] = None; return
        ctx.log("    TX relayed=%s   RX deltas: delivered %+s  slot-found %+s  rx-events %+s"
                "  cd-calls %+s  cd-notready %+s   trans %s->%s"
                % (rel, d["dlv"], d["slot"], d["ev"], d["cdc"], d["cdn"], pre["trans"], post["trans"]))
        if lost:
            ctx.log("    ⓘ lost=%d: the fill-once tape FILLED — the bus was busy. What is analysed is the"
                    " first %d bytes from the arm instant." % (lost, n))
        hi, ho = _show(ctx, label, rows)
        res[label] = dict(rel=rel, d=d, hi=hi, ho=ho, n=n, lost=lost)

    console_arm("console1")
    boundary_arm("boundary")
    svc_arm("svc", transmit=True)
    svc_arm("svcnotx", transmit=False)
    console_arm("console2")

    # ── read ───────────────────────────────────────────────────────────────────────────────────
    ctx.log("-- READ --")
    # Each arm is bound by name: a positional unpack in the wrong order reports the positive control as FAILED while
    # the data is right.
    c1 = res.get("console1")
    c2 = res.get("console2")
    sv = res.get("svc")
    sn = res.get("svcnotx")
    if any(x is None for x in (c1, sv, sn, c2)):
        ctx.log("  NO VERDICT: an arm was void. Nothing here says anything about the service-driven receiver.")
        return 1

    def inb(r, fid): return sum(n for (t, f), n in r["hi"].items() if f == fid)
    # the positive control: the tap MUST see the SCT pushing on the path that is known to work
    ok1 = inb(c1, 0x01) > 0 and (c1["d"]["dlv"] or 0) > 0
    ok2 = inb(c2, 0x01) > 0 and (c2["d"]["dlv"] or 0) > 0
    if not (ok1 and ok2):
        ctx.log("  ⛔ POSITIVE CONTROL FAILED: the tap did not see inbound CHAN_D on the console path"
                " (console1 in-0x01=%d dlv=%s, console2 in-0x01=%d dlv=%s)."
                % (inb(c1, 0x01), c1["d"]["dlv"], inb(c2, 0x01), c2["d"]["dlv"]))
        ctx.log("     Either the tap is not recording or the console path did not work this run."
                " The svc arm cannot be read against a failed control.")
        return 1
    ctx.log("  ✅ positive control: the tap sees the SCT push on the console path (in-0x01 %d and %d,"
            " delivered %+d and %+d)" % (inb(c1, 0x01), inb(c2, 0x01), c1["d"]["dlv"], c2["d"]["dlv"]))

    s_in = sum(sv["hi"].values()); b_in = sum(sn["hi"].values())
    s_ev = inb(sv, 0x1b) + inb(sv, 0x7f) + inb(sv, 0x01)
    if s_ev > 0:
        ctx.log("  ⇒ THE SCT *IS* PUSHING under the service (in: NEW_EVENT=%d SLOT_FOUND=%d CHAN_D=%d)"
                % (inb(sv, 0x1b), inb(sv, 0x7f), inb(sv, 0x01)))
        ctx.log("    and the service still delivered %+s / synced %+s. The chip has data; OUR LOOP"
                " does not consume it. An MCU-side bug in the service path." % (sv["d"]["dlv"], sv["d"]["slot"]))
    else:
        ctx.log("  ⇒ THE SCT PUSHES NOTHING under the service (inbound frames=%d, baseline no-TX=%d)"
                % (s_in, b_in))
        ctx.log("    while the same chip on the same channel pushes %d/%d CHAN_D under the console."
                % (inb(c1, 0x01), inb(c2, 0x01)))
        ctx.log("    The chip is in a DIFFERENT STATE under the service. Now diff what each path SENDS:")
        so = set(sv["ho"]) | set(sn["ho"]); co = set(c1["ho"]) | set(c2["ho"])
        only_svc = sorted(so - co); only_con = sorted(co - so)
        ctx.log("    OUT only under service: %s" % (" ".join("t%02x:f%02x" % k for k in only_svc) or "(none)"))
        ctx.log("    OUT only under console: %s" % (" ".join("t%02x:f%02x" % k for k in only_con) or "(none)"))
        if sv["ho"] == sn["ho"]:
            ctx.log("    svc OUT == svcnotx OUT: the firmware sent the SAME things with and without a"
                    " carrier — nothing in the service path reacted to the over.")
    bd = res.get("boundary")
    if bd:
        ctx.log("  hand-off: trans %s->%s across the console listen + the service's first ticks;"
                " OUT frames=%d IN frames=%d (tape_boundary.txt has the byte-exact sequence)"
                % (bd["trans"][0], bd["trans"][1], sum(bd["ho"].values()), sum(bd["hi"].values())))
    ctx.log("  ⚠ n=1 per arm. A direction-finder, not a verdict — re-run before quoting it.")
    return 0
