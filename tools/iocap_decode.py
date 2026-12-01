#!/usr/bin/env python3
"""iocap_decode.py — decode a multi-bus I/O capture ring into ONE timeline.

Pairs with the stock-image capture patch builder (build_sctcap_d878_iocap.py). The dump is a raw CPS read-back of the
SRAM span that covers the ring; the geometry is NOT guessed here — it is read out of the self-describing header the
trampoline writes, which is the whole reason that header exists.

Refuses to decode on a magic mismatch (a stale ring survives a brief power cycle and would otherwise be silently decoded
as current) and reports canary damage as VOID rather than as data, because the ring shares SRAM with live firmware
globals and a disturbed canary means the run cannot be trusted.

  python3 iocap_decode.py dump.bin              # timeline
  python3 iocap_decode.py --selftest            # round-trip the decoder against a synthetic ring
"""
import re
import os, sys, struct, collections

# --names: append a verified/inferred semantic name to each RF/HPI line (iocap_names.py). Additive —
# the raw id is always kept. Guarded so a missing legend never breaks decoding.
try:
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import iocap_names as _names
except Exception:
    _names = None
NAMES = False


def _annot(bus, det):
    return (_names.annotate(bus, det) if (NAMES and _names) else "")

# ── RING MAGIC ────────────────────────────────────────────────────────────────────────────────────
# Note: SINGLE SOURCE. The builder owns this value; a duplicated copy here goes stale the moment the builder bumps it,
# and the decoder then REFUSES a perfectly good dump ("magic ... not found") from a freshly flashed image. Read it from
# the builder when the builder is reachable, and otherwise fall back to the table of magics shipped — which also lets
# the decoder say WHICH build wrote a dump instead of only that it disagrees.
KNOWN_MAGICS = {
    0xA11846AF: "OUR MONITOR's tape, v6 — + GPIO edges, GPIO snapshots, analog nodes, PA edge",
    0xA11846AE: "OUR MONITOR's rf tape, v5 — same 40-byte records, now DWT-stamped. NO GPIO/ANALOG/PA records exist in an AE dump — absence is NOT quiet",
    0xA11846C5: "v23: inbound HPI is len_lo+6 — pre-C5 dumps DROP THE LAST BYTE of every RX frame",
    0xA11846C4: "v22: + A3 EXTI0/PTT (hardware t=0) and G3 PTT sensing; A2/A4 dropped",
    0xA11846C3: "v21: tick ISRs record only — never drain from an interrupt",
    0xA11846C2: "v20: A2 filtered to cal/codeplug; lap only on a record boundary",
    0xA11846C1: "v19: + A2 NAND reads (cal / codeplug / channel entry)",
    0xA11846C0: "v18: + A4 tick ISRs (TIMER5 100 ms, TIMER6 1 ms decimated)",
    0xA11846BF: "v17: + A1 analog nodes (DAC0/DAC1/varactor PWM) + T2 full-packet packing",
    0xA11846BD: "v15: K1 redone — full-rate DWT + software tick_hi + RTC seconds (the >>4 was wrong)",
    0xA11846BC: "v14: arm expires on a RECORD BUDGET (the clock deadline was undiagnosable)",
    0xA11846BB: "v13: + in-band STATS records — counters without a CPS session",
    0xA11846BA: "v12: io_stream exit-reason counters — the drain says WHY it stopped",
    0xA11846B9: "v11: ARM anchors the stream cursor — overrun counted history, not loss",
    0xA11846B8: "v10: the arm EXPIRES — an armed stream could block its own disarm",
    0xA11846B7: "v9: STAGE 1 — coverage descriptor, cursor drain, tick>>4 (wrap 572.7 s)",
    0xA11846B6: "v8: GPIO masks ENFORCED again — PE7-PE14 (keypad columns / LCD data) excluded",
    0xA11846B5: "v7: CPS read freezes the ring (consistent snapshot) + disarms",
    0xA11846B4: "v6: arm/disarm mutual exclusion (any non-arm CPS read disarms)",
    0xA11846B3: "v5s4: + read values, + GPIO (edge-only), + stream-capable",
    0xA11846AD: "AMBIGUOUS — TWO DIFFERENT PRODUCERS SHIPPED THIS MAGIC. The stock iocap patch\n                 (5fb4eb5, 7953a3b) and OUR MONITOR's rf tape (ddbe2e5) both used it, for\n                 DIFFERENT record layouts. Tell them apart by SIZE: a stock readback is 6316 B\n                 (HDR 192 + 3 segments x 40 B), the monitor's tape is 5848 B (HDR 96, 143 recs).\n                 Refused rather than guessed. The monitor moved to a11846ae, stock to a11846c5.",
    0xA11846AC: "v3: timestamped 40-B records, DWT tick per record",
    0xA11846AA: "v1: 868-based inbound patch (do NOT use as a receiver reference)",
}

# Note: ACCEPTING A MAGIC IS A CLAIM ABOUT RECORD LAYOUT, NOT JUST ABOUT AGE. Only versions that encode
# records IDENTICALLY may be decoded by this file; anything else would mis-decode SILENTLY, which is
# far worse than refusing. v5s4 -> v6 changed the CPS arm path only and left records untouched, so the
# two are interchangeable. v3 and v1 predate the GPIO/read-value tags and the bit-7 AUX escape, so a
# v3 dump decoded here would produce plausible-looking WRONG events. Refuse those, by name.
LAYOUT_COMPATIBLE = {0xA11846AF, 0xA11846AE, 0xA11846C5, 0xA11846C4, 0xA11846C3, 0xA11846C2, 0xA11846C1, 0xA11846C0, 0xA11846BF, 0xA11846BD, 0xA11846BC, 0xA11846BB, 0xA11846BA, 0xA11846B9, 0xA11846B8, 0xA11846B7, 0xA11846B6, 0xA11846B5, 0xA11846B4, 0xA11846B3}
# Note: B6 differs from B5 in COVERAGE, not in record layout. B7 additionally changes the TICK SCALE, which
# IS a semantic change — but refusing it would be wrong, because a B6 dump is still good data that
# simply ticks 16x faster. So the scale is applied PER MAGIC below. Anything not listed here is refused
# rather than silently mis-decoded.
# Note: B7..BC shift the stamp right by 4. That does NOT extend the wrap (a 28-bit value still wraps in 35.791 s) — it
# only costs 4 bits of resolution, and the bogus comparison it enables is what kills the arm. BD reverts to full rate
# and extends the range properly, with tick_hi + the RTC.
TICK_SHIFT = {0xA11846AF: 0, 0xA11846AE: 0, 0xA11846C5: 0, 0xA11846C4: 0, 0xA11846C3: 0, 0xA11846C2: 0, 0xA11846C1: 0, 0xA11846C0: 0, 0xA11846BF: 0, 0xA11846BD: 0, 0xA11846BC: 4, 0xA11846BB: 4, 0xA11846BA: 4, 0xA11846B9: 4, 0xA11846B8: 4, 0xA11846B7: 4}          # magic -> right-shift applied to the DWT stamp on the device
# A B5 dump can have been taken with EITHER the 6-pin GPIO whitelist or the all-16 build whose masks were dead. If a
# capture's GPIO content matters, require B6 or later before concluding from it.


def _builder_magic():
    import re as _re
    import private_ref   # the builder is not distributed: the maintainer's tree, or deployed flat beside this file
    try:
        m = _re.search(r"^MAGIC_VAL\s*=\s*(0x[0-9A-Fa-f]+)", open(private_ref.path("re/build_sctcap_d878_iocap.py")).read(),
                       _re.M)
    except OSError:
        return None
    return int(m.group(1), 16) if m else None


def _monitor_magic():
    """Our monitor's rf-tape magic, read from the firmware source (not copied here)."""
    import re as _re
    here = os.path.dirname(os.path.abspath(__file__))
    for c in (os.path.join(here, "..", "firmware", "monitor", "src", "radio", "rf.inc.c"),
              os.path.join(here, "rf.inc.c")):
        try:
            m = _re.search(r"^#define\s+RFTAPE_MAGIC\s+(0x[0-9A-Fa-f]+)", open(c).read(), _re.M)
            if m:
                return int(m.group(1), 16)
        except OSError:
            continue
    return None


MAGIC = _builder_magic() or max(KNOWN_MAGICS)
# THE TWO PRODUCERS MUST NEVER SHARE A MAGIC: one magic shipped by BOTH the stock capture patch and the monitor's rf
# tape, for different record layouts, would let either firmware's dump decode as the other's. This decoder reads BOTH
# values from BOTH sources and refuses to run if they ever collide — the check costs nothing and the failure it prevents
# is silent mis-decoding, which is the worst kind this tool can produce.
_MON = _monitor_magic()
if _MON is not None and _MON == MAGIC:
    raise SystemExit("MAGIC COLLISION: the monitor's RFTAPE_MAGIC and the stock builder's MAGIC_VAL "
                     "are both %08x. They encode records differently; bump one." % MAGIC)
H = dict(magic=0, seq=4, frozen=8, trunc=12, nrec=16, recsz=20, nseg=24,
         tick0=52, rcu_ctl=56, rcu_cfg0=60, rcu_cfg1=64, hdr_va=68,
         busy=84, streamed=88, arm=92)
# C1 — present only from B7. Read through cov() so a pre-B7 dump reports 'unknown' rather
# than decoding whatever those bytes happened to be (they were the first ring canary).
HCOV = dict(cov_flags=96, cov_gpio_ac=100, cov_gpio_e=104, cov_filt=108, cov_rfrd=112,
            stream_rd=116, stream_overrun=120)
# B8+ the arm's own expiry. Note: From BC the field at 128 is a RECORD BUDGET, not seconds: the
# time-based deadline was removed after arm_tick came back AHEAD of every stamp in its own ring.
# +132 is VESTIGIAL from the removed clock deadline — nothing writes it, so it is not read here.
HARM = dict(arm_budget=128)
# BA+: WHY the drain stopped. Reported as a line, because inferring it from sent/busy/overrun arithmetic is unreliable
# (wrong twice in three runs).
HEXIT = dict(x_notarm=136, x_expired=140, x_settle=144, x_devstate=148, x_empty=152)
# BD+: io_stream is non-reentrant; this counts calls that found the guard held. Non-zero is
# NORMAL (hooks fire from ISRs and thread context) and is the proof the guard is doing work.
HGUARD = dict(x_guard=172)
# BD+: the two clocks. tick_hi extends the 35.791 s DWT stamp; rtc_* are stock's own SECONDS
# counter (RE'd at real 0x08007134), independent of the DWT entirely — so the extension can be
# VERIFIED rather than trusted.
HCLK = dict(tick_hi=156, tick_prev=160, rtc_arm=164, rtc_deadline=168)
TAG_AUX, SUB_RFW, SUB_RFR, SUB_HPITX, SUB_GPIO = 0x80, 0x01, 0x02, 0x03, 0x04
# ONE port-id map, used by both SUB_GPIO and SUB_GPIOSNAP. Restating it is how they drifted apart.
PORTID = {0x42: "A", 0x43: "B", 0x44: "C", 0x45: "D", 0x46: "E"}
SUB_GPIOSNAP = 0x05      # full GPIO register snapshot: one record per port, CRL/CRH/IDR/ODR
SUB_STATS    = 0x06      # the drain's own counters, in band — no CPS session needed
SUB_ANALOG   = 0x07      # A1: DAC0 (PA APC), DAC1 (ref trim), TIMER2-CH0 (varactor PWM)
SUB_PTT      = 0x0A      # A3: the EXTI0 PTT edge — the hardware t=0
SUB_GPIN     = 0x0B      # G3: a GPIO input stock READ (whitelisted to PTT)
SUB_SND      = 0x0C      # stock's sound player (kind 1 = id) / note player (kind 2 = Hz) + beep hardware state
# 0x0D is the MONITOR's, not stock's. The monitor does not key from a PTT press and on this hardware PD0 carries the
# SCT's RF_TIMING slot clock, so emitting its key edge as SUB_PTT would file it under a different physical signal. The
# PA edge is the RF anchor: the MCU stamps DWT here and the IQ capture shows the carrier rise, which is what lets a
# firmware timeline and an RF observation be joined.
SUB_PAEDGE   = 0x0D      # monitor only: the PE5 external-PA key edge
SUB_TICK     = 0x08      # A4: the 1 ms / 100 ms tick ISRs stock schedules against
SUB_NAND     = 0x09      # A2: SPI-NAND reads — how stock loads cal and the codeplug      # A1: DAC0 (PA APC), DAC1 (ref trim), TIMER2-CH0 (varactor PWM)


def u32(b, o): return struct.unpack_from('<I', b, o)[0]


def core_hz(rcu_cfg0, hxtal=12_000_000):
    """Derive the DWT tick rate from the captured RCU_CFG0 instead of assuming it.

    Both firmwares happen to run at 120.000 MHz today (verified: stock 0x0021840a and ours
    0x00a1c40a both decode to PLLSEL=HXTAL, PLLMF x10, AHB /1 — they differ only in the ADC and USB
    prescalers). Hardcoding that would turn any future clock change into a silently skewed timeline
    rather than a visible one, which is exactly the failure mode this capture format exists to avoid."""
    if not rcu_cfg0:
        return 120e6
    scs = rcu_cfg0 & 3
    if scs != 2:
        return float(hxtal if scs == 1 else 8_000_000)
    mf = ((rcu_cfg0 >> 18) & 0xF) | (((rcu_cfg0 >> 27) & 1) << 4)
    mult = mf + 2 if mf <= 14 else mf + 1
    src = hxtal // 2 if ((rcu_cfg0 >> 17) & 1) else hxtal
    ahb = (rcu_cfg0 >> 4) & 0xF
    div = {8: 2, 9: 4, 10: 8, 11: 16, 12: 64, 13: 128, 14: 256, 15: 512}.get(ahb, 1)
    return float(src * mult) / div


def tick_hz(g):
    """Ticks per second for THIS dump's stamps.

    Note: USE THIS, NEVER core_hz(), to turn a stamp into time. core_hz() is the CORE clock; from B7 the
    device shifts the stamp right by 4 (K1), so the two differ by 16x. Putting the scaling in one
    place is deliberate: three call sites each remembering it is three chances to publish a timeline
    that is silently 16x wrong."""
    return core_hz(g['rcu_cfg0']) / float(1 << g.get('tick_shift', 0))


def wrap_seconds(g):
    """How long this dump's stamp can run before it wraps.

    Note: The width is 32 - tick_shift bits, NOT 32: a right-shifted stamp is a NARROWER value at a SLOWER rate, and
    those cancel exactly. Computing 2**32 / tick_hz here would make a >>4 stamp look like a 572.7 s window when it still
    wraps in 35.791 s."""
    return (2 ** (32 - g.get('tick_shift', 0))) / tick_hz(g)


def parse(dump):
    hdr_off = None
    for o in range(0, len(dump) - 4, 4):
        if u32(dump, o) in LAYOUT_COMPATIBLE:
            hdr_off = o
            break
    if hdr_off is None:
        # Name the version if we recognise it — "REFUSED: stale v3 ring" is actionable, a bare
        # mismatch is not.
        seen = [u32(dump, o) for o in range(0, min(len(dump), 4096) - 4, 4)]
        old = next((m for m in seen if m in KNOWN_MAGICS), None)
        if old is not None:
            raise SystemExit("REFUSED: ring written by %08x (%s) — that build encodes records "
                             "DIFFERENTLY and would mis-decode here. Re-flash, or decode it with the "
                             "matching tool version." % (old, KNOWN_MAGICS[old]))
        raise SystemExit("REFUSED: no known ring magic found — wrong image, or the ring was never "
                         "initialised (no hook ever fired). Expected one of: %s"
                         % ", ".join("%08x" % m for m in sorted(LAYOUT_COMPATIBLE, reverse=True)))
    found = u32(dump, hdr_off)
    if found != MAGIC:
        # Layout-compatible but not the current build: decode it, and SAY SO. A dump from an older
        # image is a real finding — the radio is not running what you think it is.
        print("  NOTE: dump written by %08x (%s); current builder is %08x"
              % (found, KNOWN_MAGICS[found], MAGIC), file=sys.stderr)
    g = {k: u32(dump, hdr_off + v) for k, v in H.items()}
    base_va = g['hdr_va'] - hdr_off
    if g['recsz'] == 0 or g['nrec'] == 0:
        raise SystemExit("REFUSED: degenerate geometry nrec=%d recsz=%d" % (g['nrec'], g['recsz']))
    segs = []
    for i in range(g['nseg']):
        b = u32(dump, hdr_off + 28 + 8 * i)
        n = u32(dump, hdr_off + 32 + 8 * i)
        segs.append((b, n))
    if sum(n for _, n in segs) != g['nrec']:
        raise SystemExit("REFUSED: segment table sums to %d but nrec=%d"
                         % (sum(n for _, n in segs), g['nrec']))
    # C1: the coverage descriptor exists only from B7. Absent => 'unknown', never a fabricated value.
    # COVERAGE IS A STOCK-RING FIELD AND THE MONITOR'S RING DOES NOT HAVE IT. The monitor's ring uses a 96-byte header;
    # the offsets the C1 descriptor lives at are, in that layout, the CANARY — so keying coverage on where a magic sorts
    # renders 0xA5 filler as configuration (`gpio A=a5a5 C=a5a5 E=a5a5 ... tick>>165` for a good capture). Coverage
    # depends on the RING FORMAT. Presenting filler as coverage is worse than saying UNKNOWN: it invites a reader to
    # conclude the GPIO mask was 0xa5a5.
    MONITOR_MAGICS = {0xA11846AF, 0xA11846AE, 0xA11846AD}
    if found in MONITOR_MAGICS:
        print("coverage: UNKNOWN — this is OUR MONITOR's ring (96-byte header), which carries no C1"
              " descriptor. Its coverage is whatever `rf tape` was armed with.", file=sys.stderr)
    elif found in TICK_SHIFT or found >= 0xA11846B7:
        for k, v in HCOV.items():
            g[k] = u32(dump, hdr_off + v)
    if found >= 0xA11846B8:
        for k, v in HARM.items():
            g[k] = u32(dump, hdr_off + v)
        g["arm_secs"] = g["arm_budget"]      # back-compat for pre-BC readers
    if found >= 0xA11846BA:
        for k, v in HEXIT.items():
            g[k] = u32(dump, hdr_off + v)
    if found >= 0xA11846BD:
        for k, v in HCLK.items():
            g[k] = u32(dump, hdr_off + v)
        for k, v in HGUARD.items():
            g[k] = u32(dump, hdr_off + v)
    g['tick_shift'] = TICK_SHIFT.get(found, 0)
    return g, segs, base_va


def coverage(g):
    """Human-readable statement of what this capture COULD have seen.

    The whole point of C1: a dump that cannot state its own coverage supports no completeness claim.
    Pre-B7 dumps say so explicitly rather than implying full coverage."""
    if 'cov_flags' not in g:
        return ("coverage: UNKNOWN — this dump predates the C1 descriptor (magic %08x). It cannot say "
                "which buses were hooked or what its filters discarded, so it CANNOT support a "
                "completeness claim." % g['magic'])
    f = g['cov_flags']
    trig = {0: "none", 1: "key", 2: "full"}.get((f >> 4) & 3, "?")
    on = lambda b, n: n if f & b else n.lower() + "=off"
    filt, rfrd = g['cov_filt'], g['cov_rfrd']
    hf, hm, ts, nrf = (filt >> 24) & 0xFF, (filt >> 16) & 0xFF, (filt >> 8) & 0xFF, filt & 0xFF
    skips = " ".join("%02x" % ((rfrd >> (8 * i)) & 0xFF) for i in range(min(nrf, 4))) or "none"
    return ("coverage: %s %s %s %s  trig=%s   gpio A=%04x C=%04x E=%04x   "
            "hpifilt=%s   rfrd_skip=%s   tick>>%d"
            % (on(1, "HPI"), on(2, "RF"), on(4, "GPIO"), on(8, "STREAM"), trig,
               (g['cov_gpio_ac'] >> 16) & 0xFFFF, g['cov_gpio_ac'] & 0xFFFF, g['cov_gpio_e'] & 0xFFFF,
               "OFF" if hm == 0xFF else "drop field %02x len>=%d" % (hf, hm), skips, ts))


def canaries(dump, segs, base_va, recsz):
    bad = []
    for b, n in segs:
        lo, hi = b - 16 - base_va, b + n * recsz - base_va
        if lo < 0 or hi + 16 > len(dump):
            bad.append(("segment %08x outside dump" % b, "", ""))
            continue
        if dump[lo:lo + 16] != b'\xA5' * 16:
            bad.append(("%08x canary_lo" % (b - 16), dump[lo:lo + 16].hex(), 'a5' * 16))
        if dump[hi:hi + 16] != b'\x5A' * 16:
            bad.append(("%08x canary_hi" % (b + n * recsz), dump[hi:hi + 16].hex(), '5a' * 16))
    return bad


def records(dump, g, segs, base_va):
    nrec, recsz, total = g['nrec'], g['recsz'], g['seq']
    slots = []
    for b, n in segs:
        for i in range(n):
            slots.append(b + i * recsz)
    out = []
    for k, va in enumerate(slots):
        if total <= k:
            continue                      # slot never written
        seq = k + ((total - 1 - k) // nrec) * nrec
        o = va - base_va
        if o + recsz > len(dump):
            continue
        out.append((seq, dump[o:o + recsz]))
    out.sort(key=lambda x: x[0])
    return out


def decode(recs):
    """Absolute-order records -> events, unwrapping the stamp counter.

    Note: The stamp is in DEVICE TICKS, whose size depends on the magic (B7..BC shift right by 4: a coarser tick, the
    same 35.791 s wrap). Unwrapping here is only correct while consecutive records are closer together than one wrap
    period — a longer GAP wraps with no observer and is invisible (BD adds tick_hi + the RTC for that). Callers must
    scale with tick_hz() (core_hz() >> tick_shift)."""
    ev, hi, prev = [], 0, None
    for seq, r in recs:
        t = u32(r, 36)
        if prev is not None and t < prev:
            hi += 1 << 32
        prev = t
        tag = r[0]
        if tag & TAG_AUX:
            sub = tag & 0x7F
            if sub == SUB_RFW:
                ev.append((hi + t, seq, 'RF-WR', "reg %02x = %04x" % (r[1], (r[2] << 8) | r[3])))
            elif sub == SUB_RFR:
                ev.append((hi + t, seq, 'RF-RD', "reg %02x -> %04x" % (r[1], (r[2] << 8) | r[3])))
            elif sub == SUB_NAND:
                a, n_ = u32(r, 4), u32(r, 8)
                zone = ("factory cal" if 0x02F60000 <= a < 0x02F80000 else
                        "codeplug" if 0x02F00000 <= a < 0x02F60000 else "")
                ev.append((hi + t, seq, 'NAND', "read %08x len=%d %s" % (a, n_, zone)))
            elif sub == SUB_TICK:
                ev.append((hi + t, seq, 'TICK', "TIMER%d  ms_count=%d" % (r[1], u32(r, 4))))
            elif sub == SUB_PTT:
                ev.append((hi + t, seq, 'PTT', "EXTI0 edge  PD0=%d  GPIOD_IDR=%04x"
                           % (r[1], u32(r, 4) & 0xFFFF)))
            elif sub == SUB_GPIN:
                ev.append((hi + t, seq, 'GPIN', "read port %02x  IDR=%04x mask=%04x"
                           % (r[1], u32(r, 4) & 0xFFFF, u32(r, 8) & 0xFFFF)))
            elif sub == SUB_SND:
                q = [u32(r, 4 + 4 * i) for i in range(8)]
                kind = "SOUND id=%d" % (r[2] | (r[3] << 8)) if r[1] == 1 else "NOTE hz=%d" % (r[2] | (r[3] << 8))
                ev.append((hi + t, seq, 'SND', "%-14s T3ctl=%04x T3cv=%d T4ctl=%04x T4car=%d T4psc=%d PB9=%x PA7=%d PE=%04x"
                           % (kind, q[0] & 0xFFFF, q[1] & 0xFFFF, q[2] & 0xFFFF, q[3] & 0xFFFF, q[4] & 0xFFFF,
                              (q[5] >> 4) & 0xF, (q[6] >> 7) & 1, q[7] & 0xFFFF)))
            elif sub == SUB_ANALOG:
                q = [u32(r, 4 + 4 * i) for i in range(8)]
                ev.append((hi + t, seq, 'ANALOG',
                           "dac0=%d dac1=%d pwm=%d/%d  dacctl=%08x t2ctl=%08x apb1en=%08x"
                           % (q[0] & 0xFFF, q[1] & 0xFFF, q[2] & 0xFFFF, q[3] & 0xFFFF,
                              q[4], q[5], q[6])))
            elif sub == SUB_STATS:
                q = [u32(r, 4 + 4 * i) for i in range(8)]
                ev.append((hi + t, seq, 'STATS',
                           "seq=%d sent=%d busy=%d overrun=%d | notarm=%d rtc=%ds devstate=%d "
                           "tick_hi=%d" % tuple(q)))
            elif sub == SUB_GPIOSNAP:
                # port id is the compact (base>>10) form used by SUB_GPIO — use the SUB_GPIO map (PORTID), never a
                # restated one: in that form A is 0x42 and B is 0x43, and a hand-written {0x10:"A", 0x11:"B", ...}
                # renders ports A and B as "p42"/"p43".
                pid = PORTID.get(r[1], "p%02x" % r[1])
                crl, crh, idr, odr = (u32(r, 4), u32(r, 8), u32(r, 12), u32(r, 16))
                ev.append((hi + t, seq, 'GPIOSNAP',
                           "P%s CRL=%08x CRH=%08x IDR=%08x ODR=%08x" % (pid, crl, crh, idr, odr)))
            elif sub == SUB_GPIO:
                # whitelist-only: PE6 antenna, PE5 ext PA, PE3 amp, PE2 USB, PA7 audio, PC4 RX path
                port = PORTID.get(r[1], "p%02x" % r[1])
                mask = (r[2] << 8) | r[3]
                # Note: KEEP THIS IN STEP WITH mon.h's NAMED PIN HELPERS. A pin driven through the HAL but
                # missing here renders as "?", which reads like an unknown pin rather than a missing
                # table entry.
                PINS = {"E": ((0x40, "PE6-ant"), (0x20, "PE5-extPA"), (0x10, "PE4-amp2"),
                               (0x08, "PE3-amp"), (0x04, "PE2-usb"), (0x01, "PE0-rxled")),
                        "A": ((0x80, "PA7-audio"), (0x100, "PA8-rfpwr")),
                        "C": ((0x40, "PC6-rfpwr"), (0x10, "PC4-rxpath"))}
                names = [nm for bit, nm in PINS.get(port, ()) if mask & bit]
                ev.append((hi + t, seq, 'GPIO', "%s mask=%04x %s -> %s"
                           % (port, mask, ",".join(names) or "?", "SET" if r[4] else "CLR")))
            elif sub == SUB_HPITX:
                # MCU->SCT, stamped at the TRANSMIT INSTANT. The dispatcher hook skips stock's
                # build-time echo of this same frame, so an outbound frame appears exactly once.
                ln = r[1]
                pkt = r[2:2 + min(ln, 34)]
                fid = pkt[6] if len(pkt) > 6 else -1
                typ = pkt[5] if len(pkt) > 5 else -1
                ev.append((hi + t, seq, 'HPI-TX', "len=%d type=%02x field=%02x %s"
                           % (ln, typ & 0xff, fid & 0xff, pkt[:12].hex())))
            elif sub == SUB_PAEDGE:
                ev.append((hi + t, seq, 'PA-EDGE', "PE5 ext PA %s   GPIOD_IDR=%04x (PD0=%d RF_TIMING)"
                                                  "  GPIOE_ODR=%04x"
                           % ("ON" if r[1] else "off", u32(r, 4) & 0xFFFF, u32(r, 4) & 1,
                              u32(r, 8) & 0xFFFF)))
            else:
                ev.append((hi + t, seq, 'AUX?', "sub=%02x" % sub))
        elif tag == 0:
            continue
        else:
            pkt = r[1:1 + min(tag, 35)]
            fid = pkt[6] if len(pkt) > 6 else -1
            typ = pkt[5] if len(pkt) > 5 else -1
            # SELF-CHECK THE LENGTH, don't just print it. The frame declares its own payload size, so the record's
            # stored length is CHECKABLE: sync(3) + len(2) + type(1) + len_lo = len_lo+6. Hooks up to C4 used +5 and
            # silently truncated the last payload byte of every inbound frame — a field write arrived with its VALUE
            # missing — and nothing caught it because the stored length was derived from the same wrong expression
            # anyone would have checked it against. The data itself is the witness.
            short = ""
            if len(pkt) >= 5 and pkt[0:3] == b"\x84\xa9\x61":
                want = ((pkt[3] << 8) | pkt[4]) + 6
                if want != tag:
                    short = "  ⚠TRUNC stored=%d declared=%d(%+d)" % (tag, want, tag - want)
            ev.append((hi + t, seq, 'HPI-RX', "len=%d type=%02x field=%02x %s%s"
                       % (tag, typ & 0xff, fid & 0xff, pkt[:12].hex(), short)))
    return ev



RECSZ = 40          # a record is 40 bytes in every version this file accepts


def flat_records(blob):
    """Re-frame a FLAT record stream (what --raw writes) into records, resyncing on structure.

    The ring decoder above needs a header and a segment table; a streamed capture has neither — it is just records end
    to end — so the ring decoder reads an 84,178-record stream as ZERO lines, with a 'no known ring magic' refusal
    pointing at the image rather than at the file format.

    Byte-wise resync rather than assuming alignment: T2 packing makes records STRADDLE 64-byte USB
    packets, so a single lost packet removes a non-multiple of 40 and everything after it is
    misframed. Advancing one byte at a time until the structure validates recovers the remainder
    instead of discarding it, which matters when the capture cost someone standing at a radio.
    """
    out, i, n, resync = [], 0, 0, 0
    while i + RECSZ <= len(blob):
        r = blob[i:i + RECSZ]
        if _rec_ok(r):
            out.append((n, r)); n += 1; i += RECSZ
        else:
            resync += 1; i += 1
    return out, resync


PORTS = {0x42, 0x43, 0x44, 0x45, 0x46}       # (base>>10)&0xff for GPIOA..GPIOE


def _rec_ok(r):
    """Structural test for ONE record window, per sub-type.

    Note: EVERY SUB-TYPE NEEDS ITS OWN CHECK. Accepting a window because its TAG is known lets a random 40 bytes through
    whenever byte 0 happens to land on a legal value, which on a 3.4 MB capture is constantly: a stock key-down decode
    showed `dac0=2262 pwm=16406/56754`, `read port 2d`, `PD0=156`, and a monitor-only PA-EDGE record inside a STOCK
    capture — all garbage that passed on tag alone. Every one is refutable from the record's own fields, which is what
    this does.
    """
    tag = r[0]
    if tag & 0x80:
        sub = tag & 0x7F
        if sub == 0x01 or sub == 0x02:            # RF-WR / RF-RD: AT1846S registers are 7-bit
            return r[1] <= 0x7F
        if sub == 0x03:                            # HPI-TX: length, then the whole packet
            return 6 <= r[1] <= 34 and r[2:5] == b"\x84\xa9\x61"
        if sub == 0x04:                            # GPIO edge: known port, and a boolean direction
            return r[1] in PORTS and r[4] in (0, 1)
        if sub == 0x05 or sub == 0x0B:             # GPIOSNAP / GPIN: known port
            return r[1] in PORTS
        if sub == 0x07:                            # ANALOG: the DACs are 12-bit, the PWM 16
            return (u32(r, 4) <= 0xFFF and u32(r, 8) <= 0xFFF and u32(r, 12) <= 0xFFFF)
        if sub == 0x0A or sub == 0x0D:             # PTT edge / PA edge: r[1] is a level
            return r[1] in (0, 1)
        if sub == 0x06:                            # STATS: 8 counters; seq is the first and monotonic
            return True                            #   no cheap invariant — accepted, and rare
        return False
    # HPI-RX: tag IS the length, and the minimum legal frame is sync(3)+len(2)+type(1) = 6
    return 6 <= tag <= 0x7F and r[1:4] == b"\x84\xa9\x61"


def crosscheck(ev, g):
    """Compare the DWT-derived timeline against the RTC across STATS records.

    This is the point of carrying two clocks. The DWT stamp wraps every 35.791 s and both the
    decoder's unwrap-on-decrease and the firmware's tick_hi can miss a wrap that happens with no
    records in between — which is exactly what a CPS session produces. The RTC cannot: it counts
    seconds and does not wrap in 136 years. So any disagreement means a wrap WAS missed, and by how
    much, instead of a timeline that is quietly wrong.

    Returns a list of human-readable problems; empty means the two clocks agree.
    """
    hz = tick_hz(g)
    pts = []
    for t, _seq, bus, det in ev:
        if bus != 'STATS':
            continue
        m = re.search(r"rtc=(\d+)s", det)
        if m:
            pts.append((t, int(m.group(1))))
    if len(pts) < 2:
        return ["only %d STATS record(s) — too few to cross-check the clocks" % len(pts)] if pts else []
    bad = []
    wrap = 2 ** (32 - g.get('tick_shift', 0)) / hz
    for (t0, r0), (t1, r1) in zip(pts, pts[1:]):
        dwt_s = (t1 - t0) / hz
        rtc_s = r1 - r0
        # RTC resolution is 1 s, so ±2 s covers quantisation at both ends.
        if abs(dwt_s - rtc_s) <= 2.0:
            continue
        n = (rtc_s - dwt_s) / wrap
        # Note: TWO CAUSES, AND THEY ARE NOT THE SAME FINDING. The RTC is SETTABLE — rtc_set_counter has three callers
        # and the radio time-syncs from GPS — so a discrepancy is either an unobserved stamp wrap (a WHOLE number of
        # wraps, positive) or the wall clock being moved (arbitrary, often huge, and possibly negative). Calling a
        # time-set a "missed wrap" would corrupt the timeline it is supposed to protect.
        if rtc_s < 0 or n < 0:
            bad.append("RTC WENT BACKWARDS by %d s while the DWT advanced %.1f s — the wall clock was "
                       "SET (GPS sync or a settings change), not a wrap. Timeline is intact; the RTC "
                       "epoch is not." % (-rtc_s, dwt_s))
        elif abs(n - round(n)) < 0.05 and round(n) >= 1:
            bad.append("DWT says %.1f s but the RTC says %d s (deficit = %.2f stamp wraps) — records "
                       "stopped for longer than %.3f s and the gap was invisible" % (dwt_s, rtc_s, n, wrap))
        else:
            bad.append("DWT says %.1f s but the RTC says %d s (%.2f wraps — NOT a whole number, so "
                       "not a missed wrap): the wall clock was SET during the run" % (dwt_s, rtc_s, n))
    return bad


def report(dump):
    g, segs, base_va = parse(dump)
    print("magic %08x  seq/total=%d  frozen=%d  trunc=%d  nrec=%d recsz=%d nseg=%d"
          % (g['magic'], g['seq'], g['frozen'], g['trunc'], g['nrec'], g['recsz'], g['nseg']))
    print("hdr @ %08x   dump base %08x   segments: %s"
          % (g['hdr_va'], base_va, " ".join("%08x x%d" % s for s in segs)))
    print("RCU_CTL=%08x CFG0=%08x CFG1=%08x  tick0=%u   -> core %.3f MHz, stamp %.3f MHz "
          "(derived), wrap %.1f s"
          % (g['rcu_ctl'], g['rcu_cfg0'], g['rcu_cfg1'], g['tick0'], core_hz(g['rcu_cfg0']) / 1e6,
             tick_hz(g) / 1e6, wrap_seconds(g)))
    print(coverage(g))
    if 'stream_rd' in g:
        print("stream: cursor=%d streamed=%d busy=%d overrun=%d  (overrun is the ONLY real loss;"
              " busy means the endpoint was full and the cursor held)"
              % (g['stream_rd'], g['streamed'], g['busy'], g['stream_overrun']))
    if 'tick_hi' in g:
        print("clocks: tick_hi=%d (stamp wraps every %.3f s) rtc_arm=%ds rtc_deadline=%ds"
              % (g['tick_hi'], wrap_seconds(g), g['rtc_arm'], g['rtc_deadline']))
        if g['rtc_arm'] == 0:
            print("  ⚠ RTC read 0 at arm — the RTC is NOT running, so only the record budget can "
                  "release the arm, and tick_hi cannot be cross-checked.")
    if 'x_notarm' in g:
        print("drain exits: notarm=%d expired=%d settle=%d devstate=%d empty=%d  (these + sent + busy"
              " account for EVERY io_stream call, so the blocker is NAMED, not inferred)"
              % (g['x_notarm'], g['x_expired'], g['x_settle'], g['x_devstate'], g['x_empty']))
        if 'x_guard' in g:
            print("drain guard: %d call(s) found it held (io_stream is non-reentrant; hooks fire from "
                  "ISRs AND thread context, so a non-zero count is normal and is the guard working)"
                  % g['x_guard'])
    bad = canaries(dump, segs, base_va, g['recsz'])
    if bad:
        print("\n*** CANARY DAMAGE — RUN IS VOID, do not interpret these records ***")
        for w, got, want in bad:
            print("   %s got %s want %s" % (w, got, want))
    else:
        print("canaries: all intact")
    if g['seq'] > g['nrec']:
        print("ring WRAPPED %.1fx — holds the last %d of %d records" % (g['seq'] / g['nrec'], g['nrec'], g['seq']))
    ev = decode(records(dump, g, segs, base_va))
    if not ev:
        print("\nno records")
        return bad, ev
    t0 = ev[0][0]
    hz = tick_hz(g)
    print("\n     t(ms)   seq  bus     detail")
    for t, seq, bus, det in ev:
        print("  %9.3f %5d  %-6s %s%s" % ((t - t0) / hz * 1e3, seq, bus, det, _annot(bus, det)))
    prob = crosscheck(ev, g)
    if prob:
        print("\n*** CLOCK CROSS-CHECK ***")
        for p_ in prob:
            print("   " + p_)
        print("   (the RTC is the authority here — it does not wrap. A deficit in whole stamp wraps"
              " means records stopped for longer than %.3f s and the gap was invisible.)" % wrap_seconds(g))
    elif any(b == 'STATS' for _, _, b, _ in ev):
        print("\nclock cross-check: DWT and RTC agree across every STATS record")
    c = collections.Counter(b for _, _, b, _ in ev)
    print("\ntotals: " + "  ".join("%s=%d" % kv for kv in sorted(c.items())))
    rd = [d for _, _, b, d in ev if b == 'RF-RD']
    if rd and all(d.endswith('-> 0000') for d in rd):
        print("note: every RF-RD value is 0000 — this is a STOCK capture, whose entry-side hook can "
              "only see the register (stock's read primitive RETURNS its value). Read VALUES are "
              "available on our own captures only; do not read these zeros as chip state.")
    return bad, ev


def selftest():
    """Round-trip: build a synthetic ring with the SHIPPED geometry, decode it, check every field."""
    RECSZ, NREC = 40, 143
    segs = [(0x2001579c, 53), (0x20016820, 49), (0x20016164, 41)]
    HDR_VA = 0x2001572c
    base_va = HDR_VA
    end = max(b + n * RECSZ + 16 for b, n in segs)
    dump = bytearray(b'\x00' * (end - base_va))

    def w32(va, v): struct.pack_into('<I', dump, va - base_va, v)
    TOTAL = NREC + 7                       # deliberately WRAPPED, so ordering is actually exercised
    w32(HDR_VA + H['magic'], MAGIC); w32(HDR_VA + H['seq'], TOTAL)
    w32(HDR_VA + H['frozen'], 1); w32(HDR_VA + H['trunc'], 2)
    w32(HDR_VA + H['nrec'], NREC); w32(HDR_VA + H['recsz'], RECSZ)
    w32(HDR_VA + H['nseg'], len(segs)); w32(HDR_VA + H['hdr_va'], HDR_VA)
    for i, (b, n) in enumerate(segs):
        w32(HDR_VA + 28 + 8 * i, b); w32(HDR_VA + 32 + 8 * i, n)
    for b, n in segs:
        dump[b - 16 - base_va:b - base_va] = b'\xA5' * 16
        dump[b + n * RECSZ - base_va:b + n * RECSZ + 16 - base_va] = b'\x5A' * 16

    slots = [b + i * RECSZ for b, n in segs for i in range(n)]
    expect = {}
    for k, va in enumerate(slots):
        if TOTAL <= k: continue
        seq = k + ((TOTAL - 1 - k) // NREC) * NREC
        o = va - base_va
        if seq % 4 == 0:
            dump[o] = TAG_AUX | SUB_RFW; dump[o + 1] = 0x30
            dump[o + 2] = (seq >> 8) & 0xff; dump[o + 3] = seq & 0xff
            expect[seq] = ('RF-WR', "reg 30 = %04x" % (seq & 0xffff))
        elif seq % 4 == 1:
            dump[o] = TAG_AUX | SUB_RFR; dump[o + 1] = 0x1b
            dump[o + 2] = 0x82; dump[o + 3] = 0x89          # a plausible reg-0x0D-style status value
            expect[seq] = ('RF-RD', "reg 1b -> 8289")
        elif seq % 4 == 2:
            # len_lo=2 declares a TWO-byte payload (field id 0x1a AND its value 0x02), so the true
            # stored length is 2+6 = 8. The C4 hook stored 7 and lost the value; this record is now
            # the CORRECT shape, and the truncated one is exercised separately below.
            pkt = bytes([0x84, 0xa9, 0x61, 0x00, 0x02, 0x05, 0x1a, 0x02]) + bytes(27)
            dump[o] = 8; dump[o + 1:o + 1 + 35] = pkt[:35]
            expect[seq] = ('HPI-RX', 8)
        else:
            pkt = bytes([0x84, 0xa9, 0x61, 0x00, 0x02, 0x00, 0x3e]) + bytes(27)
            dump[o] = TAG_AUX | SUB_HPITX; dump[o + 1] = 7
            dump[o + 2:o + 2 + 34] = pkt[:34]
            expect[seq] = ('HPI-TX', 7)
        struct.pack_into('<I', dump, o + 36, (seq * 7000) & 0xffffffff)

    g, s2, bv = parse(bytes(dump))
    assert s2 == segs and bv == base_va and g['seq'] == TOTAL, "header round-trip FAILED"
    assert not canaries(bytes(dump), segs, bv, RECSZ), "canary check false-positived on a clean ring"
    ev = decode(records(bytes(dump), g, segs, bv))
    assert len(ev) == NREC, "expected %d records, got %d" % (NREC, len(ev))
    seqs = [e[1] for e in ev]
    assert seqs == sorted(seqs), "records not in absolute sequence order"
    assert seqs[0] == TOTAL - NREC and seqs[-1] == TOTAL - 1, \
        "wrap reconstruction wrong: %d..%d" % (seqs[0], seqs[-1])
    for t, seq, bus, det in ev:
        exp = expect[seq]
        assert bus == exp[0], "seq %d: bus %s != %s" % (seq, bus, exp[0])
        if not bus.startswith('HPI'): assert det == exp[1], "seq %d: %r != %r" % (seq, det, exp[1])
    print("PASS  header round-trip, %d records, wrap reconstruction (seq %d..%d), tags, canaries"
          % (len(ev), seqs[0], seqs[-1]))

    # PROVE THE TRUNCATION CHECK BY REINTRODUCING THE BUG. A guard that has never fired on data
    # it was written for is an assumption. Every HPI-RX record above is well-formed, so a clean
    # decode must be silent; re-storing the C4 length of 7 for a len_lo=2 frame must be flagged.
    assert not any("TRUNC" in e[3] for e in ev), "clean HPI-RX records must not be flagged"
    dT = bytearray(dump)
    nT = 0
    for va in slots:
        o = va - base_va
        if dT[o] == 8 and bytes(dT[o + 1:o + 4]) == b"\x84\xa9\x61":
            dT[o] = 7; nT += 1                      # exactly the C4 hook's len_lo+5
    assert nT, "selftest built no HPI-RX records to truncate"
    evT = decode(records(bytes(dT), g, segs, bv))
    flagged = [e for e in evT if "TRUNC" in e[3]]
    assert len(flagged) == len([e for e in ev if e[2] == 'HPI-RX']), \
        "the C4 off-by-one was NOT flagged on every HPI-RX record: %d of %d" \
        % (len(flagged), len([e for e in ev if e[2] == 'HPI-RX']))
    assert "stored=7 declared=8(-1)" in flagged[0][3], flagged[0][3]
    print("PASS  the C4 inbound-HPI off-by-one is detected on every RX record (stored=7, declared=8)")

    # EVERY RECORD TYPE THE MONITOR EMITS, rendered once: an emitter whose output has never been decoded is not
    # instrumentation — it is a hope. Built here the way the firmware builds them, so a layout change on either side
    # shows up as a failure rather than as a puzzling capture.
    dR = bytearray(RECSZ * 4)
    def _put(i, tag, body, tick):
        o = i * RECSZ
        dR[o] = tag
        dR[o + 1:o + 1 + len(body)] = body
        struct.pack_into('<I', dR, o + 36, tick)
    _put(0, TAG_AUX | SUB_GPIO, bytes([0x46, 0x00, 0x20, 1]), 1000)          # PE5 ext PA -> SET
    _put(1, TAG_AUX | SUB_GPIOSNAP,
         bytes([0x42, 0, 0]) + struct.pack('<4I', 0x44444444, 0x33333333, 0x0080, 0x0080), 2000)
    _put(2, TAG_AUX | SUB_ANALOG,
         bytes([0, 0, 0]) + struct.pack('<7I', 1506, 1506, 2259, 4095, 0x10001, 1, 0x20000000), 3000)
    _put(3, TAG_AUX | SUB_PAEDGE, bytes([1, 0, 0]) + struct.pack('<2I', 0x0001, 0x0028), 4000)
    evR = decode([(i, bytes(dR[i * RECSZ:(i + 1) * RECSZ])) for i in range(4)])
    got = {e[2]: e[3] for e in evR}
    assert "E mask=0020 PE5-extPA -> SET" in got.get('GPIO', ""), got
    assert "PA CRL=44444444" in got.get('GPIOSNAP', ""), got.get('GPIOSNAP')   # not "p42"
    assert "dac0=1506 dac1=1506 pwm=2259/4095" in got.get('ANALOG', ""), got.get('ANALOG')
    assert "PE5 ext PA ON" in got.get('PA-EDGE', "") and "PD0=1" in got.get('PA-EDGE', ""), got
    print("PASS  GPIO / GPIOSNAP / ANALOG / PA-EDGE all render (port A no longer decodes as 'p42')")

    d2 = bytearray(dump); d2[segs[1][0] - 16 - base_va + 3] = 0xFF
    assert canaries(bytes(d2), segs, base_va, RECSZ), "canary damage NOT detected"
    print("PASS  canary damage detected")

    d3 = bytearray(dump); struct.pack_into('<I', d3, H['magic'], 0xA11846AC)   # the OLD v3 magic
    try:
        parse(bytes(d3)); print("FAIL  stale v3 magic was accepted"); sys.exit(1)
    except SystemExit as e:
        assert "REFUSED" in str(e), e
        assert "v3" in str(e), "refusal should NAME the version it found: %s" % e
    print("PASS  stale v3 magic refused loudly, by name")

    d3b = bytearray(dump); struct.pack_into('<I', d3b, H['magic'], 0xDEADBEEF)   # never shipped
    try:
        parse(bytes(d3b)); print("FAIL  unknown magic was accepted"); sys.exit(1)
    except SystemExit as e:
        assert "REFUSED" in str(e), e
    print("PASS  unknown magic refused")

    # EVERY layout-compatible magic must decode identically — this is the check that would have caught
    # the decoder refusing a freshly flashed image because its own copy of the constant went stale.
    g0, s0, b0 = parse(bytes(dump))
    ref = decode(records(bytes(dump), g0, s0, b0))
    for m in sorted(LAYOUT_COMPATIBLE):
        dm = bytearray(dump); struct.pack_into('<I', dm, H['magic'], m)
        gm, sm, bm = parse(bytes(dm))
        assert decode(records(bytes(dm), gm, sm, bm)) == ref, "magic %08x decoded differently" % m
    print("PASS  all %d layout-compatible magics decode identically" % len(LAYOUT_COMPATIBLE))

    d4 = bytearray(dump); w32b = lambda va, v: struct.pack_into('<I', d4, va - base_va, v)
    w32b(HDR_VA + H['nrec'], 999)
    try:
        parse(bytes(d4)); print("FAIL  inconsistent geometry accepted"); sys.exit(1)
    except SystemExit as e:
        assert "REFUSED" in str(e), e
    print("PASS  inconsistent segment table refused")

    # ── STAGE 1: the C1 descriptor, the K1 tick scale and the T1 counters ───────────────────────
    # An instrument is not trusted until it is proved, and these three are exactly the fields a
    # future reader will build conclusions on. Round-trip them against KNOWN values.
    d5 = bytearray(dump)
    struct.pack_into('<I', d5, H['magic'], 0xA11846B7)
    cov = dict(cov_flags=(1 | 2 | 4 | 8 | (0 << 4)),          # HPI+RF+GPIO+STREAM, trig=none
               cov_gpio_ac=(0xFFFF << 16) | 0xFFFF,
               cov_gpio_e=0x807F,
               cov_filt=(0x01 << 24) | (0xFF << 16) | (4 << 8) | 0,
               cov_rfrd=0, stream_rd=1234, stream_overrun=7)
    for k, v in cov.items():
        struct.pack_into('<I', d5, HCOV[k], v)
    struct.pack_into('<I', d5, H['streamed'], 99)
    struct.pack_into('<I', d5, H['busy'], 5)
    g5, s5, b5 = parse(bytes(d5))
    assert g5['tick_shift'] == 4, g5['tick_shift']
    assert abs(tick_hz(g5) - 120e6 / 16) < 1, tick_hz(g5)
    # Note: a >>4 stamp wraps in the SAME 35.791 s (not 572.66 s).
    assert abs(wrap_seconds(g5) - 35.791) < 0.01, wrap_seconds(g5)
    assert g5['stream_overrun'] == 7 and g5['stream_rd'] == 1234
    c = coverage(g5)
    assert "E=807f" in c and "hpifilt=OFF" in c and "tick>>4" in c and "UNKNOWN" not in c, c
    assert "gpio=off" not in c and "GPIO" in c, c
    print("PASS  B7 coverage descriptor + tick>>4 + stream counters round-trip")

    # A PRE-B7 dump must say UNKNOWN — never imply coverage it cannot know (the point of C1: two captures with different
    # coverage are otherwise indistinguishable).
    d6 = bytearray(dump)
    struct.pack_into('<I', d6, H['magic'], 0xA11846B6)
    g6, _s6, _b6 = parse(bytes(d6))
    assert g6['tick_shift'] == 0 and abs(tick_hz(g6) - 120e6) < 1
    assert "UNKNOWN" in coverage(g6) and "CANNOT support a completeness claim" in coverage(g6)
    print("PASS  pre-B7 dump reports coverage UNKNOWN and a 35.8 s wrap")

    # Note: a 32-bit counter shifted right by 4 is a 28-bit value that wraps in the SAME 35.791 s; the period follows
    # the counter's rate, not its width — the two magics render 16x apart in RESOLUTION, not in RANGE. Assert the
    # property that matters: the WRAP PERIOD is unchanged by shifting, and BD restores full resolution.
    d7 = bytearray(dump); struct.pack_into('<I', d7, H['magic'], 0xA11846BD)
    g7, _s7, _b7 = parse(bytes(d7))
    assert g7['tick_shift'] == 0 and abs(tick_hz(g7) - 120e6) < 1
    assert abs(wrap_seconds(g7) - 35.791) < 0.01, wrap_seconds(g7)
    assert abs(wrap_seconds(g5) - 35.791) < 0.01, (
        "a >>4 stamp must ALSO wrap in 35.791 s: %.3f" % wrap_seconds(g5))
    print("PASS  shifting the stamp changes RESOLUTION, not WRAP (both %.3f s) — the >>4 'fix' is "
          "refuted by the decoder itself" % wrap_seconds(g7))

    # ── the clock cross-check must actually CATCH a missed wrap, or carrying two clocks is theatre ──
    hz7 = tick_hz(g7)

    def _stats(t, rtc):
        return (t, 0, 'STATS', "seq=1 sent=1 busy=0 overrun=0 | notarm=0 rtc=%ds devstate=0 tick_hi=0"
                % rtc)

    agree = [_stats(0, 100), _stats(int(10 * hz7), 110)]          # 10 s by both clocks
    assert crosscheck(agree, g7) == [], crosscheck(agree, g7)
    # one WHOLE wrap lost: the DWT shows 10 s while 10 + 35.791 s really elapsed
    miss = [_stats(0, 100), _stats(int(10 * hz7), 146)]
    bad = crosscheck(miss, g7)
    # ~1 wrap, not exactly 1.00: the RTC quantises to whole seconds and a wrap is 35.791 s.
    assert len(bad) == 1 and "invisible" in bad[0], bad
    _n = float(re.search(r"deficit = ([\d.]+) stamp wraps", bad[0]).group(1))
    assert abs(_n - 1.0) < 0.05, bad
    # an RTC that goes BACKWARDS is a time-set, not a wrap, and must not be reported as one
    back = [_stats(0, 5000), _stats(int(10 * hz7), 200)]
    b2 = crosscheck(back, g7)
    assert len(b2) == 1 and "SET" in b2[0] and "wrap" not in b2[0].split("not a wrap")[0], b2
    # a large NON-integer forward jump is also a time-set, not a wrap
    fwd = [_stats(0, 100), _stats(int(10 * hz7), 5000)]
    b3 = crosscheck(fwd, g7)
    assert len(b3) == 1 and "SET during the run" in b3[0], b3
    # quantisation must NOT trip it: the RTC has 1 s resolution
    near = [_stats(0, 100), _stats(int(10.4 * hz7), 111)]
    assert crosscheck(near, g7) == [], crosscheck(near, g7)
    print("PASS  cross-check separates a missed wrap from a GPS time-set, and tolerates RTC "
          "quantisation")


def _flat_main(path):
    blob = open(path, "rb").read()
    recs, resync = flat_records(blob)
    print("flat stream: %d bytes -> %d records (%d bytes skipped resyncing)"
          % (len(blob), len(recs), resync), file=sys.stderr)
    if resync:
        print("  ⚠ resync bytes > 0 means the stream lost packets; records after each gap are"
              " recovered, the lost ones are gone.", file=sys.stderr)
    # Note: MILLISECONDS, RELATIVE TO THE FIRST RECORD — the same units report() uses. `t / 1e6` on a value in DEVICE
    # TICKS is neither seconds nor milliseconds and differs from the ring path's format by ~1000x (a 215 us key sequence
    # can be misread as 215 ms).
    ev = decode(recs)
    t0 = ev[0][0] if ev else 0
    hz = 120e6
    for t, seq, bus, det in ev:
        print("%12.3f  %6d  %-9s %s%s" % ((t - t0) / hz * 1e3, seq, bus, det, _annot(bus, det)))
    return 0


if __name__ == "__main__":
    # --names: append verified/inferred semantic names (iocap_names.py, single legend). Additive.
    NAMES = "--names" in sys.argv
    argv = [x for x in sys.argv[1:] if x != "--names"]
    if "--selftest" in argv:
        selftest()
    elif "--flat" in argv:
        # a STREAMED capture: records end to end, no header, no segment table
        a = [x for x in argv if x != "--flat"]
        sys.exit(_flat_main(a[0]))
    elif argv:
        report(open(argv[0], "rb").read())
    else:
        print(__doc__)
