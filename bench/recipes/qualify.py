"""qualify — does the CURRENTLY FLASHED build produce working calls? Run this BEFORE measuring anything.

Why: a build that has a fault flashed into it can look like a bench that "degrades" through the day (calls going from
relayed=140 to relayed=8, SHORT), and hours of its output then get interpreted as physics. An instrument's own
acceptance does not catch it: a non-perturbation test that compares trace-on against trace-off finds them identical
when BOTH arms are already SHORT. It proves the trace does not perturb a BROKEN call; it never checks that the
firmware still produces a working one. Such a suite compares the instrument against itself.

WHAT THIS IS. A build gate: N calls, no arms, no knobs, and a report of how many were healthy. It is
the reference every later measurement is read against, and a build that cannot produce a healthy call
must not be used to measure anything.

Note: n=1 is not a qualification (R-M3). SHORT and VOID are both stochastic: the very reason this took so long to
notice is that a single call can look fine on a broken build or broken on a good one. Default n=3, and
the verdict states the counts rather than a pass/fail on one sample.

PASS (exit 0) = EVERY call DECODING (some un-muted frames; a PARTIAL verdict, >=30 % muted, still exits 0); a call
that is INVALID, NO-RX, VOID or ALL-MUTED fails the gate. Keys the TX radio n times (`secs` each, dummy load).

Args: n=3 (calls)  secs=8
      freq=440000 (DECIMAL kHz) — both radios tuned there by the prep and asserted before every call (the stock
          oracle listens on 436.325, so a same-frequency comparison needs ours there too)
      txapc= cap the TX radio's APC for the run — `link` (its bench no-overload level), a calibrated level name,
          or raw hex (C.txapc_cap); restored after. Default: none (the prep's `rf pwr low`, which couples hard here)
      gap=0 (s) — extra idle before every call after the first. qualify keys ~every 29 s; paircap (HackRF decode
          between overs) every ~65 s, and only qualify shows the late-acquisition call. gap= makes spacing ONE
          variable.
      rxtape=1|last — arm `sct tape rx` on the RECEIVER before every call (or, `last`, only before the final one:
          each dump takes ~20 s and so changes the cadence the fault depends on) (fill-once from the SCT's 0x0C
          carrier event) and save its HPI wire as rx_tape<i>.txt: the call start, byte for byte, as the receiver's
          MCU saw it.
"""
import os, re, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

# The RX summary line carries "muted= <n>/<total> ( <pct>% )". A received sub-frame that is MUTED produced no audio
# (decrypt not locked / wrong key / provisional), so the metric that actually says "did we hear it" is
# UN-MUTED = sub - muted, NOT the raw sub-frame COUNT and NOT `relayed`.
MUTED_RE = re.compile(r"muted=\s*(\d+)/\s*(\d+)")


def run(ctx, args):
    import _common as C               # lazily, like ctlrx: `--selftest` runs on the host with no benchctl
    import benchctl as B
    n = int(args.get("n", "3"))
    secs = int(args.get("secs", "8"))
    gap = max(0, min(300, int(args.get("gap", "0"))))
    rxtape = args.get("rxtape", "0") not in ("0", "no", "off")
    tape_last = args.get("rxtape", "0") == "last"
    khz = int(args.get("freq", "440000"))   # DECIMAL kHz, both radios (e.g. on the stock oracle's channel)
    build = "?"
    try:
        r = B.mon(B.TX_ID, "id", read_secs=12) or ""
        for ln in r.replace("\r", "\n").split("\n"):
            if ln.strip().startswith("build "):
                build = ln.split()[1]
                break
    except Exception:
        pass
    ctx.log("QUALIFYING build %s over %d calls — no arms, no knobs, just: does it work?" % (build, n))

    rows = []
    txapc = args.get("txapc", "")     # TX power cap for the run (C.txapc_cap: vlow|low|..|link|raw hex); '' = none
    ok_, applied = C.txapc_cap(ctx, txapc)
    if not ok_:
        return 1
    try:
        for i in range(1, n + 1):
            # The clean path (clean_call), not the legacy oracle_prefill harness whose prep fights dmr2's own arm
            # table: a build gate must exercise the drivers that ship. Prep once, then call: stock's model (entry
            # once, keys are field deltas). `sct ensure` trusts the loaded flag, so a per-call ensure starting from
            # the state a previous call left behind is not enough, and a per-call reload HANGS the SCT.
            if i > 1 and gap:
                ctx.log("  gap: %d s idle before call %d (spacing arm)" % (gap, i))
                time.sleep(gap)
            tape_this = rxtape and (not tape_last or i == n)
            if tape_this:
                B.mon(B.RX_ID, "sct tape rx", read_secs=8, idle_gap=4)
            rec = C.clean_call(ctx, secs=secs, prep=(i == 1), khz=khz)
            if tape_this:
                C.save_rx_tape(ctx, "rx_tape%d.txt" % i, "call %d" % i)
            rel, sub = rec.get("relayed"), rec.get("sub_frames")
            mm = MUTED_RE.search(rec.get("measured") or "")
            muted = int(mm.group(1)) if mm else None
            # Clean-path scoring: the clean driver reports rx-decoded=N (frames it decrypted AND re-injected), not
            # the legacy "muted=M/N". It is the same question ("did any real audio come out?") measured directly.
            # Without this, a HEALTHY clean call (284 delivered, 284 decoded) falls through with muted=None and the
            # gate condemns the build on a field its driver does not emit.
            _dm = re.search(r"\bdecoded=(\d+)", rec.get("measured") or "")
            if mm is None and _dm is not None:
                muted = (rec.get("sub_frames") or 0) - int(_dm.group(1))   # not-decoded == effectively muted
            umut = (sub - muted) if (sub is not None and muted is not None) else None
            mpct = (100 * muted // sub) if (muted is not None and sub) else None
            # Score on un-muted sub-frames, not `relayed<100`: relayed~8 is normal for an encrypted call (it counts
            # loop-consumed, not frames), so that rule would never look at the receiver. VOID = received nothing;
            # ALL-MUTED = received the frames but the decrypt produced no audio; DECODING = some real (un-muted) audio.
            # The muted% is reported so quality is visible even when a call "decodes".
            if not rec.get("valid"):
                state = "INVALID(%s)" % rec.get("invalid_reason", "?")
            elif sub is None:
                state = "NO-RX"
            elif sub == 0:
                state = "VOID"
            elif umut is None:
                state = "sub=%d(muted?)" % sub
            elif umut == 0:
                state = "ALL-MUTED"
            else:
                state = "DECODING"
            ctx.log("  call %d: relayed=%-4s sub=%-4s muted=%s/%s (%s%%) un-muted=%-4s -> %s"
                    % (i, rel, sub, muted, sub, mpct, umut, state))
            rows.append(dict(state=state, umut=umut, mpct=mpct, sub=sub))
            ctx.record(build=build, call=i, relayed=rel, sub_frames=sub, muted=muted, un_muted=umut,
                       rx_answered=rec.get("rx_answered"), state=state)

    finally:
        if applied:
            C.txapc_restore(ctx)
    return _verdict(ctx.log, build, rows)


def _verdict(log, build, rows):
    """The build gate's verdict over the per-call rows -> rc. Pure (host-testable, `--selftest`)."""
    decoding = [r for r in rows if r["state"] == "DECODING"]
    umuts = [r["umut"] for r in rows]
    mpcts = [r["mpct"] for r in rows]
    log("")
    log("build %s: %d/%d DECODED audio (some un-muted frames)   states=%s"
            % (build, len(decoding), len(rows), [r["state"] for r in rows]))
    log("  un-muted per call = %s   muted%% = %s   (a full 8 s encrypted call is ~88-90 frames)"
            % (umuts, mpcts))
    if not decoding:
        log("VERDICT: ⛔ NO CALL DECODED ANY AUDIO — every received frame was muted (or the RX heard")
        log("  nothing). Encrypted decode is not working; do not read anything else off this build.")
        return 1
    # EVERY call must be DECODING. A gate that scores muted% over only the decoding calls passes 1 DECODING + 1 VOID,
    # and failing only `sub == 0` still passes an INVALID call (the harness could not prove the key / the channel), a
    # NO-RX call (the receiver did not answer) or an ALL-MUTED call beside one good call. A build gate that passes
    # while a call received nothing certifies exactly the runs whose measurements are not admissible.
    bad = [(i + 1, r["state"]) for i, r in enumerate(rows) if r["state"] != "DECODING"]
    if bad:
        log("VERDICT: ⛔ %d of %d call(s) did not decode: %s. Reception is not proven on this build,"
                % (len(bad), len(rows), ", ".join("call %d %s" % b for b in bad)))
        log("  so no measurement from this run is admissible, however clean the calls that DID decode look.")
        return 1
    worst = max((r["mpct"] for r in decoding if r["mpct"] is not None), default=0)
    if worst >= 30:
        log("VERDICT: ⚠ PARTIAL — audio decodes but up to %d%% of frames are muted. The decrypt is not"
                % worst)
        log("  locking cleanly; report the muted% alongside any result, and fix the muting next.")
        return 0
    log("VERDICT: ✅ decoding cleanly — muted% low on every call. Measurements are admissible.")
    return 0


def _selftest():
    """Every call must be DECODING: one good call beside an INVALID / NO-RX / ALL-MUTED / VOID call fails."""
    D = dict(state="DECODING", umut=80, mpct=2, sub=90)
    cases = [("3 decoding", [D, D, D], 0),
             ("1 INVALID beside 2 decoding", [D, dict(state="INVALID(key unproven)", umut=80, mpct=2, sub=90), D], 1),
             ("1 NO-RX", [D, dict(state="NO-RX", umut=None, mpct=None, sub=None), D], 1),
             ("1 ALL-MUTED", [D, dict(state="ALL-MUTED", umut=0, mpct=100, sub=90), D], 1),
             ("1 VOID", [D, dict(state="VOID", umut=None, mpct=None, sub=0), D], 1),
             ("none decoding", [dict(state="VOID", umut=None, mpct=None, sub=0)], 1)]
    bad = 0
    for name, rows, want in cases:
        got = _verdict(lambda *_: None, "selftest", rows)
        print("  %-28s rc=%d %s" % (name, got, "ok" if got == want else "WRONG (want %d)" % want)); bad += got != want
    print("qualify selftest: %s" % ("PASS" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(_selftest())
