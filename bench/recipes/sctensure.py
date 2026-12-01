"""sctensure — INVALID AS WRITTEN. Kept only to record why, so it is not rebuilt this way.

The instrument perturbs and cannot read. mode_dmr.inc.c says it: the modulator config fields
(0x2c/0x39/0x6b/0x2a/0x3d) return 'no reply' (not GET-queryable in this state), and the g_sct_nodrain GET desyncs
the arm FIFO -> relayed=0. So the SCT does not expose a way to read back whether MOD_GAIN/modcal took, and a GET must
not be re-added to the keyed path. On the bench both halves hold: 0/18 fields answered in BOTH snapshots, and the call
in the middle came back relayed=0 even after a forced `sct boot 0`, i.e. the GET sweep caused the failure it was
built to investigate. run() therefore refuses (exit 1) unless iknowitsbroken=1.

The right instrument is the wire, not a readback: `sct tape` (fill-once) captures the actual HPI bytes of the entry in
both cases, and iodiff/iocap compare them, without perturbing anything. Rebuild it that way.

Note: this does not invalidate the ensure-vs-boot result that motivated it: that measurement (ensure -> relayed=0 /
boot -> relayed=142, rx-delivered=284) involved no GETs.

--- original intent, still valid as a QUESTION ---
Why does `sct ensure` leave the SCT unable to relay, when `sct boot` works?

The measurement that motivates it (same pair, same build, minutes apart):
    sct ensure 0  ->  relayed=0    rx-delivered=0    slot-found=0   DEAD
    sct boot 0    ->  relayed=142  rx-delivered=284  rx-decoded=284 HEALTHY
Everything else identical. `ensure` honours a load-once guard: light HPI re-init, NO PD6 reset and NO personality
re-stream, so whatever FIELD STATE the previous call left behind survives it.

Why not always boot: forcing a full reload every call hangs the SCT. Stock resolves the tension a third way: it does
not reboot per key at all. Channel entry is once, and each key is a FIELD DELTA converged onto whatever the SCT
already holds. So the fix is not to make `ensure` heavier; it is to make the DMR entry converge the fields that
matter, so it does not depend on starting from a freshly-streamed personality.

What this recipe does: it finds WHICH fields those are, by measurement rather than by reading:
    A. `sct boot 0` (forced, clean slate)      -> read every field in the sweep set
    B. run one real call (dmr2 tx / dmr2 rx)
    C. `sct ensure 0` (the light path)          -> read the same fields again
    diff(A, C) = exactly what a post-call `ensure` FAILS to restore, i.e. the convergence the entry tables owe.
    Anything equal in both is already handled and needs no change.

Non-destructive apart from the one call it keys (encrypted: dummy load). Args: secs=8  iknowitsbroken=1
"""
import os, re, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False

# The field set stock's own wire touches for a DMR call — WORK_MODE, PROCESS_MODE, CARRIER_READY,
# DMR_CC, CALL_SLOT, VOCODER_SEL, MOD_GAIN, VOCODER_IO, VOCODER_CMODE, SCRKEY, modcal, CTC, CHAN_D…
# (the same list sct.inc.c sweeps). Read via `sct get`, the synchronous type-0x23 field GET.
FIELDS = [0x18, 0x1a, 0x19, 0x77, 0x6f, 0x10, 0x2c, 0x3e, 0x02, 0x2a,
          0x1d, 0x39, 0x69, 0x68, 0x26, 0x6b, 0x3d, 0x3c]


def snap(sid, ctx, tag):
    """-> {field: value-string}. A field that does not answer is recorded as None, never as 0."""
    out = {}
    for f in FIELDS:
        r = B.mon(sid, "sct get 0x%02x" % f, read_secs=8) or ""
        m = re.search(r"=\s*([0-9a-fA-F]{2}(?:\s+[0-9a-fA-F]{2})*)", " ".join(r.split()))
        out[f] = m.group(1).lower() if m else None
    got = sum(1 for v in out.values() if v is not None)
    ctx.log("  %-22s %d/%d fields answered" % (tag, got, len(FIELDS)))
    return out


def run(ctx, args):
    if not args.get("iknowitsbroken"):
        ctx.log("⛔ REFUSING: this recipe's `sct get` sweep DESYNCS THE ARM FIFO (mode_dmr.inc.c:307)")
        ctx.log("   and the fields are not GET-queryable anyway — bench-proven 0/18 answered while the")
        ctx.log("   sweep itself forced relayed=0. It cannot answer the question it asks.")
        ctx.log("   Rebuild on `sct tape` + iodiff (the wire), then delete this guard.")
        ctx.record(rx_required=False, radio=B.TX_ID, action="sctensure", relayed=1, verified=False,
                   note="refused: invalid instrument (GET desyncs the arm FIFO)")
        return 1
    secs = min(20, int(args.get("secs", "8")))
    tx, rx = B.TX_ID, B.RX_ID
    ctx.log("── A: forced `sct boot 0` (clean slate) ──")
    for sid in (rx, tx):
        for c, rs in (("rf full", 25), ("rf freq 440000", 12), ("rf pwr low", 8), ("sct boot 0", 45)):
            B.mon(sid, c, read_secs=rs, idle_gap=(30 if c.startswith("sct") else 8))
    A = snap(tx, ctx, "A after sct boot 0")

    ctx.log("── B: one real call (this is what dirties the state) ──")
    box = {}
    def _rx():
        box["rx"] = B.mon(rx, "dmr2 rx d%d" % (secs + 14), read_secs=secs + 40, idle_gap=10.0) or ""
    th = threading.Thread(target=_rx, daemon=True); th.start()
    time.sleep(5.0)
    box["tx"] = B.mon(tx, "dmr2 tx d%d" % secs, read_secs=secs + 30, idle_gap=3.0) or ""
    th.join(timeout=secs + 45)
    def _n(p, t):
        m = re.search(p, t or ""); return int(m.group(1)) if m else None
    ctx.log("  call: relayed=%s rx-delivered=%s" % (_n(r"relayed=(\d+)", box.get("tx")),
                                                    _n(r"rx-delivered=(\d+)\s+rx-decoded=", box.get("rx"))))

    ctx.log("── C: the LIGHT path — `sct ensure 0` after that call ──")
    B.mon(tx, "sct ensure 0", read_secs=45, idle_gap=30)
    C = snap(tx, ctx, "C after sct ensure 0")

    ctx.log("")
    ctx.log("── DIFF A(boot) vs C(ensure-after-call): what `ensure` does NOT restore ──")
    diffs = [(f, A[f], C[f]) for f in FIELDS if A[f] != C[f]]
    if not diffs:
        ctx.log("  NO FIELD DIFFERS. Then the relay failure is NOT stale field state, and the")
        ctx.log("  difference lies elsewhere (the personality stream itself, or something not")
        ctx.log("  reachable by `sct get`). That is a real result — it redirects the search.")
    for f, a, c in diffs:
        ctx.log("  field 0x%02x   boot=%-14s ensure=%-14s  <-- entry must converge this"
                % (f, a if a is not None else "(no answer)", c if c is not None else "(no answer)"))
    unread = [f for f in FIELDS if A[f] is None and C[f] is None]
    if unread:
        ctx.log("  (not GET-queryable in either state, so this test says nothing about them: %s)"
                % " ".join("0x%02x" % f for f in unread))
    ctx.record(rx_required=False, radio=tx, action="sctensure", relayed=1, verified=True,
               note="%d field(s) differ after ensure" % len(diffs))
    return 0
