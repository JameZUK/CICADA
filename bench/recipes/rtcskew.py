"""rtcskew — measure (and optionally correct) the RTC difference between the two radios. Non-keying.

Why: frequency hopping derives the channel on BOTH radios from
    aesfh_hop_index(seed, rtc/HOP_SLOT_SECONDS, rtc/FH_DWELL_S, N)
so the schedule is shared ONLY as far as the two RTCs agree. Hops that do not re-acquire AT ALL (rather than slowly)
are the signature of two radios sitting on DIFFERENT channels, not of a slow retune.

The per-call `rtc0` values cannot answer it: each driver samples its own clock when IT starts, and the
RX arms several seconds before the TX keys, so their difference is skew PLUS that start offset and the
two cannot be separated. This reads both clocks at (nearly) the same instant instead.

METHOD — A, B, A. The host round-trip is what limits the answer, so it is MEASURED, not assumed: read
radio A, then B, then A again. B's clock is compared against A interpolated to B's read instant, and
the residual uncertainty is reported alongside the number. A skew far larger than that bound is real;
one inside it is not resolvable by this method and is reported as such rather than as zero.

Note: notation. `rtc set` parses its argument with parse_num, HEX by default. The value is formatted
with %x here deliberately. A decimal-looking value would set a completely different time (the exact
class of defect check_arg_notation.py exists for), and 'now' epochs are large enough that hex and
decimal never coincide.

Args: [set=1|now]  SET both radios to REAL UTC (the bench host's clock, Unix seconds, which is what the RTC holds:
      GPS writes epoch seconds and the status bar shows rtc % 86400 as UTC HH:MM). Each write is aligned to the
      host's next second boundary, so a radio is off by its command latency (~0.1-0.5 s), not by up to a second;
      the background time sync then pulls the slave onto the master (deadband 50 ms).
      [offset=<DECIMAL secs>]  with set: set the RX to UTC+offset, a DELIBERATE skew for the time-rotating-key arms
      (+20 = inside the +/-127-slot key-ID window, crossing a 30 s slot boundary on ~2/3 of overs; +10800 = 3 h,
      OUTSIDE it: the negative control, must not decode). For this run only: benchctl restores both clocks to UTC
      at teardown, so a skewed arm must key inside the same run. Decimal on the host; benchctl.rtc_set_utc does the
      %x itself.
Non-keying: reads the RTC and optionally writes it. Nothing touches the PA. Exit 1 when a clock cannot be read, or a
set did not hold (the TX off the host's UTC, or the two clocks still apart beyond the round-trip bound).
"""
import re
import time

import benchctl as B

RX_REQUIRED = False

# Note: the fraction is optional. `rtc` prints "rtc = 1757000000.123 s" when the fine clock is live and
# "rtc = 1757000000 s" when it is not; a pattern that requires `s` immediately after the digits matches NOTHING on
# the fine form, and a firmware improvement then presents as a dead instrument (check_recipe_parsers covers both).
RTC  = re.compile(r"rtc\s*=\s*(\d+)(?:\.(\d{1,3}))?\s*s")
FINE = re.compile(r"\[FINE\]")


def _read(sid):
    """Return (rtc_seconds_as_float, host_monotonic_at_read, fine) or (None, None, False).

    The fraction is the whole point: with whole seconds only, the method's floor is the RTC tick itself and a
    sub-second skew (most of a dwell) is invisible. `fine` is reported per radio rather than assumed: a radio whose
    prescaler shadow is unknown prints [WHOLE SECONDS ONLY], and its reading really is quantised to a second."""
    t0 = time.monotonic(); w0 = time.time()
    out = (B.mon(sid, "rtc", read_secs=8) or "").replace("\r", "\n")
    t1 = time.monotonic(); w1 = time.time()
    m = RTC.search(out)
    if not m:
        return (None, None, False, None)
    sec = float(m.group(1))
    if m.group(2):                       # zero-padded to 3 digits by the firmware
        sec += int(m.group(2)) / 1000.0
    return (sec, (t0 + t1) / 2.0, bool(FINE.search(out)), (w0 + w1) / 2.0)


def _measure():
    """ONE A, B, A measurement (the method in the docstring) — used for the reading AND for the check after a set.
    Returns None when a radio did not answer, else a dict: skew (RX - TX, s), bound (+/- s), fine, the raw reads, and
    tx_host (TX's clock minus the host's UTC, both at the RX read instant).
    The after-set check uses this same method, never two sequential reads against a fixed bound: with a remote radio
    a read takes ~2.25 s, so the read latency alone would fail a set that held (while this method reads the same
    clocks at -0.005 s), and a "TX-host" sample from the start of the first read against the host clock after both
    is skewed the same way."""
    a_1, ta_1, fa1, _ = _read(B.TX_ID)
    b_v, tb, fb, wb = _read(B.RX_ID)
    a_2, ta_2, fa2, _ = _read(B.TX_ID)
    if None in (a_1, b_v, a_2):
        return None
    fine = fa1 and fa2 and fb
    span = ta_2 - ta_1
    frac = (tb - ta_1) / span if span > 0 else 0.0
    a_at_b = a_1 + (a_2 - a_1) * frac               # TX's clock interpolated to the instant RX was read
    # The floor: with the fine read the only remaining term is the host round trip, so the bound is span/2
    # (typically tens of milliseconds). When either radio reports [WHOLE SECONDS ONLY] the whole-second floor is
    # still the truth and is used: claiming millisecond resolution from a coarse reading is the confident-wrong-number
    # failure.
    bound = (span / 2.0) if fine else max(1.0, span / 2.0)
    return {"skew": b_v - a_at_b, "bound": bound, "fine": fine, "a_1": a_1, "a_2": a_2, "b": b_v, "span": span,
            "tb": tb - ta_1, "a_at_b": a_at_b, "fa": fa1 and fa2, "fb": fb, "tx_host": a_at_b - wb}


def run(ctx, args):
    m = _measure()
    if m is None:
        ctx.log("  ⛔ could not read `rtc` from both radios — no verdict.")
        return 1
    fine, skew, bound, a_at_b, span = m["fine"], m["skew"], m["bound"], m["a_at_b"], m["span"]
    a_1, a_2, b_v, fa, fb = m["a_1"], m["a_2"], m["b"], m["fa"], m["fb"]
    ctx.log("  TX(%s) rtc = %.3f -> %.3f over %.1f s of host time%s"
            % (B.TX_ID, a_1, a_2, span, "" if fa else "   [COARSE - whole seconds only]"))
    ctx.log("  RX(%s) rtc = %.3f, read %.1f s into that window%s"
            % (B.RX_ID, b_v, m["tb"], "" if fb else "   [COARSE - whole seconds only]"))
    ctx.log("")
    ctx.log("  RX - TX = %+.3f s   (resolvable to about +/-%.3f s)" % (skew, bound))

    if abs(skew) <= bound:
        if fine:
            # With the fine read the sub-second IS the reading, and the residual is the host round trip rather than
            # the clock. "The schedule is shared" is never claimed whatever the bound: at +/-2.26 s (a remote radio)
            # that is up to 28 % of every dwell, so the line states the bound as a fraction of a dwell.
            ctx.log("  => the clocks agree to within +/-%.0f ms, which is the HOST ROUND TRIP, not the clock: up to "
                    "%.1f%% of an 8 s dwell is not resolvable from here.%s"
                    % (bound * 1000.0, bound / 8.0 * 100.0,
                       "" if bound <= 0.5 else " For sub-second agreement read the over-the-air time sync (`rtc sync`)."))
        else:
            ctx.log("  => agreement is only to within a WHOLE SECOND, because at least one radio has no "
                    "fine clock (its `rtc` says [WHOLE SECONDS ONLY]). A sub-second offset still splits "
                    "a dwell and cannot be seen from here. Check `rtc` on each radio: psc=0 means the "
                    "prescaler shadow is unset, i.e. rtc_boot() failed.")
    else:
        ctx.log("  => THE CLOCKS DISAGREE BY %.0f SECONDS. The hop schedule is derived from the RTC, so "
                "the radios are NOT on a common schedule:" % abs(skew))
        for nm, v in (("TX", a_at_b), ("RX", float(b_v))):
            ctx.log("       %s: slot(/30)=%d  dwell-ctr(/2)=%d" % (nm, int(v) // 30, int(v) // 2))
        ctx.log("     Different slot AND different counter => a different channel sequence entirely. "
                "Any agreement observed on air is then coincidence or off-channel capture, NOT a "
                "shared schedule.")

    if args.get("set"):
        # Every set is UTC, through benchctl.rtc_set_utc, the one setter every recipe uses. offset= skews the RX for
        # THIS run only: benchctl puts both back on UTC at teardown.
        offset = int(args.get("offset", "0"), 10)
        ctx.log("")
        ctx.log("  setting BOTH radios to the host's UTC (%s), each on a second boundary%s"
                % (time.strftime("%Y-%m-%d %H:%M:%S UTC", time.gmtime()),
                   ("; RX %+d s (deliberate, undone at teardown)" % offset) if offset else ""))
        for sid, off in ((B.TX_ID, 0), (B.RX_ID, offset)):
            v, r = B.rtc_set_utc(sid, off)
            ctx.log("    %s -> %d (%s) : %s" % (sid, v, time.strftime("%H:%M:%S", time.gmtime(v)),
                                                 " ".join(r.split())[:40]))
        m2 = _measure()                              # the SAME A, B, A method as the reading above
        if m2 is None:
            ctx.log("  ⛔ after: could not RE-READ both clocks — the set is UNCONFIRMED.")
            return 1
        d = m2["skew"] - offset
        ctx.log("  after: RX - TX = %+.3f s (+/-%.3f s)  (requested offset %+d, residual %+.3f; TX-host %+.1f s)"
                % (m2["skew"], m2["bound"], offset, d, m2["tx_host"]))
        if abs(m2["tx_host"]) > B.CLOCK_TOL_S + m2["bound"]:
            ctx.log("  ⛔ TX is %+.1f s from the host's UTC after setting — the set did not hold." % m2["tx_host"])
            return 1
        if abs(d) <= m2["bound"]:
            if offset:
                ctx.log("  ✅ RX SKEWED by %+d s (residual %.3f s, inside the +/-%.3f s host round trip). Deliberately off"
                        " a common schedule for THIS run only — benchctl restores UTC at teardown."
                        % (offset, abs(d), m2["bound"]))
            else:
                ctx.log("  ✅ CLOCKS ALIGNED to within the +/-%.3f s host round trip (residual %+.3f s). For a sub-second"
                        " agreement the over-the-air time sync is the instrument (`rtc sync`), not the host." % (m2["bound"], d))
        else:
            ctx.log("  ⛔ STILL %.3f s APART after setting (more than the +/-%.3f s round trip), so the set did not hold."
                    " Do NOT run an FH test on this." % (abs(d), m2["bound"]))
            return 1
    return 0
