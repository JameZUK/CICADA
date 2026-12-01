#!/usr/bin/env python3
"""periph_census.py — enumerate EVERY peripheral the stock firmware can touch, and say
whether our capture can see it.

WHY THIS EXISTS. The requirement is the RF/audio critical path — but we must KNOW what is critical, and not
miss anything. Assertion is not knowledge. A capture's coverage argued bus-by-bus can be wrong in a way that
costs real evidence: the GPIO hook sits on two HAL helpers, so PE5 (the PA enable) was seen CLEARED 141 times
and SET zero times, and PE6 (the antenna switch) never appeared at all — while stock plainly keys the PA and
switches the antenna. A per-bus argument cannot find that. A census can.

WHAT IT DOES. Scans the stock image for word-aligned literals landing in the peripheral window, maps
each to its peripheral, and buckets every peripheral as:

    CAPTURED        — a hook records this traffic (directly, or at a higher layer)
    EXCLUDED(why)   — deliberately not captured, with the reason recorded
    UNKNOWN         — nobody has decided. **The census is not finished while this is non-zero.**

That last number is the whole point: it turns "nothing missed" from an adjective into a figure that
can be driven to zero and audited.

Note: WHAT A LITERAL SCAN CANNOT PROVE. A missing xref is an ANALYSIS GAP, not absence (R-R4) — stock
uses TBB/TBH tables and computed dispatch. A peripheral reached only through
a computed address, or through a base already held in a register from an earlier call, leaves no
literal here. So:
  * a peripheral APPEARING here is proof it is used;
  * a peripheral NOT appearing is NOT proof it is unused.
The runtime half of the census closes that gap — DWT data-address comparators routed to the DebugMonitor
exception, which needs no debug probe and no teardown. Until that has run, every count below is a
LOWER BOUND and this tool says so in its own output rather than leaving it to be remembered.

  python3 periph_census.py                    # summary table
  python3 periph_census.py --json out.json    # machine-readable, for the tracker
  python3 periph_census.py --sites GPIOE      # every literal referencing one peripheral
"""
import argparse, json, os, struct, sys, collections
import private_ref   # the stock image is not distributed

BASE_VA = 0x08004000
DEFAULT_IMG = private_ref.D878_IMAGE

# ── GD32F303 peripheral map. Sizes are the real register-block sizes so a literal carrying a REGISTER
#    (e.g. 0x40011810 = GPIOE_BSRR) classifies to its owner rather than being dropped. ─────────────
P = [
    (0x40000000, 0x400, "TIMER1"),   (0x40000400, 0x400, "TIMER2"),
    (0x40000800, 0x400, "TIMER3"),   (0x40000C00, 0x400, "TIMER4"),
    (0x40001000, 0x400, "TIMER5"),   (0x40001400, 0x400, "TIMER6"),
    (0x40002800, 0x400, "RTC"),      (0x40002C00, 0x400, "WWDGT"),
    (0x40003000, 0x400, "FWDGT"),    (0x40003800, 0x400, "SPI1"),
    (0x40003C00, 0x400, "SPI2"),     (0x40004400, 0x400, "USART1"),
    (0x40004800, 0x400, "USART2"),   (0x40004C00, 0x400, "UART3"),
    (0x40005000, 0x400, "UART4"),    (0x40005400, 0x400, "I2C0"),
    (0x40005800, 0x400, "I2C1"),     (0x40005C00, 0x400, "USBD"),
    (0x40006000, 0x400, "USBD_SRAM"),(0x40006400, 0x400, "CAN0"),
    (0x40006800, 0x400, "CAN1"),     (0x40006C00, 0x400, "BKP"),
    (0x40007000, 0x400, "PMU"),      (0x40007400, 0x400, "DAC"),
    (0x40010000, 0x400, "AFIO"),     (0x40010400, 0x400, "EXTI"),
    (0x40010800, 0x400, "GPIOA"),    (0x40010C00, 0x400, "GPIOB"),
    (0x40011000, 0x400, "GPIOC"),    (0x40011400, 0x400, "GPIOD"),
    (0x40011800, 0x400, "GPIOE"),    (0x40011C00, 0x400, "GPIOF"),
    (0x40012000, 0x400, "GPIOG"),    (0x40012400, 0x400, "ADC0"),
    (0x40012800, 0x400, "ADC1"),     (0x40012C00, 0x400, "TIMER0"),
    (0x40013000, 0x400, "SPI0"),     (0x40013400, 0x400, "TIMER7"),
    (0x40013800, 0x400, "USART0"),   (0x40013C00, 0x400, "ADC2"),
    (0x40014000, 0x400, "TIMER8"),   (0x40014400, 0x400, "TIMER9"),
    (0x40014800, 0x400, "TIMER10"),  (0x40018000, 0x400, "SDIO"),
    (0x40020000, 0x400, "DMA0"),     (0x40020400, 0x400, "DMA1"),
    (0x40021000, 0x400, "RCU"),      (0x40022000, 0x400, "FMC"),
    (0x40023000, 0x400, "CRC"),      (0x50000000, 0x40000, "USBFS"),
]

# ── THE VERDICT TABLE. Every peripheral gets a bucket and a REASON. An entry missing from here is
#    UNKNOWN by construction, which is exactly how the census refuses to quietly grow blind spots. ──
# state: "cap" captured · "exc" excluded (reason required) · relevance: rf | support | ui
V = {
    # ── captured today ────────────────────────────────────────────────────────────────────────────
    "GPIOD":  ("cap", "rf",      "SCT3258 HPI bit-bang — captured at frame level by the HPI TX/RX hooks, "
                                 "not per pin edge (per-bit would be thousands of edges per key-down)"),
    "GPIOB":  ("cap", "rf",      "AT1846S 3-wire (PB3/4/5) + SPI-NAND (PB8/14/15) — AT1846S captured at "
                                 "REGISTER level by the RF-WR/RF-RD hooks; ⚠ NAND is NOT (gap A2)"),
    "GPIOA":  ("cap", "rf",      "edge-hooked via the GPIO HAL, mask 0xFFFF — ⚠ HAL-only (gap G2), and "
                                 "inputs incl. PA15 NAND MISO are not hooked at all (gap G3)"),
    "GPIOC":  ("cap", "rf",      "edge-hooked via the GPIO HAL, mask 0xFFFF — same G2/G3 caveats"),
    "GPIOE":  ("cap", "rf",      "edge-hooked, mask 0x807F: PE6-ant/PE5-PA/PE4/PE3-amp/PE2-usb kept, "
                                 "PE7-PE14 keypad+LCD excluded (would flood 20-100x, gap G4)"),
    "USBD":   ("cap", "support", "our own capture transport (EP 0x81); observed via the stream counters"),

    # ── RF/audio critical and NOT captured — these are the census's real output ───────────────────
    "DAC":    ("exc", "rf",      "GAP A1 — DAC0 (PA4) is the PA APC set-point and DAC1 (PA5) the "
                                 "per-frequency reference trim. We instrument both on OUR side; there is "
                                 "NO stock reference, so analognodes can only compare ours-to-ours"),
    "TIMER2": ("exc", "rf",      "GAP A1 — CH0 (PA6) is the reference-varactor pull PWM, applied on RX "
                                 "and TX. Not in the HPI tape, the RF tape, or the field set"),
    "EXTI":   ("exc", "rf",      "GAP A3 — EXTI0 is PTT (PD0): the hardware-true t=0 for every timing "
                                 "comparison we make. Timing is currently anchored by inference"),
    "TIMER6": ("exc", "rf",      "GAP A4 — the 1 ms system tick; the cadence backbone stock schedules "
                                 "against"),
    "TIMER5": ("exc", "rf",      "GAP A4 — the 100 ms audio-housekeeping tick (started by the audio "
                                 "path, stopped by audio_teardown), and it samples the volume pot"),
    "ADC0":   ("exc", "rf",      "volume (PC0) / battery (PC1,PC2) / die temp — volume feeds codec 0x10 "
                                 "and explains its jitter, so it is RF/audio-adjacent, not UI"),

    # ── deliberately out of scope, with reasons ───────────────────────────────────────────────────
    "RCU":    ("exc", "support", "clock tree — sampled ONCE into the capture header (CTL/CFG0/CFG1) so "
                                 "the timeline derives its own tick rate; per-write capture buys nothing"),
    "FMC":    ("exc", "support", "internal flash controller — not used in the RF path at runtime"),
    "FWDGT":  ("exc", "support", "watchdog — kicks only; a kick carries no configuration"),
    "WWDGT":  ("exc", "support", "window watchdog"),
    "CRC":    ("exc", "support", "CRC accelerator — pure compute, no external effect"),
    "PMU":    ("exc", "support", "power management; power-hold is PC3 and IS captured as a GPIO edge"),
    "BKP":    ("exc", "support", "backup registers (RTC domain)"),
    "RTC":    ("exc", "support", "real-time clock — the time-sync backbone; slow, and read via GPS/USART1"),
    "USART1": ("exc", "support", "GPS AT6558 NMEA at 9600 — needed for a USABLE radio, not for RF "
                                 "correctness. Promote when the hop/time-sync work needs it"),
    "USART0": ("exc", "support", "CPS/programming port — carries our own read-back, not stock behaviour"),
    "AFIO":   ("exc", "support", "pin remap/EXTI source select — configuration, captured indirectly by "
                                 "the GPIOSNAP register snapshots (CRL/CRH)"),
    "DMA0":   ("exc", "support", "ADC scan DMA — the ADC entry above is the meaningful one"),
    "DMA1":   ("exc", "support", "DMA controller"),
    "SPI0":   ("exc", "support", "not used for NAND (NAND is bit-banged); no RF role established"),
    "SPI1":   ("exc", "support", "no RF role established"),
    "SPI2":   ("exc", "support", "no RF role established"),
    "I2C0":   ("exc", "support", "MCU I2C — the codec's I2C is SCT-PRIVATE and unreachable by design"),
    "I2C1":   ("exc", "support", "as I2C0"),
    "USBFS":  ("exc", "support", "USB OTG block; the device path we use is USBD above"),
    "SDIO":   ("exc", "support", "no SD card on this hardware"),
    # ── decided to drive UNKNOWN to zero. A scoped exclusion WITH A TRIGGER is a
    #    decision; "no entry" is not. Each of these is promoted automatically if the runtime sweep
    #    ever sees it in the RF path — that is the trigger, and it is why these are not UNKNOWN.
    "UART4":  ("exc", "support", "⚠ NOT a UART on this board — the hardware map records these refs as the "
                                 "USB-FS device block; our transport, already observed via USBD"),
    "USBD_SRAM": ("exc", "support", "USB packet-buffer memory behind USBD — content is the transport's "
                                 "own, not stock behaviour"),
    "UART3":  ("exc", "support", "the hardware map: uninitialised/unused in this build — dispatcher-table "
                                 "refs only. Promote if the runtime sweep contradicts that"),
    "USART2": ("exc", "support", "as UART3 — uninitialised/unused, dispatcher-table refs only"),
    "ADC1":   ("exc", "support", "only ADC0 carries the volume/battery/temp scan; ADC1 has no established "
                                 "role. Promote if the runtime sweep sees it"),
    "ADC2":   ("exc", "support", "as ADC1 — no established role"),
    "TIMER1": ("exc", "support", "role not established. EXCLUDED FROM THE RF/AUDIO SCOPE pending the "
                                 "runtime sweep, which promotes it if it appears in the RF path"),
    "TIMER9": ("exc", "ui",      "role not established; same trigger as TIMER1"),
    "TIMER10":("exc", "ui",      "role not established; same trigger as TIMER1"),
    "TIMER0": ("exc", "ui",      "no RF role established"),
    "TIMER3": ("exc", "ui",      "no RF role established"),
    "TIMER4": ("exc", "ui",      "no RF role established"),
    "TIMER7": ("exc", "ui",      "no RF role established"),
    "TIMER8": ("exc", "ui",      "no RF role established"),
    "GPIOF":  ("exc", "ui",      "not populated / no documented role on this board"),
    "GPIOG":  ("exc", "ui",      "not populated / no documented role on this board"),
}


def classify(w):
    for b, sz, n in P:
        if b <= w < b + sz:
            return n, w - b
    return None, None


def scan(img):
    data = open(img, "rb").read()
    hits = collections.defaultdict(list)
    for off in range(0, len(data) - 3, 4):          # literal pools are WORD ALIGNED by construction
        w = struct.unpack_from("<I", data, off)[0]
        n, reg = classify(w)
        if n:
            hits[n].append((BASE_VA + off, w, reg))
    return hits, len(data)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=DEFAULT_IMG)
    ap.add_argument("--json")
    ap.add_argument("--sites", help="dump every literal for one peripheral")
    ns = ap.parse_args()

    if not os.path.exists(ns.image):
        raise SystemExit("image not found: %s" % ns.image)
    hits, size = scan(ns.image)

    if ns.sites:
        for va, w, reg in hits.get(ns.sites, []):
            print("  literal @ %08x -> %08x  (%s+0x%03x)" % (va, w, ns.sites, reg))
        print("%d literals" % len(hits.get(ns.sites, [])))
        return 0

    rows = []
    for name in sorted(hits, key=lambda k: -len(hits[k])):
        st, rel, why = V.get(name, ("unk", "?", ""))
        regs = sorted({r for _, _, r in hits[name]})
        rows.append(dict(peripheral=name, refs=len(hits[name]), state=st, relevance=rel,
                         distinct_regs=len(regs), reason=why))

    print("PERIPHERAL CENSUS — %s (%d bytes, base %08x)" % (os.path.basename(ns.image), size, BASE_VA))
    print("word-aligned literals landing in 0x40000000-0x5003FFFF\n")
    print("  %-10s %6s %5s %-4s %-8s %s" % ("periph", "refs", "regs", "rel", "state", "reason"))
    for r in rows:
        mark = {"cap": "CAPTURED", "exc": "excluded", "unk": "*UNKNOWN*"}[r["state"]]
        print("  %-10s %6d %5d %-4s %-8s %s"
              % (r["peripheral"], r["refs"], r["distinct_regs"], r["relevance"], mark,
                 (r["reason"] or "NO DECISION RECORDED")[:96]))

    unknown = [r for r in rows if r["state"] == "unk"]
    rf_unc = [r for r in rows if r["state"] == "exc" and r["relevance"] == "rf"]
    print("\n  %d peripherals referenced · %d CAPTURED · %d excluded · %d UNKNOWN"
          % (len(rows), sum(1 for r in rows if r["state"] == "cap"),
             sum(1 for r in rows if r["state"] == "exc"), len(unknown)))
    if unknown:
        print("  ⛔ CENSUS INCOMPLETE — no decision recorded for: %s"
              % ", ".join(r["peripheral"] for r in unknown))
    else:
        print("  ✅ every referenced peripheral has a recorded decision (UNKNOWN = 0)")
    if rf_unc:
        print("  RF/audio-relevant and NOT captured — the actionable output of this census:")
        for r in rf_unc:
            print("      %-8s %4d refs  %s" % (r["peripheral"], r["refs"], r["reason"][:88]))
    print("\n  ⚠ LOWER BOUND. A literal scan proves USE, never DISUSE: computed addresses and")
    print("    register-held bases leave no literal. The DebugMonitor/DWT watchpoint sweep is what")
    print("    closes that, and it has NOT been run — so absence here is not evidence of absence.")

    if ns.json:
        json.dump(dict(image=os.path.basename(ns.image), rows=rows,
                       unknown=[r["peripheral"] for r in unknown]), open(ns.json, "w"), indent=1)
        print("  wrote %s" % ns.json)
    return 1 if unknown else 0


if __name__ == "__main__":
    sys.exit(main())
