"""bootstate — READ-ONLY: what state did a radio come up in? Build, clock, links, faults, last TX.

Why: a cold power-on needs a hand on the radio, so a software reset is all the harness can cause, and the boot path
that matters most is the one least often measured. Claims made from software-reset data can be wrong (a "~30 s
transmission" from a STALE g_pahot_ms; an "SCT-requests=1" that is a legacy-path witness, not evidence of a key).

This recipe exists so that a cold boot IS measured, and measured the same way every time. It keys nothing, arms
nothing, and changes no state: it only reads. Run it right after a power-cycle, before anything else touches the
radio, or the numbers are about this session instead of about boot. Exit 1 only when no radio answered.

READING THE OUTPUT, and two caveats that matter:
  · `PTT boot-low polls: N (NO RELEASE SEEN YET)` means PA10 has been LOW since boot, i.e. the PTT is
    HELD (or reads as held). The lockout latches until it sees a release, so this is the CORRECT and
    safe state, not a fault. `0 (released since boot)` is a clean boot.
  · `hw txlast` reports the last COMPLETE PA-hot window. If its sequence number has not advanced, the
    milliseconds are LEFT OVER FROM AN EARLIER SESSION and say nothing about this boot. The raw line is
    printed verbatim and the seq is called out; do not quote the ms without it.

OPTIONAL BOOT-ARM CHECK (armed=<addr> for=<stamp>)
  The saved-mode arm state lives in two flags that NOTHING on the console reports (the LCD is the
  only place they surface), so "did the boot arm actually run?" cannot be answered from the bench.
  They can be read straight out of SRAM with the monitor's own `md`,
  which is non-perturbing. Pass the address of g_boot_arm_pending (from `arm-none-eabi-nm
  monitor.elf`); g_mode_armed is the next byte, so one word-read returns both:
        pending = word & 0xff        armed = (word >> 8) & 0xff
  and the three cases are distinct — pending=1 means t_service never consumed it, pending=0 armed=1
  means the arm ran and succeeded, both 0 means it ran and FAILED partway.

  Note: `for=` is required with it, and is the build stamp the address was taken from. A hardcoded
  address silently rots the moment the firmware is rebuilt, and would then report a confident,
  wrong answer from whatever else moved into that SRAM slot. If the radio is not running that exact
  build, the read is refused rather than interpreted.

The reads also cover the subsystems with no other bench visibility (sub-second RTC, boot-time RTC bring-up, time
sync, GPS, BT, phone book, call addressing). They belong here rather than in a new recipe, because "what state did
this radio come up in?" is precisely the question they answer, and a second read-only boot probe would be a
duplicate (R-S5). They are all pure reads; the never-keys contract stands.

Args: who=tx|rx|both (default both)   [armed=<hex addr of g_boot_arm_pending> for=<build stamp>]
      [usb=<hex addr of g_usb_ready's word> for=<build stamp>]  (is the USB peripheral flagged for servicing?)
"""
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False
KEEP_TIMESYNC = True   # reports the radios' state as they are used, time sync included
# Read-only: this recipe must never key. Preflight is fine here (it does not flash), but the queries
# below are all pure reads, so there is nothing for teardown to make safe beyond benchctl's own check.

QUERIES = [("id",         12, "build"),
           # What the radio came up as. `cfg show` reports the persisted runtime config (RC_CFG_ADDR 0x08079000):
           # stored VALID/none, loaded-at-boot, and the LIVE freq/mode/enc plus a CRC32 FINGERPRINT of the 32-byte
           # root seed, never the seed itself. This is the only readback that answers "will this radio be armed for
           # AES DMR after a flash?", and the app region ends far below 0x08079000 so the answer should survive one.
           ("cfg show",   12, "persisted runtime config (mode/enc/freq + seed fingerprint)"),
           # Read the counters in the same breath as the fault ring. The fault context carries the per-attempt
           # silent count while `dmr2 stat` carries the CUMULATIVE one, and reading them from separate runs gives
           # two numbers that cannot both be true. Same probe, same instant, no reconciling across runs.
           ("dmr2 stat",  14, "RX counters (sct-ok / sct-silent / arm-ok / cd-*)"),
           # Which retune never locked, by name. The fault ring records E-0303's context as the frequency in MHz, so
           # 440000 / 440025 / 440175 all encode as 01/b8 and it distinguishes neither the hop channel from the base
           # nor one call site from another. `rf pllwd` prints g_rf_tf_file:line and the EXACT kHz of the last
           # no-lock, plus the watchdog's repair counts: the site is the difference between chasing and guessing.
           ("rf pllwd",   12, "PLL watchdog: repairs, and WHO asked for the last retune that never locked"),
           # The boot audio window. audio_boot_seq silences the speaker across init and restores it; this reports
           # the amp state it saved and whether the codec route to the DAC was ACKed. Without it, "silenced
           # correctly but something else pops" and "the silencing never ran" are the same observation to an ear.
           ("audio bootstate", 14, "boot audio window + SCT boot outcome"),
           # USB link health, captured on every probe: "not enumerated" alone cannot distinguish a bus SUSPEND from a
           # host-side reset from a hung MCU. `usb` reports configured/suspended/present plus susp_cnt and rst_cnt,
           # so every healthy run leaves a BEFORE picture to compare the next failure against.
           ("usb", 12, "USB link health (configured/suspended, susp_cnt, rst_cnt)"),
           # Which channel the radio came up on, AND enc-isr, the count of EXTI5_9 entries. A knob that still steps
           # proves only that the 1 ms backstop poll works; this counter is what proves the interrupt vector is
           # actually being taken.
           ("chan", 12, "channel + encoder ISR count"),
           ("ptt",        12, "PTT / boot trace"),
           # `fault` (no argument) dumps the ring with timestamps, caller and TX state: what actually happened.
           # (`fault list` prints the TABLE OF KNOWN CODES, a static listing.)
           ("fault", 14, "faults since boot (the RING: what actually happened)"),
           # And the screen itself: g_ui_have is the glass, so this is exactly what the screen shows,
           # including the banner text, which outlives its time on screen.
           ("display text", 14, "LCD as the operator sees it"),
           # The one that survives a reset. Rows marked PREV are from before the last reset,
           # i.e. the evidence a lockup would otherwise destroy along with the .bss fault ring.
           ("log", 16, "persistent log (.noinit — outlives the reset)"),
           ("hw txlast",  12, "last PA-hot window"),
           # The subsystems with no other bench visibility. Every one is a pure read; none keys.
           #
           # The clock is first because it is the one that fails silently. On a radio whose backup domain lost
           # power, an RTC nothing initialises is simply STOPPED, and a stopped RTC reads the SAME CONSTANT on both
           # radios, which makes two hop schedules agree PERFECTLY while being completely wrong: FH would pass on
           # the bench and be broken everywhere else.
           # Read: psc= must be 32767 (LSE) or 39999 (LSI); psc=0 means rtc_boot() FAILED. [FINE]
           # means the sub-second read is live; [WHOLE SECONDS ONLY] caps time sync at 1 s.
           ("rtc", 12, "RTC: seconds.MS, prescaler shadow, sub-second offset  (psc=0 => boot FAILED)"),
           # Bare `rtc sync` REPORTS ONLY; `rtc sync req` is the one that keys, and is not used here.
           # applied/UNAPPLIED is the pair that matters: UNAPPLIED rising means the policy accepted a
           # correction the clock could not take, which should never happen on a [FINE] radio.
           ("rtc sync", 12, "time sync: stratum, decisions, applied vs UNAPPLIED"),
           # Why both counters exist: irq= counts ISR ENTRIES, the only thing that proves the VECTOR fired.
           # bytes= counts work attributed to it. entries=0 with bytes>0 is impossible; entries>0 with bytes=0
           # means the vector fires on something other than RBNE. "NMEA arrived" would prove neither.
           # dropped>0 means the foreground is late.
           ("gps", 12, "GPS: vector entries vs bytes, ring drops, fixes, RTC sets"),
           # When irq=0: is it "never listening" or "nothing arrives"? irq=0 bytes=0 [VECTOR NEVER FIRED] alone
           # cannot tell the two apart. These four reads can (addresses HEX, md's default, R-M5):
           #   USART1 @40004400: STAT0 | DATA | BAUD | CTL0 — CTL0 needs UEN (bit13) + REN (bit2) + RBNEIE (bit5)
           #   GPIOA  @40010800: CTL0 | CTL1 | ISTAT      — PA3 = CTL0 bits15:12 (input, 0x4 float / 0x8 pull);
           #                                                ISTAT bit3 = the RX pin's level (idle HIGH)
           #   NVIC ISER1 @E000E104 — bit6 = IRQ 38 (USART1) enabled
           #   RCU APB1EN @4002101C — bit17 = the USART1 clock
           # All four correct and still irq=0 => the MCU is listening and nothing reaches PA3 (module absent,
           # unpowered, or held in reset) — a hardware question, not a drain one.
           ("md 40004400 4", 8, "GPS USART1 STAT0 DATA BAUD CTL0 (need CTL0 UEN|REN|RBNEIE = 0x2024)"),
           ("md 40010800 3", 8, "GPS GPIOA CTL0 CTL1 ISTAT (PA3 = CTL0[15:12]; level = ISTAT bit3)"),
           ("md e000e104 1", 8, "GPS NVIC ISER1 (bit6 = USART1 IRQ 38)"),
           ("md 4002101c 1", 8, "GPS RCU APB1EN (bit17 = USART1 clock)"),
           # Same shape for UART3. Note: its report NAMES its own ambiguity: no reply can mean the module
           # is absent, already off, or that stock's OTHER UART3 consumer owns the port, which is
           # exactly why the firmware does not auto-quieten it.
           ("bt", 12, "BT: vector entries vs bytes; a silent module is AMBIGUOUS, not absent"),
           # An incoming call is labelled from this roster, so an empty one means every call
           # shows a bare DMR ID. It fills from AUTHENTICATED traffic only, so `heard=0` on a radio
           # that has been receiving is itself a finding about the control plane, not about the roster.
           ("pb", 14, "phone book: roster, who is present, NAME_ADVERTs accepted/rejected"),
           # `peer-dmrid` and the private/group counters say WHICH ADDRESSING a call
           # actually used. Without them a measurement cannot distinguish "addressed the peer" from
           # "fell back to the talkgroup because the roster was cold" — two very different results
           # that look identical in a call log.
           ("call", 12, "call FSM + which addressing each control over used (private vs group)")]


def run(ctx, args):
    who = args.get("who", "both")
    sids = {"tx": [B.TX_ID], "rx": [B.RX_ID], "both": [B.TX_ID, B.RX_ID]}.get(who)
    if sids is None:
        ctx.log("who= must be tx, rx or both (got %r)" % who)
        return 1

    seen = 0
    for sid in sids:
        ctx.log("── %s ──" % sid)
        if B.resolve(sid) is None:
            ctx.log("  NOT ENUMERATED — nothing to read.")
            continue
        seen += 1
        text = {}
        for cmd, secs, label in QUERIES:
            try:
                out = B.mon(sid, cmd, read_secs=secs) or ""
            except Exception as e:
                out = "(no answer: %s)" % e
            text[cmd] = out
            ctx.log("  %s:" % label)
            for line in [l for l in (out or "").splitlines() if l.strip()][:8]:
                ctx.log("      %s" % line.strip())
        with open(ctx.artifact("bootstate_%s.txt" % sid), "w") as f:
            for cmd, _, _ in QUERIES:
                f.write("=== %s ===\n%s\n" % (cmd, text.get(cmd, "")))

        # Optional: did the deferred boot arm actually run? (see the header)
        addr, want_build = args.get("armed"), args.get("for")
        if addr:
            build = ""
            m = re.search(r"build\s+(\S+)", " ".join((text.get("id") or "").split()))
            if m:
                build = m.group(1)
            if not want_build:
                ctx.log("  armed=: refused — `for=<build stamp>` is required, so a stale address")
                ctx.log("    cannot be read as a confident wrong answer. (radio is on %s)" % (build or "?"))
            elif build != want_build:
                ctx.log("  armed=: REFUSED — address was taken from %s but this radio runs %s."
                        % (want_build, build or "an unknown build"))
                ctx.log("    Re-derive it: arm-none-eabi-nm monitor.elf | grep g_boot_arm_pending")
            else:
                raw = B.mon(sid, "md %s 1" % addr.replace("0x", "").replace("0X", ""), read_secs=10) or ""
                w = re.search(r"[0-9a-fA-F]{8}\s*:\s*([0-9a-fA-F]{8})", " ".join(raw.split()))
                if not w:
                    ctx.log("  armed=: no readable word back from `md %s 1` — got %r"
                            % (addr, " ".join(raw.split())[:80]))
                else:
                    word = int(w.group(1), 16)
                    pending, armed = word & 0xff, (word >> 8) & 0xff
                    ctx.log("  boot arm: g_boot_arm_pending=%d  g_mode_armed=%d  (word 0x%08x @ %s)"
                            % (pending, armed, word, addr))
                    if pending:
                        ctx.log("    ⇒ NOT ARMED: t_service never consumed the request. The arm is not running.")
                    elif armed:
                        ctx.log("    ⇒ ARMED: the request was consumed and the SCT reached DMR. Working.")
                    else:
                        ctx.log("    ⇒ ATTEMPTED AND FAILED: the request was consumed but the entry never")
                        ctx.log("      reached g_mode_armed=1. Read `fault`/devfail for why.")

        # Optional: is the USB peripheral flagged for servicing? (the g_usb_ready fix)
        uaddr = args.get("usb")
        if uaddr:
            build = ""
            m = re.search(r"build\s+(\S+)", " ".join((text.get("id") or "").split()))
            if m:
                build = m.group(1)
            if not want_build or build != want_build:
                ctx.log("  usb=: REFUSED — needs for=<stamp> matching the running build (%s)" % (build or "?"))
            else:
                raw = B.mon(sid, "md %s 2" % uaddr.replace("0x", "").replace("0X", ""), read_secs=10) or ""
                ws = re.findall(r"[0-9a-fA-F]{8}\s*:\s*([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})",
                                " ".join(raw.split()))
                if not ws:
                    ctx.log("  usb=: no readable words from `md %s 2`" % uaddr)
                else:
                    w0, w1 = int(ws[0][0], 16), int(ws[0][1], 16)
                    ready = (w0 >> 24) & 0xff      # g_usb_ready is the LAST byte of the first word
                    iousb = w1 & 0xff              # g_io_usb is the first byte of the next word
                    ctx.log("  usb: g_usb_ready=%d  g_io_usb=%d" % (ready, iousb))
                    if ready:
                        ctx.log("    ⇒ SysTick WILL pump USB regardless of console routing — the")
                        ctx.log("      circular dependency is gone. (Physical unplug/reboot/replug is")
                        ctx.log("      still the test that proves it end to end.)")
                    else:
                        ctx.log("    ⇒ g_usb_ready is 0: USB would NOT be pumped. The fix is not live.")

        # The one line worth a verdict: was the PTT held through boot?
        p = " ".join((text.get("ptt") or "").split())
        m = re.search(r"PTT boot-low polls:\s*(\d+)\s*\(([^)]*)\)", p)
        if m:
            n, note = int(m.group(1)), m.group(2)
            if "NO RELEASE" in note.upper():
                ctx.log("  ⇒ PA10 has been LOW for %d polls with no release: the PTT reads as HELD." % n)
                ctx.log("    The lockout stays latched until a release — correct, and NOT a self-key.")
            else:
                ctx.log("  ⇒ clean boot: PA10 released, %d low poll(s) before it." % n)
        else:
            ctx.log("  ⇒ no boot trace in `ptt` output — is this build older than the boot-trace instrumentation?")

        ctx.record(rx_required=False, radio=sid, action="bootstate", relayed=1, verified=True)

    if seen == 0:
        ctx.log("no radio answered — nothing was measured")
        return 1
    return 0
