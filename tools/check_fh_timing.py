#!/usr/bin/env python3
"""check_fh_timing — the cal-free hop's PLL-lock wait must be a DEADLINE, and must fit the guard.

rf_hop_fast() is the cal-free retune: it skips the VCO calibration, which makes it ~121 us instead of ~11.5 ms, and that
speed is the reason per-slot frequency hopping is possible against DMR's ~2.5 ms guard interval. It must still check
that the synthesiser locked: retuning and assuming the PLL followed is an unchecked device operation (R-C1).

The lock wait must be bounded by time, not by a poll count. A poll count silently encodes an assumption about bus speed:
at the measured 12 us per register access, 400 polls is ~4.8 ms, nearly twice the guard interval. The fast path exists
for a timing budget, so a bound that cannot be read as a duration is a defect.

WHAT IT CHECKS
  1. FH_LOCK_US_MAX exists and is strictly less than the DMR guard interval (2500 us), with margin;
  2. no FH_LOCK_POLLS-style count bound survives anywhere;
  3. rf_hop_fast's lock loop is bounded by a DWT deadline, not by an iteration counter.
  4. A RECEIVE hop re-asserts the receive band word: `if(!apc_was && en == 0x0020u) rf_rx_bandpath(khz);`. "Receive" is
     the latched apc_was, not the 0x30 readback (tx_on is low between TDMA bursts while keyed). Without it every receive
     landing keeps the TRANSMIT band word of the last over (T/R + PA branch in TX positions), heard as the receiving
     radio's own mic howling in its speaker.
  5. A KEYED hop restores the PA drive SLOT-GATED: zero first (`g_slotgate_apc = 0u; dac0_apc(0);`), and on lock
     re-drive DAC0 only `if(!g_slotgate_armed || g_slotgate_last)` under PRIMASK. An unconditional dac0_apc(a) drives on
     the OFF slot too, radiating into the other slot until the next EXTI0 edge.
  8. The KEY-UP never radiates unlocked either: in rf_tx_carrier the PA ramp sits in the else of `if(!rf_pll_locked())`,
     whose branch OWES the drive (g_hop_drive_owed), and slotgate_arm arms 0 while a drive is owed. Otherwise a relock
     wait that ends with g_key_relock_fail++ is followed by a ramp that drives the PA on an unlocked synthesizer.
  9. rf_tx_carrier parks g_slotgate_apc at 0 before its retune and, on a keyed re-key under an armed gate, hands the
     drive back with rule 5's on-slot test under PRIMASK. The re-key's T/R writes (PC4 to TX, PE6 to TX) take the same
     on-slot test: in the off-slot slotgate_tick has switched them to RX.
  10. Burst FH retunes the TRANSMITTER for the burst of the frame it just handed the SCT (g_txr_sent_burst, tagged in
      tx_relay_service BEFORE dmr_relay_encrypt advances g_vtx), never for the encrypt pointer: a delivery is encrypted
      on arrival and waits in the relay ring, so g_vtx leads the air by the ring depth (several frames at key-up) and
      hopping on it moves that many bursts early — the receiver loses every hopped burst. It also subtracts the SCT's
      measured transmit depth (BFH_SCT_TX_DEPTH = 2): the burst on air next is the one sent two relays ago (bracket:
      depths 1 and 3 lose the call, 2 holds it 84/85). (Applies where bfh_tx_tick exists.)
  11. A TWO-BAND plan carries a burst-hopping call. bfh_khz draws each burst's channel from the band of this moment's
      rendezvous (hop_band_count / hop_band_khz over fhb_band(rv)), not from the whole plan; every burst retune (park,
      TX tick, delivery, free-wheel) goes through bfh_retune, which takes the SHARED mid-call cross-band retune
      (fh_xband_needed / fh_xband_midcall, also used by fh_hop_tick — one implementation) when the rendezvous has moved
      band; and the TX tick keeps a band change due while it waits for the off-slot (-1). Drawing from the whole plan
      picks across the band divide, which rf_hop_fast refuses (57-59 % of a call's hops), and a parked receiver re-bands
      to a rendezvous the transmitter can never fast-hop to (62 of 339 bursts delivered). The cross-band rules below
      read the shared helper.
  12. THE channel setter (radio_set_channel_khz: `rf freq`, the menu Frequency row, a channel select, Freq Hop off)
      follows its DMR retune with dmr_rx_band_landed(from), from = g_cur_khz read BEFORE the retune — the destination
      band's receive map when the move crossed the 300 MHz DSP split (the stock receive entry runs the map on every
      channel entry). A bare rf_tune keeps the other band's 0x33/0x34 words across a VHF<->UHF change, and every later
      comparator reads the band from g_cur_khz, which the retune has already moved, so nothing repairs it until a full
      arm (measured: the VHF words 0x44DD/0x2392 live while hopping at 418.640 MHz; the call decoded 83 %). `ptt arm`'s
      frequency override (main.c) is the same retune and follows it the same way.
  13. The cal-free fast hop (rf_hop_fast) writes the reference trim for the new frequency (rf_trim(khz): the
      PA6/TIMER2_CH0 duty + DAC1) FIRST, before its enable drop — every stock retune writes the trim before the
      frequency, and rf_tune_run writes rf_trim first. Without it the hop keeps the last full retune's duty (measured
      idle on a UHF plan: CH0CV 532-1093 counts off at the hop channel). EXCEPT a burst hop (g_bfh_live), which HOLDS
      the trim: re-trimming every 30 ms burst measured worse (whole-UHF burst FH 94.5 / 88.0 % / no join vs 98.3 / 94.6
      / 95.1 %), so an unconditional rf_trim in the hop also fails.
  14. THE TX BURST CLOCK: a relay edge is a hop trigger only on the 60 ms cadence of the last accepted one
      (BFH_TX_CADENCE_TOL_MS 8u — the stray requests around the terminator sit 18-20 ms off and would split it across
      two channels, seen in 6 of 7 overs with a HackRF + de-hopped decode), the stray edge moves neither the anchor nor
      the burst, and a slot whose edge never comes is hopped anyway from its virtual edge (anchor + m slots, the retune
      target + g_bfh_tx_wheel); bfh_tx_reset clears the anchor; the slot clock gives up past BFH_TX_WHEEL_LATE_MS 24u
      into a slot (the burst is near). The two decisions + their constants live ONCE in bfh_txclk.h; bfhtxclkhost
      replays the measured edge sequences through them.
      A STRAY EDGE DOES NOT END ITS PASS: the loop passes when the SCT sends a record, and once the SCT has the
      terminator the record ~16 ms after a regular edge — the pass that runs the retune that edge made due — is itself
      the stray request. Returning there leaves the retune for the next record, 32-35 ms after its edge, inside the
      terminator (measured: 19 of 24 echoes late that way; 12 of 12 on time with the fall-through). So the stray branch
      has no `return`, and what an accepted edge does sits in its `else`. (The retune one slot EARLIER, 60-62 ms late in
      the same overs, is the terminator send's blocking wait — check_burst_route rule 6e — not a stray's.)
  15. The burst-FH RECEIVER parks on the call's TERMINATOR: bfh_rx_freewheel's first act after "live and not keyed" is
      the follow decision, `switch(bfh_rx_follow(radio_call_ended(), el))` (the pure function's precedence — the
      terminator, then the follow's end — is proven by bfhtxclkhost), and `case BFH_FW_TERM:` parks (counted) before any
      free-wheel hop: hopping the finished call's schedule is the window a quick re-key's header airs in on the
      rendezvous (burst re-key 0/24 without it). The SCT's CARRIER LOST / LOST SYNC while live parks NOTHING (#70: the
      call is followed through a fade; Hopping > Carrier Park, which parked on it, was retired 2026-12-14) — so the
      free-wheel's only parks are the terminator's and the follow's end. The evidence (g_bfh_cl: set at the 0x0d / 0x08
      event only while live, cleared by every delivery and by the park) decides whether the follow's end prints the
      kept call's end.
  16. The MID-CALL crossing (fh_xband_midcall's receive branch) writes the LANDING frequency's whole receive map
      (digital_rx_at1846_fork_at(1, khz): its DSP block on the 300 MHz split, its 0x49 squelch) BEFORE rf_tune — whose
      0x30 latch is the receiver's rx_on edge — and nothing after it: the stock receive entry runs the map and only then
      the edge. With the map after the edge a VHF -> UHF crossing starts the UHF receiver with VHF's 0x33/0x34 live (the
      registers are identical afterwards, so a read-back cannot see it). The fork is MOVED, not duplicated: a block
      before plus the fork after doubles the crossing (3886 -> 7414 us).
  17. A KEYED cross-band hop that changes the SCT modulator-cal struct (C >= 300 MHz / D below) sends the LANDING band's
      0x39 (dmr_send_modcal_paced(khz)), PACED: sct_field_send_m(.., 0u) — no ACK wait, no settle — because a draining
      ACK wait inside the TX relay eats the relay's own SCT replies. Without it the over keeps its key-up band's cal:
      VAR6 (the DAC gain) differs ~2.9x between the bands on both radios, so UHF is left at ~2.9x VHF's deviation.
  18. A burst-FH TX BAND CHANGE runs in its relay edge's own pass (bfh_tx_tick's edge branch falls through to
      bfh_txclk_hop_now, which does not make a band change wait BFH_TX_HOP_US); an in-band hop still waits.
      rf_xband_keyed may run only < 20 ms after PD0's fall, the fall is ~2.1 ms before the edge, and the retune pass is
      edge + 15-20 ms — astride the window's close, once per slot (measured with the wait: 34-57 % lost in 4 of 6
      two-band overs, 8-9 of ~16 crossings taken). Also: a one-band plan computes nothing early (fh_two_bands() asked
      first), and the retune lag cannot wrap negative for a hop that ran before BFH_TX_HOP_US. The burst channel is
      derived ONCE per due (g_bfh_tx_k): two HMACs take ~1.8 ms each, and recomputing them at the edge pass and again
      later pushes in-band hops ~3 ms late (26 an over).
  19. A CALL'S START DOES NOT MOVE AT A DWELL EDGE (bfh_rv.h, host-proven by bfhrvhost): bfh_khz takes a rendezvous
      burst's channel through bfh_rv_khz with the call's home (bfh_home_now — this radio's key channel, or a received
      onset's), bfh_park parks there in the first visit, fh_hop_tick lets the edge WAIT (bfh_enabled() &&
      fh_dwell_waits, before it is consumed) through the local header + first visit, a received onset and its first
      visit — burst and slow FH, encrypted calls — and the home is latched at the key, the onset and that call's first
      delivery. Without it a dwell edge inside a call's onset moves both radios mid-header on their own clocks (no PI,
      340 ms muted; 5 of 60 burst-FH test calls lost an over, 0 of 60 with it). #200: an onset that is the kept call
      coming back after its follow expired (bfh_rx_kept_back -> bfh_rx_kept_visit) is a LATER visit, whose channel moves
      with the schedule: its home never governs (g_bfh_home_rx = 2) and, once it delivers, it holds no deferred edge
      (fh_call_up); the kept clock is dropped on a heard terminator and on our key. Held like a new call, it kept the
      receiver on the old channel while the sender moved at the edge (s_p200a: 3/3 lost to the next visit). Its ONSET
      still waits, as any onset: until a header / PI or a voice delivery says which call it is, it may be a new over keyed
      just before the edge (s_f200a, an onset that did not wait: 2 new overs' headers of 3 lost).
  20. A BURST-FH CALL RE-LATCHES ITS RECEIVER BEFORE EVERY BURST THAT DOES NOT HOP (measured: the first voice frame of a
      burst is lost 5.9 % of the time fresh from a latch and 66 % on the 1st-6th burst after the receiver stopped
      retuning; re-latching the same frequency took sustained overs 9.3 -> 4.1 % and 11.5 -> 6.0 %, Burst 6 47-53 -> 1-5
      %, and with Hop Conceal Off the pops and dropouts of real speech from 0.34 /s each to none in 20 s). A deliberate
      deviation from stock, so its edges are pinned: bfh_rx_relatch() never runs keyed, latches g_cur_khz ONLY (so it may
      call rf_hop_fast where rule 11 sends a burst RETUNE through bfh_retune — it is not a hop: no hop count, no ring
      trace), and counts g_bfh_relatch; bfh_rx_on_delivery calls it, UNCONDITIONALLY, on the no-hop-due return, which
      sits after the lock test (aesfh_voice_rx_next_burst) — the no-clock return above it re-latches nothing (a call
      head is left alone); and that is its ONLY caller: a fixed channel, a clear call and the free-wheel do not
      re-latch, and there is no bench switch for it (R-S4).
  21. THE TX LEAD-IN — the carrier HELD through the off-slot on a hopping channel, on by default for hopping channels
      only. Measured with the gate simply switched off on the sender: the receiver loses the first voice frame of a
      burst when the carrier ARRIVES with it (fixed 65 / 58 of 671 -> 0 / 0; burst FH 57 / 46 of ~1002 -> 1 / 2;
      sustained 294 / 213 of ~4002 -> 35 / 19). A disarmed gate cannot change band while keyed, so the product is the
      ARMED gate with one difference — a deliberate deviation from stock, its edges pinned: slotgate_tick detects the
      edge on g_slotgate_pd0 (the level SEEN), drives the rise always (g_slotgate_last = 1, PE6, PC4, DAC0 = the cached
      APC) and the fall ONLY when not holding (g_slotgate_last = 0, DAC0 = 0, PC4, PE6) — so under hold g_slotgate_last
      stays 1 and every restore site of rules 5 / 9 drives at its own lock, unedited; slotgate_arm starts both levels at
      1 and is the ONE writer of g_slotgate_hold, from slotgate_hold_policy() = txlead_hold_of(the setting, the bench
      override, hop_N() != 0) — hopping channels only, and the override alone decides for an A/B; rf_xband_slot_ok reads
      g_slotgate_pd0 (the driven level never falls under hold: a two-band channel would never change band); the setting
      g_tx_leadin is written by the settings apply alone and the override g_tx_leadin_ovr by `hw slotgate`, behind its
      keyed refusal.
  22. A KEYED FAST HOP WRITES ITS FREQUENCY FIRST, THEN DROPS AND RAISES tx_on WITH NOTHING BETWEEN. Measured in the
      transmitter's own encoder output, nobody speaking: the tx_on drop of every keyed retune puts a click on the
      codec's microphone input line, and the click grows with the time tx_on is off — the order "drop, 0x05 / 0x29 /
      0x2A inside the gap, raise" gives +15.4 / +17.2 dB on every hopping burst against a -28 dB floor; this order -1.6
      dB with the far end receiving as before. With no drop at all the transmitter does not move; with the frequency
      words inside a shorter gap it does not follow either. So rf_hop_fast's latch is a PAIR:
      `if(apc_was){ 0x05, 0x29, 0x2A, then at1846_pulse30(r & ~en, r) } else { the receive order: drop, 0x05, 0x29,
      0x2A, raise }` — the receive order was measured separately and is not changed.
      THE DROP + RAISE IS at1846_pulse30(): the two 0x30 words back to back on a fast fixed clock (4-cycle phases, 33 ns
      against the chip's 10 ns minima) inside ONE masked section — about 4-5 us off instead of one ordinary write
      (~12-17 us), a further ~10 dB off the click (+0.3 / +0.2 -> -9.8 / -8.3 and -10.2 / -10.0 dB, controls first and
      last) with the far end receiving as before on UHF, VHF and a two-band channel. Pinned: the keyed latch calls it;
      its body sends the two words with only RF_NOP4() between, under `cpsid i`, with no rf_delay / ordinary write
      inside; at1846_word_fast's three phases are RF_NOP4() each and RF_NOP4 is four nops.

Prove it: `--selftest` reintroduces each fault and requires a failure.
Order-only prerequisite of the build, like the other gates.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
GUARD_US = 2500          # DMR guard interval between slots
MARGIN_US = 1000         # leave at least this much of the guard unspent


def sources():
    out = {}
    for f in fwsrc.names():
        if f.endswith(".inc.c") or f in ("mon.h", "main.c", "bfh_txclk.h"):   # main.c: rule 12; bfh_txclk.h: rule 14
            with open(fwsrc.path(f), encoding="utf-8", errors="replace") as fh:
                out[f] = fh.read()
    return out


def hop_body(blob):
    # Note: the return type is deliberately not pinned: it is int so the caller can tell a REFUSED cross-band hop
    # from a completed one, and pinning the spelling would fail this gate on a change it has no opinion about. What it
    # cares about is the lock bound inside.
    m = re.search(r"static \w+ rf_hop_fast\(.*?\n\}", blob, re.S)
    return m.group(0) if m else None


def check(src):
    bad = []
    blob = "\n".join(src.values())

    m = re.search(r"#define\s+FH_LOCK_US_MAX\s+(\d+)", blob)
    if not m:
        bad.append("FH_LOCK_US_MAX is not defined — the cal-free hop's lock wait has no deadline.")
    else:
        us = int(m.group(1))
        if us > GUARD_US - MARGIN_US:
            bad.append("FH_LOCK_US_MAX = %d us, but the DMR guard interval is %d us and this must "
                       "leave >= %d us unspent. The fast hop exists ONLY to fit that guard; a lock "
                       "wait that can overrun it defeats the whole path."
                       % (us, GUARD_US, MARGIN_US))

    if re.search(r"#define\s+FH_LOCK_POLLS", blob):
        bad.append("FH_LOCK_POLLS is back — a POLL COUNT bound. At 12 us/access (calspan) a count is "
                   "an assumption about bus speed; 400 polls was ~4.8 ms against a 2500 us guard. "
                   "Bound the wait by a DWT deadline instead.")

    body = hop_body(blob)
    if body is None:
        bad.append("rf_hop_fast() not found — cannot verify its lock bound.")
    elif "rf_pll_locked" not in body:
        bad.append("rf_hop_fast() no longer checks rf_pll_locked() — the retune is again an UNCHECKED "
                   "device operation. It is not the known cause of dead dwells (calspan locked 12/12 "
                   "out to +3 MHz), but it is what breaks silently when a hop set is widened.")
    else:
        loop = re.search(r"while\s*\((.*?)\)\s*\{", body, re.S)
        if not loop:
            bad.append("rf_hop_fast()'s lock wait is not a bounded loop.")
        elif "DWT_CYCCNT" not in loop.group(1):
            bad.append("rf_hop_fast()'s lock loop is not bounded by a DWT deadline (its condition is "
                       "'%s'). A poll/iteration count cannot be read as a duration."
                       % " ".join(loop.group(1).split())[:60])
    if body is not None and not re.search(r"if\s*\(\s*!\s*apc_was\s*&&\s*en\s*==\s*0x0020u?\s*\)\s*rf_rx_bandpath\s*\(\s*khz\s*\)", body):
        bad.append("rf_hop_fast() must re-assert the RECEIVE band word on a receive hop "
                   "(`if(!apc_was && en == 0x0020u) rf_rx_bandpath(khz);`) — without it, FH receive keeps the TX reg-0x1F word "
                   "from the last over and the receiving radio's own mic howls in its speaker; without `!apc_was`, a KEYED hop "
                   "in a TDMA gap (tx_on low) writes the RX word mid-over.")
    # the watchdog's keyed repair repays the drive inline once the PLL relocks (bounded wait), and the locked poll
    #   repays through the same ONE helper
    _nc = re.sub(r"/\*.*?\*/", "", src.get("rf.inc.c", ""), flags=re.S)
    if "pll_repair_keyed(r30);" not in _nc or not re.search(
            r"pll_repair_keyed\(r30\);\s*\{ uint32_t l0 = DWT_CYCCNT;\s*while\(\(\(DWT_CYCCNT - l0\) / CYC_PER_US\) < "
            r"FH_LOCK_US_MAX\)\{ if\(rf_pll_locked\(\)\)\{ \(void\)pll_repay_owed\(\); break; \} \} \}", _nc):
        bad.append("the watchdog's keyed repair does not repay the drive inline on relock — one unlock costs 100-200 ms "
                   "of zero drive (pllwd_retune_hold + the 100 ms TX tick) even when the re-key relocks in ~1 ms.")
    # the keyed repair owes the OVER's live drive (slot-gate cache, else DAC0), not rf_apc_eff's operator level
    if not re.search(r"uint8_t a = g_slotgate_apc \? g_slotgate_apc : \(uint8_t\)\(\(REG\(0x40007408u\) >> 4\) & 0xFFu\);\s*"
                     r"(?:#ifndef PLL_FAULT_ZERO_OWES_OPERATOR[^\n]*\n\s*)?if\(!g_hop_drive_owed && a\) g_hop_drive_owed = a;", _nc):
        bad.append("pll_repair_keyed() owes rf_apc_eff (the operator's level), not the over's live drive — an over keyed "
                   "at an explicit level (pairing ladder, Radio Check ramp) comes back from a repair at a higher power.")
    if not re.search(r"if\(r30 & 0x0040u\) \(void\)pll_repay_owed\(\);", _nc):
        bad.append("pll_watchdog_poll's locked branch no longer repays through pll_repay_owed().")
    # the sub-band filter (0x05) is written in the idle window of EVERY fast hop (the stock frequency set writes it on
    #   every set; the class changes inside a band) — between the enable drop and the latch
    if body is not None and not re.search(r"at1846_write\(0x30, \(uint16_t\)\(r & ~en\)\);[^;]*?(?:\s|/\*.*?\*/)*at1846_write\(0x05, rf_band05\(khz\)\);"
                                          r"\s*at1846_write\(0x29,", body, re.S):
        bad.append("rf_hop_fast() does not write reg 0x05 = rf_band05(khz) in the idle window — an in-band hop across "
                   "a sub-band class (433.000/433.3125 MHz on the shipped UHF preset) keeps the previous filter.")
    # rule 13: the fast hop writes the reference trim for the new frequency FIRST — before the enable drop and the
    #   frequency words (every stock retune does; rf_tune_run's order)
    if body is not None:
        import check_tx_pllpoll as _pp13   # (the function's own _pp import comes later; a local name here, not a shadow)
        _hl = _pp13.live_code(body)
        t_at, i_at = _hl.find("if(!g_bfh_live) rf_trim(khz);"), _hl.find("at1846_write(0x30, (uint16_t)(r & ~en));")
        if t_at < 0 or i_at < 0 or t_at > i_at:
            bad.append("rf_hop_fast() does not write the reference trim before its enable drop on a dwell / cold / park hop "
                       "(`if(!g_bfh_live) rf_trim(khz);`) — the hop keeps the PA6 duty of the LAST FULL retune (HW: 532-1093 counts "
                       "off), or it trims on EVERY burst hop (HW: whole-UHF burst FH 94.5 / 88.0 % / no join vs 98.3 / 94.6 / 95.1 %)")
        if re.search(r"(?<!if\(!g_bfh_live\) )rf_trim\(khz\);", _hl):
            bad.append("rf_hop_fast() trims unconditionally — a burst hop must HOLD the trim (per-burst re-trim measured worse)")
        # rule 22: the latch is the pinned pair (see the docstring) — on LIVE code, so a comment cannot satisfy it
        _W = r"at1846_write\(0x05, rf_band05\(khz\)\);\s*at1846_write\(0x29, [^;]*\);\s*at1846_write\(0x2A, [^;]*\);"
        if not re.search(r"if\(!g_bfh_live\) rf_trim\(khz\);\s*if\(apc_was\)\{\s*" + _W +
                         r"\s*at1846_pulse30\(\(uint16_t\)\(r & ~en\), r\);\s*\} else \{\s*"
                         r"at1846_write\(0x30, \(uint16_t\)\(r & ~en\)\);\s*" + _W + r"\s*at1846_write\(0x30, r\);\s*\}", _hl):
            bad.append("rf_hop_fast()'s latch is not the pinned pair — a KEYED hop must write 0x05 / 0x29 / 0x2A with tx_on UP and "
                       "then drop and raise it through at1846_pulse30() with nothing between (the tx_on gap is the click in the "
                       "transmitter's audio: old order +15.4 / +17.2 dB a hopping burst, this order with the fast pair about "
                       "-10 dB); a RECEIVE hop keeps drop, 0x05, 0x29, 0x2A, raise (2026-09-02: the receiver did not move the "
                       "other way round)")
        # rule 22 (the fast pair): at1846_pulse30 sends the two words with only RF_NOP4() between, masked, nothing slow
        # inside
        _p30 = re.search(r"static void at1846_pulse30\(uint16_t off, uint16_t on\)\{(.*?)\n\}", _nc, re.S)
        _wf = re.search(r"void at1846_word_fast\(uint32_t w\)\{(.*?)\n\}", _nc, re.S)
        if not _p30 or not re.search(r"cpsid i.*?at1846_word_fast\(0x300000u \| off\); RF_NOP4\(\); at1846_word_fast\(0x300000u \| on\);.*?msr primask",
                                     _p30.group(1), re.S) \
                or re.search(r"rf_delay\(|at1846_write\(|dwt_delay", _p30.group(1)):
            bad.append("at1846_pulse30() is not the pinned fast pair — the two 0x30 words go out back to back (only RF_NOP4() "
                       "between) inside ONE masked section with no rf_delay / ordinary write: the time tx_on is off IS the click "
                       "(one ordinary write ~0 dB, this pair about -10 dB)")
        if not _wf or _wf.group(1).count("RF_NOP4();") != 4 or re.search(r"rf_delay\(|dwt_delay", _wf.group(1)) \
                or not re.search(r'#define RF_NOP4\(\) __asm__ volatile\("nop\\n\\tnop\\n\\tnop\\n\\tnop"\)', _nc):
            bad.append("at1846_word_fast() / RF_NOP4 are not the pinned fixed clock — four 4-nop phases a bit (enable, data, "
                       "clock high, clock low): slower reopens the gap, faster leaves the chip's 10 ns minima")
    # a KEYED hop re-evaluates gpio7 (0x1F[15:14], TX 165-300 MHz) for the new frequency
    if body is not None and not re.search(r"if\(apc_was\)\{ uint16_t w7 = rf_gpio7_tx\(g_rf1f, khz, 1\); if\(w7 != g_rf1f\)\{ g_rf1f = w7; "
                                          r"at1846_write\(0x1F, w7\); \} \}", body):
        bad.append("a keyed rf_hop_fast() keeps the key-up's gpio7 bits — a hop across 165 MHz transmits with the "
                   "wrong 0x1F[15:14] (stock: 11 on TX 165-300 MHz).")
    # the owed drive is repaid like the hop restore: cached value + DAC0 now when the gate is off or on-slot
    allsrc = "\n".join(src.values())
    mr = re.search(r"g_slotgate_apc\s*=\s*a;\s*g_hop_drive_owed\s*=\s*0u;\s*if\s*\(\s*!g_slotgate_armed\s*\|\|\s*g_slotgate_last\s*\)\s*dac0_apc\(a\);", allsrc)
    if not mr:
        bad.append("the owed keyed-hop drive is not repaid to DAC0 (gate off / on-slot) — only the slot gate's cache is "
                   "set, so with the gate disarmed the rest of the over airs at zero drive.")
    if body is not None:
        if not re.search(r"g_slotgate_apc\s*=\s*0u;\s*dac0_apc\(0\);", body):
            bad.append("a keyed hop no longer zeroes the slot-gate APC + DAC0 before the retune.")
        if not re.search(r"cpsid i.*?g_slotgate_apc\s*=\s*a;\s*if\s*\(\s*!g_slotgate_armed\s*\|\|\s*g_slotgate_last\s*\)\s*dac0_apc\(a\);.*?msr primask", body, re.S):
            bad.append("the keyed hop's drive restore is not slot-gated under PRIMASK "
                       "(`if(!g_slotgate_armed || g_slotgate_last) dac0_apc(a);`) — it re-drives on the OFF slot.")
    # a LOCKED hop clears the owed drive (rf_hop_fast + rf_xband_keyed): a stale debt from an earlier unlocked hop would
    # otherwise be "repaid" by pll_watchdog_poll at THAT hop's APC — another band's level.
    if body is not None and not re.search(r"cpsid i.*?g_hop_drive_owed\s*=\s*0u;.*?g_slotgate_apc\s*=\s*a;.*?msr primask", body, re.S):
        bad.append("rf_hop_fast's LOCKED branch does not clear g_hop_drive_owed — a stale debt is repaid later "
                   "at another hop's APC.")
    xk = re.search(r"static int rf_xband_keyed\(.*?\n\}", allsrc, re.S)
    if xk is None or not re.search(r"g_slotgate_apc\s*=\s*\(uint8_t\)a;\s*g_hop_drive_owed\s*=\s*0u;", xk.group(0)):
        bad.append("rf_xband_keyed's LOCKED tail does not clear g_hop_drive_owed.")
    # the keyed PLL REPAIR (a retune / VCO cal on an unlocked keyed synthesizer) holds the drive off and owes it, like
    # the hop: it runs with DAC0 and the slot gate's cached APC live. The hold is ONE helper, pll_hold_drive(), called
    # first by pll_repair_keyed AND by the AT1846N arm
    pr = re.search(r"static void pll_repair_keyed\(uint16_t r30\)\{(.*?)\n\}", allsrc, re.S)
    hd = re.search(r"static void pll_hold_drive\(void\)\{(.*?)\n\}", allsrc, re.S)
    if pr is None or hd is None or not re.match(r"(?:\s|/\*.*?\*/)*pll_hold_drive\(\);", pr.group(1), re.S) or \
       not re.search(r"if\(!g_tx_active\) return;.*?cpsid i.*?g_hop_drive_owed.*?g_slotgate_apc = 0u; dac0_apc\(0u\);.*?msr primask",
                     hd.group(1), re.S):
        bad.append("pll_repair_keyed retunes a keyed synthesizer with the PA drive live — zero it and owe it first "
                   "(never radiate unlocked).")
    # a zero drive is owed as zero, never substituted with the operator's level
    if hd is None or "rf_apc_eff(" in re.sub(r"#else.*?#endif", "", hd.group(1), flags=re.S) \
            or not re.search(r"if\(!g_hop_drive_owed && a\) g_hop_drive_owed = a;", hd.group(1)):
        bad.append("pll_hold_drive owes the operator's level (rf_apc_eff) for an over keyed at zero drive — the repay "
                   "then drives the PA at full setting.")
    # a pairing park that ends INSIDE a caller (lazy expiry) restores home; the caller re-reads g_cur_khz instead of its
    #   stale copy (the rendezvous), or it tunes straight back and stays there with FH off
    nck = lambda f: re.sub(r"/\*.*?\*/", "", src.get(f, ""), flags=re.S)
    if not re.search(r"g_pair_park_khz = 0u; g_pair_park_restored\+\+;", nck("pair_wire.inc.c")) \
            or not re.search(r"uint32_t pr0 = g_pair_park_restored;\s*if \(pair_hop_parked\(\)\) return pair_park_channel\(\);\s*"
                             r"(?:#ifndef PARK_FAULT_STALE_FALLBACK[^\n]*\n\s*)?if \(g_pair_park_restored != pr0\) fallback_khz = g_cur_khz;", nck("rtc_hop.inc.c")) \
            or not re.search(r"const uint32_t pr0 = g_pair_park_restored;\s*int derived = \(pair_hop_parked\(\) \|\| hop_N\(\) != 0\);\s*"
                             r"(?:#ifndef ARM_FAULT_STALE_PARK_KHZ[^\n]*\n\s*)?if\(g_pair_park_restored != pr0\) tune_khz = g_cur_khz;", nck("mode_dmr.inc.c")):
        bad.append("a pairing park that expires inside net_active_khz / the RX arm restores home and the caller then tunes "
                   "its stale copy — the rendezvous — and the radio stays there for good with FH off.")
    # a cold landing that did not lock is re-driven (the arm's converge rule) ...ONCE per dwell (a latch on the
    #   counter), returning before the publish tail but after the band-map fork — an unbounded re-drive re-tunes every
    #   service tick and starves the PLL watchdog's own repair. Read on the text the COMPILER builds
    #   (check_tx_pllpoll.live_code: `//` comments, `#if 0` copies and every dead arm gone) — a correct copy under
    #   `#if 0` would otherwise satisfy these rules
    import check_tx_pllpoll as _pp
    _md = _pp.live_code(src.get("mode_dmr.inc.c", ""))
    if not re.search(r"const int land_ok = hop_land\(\(uint32_t\)khz\);[\s\S]{0,400}?digital_rx_at1846_fork\(1\);\s*"
                     r"(?:#ifndef FH_FAULT_COLD_LAND_IGNORED[^\n]*\n\s*)?(?:#ifndef FH_FAULT_REDRIVE_UNBOUNDED[^\n]*\n\s*)?"
                     r"(?:/\*.*?\*/\s*)?(?:#ifndef FH_FAULT_REDRIVE_ONE_LATCH[^\n]*\n\s*)?const uint8_t rb = fhb_band\(\(uint32_t\)khz\);\s*(?:#endif\s*)?"
                     r"if\(!land_ok && \(g_fh_redrive_ctr\[rb\] != ctr \|\| g_fh_redrive_khz\[rb\] != \(uint32_t\)khz\)\)\{\s*"
                     r"g_fh_redrive_ctr\[rb\] = ctr; g_fh_redrive_khz\[rb\] = \(uint32_t\)khz; g_fh_last_ctr = 0xFFFFFFFFu; return; \}", _md, re.S) \
            or re.search(r"\(void\)hop_land\(\(uint32_t\)khz\);|\(void\)land_ok;", _md):
        bad.append("mode_dmr.inc.c fh_hop_tick: a cold landing that did not lock is not re-driven, or is re-driven "
                   "every tick (no once-per-dwell latch — rf_tune on every service pass, the PLL watchdog's repair starved), or the "
                   "failed attempt is published as a hop / skips the band-map fork")
    # a voice over that skips the entry keys the channel the net is on NOW (net_active_khz) ...on BOTH branches (ahead
    # of the skip test) and against the band LOADED (g_cur_khz)
    if not re.search(r"\{ uint32_t _e = DWT_CYCCNT;\s*(?:#ifndef DOVER_FAULT_STALE_CHANNEL[^\n]*\n\s*)?\{ const uint32_t nk = net_active_khz\(c->khz\);\s*"
                     r"if\(nk && \(nk >= RF_BAND_SPLIT_KHZ\) == \(g_cur_khz >= RF_BAND_SPLIT_KHZ\)\) c->khz = nk; \}\s*(?:#endif\s*)?"
                     r"if\(sct_in_dmr_valid\(\)\)\{", _md):
        bad.append("mode_dmr.inc.c dmr_over: a voice over that skips the entry keys the caller's g_cur_khz — after a dwell "
                   "edge the service has not hopped yet, the header and call-open LC go out on the previous dwell's channel")
    # every console sweep restores the band map + invalidates the service's landing
    _rh = _pp.live_code(src.get("rtc_hop.inc.c", ""))
    if not re.search(r"static void hop_console_done\(uint32_t from_khz\)\{\s*(?:#ifndef[^\n]*\n\s*)?dmr_rx_band_landed\(from_khz\);\s*"
                     r"g_fh_last_ctr = 0xFFFFFFFFu;", _rh) or len(re.findall(r"\bhop_console_done\(from_khz\);", _rh)) < 4 \
            or "hop_one(); hop_console_done(from_khz); }" not in _rh:
        bad.append("rtc_hop.inc.c: `hop auto|step|run` leave the radio off the schedule (the service believes the dwell "
                   "landed) and on the other band's receive map after a sweep")
    # ...each AFTER its own sweep loop (a restore ahead of the loop restores nothing), `hop tx` too
    for _nm in ("auto", "run", "tx"):
        _i = _rh.find('streq(s,"%s")' % _nm)
        _j = _rh.find('streq(s,"', _i + 1) if _i >= 0 else -1
        _br = _rh[_i:_j if _j > 0 else len(_rh)] if _i >= 0 else ""
        _f = _br.find("for(")
        _end = -1
        if _f >= 0:
            _o = _br.find("{", _f); _d = 0
            for _k in range(_o, len(_br)):
                if _br[_k] == "{": _d += 1
                elif _br[_k] == "}":
                    _d -= 1
                    if _d == 0: _end = _k; break
        _c = _br.rfind("hop_console_done(from_khz);")
        # and nothing skips it or hollows it out: no `return` between the loop and the restore (a `return` in place of a
        #   trip or keypress `break` leaves before it), the restore an unconditional statement, and `from_khz` declared
        #   ONCE in the branch (a shadowed recapture after the loop restores the sweep's last channel). A `goto` past
        #   the restore skips it as surely as a `return`.
        _skip = _f >= 0 and _c >= 0 and re.search(r"\b(?:return|goto)\b", _br[_f:_c]) is not None
        # a braced condition too (`if(g_never){ hop_console_done(from_khz); }` would pass guarded_at): judged inside the
        #   branch's own block — the branch's `if(streq(s,"tx")){` is the rule, not a guard
        _b0 = _br.find("{") + 1
        _cond = _c >= 0 and _b0 > 0 and _pp.conditional_at(_br[_b0:], _c - _b0)
        _redecl = len(re.findall(r"\buint32_t\s+from_khz\b", _br)) != 1
        if (_end < 0 or _c < _end or "const uint32_t from_khz = g_cur_khz;" not in _br[:_f if _f >= 0 else 0]) or _skip or _cond or _redecl:
            bad.append("rtc_hop.inc.c `hop %s`: the sweep's restore (hop_console_done) is not after its loop, or the "
                       "channel it restores is not captured before it — the radio stays on the sweep's last band map" % _nm)
    # a radio that is NOT keyed never keeps or re-asserts tx_on: the fast hop corrects an impossible 0x30 before it
    #   toggles, and the PLL watchdog clears a stray tx_on and keys its repair only for an over (g_tx_active)
    _rfl = _pp.live_code(src.get("rf.inc.c", ""))
    if not re.search(r"if\(!apc_was && \(r & 0x0040u\)\)\{ g_hop_bad30\+\+; r = \(uint16_t\)\(\(r & ~0x0040u\) \| 0x0020u\); \}", _rfl) \
            or not re.search(r"if\(\(r30 & 0x0040u\) && !g_tx_active\)\{\s*g_pllwd_stray_tx\+\+;\s*r30 = \(uint16_t\)\(\(r30 & ~0x0040u\) \| 0x0020u\);\s*at1846_write\(0x30, r30\);", _rfl) \
            or not re.search(r"if\(\(r30 & 0x0040u\) && g_tx_active\)\{", _rfl):
        bad.append("rf.inc.c: a receiving radio can keep or re-assert tx_on — the fast hop restores a 0x30 read with "
                   "tx_on up, or the PLL watchdog re-keys / keeps a stray tx_on without an over (g_tx_active)")
    # a keyed cross-band hop rf_xband_keyed did NOT do (its window closed) is not consumed / published. The retune is
    #   fh_xband_midcall (shared with the burst engine): it reports the refusal as -1 ("not now"), and fh_hop_tick must
    #   turn -1 into "the dwell is NOT consumed" — both halves, or a refused crossing is published as done
    if not re.search(r"if\(!rf_xband_keyed\(khz\) && g_cur_khz != \(uint32_t\)khz\) return -1;", _md) \
            or not re.search(r"if\(xr < 0\)\{ g_fh_last_ctr = prev_ctr; return; \}", _md) \
            or re.search(r"\(void\)rf_xband_keyed\(khz\);", _md):
        bad.append("mode_dmr.inc.c fh_xband_midcall / fh_hop_tick: a keyed cross-band hop rf_xband_keyed refused is consumed "
                   "and published — the radio keys the old band's channel for the whole dwell while the trail shows the new one")
    # the cold landing never fast-hops an unlocked same channel or across a 0x05 class edge
    if not re.search(r"static int hop_land\(uint32_t khz\)\{[\s\S]*?int same_band = [^\n]*\n\s*(?:#ifndef FH_FAULT_LAND_FAST_ALWAYS[^\n]*\n\s*)?"
                     r"if\(khz == g_cur_khz \|\| rf_band05\(khz\) != rf_band05\(g_cur_khz\)\) same_band = 0;\s*(?:#endif\s*)?g_fh_in_land = 1;",
                     nck("rtc_hop.inc.c")):
        bad.append("rtc_hop.inc.c hop_land: the cold landing fast-hops an unlocked unchanged channel (an X->X miss) "
                   "or across reg 0x05's sub-band class edge (every recorded cold-landing nolock, 3/3)")
    # the PLL repair never re-asserts tx_on after an un-key that happened inside its own delays
    if not re.search(r"rf_msdelay\(5\);[^\n]*\n\s*(?:#ifndef PLL_FAULT_REKEY_AFTER_TRIP[^\n]*\n\s*)if\(g_tx_off_gen != offgen0 \|\| g_pa_tripped\) return;\s*#endif\s*"
                     r"at1846_write\(0x30, \(uint16_t\)\(base \| 0x0006u\)\);[^\n]*\n\s*at1846_write\(0x30, r30\);", _nc) \
            or not re.search(r"rf_msdelay\(1\);[^\n]*\n\s*if\(g_tx_off_gen != offgen0 \|\| g_pa_tripped\) return;[^\n]*\n\s*"
                             r"at1846_write\(0x30, \(uint16_t\)\(r30 \|  0x0002u\)\);", _nc) \
            or not re.search(r"static void pll_repair_keyed\(uint16_t r30\)\{\s*const uint32_t offgen0 = g_tx_off_gen;", _nc):   # the witness is taken FIRST
        bad.append("the keyed PLL repair (cal modes 2/0) re-asserts tx_on after an interlock / cap un-key inside its "
                   "rf_msdelay — the RFIC stays in TX with g_tx_active = 0.")
    # the park ends with FH off, a data over keys where a mid-arm restore put the radio, and the hop sweep repays an
    #   owed drive the moment the synth locks
    if not re.search(r"(?:#ifndef FH_FAULT_PARK_NEVER_EXPIRES[^\n]*\n\s*)if\(!hop_N\(\)\)\{ \(void\)pair_hop_parked\(\); return; \}", nck("mode_dmr.inc.c")) \
            or not re.search(r"const uint32_t pr0 = g_pair_park_restored;\s*dmr_drv_rearm\(&c\);[\s\S]{0,600}?"
                             r"if \(g_pair_park_restored != pr0\) c\.khz = net_active_khz\(g_cur_khz\);[^}]*\}[\s\S]{0,400}?DMR_DRIVER\.data_key\(&c\)", nck("ctl_burst_tx.inc.c")) \
            or not re.search(r"for\(uint32_t d = 0; d < dwell; d\+\+\)\{[^}]*?if\(g_hop_drive_owed && rf_pll_locked\(\)\) \(void\)pll_repay_owed\(\);", nck("rtc_hop.inc.c")) \
            or not re.search(r"static void dmr_over\(engine_ctx \*c, const over_policy \*p\)\{\s*const uint32_t pr_over = g_pair_park_restored;", nck("mode_dmr.inc.c")) \
            or not re.search(r"static void dmr_rx_band_landed\(uint32_t from_khz\)\{\s*if\(g_mode == MODE_DMR && !g_tx_active && \(\(from_khz < RX_DSP_SPLIT_KHZ\) != \(g_cur_khz < RX_DSP_SPLIT_KHZ\)\)\) digital_rx_at1846_fork\(1\);", nck("mode_dmr.inc.c")) \
            or len(re.findall(r"dmr_rx_band_landed\(from\);", nck("pair_wire.inc.c"))) != 2 \
            or not re.search(r"engine_ctx rc = dmr_rx_ctx\(c->khz\);\s*(?:#ifndef OVER_FAULT_REARM_STALE_PARK[^\n]*\n\s*)if\(g_pair_park_restored != pr_over\) rc = dmr_rx_ctx\(g_cur_khz\);", nck("mode_dmr.inc.c")):
        bad.append("a pairing park never expires with FH off, or a data over keys the stale rendezvous after a "
                   "mid-arm restore, or the hop sweep leaves an owed drive unpaid for the dwell, or an over re-arms on the rendezvous "
                   "after a park restored inside it (#337 F12-2; G12-5 loop / key scope).")
    # the cold landing re-runs the receive DSP block + fork on the 300 MHz DSP split (xdsp), not on the 200 MHz cal
    #   split (xb): a 222 <-> 440 MHz landing in one FH band would keep the other band's 0x33/0x34 words
    _md = _pp.live_code(src.get("mode_dmr.inc.c", ""))   # the BUILT text: a correct copy in a `//` comment or under
                                                         # `#if 0` would pass nck()
    if not re.search(r"const int xdsp = \(\(khz < RX_DSP_SPLIT_KHZ\) != \(g_cur_khz < RX_DSP_SPLIT_KHZ\)\);", _md) \
            or not re.search(r"if\(xdsp && g_mode == MODE_DMR\) digital_rx_dsp_block\(khz < RX_DSP_SPLIT_KHZ\);", _md) \
            or not re.search(r"if\(xdsp && g_mode == MODE_DMR\) digital_rx_at1846_fork\(1\);", _md) \
            or re.search(r"if\(xb && g_mode == MODE_DMR\) digital_rx_(?:dsp_block|at1846_fork)\(", _md):
        bad.append("mode_dmr.inc.c fh_hop_tick: the cold landing decides the receive DSP block / fork on the 200 MHz cal "
                   "split — a 222 <-> 440 MHz landing keeps the other band's 0x33/0x34 DSP words")
    # rule 16: the mid-call crossing's map goes in BEFORE rf_tune's rx_on edge (stock's order), the fork after
    _xm = re.search(r"static int fh_xband_midcall\(uint32_t khz\)\{.*?\n\}", _md, re.S)
    if _xm is None or not re.search(r"digital_rx_at1846_fork_at\(1, khz\);\s*if\(!rf_tune\(khz\)\) g_fh_xband_fail\+\+;", _xm.group(0)) \
            or re.search(r"rf_tune\(khz\)[^\n]*\n(?:[^\n]*\n)*?[^\n]*digital_rx_(?:at1846_fork|dsp_block)", _xm.group(0)):
        bad.append("mode_dmr.inc.c fh_xband_midcall: a mid-call crossing writes the landing frequency's receive map AFTER "
                   "rf_tune's rx_on edge (or for the old channel, or twice) — stock (chan_setup) runs the map first and the edge last")
    # rule 17: a keyed crossing that changes the modulator-cal struct sends the landing band's 0x39, paced
    _vo = _pp.live_code(src.get("voice.inc.c", ""))
    _mp = re.search(r"static int dmr_send_modcal_paced\(uint32_t khz\)\{(.*?)\n\}", _vo, re.S)
    if _xm is None or not re.search(r"const uint32_t xfrom = g_cur_khz;[\s\S]*?rf_xband_keyed\(khz\)[\s\S]*?"
                                    r"if\(modcal_struct_base\(khz\) != modcal_struct_base\(xfrom\) && dmr_send_modcal_paced\(khz\)\) "
                                    r"g_fh_xband_modcal\+\+;\s*return 1;", _xm.group(0)) \
            or _mp is None or not re.search(r"sct_field_send_m\(0x00, buf, 13, g_mode, \"modcal-xb\", 0u\);", _mp.group(1)) \
            or re.search(r"SCTW_WAIT|SCTW_FULL|rf_msdelay|sct_field_send_pre", _mp.group(1)):
        bad.append("mode_dmr.inc.c fh_xband_midcall / voice.inc.c dmr_send_modcal_paced: a keyed cross-band hop no longer sends the "
                   "LANDING band's 0x39 when the modulator-cal struct changes, or sends it with an ACK wait / settle inside the TX relay")
    # the condition is fh_xband_needed (shared with the burst engine); fh_hop_tick must branch on it
    if not re.search(r"static int fh_xband_needed\(uint32_t khz\)\{\s*(?:#ifndef FH_FAULT_MIDCALL_DSP_SPLIT_IGNORED[^\n]*\n\s*)?"
                     r"return \(\(khz >= RF_BAND_SPLIT_KHZ\) != \(g_cur_khz >= RF_BAND_SPLIT_KHZ\)\)\s*"
                     r"\|\| \(\(\(khz < RX_DSP_SPLIT_KHZ\) != \(g_cur_khz < RX_DSP_SPLIT_KHZ\)\) && !\(g_tx_active && !g_slotgate_armed\)\);", _md) \
            or not re.search(r"\} else if\(fh_xband_needed\(khz\)\)\{", _md):   # mid-call
        bad.append("mode_dmr.inc.c fh_xband_needed / fh_hop_tick: a mid-call hop across the 300 MHz receive-DSP split takes "
                   "the cal-free fast hop (the other band's 0x33/0x34 stay; the watchdog's re-entry omits the map), or a keyed one is "
                   "refused without the slot gate (R22-1)")
    # the DMR TX map's 0x33/0x34 split is stock's 300 MHz one (the same map as receive), not the 200 MHz cal split: a
    #   222 MHz key would take the UHF words
    _rf = _pp.live_code(src.get("rf.inc.c", ""))
    if not re.search(r"digital_tx_at1846_fork\(khz < RX_DSP_SPLIT_KHZ, narrow\);", _rf) \
            or re.search(r"digital_tx_at1846_fork\([^;]*RF_BAND_SPLIT_KHZ", _rf):
        bad.append("rf.inc.c rf_tx_map: the DMR TX map picks its VHF/UHF 0x33/0x34 words on the 200 MHz cal split — stock's "
                   "at1846s_map_digital splits at 300 MHz (RX_DSP_SPLIT_KHZ) on the key as on receive")
    # ...keyed means the OVER (tx_on OR g_tx_active), so a poll in a TDMA gap holds the drive too
    if not re.search(r"if\(rf_chip_1846n\(\)\)\{\s*const int ov = \(r30 & 0x0040u\) \|\| g_tx_active;\s*if\(ov\)\{[^}]*pll_hold_drive\(\); \}", _nc) \
            or not re.search(r"at1846s_vco_cal_reg27\(\);\s*if\(ov\)\{ uint32_t l0 = DWT_CYCCNT;", _nc):
        bad.append("the AT1846N keyed repair (0x27 triple, 10 ms) runs with the drive live — it must pll_hold_drive() "
                   "first (never radiate unlocked).")
    # a dwell edge onto the channel the radio is ALREADY on must not re-latch it (every keyed lock miss measured was
    # X->X): the mid-call branch skips before it reaches rf_hop_fast.
    tick = re.search(r"static void fh_hop_tick\(.*?\n\}", blob, re.S)
    if tick is None:
        bad.append("fh_hop_tick() not found.")
    else:
        tb = tick.group(0)
        m_same = re.search(r"else\s+if\s*\(\s*khz\s*==\s*g_cur_khz\s*\)", tb)
        m_fast = re.search(r"rf_hop_fast\s*\(\s*khz\s*\)", tb)
        if not m_same or not m_fast or m_same.start() > m_fast.start():
            bad.append("fh_hop_tick() re-latches an UNCHANGED frequency mid-call (no `else if(khz == g_cur_khz)` "
                       "before rf_hop_fast). A pointless tx_on edge while keyed is what lost lock in every measured miss.")
    # the key-up owes the drive when unlocked; the slot gate does not re-arm an owed key
    kc = re.search(r"static (?:void|int) rf_tx_carrier\(.*?\n\}", allsrc, re.S)
    if kc is None:
        bad.append("rf_tx_carrier() not found.")
    else:
        body = kc.group(0)
        un = re.search(r"if\s*\(\s*!rf_pll_locked\(\)\s*\)\s*\{[^}]*g_hop_drive_owed\s*=[^}]*\}\s*else", body)
        if not un or body.find("rf_apc_ramp(apc);") < un.end():
            bad.append("rf_tx_carrier ramps the PA without owing the drive on an unlocked PLL — the key-up radiates "
                       "unlocked (the relock wait can end with g_key_relock_fail++).")
        # a keyed re-key parks the slot-gate APC before the retune and hands it back on-slot only
        park = re.search(r"g_slotgate_apc\s*=\s*0u;\s*(?:/\*.*?\*/\s*)?dac0_apc\(0\);", body, re.S)
        if not park or park.start() > body.find("rf_tune(khz)"):
            bad.append("rf_tx_carrier retunes with the slot-gate APC live — a PD0 rise mid-retune re-drives the PA "
                       "on a moving synthesizer (a keyed re-key).")
        if not re.search(r"else\s+if\s*\(\s*g_slotgate_armed\s*\)\s*\{[^}]*g_slotgate_apc\s*=[^}]*if\s*\(\s*g_slotgate_last\s*\)\s*dac0_apc\(apc\);", body):
            bad.append("rf_tx_carrier's keyed re-key does not hand the drive back slot-gated (on-slot only).")
        for pin, call in (("PC4", r"pin_pc4_rx_frontend\(0\)"), ("PE6", r"pin_pe6_antenna\(1\)")):
            if len(re.findall(call, body)) != 1 \
                    or not re.search(r"if\s*\(\s*!g_slotgate_armed\s*\|\|\s*g_slotgate_last\s*\)\s*" + call, body):
                bad.append("rf_tx_carrier switches %s to TX unconditionally — a keyed re-key in OUR off-slot "
                           "puts the T/R switch to TX while the slot gate holds RX." % pin)
    sa = re.search(r"static void slotgate_arm\(.*?\n\}", allsrc, re.S)
    if sa is None or not re.search(r"g_slotgate_apc\s*=\s*g_hop_drive_owed\s*\?\s*0u\s*:\s*apc\s*;", sa.group(0)):
        bad.append("slotgate_arm arms the full drive while a drive is owed — the next slot rise keys the unlocked PA.")
    # burst FH: the TX retunes for the frame it SENT, not for the encrypt pointer (rule 10)
    bt = re.search(r"static void bfh_tx_tick\(.*?\n\}", allsrc, re.S)
    if bt is not None:
        tb = bt.group(0)
        if re.search(r"aesfh_bfh_burst\s*\(\s*g_vtx", tb) or not re.search(r"g_bfh_tx_b\s*=\s*g_txr_sent_burst\s*;", tb):
            bad.append("bfh_tx_tick retunes for the ENCRYPT pointer (g_vtx), not the burst just sent (g_txr_sent_burst) — "
                       "g_vtx leads the air by the relay ring depth, so the transmitter hops that many bursts early.")
        if not re.search(r"bfh_burst_plus\s*\(\s*g_bfh_tx_b\s*,\s*-\(int8_t\)BFH_SCT_TX_DEPTH\s*\)", tb):
            bad.append("bfh_tx_tick does not subtract the SCT's transmit depth from the sent burst — the burst on air next "
                       "is the one sent BFH_SCT_TX_DEPTH relays ago (measured: depth 0/1/3 lose the call, 2 holds it).")
        dm = re.search(r"#define\s+BFH_SCT_TX_DEPTH\s+(\d+)u?", allsrc)
        if not dm or dm.group(1) != "2":
            bad.append("BFH_SCT_TX_DEPTH is not the measured 2 (bracket a4efd3fc: 1 -> 13/85 bursts, 2 -> 84/85 n=2, 3 -> 11/85).")
        rs = re.search(r"static int tx_relay_service\(.*?\n\}", allsrc, re.S)
        tag = rs and re.search(r"g_txr_burst\[g_txr_w\]\s*=\s*aesfh_bfh_burst\(\s*g_vtx\.v3_iv\s*,\s*g_vtx\.sub\s*\)", rs.group(0))
        enc = rs and rs.group(0).find("dmr_relay_encrypt(")
        if not rs or not tag or enc < 0 or tag.start() > enc or not re.search(r"g_txr_sent_burst\s*=\s*g_txr_burst\[g_txr_r\]", rs.group(0)):
            bad.append("tx_relay_service does not tag each ringed frame with its burst BEFORE the encrypt advances g_vtx, "
                       "or does not latch the sent frame's burst at the send.")
    # rule 11: a two-band plan carries a burst-hopping call (see the docstring)
    if bt is not None:
        def _body(name):
            m = re.search(r"static \w+ " + name + r"\(.*?\n\}", _md, re.S)
            return m.group(0) if m else ""
        kb = _body("bfh_khz")
        if not re.search(r"uint32_t rv = bfh_rv_khz\(burst, bfh_home_now\(\), fh_net_khz_at\(rtc_read\(\), 0, 0\)\);[^\n]*\n\s*"
                         r"if\(aesfh_bfh_is_rendezvous\(burst\)\) return rv;", kb) \
                or not re.search(r"const uint8_t band = fhb_band\(rv\);\s*const uint32_t n = hop_band_count\(band\);\s*"
                                 r"if\(n\) return hop_band_khz\(band, bfh_index\(slot, iv, burst, bfh_every\(\), n\)\);", kb):
            bad.append("bfh_khz draws a burst's channel from the WHOLE plan, not from the band of this moment's rendezvous — on a "
                       "two-band plan every other-band pick is a refused crossing (57-59 % of a call's hops) and the call cannot "
                       "follow its rendezvous across the divide")
        rb = _body("bfh_retune")
        if not re.search(r"if\(fh_xband_needed\(k\)\)\{\s*int r = fh_xband_midcall\(k\);", rb) or "rf_hop_fast(k)" not in rb:
            bad.append("bfh_retune does not route a band change through the shared mid-call cross-band retune (fh_xband_midcall)")
        for fn in ("bfh_park", "bfh_tx_tick", "bfh_rx_on_delivery", "bfh_rx_freewheel"):
            b = _body(fn)
            if not b or "rf_hop_fast(" in b or "bfh_retune(k, " not in b:   # (k, why, edge): the retune trace
                bad.append("%s retunes with rf_hop_fast directly — a band change is refused (g_bfh_fail) instead of taken; "
                           "every burst retune goes through bfh_retune" % fn)
        tb2 = _body("bfh_tx_tick")
        r_at, d_at = tb2.find("if(r < 0) return;"), tb2.rfind("g_bfh_tx_due = 0;")
        if r_at < 0 or d_at < r_at:
            bad.append("bfh_tx_tick clears the due retune when a band change must wait for the off-slot (-1) — the hop is "
                       "dropped and the transmitter stays in the old band while the receiver crosses")
        # rule 14: the TX burst clock (see the docstring; its arithmetic is bfh_txclk.h, replayed by bfhtxclkhost). The
        # stray test, then `else{`: what an accepted edge does is INSIDE the else (late / latch / anchor after it and
        # before the wheel), so a stray moves nothing — and the stray branch does not return, so its pass goes on
        _st = re.search(r"if\(!bfh_txclk_on_cadence\(g_bfh_tx_anch, \(now - g_bfh_tx_anc_t\) / CYCLES_PER_MS\)\)\{([^\n]*)\}\n\s*else\{", tb2)
        stray = _st.start() if _st else -1
        _acc = _st.end() if _st else -1
        late = tb2.find("if(g_bfh_tx_due) g_bfh_tx_late++;")
        latch = tb2.find("g_bfh_tx_b = g_txr_sent_burst;")
        _anc = tb2.find("g_bfh_tx_anch = 1; g_bfh_tx_anc_t = now; g_bfh_tx_wheel = 0;")
        _whl = tb2.find("if(!g_bfh_tx_due && g_bfh_tx_anch && g_bfh_live){")
        if stray < 0 or late < _acc or latch < _acc or _anc < _acc or (_whl >= 0 and (late > _whl or latch > _whl or _anc > _whl)) \
                or tb2.count("g_bfh_tx_b = g_txr_sent_burst;") != 1 or tb2.count("g_bfh_tx_anc_t = now;") != 1 \
                or (_st and "g_bfh_tx_offcad++; bfh_stray_note(now);" not in _st.group(1)):
            bad.append("bfh_tx_tick takes an edge OFF the 60 ms cadence as a hop trigger (or lets it move the burst / the anchor) — "
                       "the terminator's stray requests retune the transmitter inside the terminator (6 of 7 overs split, receiver 0/3)")
        if _st and re.search(r"\breturn\b|\bgoto\b|\bbreak\b", _st.group(1)):
            bad.append("bfh_tx_tick ENDS THE PASS at a stray edge — the retune already due (and the slot clock) wait for the SCT's "
                       "next record: 32-35 ms after the edge, inside the terminator (ac57a7f3: late in 19 of 24 echoes, the "
                       "terminator heard in 6 of 22; ccb1cc6a: on time 12 of 12, heard 8 of 10)")
        if not re.search(r"if\(!g_bfh_tx_due && g_bfh_tx_anch && g_bfh_live\)\{\s*"
                         r"const uint32_t m = bfh_txclk_wheel\(\(now - g_bfh_tx_anc_t\) / CYCLES_PER_MS, &g_bfh_tx_wheel\);\s*"
                         r"if\(m\)\{ g_bfh_tx_due = 2u; g_bfh_tx_due_t = g_bfh_tx_anc_t \+ m \* BFH_SLOT_MS \* CYCLES_PER_MS; \}", tb2) \
                or not re.search(r"uint32_t b = bfh_burst_plus\(g_bfh_tx_b, -\(int8_t\)BFH_SCT_TX_DEPTH\) \+ g_bfh_tx_wheel;", tb2):
            bad.append("bfh_tx_tick has no slot clock: a slot whose edge never comes (the late request before the terminator) is "
                       "not hopped on time from its own edge, or not for the burst one slot on — the retune lands inside the terminator")
        # rule 18: a band change runs in its edge's own pass; an in-band hop still waits; one-band plans compute nothing
        # early
        _an = re.search(r"g_bfh_tx_anch = 1; g_bfh_tx_anc_t = now; g_bfh_tx_wheel = 0;\s*(\S+)", tb2)
        _pre, _kat = tb2.find("if(!bfh_txclk_hop_now(fh_two_bands(), since_us)) return;"), tb2.find("g_bfh_tx_k = bfh_khz(")
        _hop = tb2.find("if(!bfh_txclk_hop_now(k && fh_xband_needed(k), since_us)) return;")
        if not _an or _an.group(1).startswith("return") or _hop < 0 or _kat < 0 or _hop < _kat \
                or re.search(r"<\s*BFH_TX_HOP_US\s*\)\s*return\s*;", tb2):
            bad.append("bfh_tx_tick makes a burst-FH BAND CHANGE wait for the 15-20 ms pass (or returns from the edge branch "
                       "before deciding): that pass is fall + 17-22 ms, astride rf_xband_keyed's 20 ms window — refused there, a "
                       "crossing is refused at that pass of every slot (meas467: 4 of 6 two-band overs, tx-late +846..+1323)")
        if _pre < 0 or _kat < 0 or _pre > _kat:
            bad.append("bfh_tx_tick computes the burst channel early on a plan that cannot cross (fh_two_bands() is not asked "
                       "first) — a one-band plan is no longer unchanged")
        _kc = re.search(r"if\(g_bfh_tx_kt != g_bfh_tx_due_t\)\{\s*uint32_t b = [^\n]*\n\s*g_bfh_tx_k = bfh_khz\([^;]*\); "
                        r"g_bfh_tx_kt = g_bfh_tx_due_t;\s*\}\s*const uint32_t k = g_bfh_tx_k;", tb2)
        if not _kc:
            bad.append("bfh_tx_tick derives the burst channel on EVERY pass of a due retune, not once per due: two HMACs (~1.8 ms "
                       "each) at the edge pass AND again later pushed the in-band hop ~3 ms late (26 an over > 12 ms, worst 43 ms)")
        if re.search(r"/\s*CYC_PER_US\s*-\s*BFH_TX_HOP_US", tb2):
            bad.append("bfh_tx_tick's retune lag subtracts BFH_TX_HOP_US unguarded: a band change runs before it and the "
                       "unsigned lag wraps to ~4295 s (`hop burst` lag max, lag_n)")
        # rule 15: the receiver parks on the terminator, before any free-wheel hop
        fw = _body("bfh_rx_freewheel")
        pk = fw.find("case BFH_FW_TERM:   g_bfh_term_ended++; bfh_park(); return;")
        if "switch(bfh_rx_follow(radio_call_ended(), el)){" not in fw:
            pk = -1     # the decision's inputs: the terminator and the time since the last delivery
        # EVERY ANCHOR MUST EXIST, then the order is tested: `pk < fw.find(guard)` would read a deleted guard's -1 as a
        # position before everything and PASS (a find() of -1 compared as a place — the gate fails open).
        gd, rt = fw.find("if(!g_bfh_live || g_tx_active) return;"), fw.find("bfh_retune(k, 'F'")
        if min(pk, gd, rt) < 0 or not (gd < pk < rt):
            bad.append("bfh_rx_freewheel does not park on the call's terminator before free-wheeling — the receiver hops the "
                       "finished call for 1 s and misses a quick re-key's header on the rendezvous (burst re-key 0/24)")
        # ...and NOTHING else parks: a loss is followed (#70). Every bfh_park() in the free-wheel is the terminator's or
        # the follow's end; a third is a park on the loss come back (a 300 ms fade cost 168 sub-frames, s_f70a).
        ex = fw.find("case BFH_FW_EXPIRED:")
        if fw.count("bfh_park()") != 2 or ex < 0 or not (pk < ex < fw.find("bfh_retune(k, 'F'")):
            bad.append("bfh_rx_freewheel parks somewhere other than the terminator and the follow's end — a park on the SCT's "
                       "carrier lost / lost sync is back, and a 300 ms fade costs the call until the next rendezvous visit "
                       "(168 sub-frames, s_f70a; 6 with the follow)")
        # the loss evidence: set at the 0x0d / 0x08 event only while live, cleared by every delivery and by the park — a
        # stale one would print a kept call's end for a call that never lost anything
        if "if(g_bfh_live){ g_bfh_rehunts++; g_bfh_cl = 1u; }" not in _md \
                or "g_bfh_fw_done = 0; g_bfh_cl = 0u;" not in _body("bfh_rx_on_delivery") \
                or "g_bfh_cl = 0u;" not in _body("bfh_park"):
            bad.append("the burst-FH loss evidence (g_bfh_cl) is no longer set at a live 0x0d and cleared by a delivery and "
                       "the park — the follow's end prints a kept call's end that never happened, or misses one")
        # ...and on LOST SYNC while live (g_bfh_cl = 2, never over a carrier lost): a call that faded into lost sync
        # alone is still a kept call whose end the follow's expiry must print
        if "if(ev == 0x08u && g_bfh_live && !g_bfh_cl) g_bfh_cl = 2u;" not in _md:
            bad.append("the burst-FH loss evidence ignores LOST SYNC while live (0x08 -> g_bfh_cl = 2) — a call kept through "
                       "a lost sync alone ends with no call-end line")
        if "g_bfh_tx_anch = 0; g_bfh_tx_wheel = 0;" not in _body("bfh_tx_reset"):
            bad.append("bfh_tx_reset leaves the last over's clock anchor: the next over's first edges are judged against it")
        for nm, want in (("BFH_TX_CADENCE_TOL_MS", "8"), ("BFH_TX_WHEEL_LATE_MS", "24"), ("BFH_SLOT_MS", "60"), ("BFH_TX_HOP_US", "12000")):
            dms = re.findall(r"#define\s+" + nm + r"\s+(\d+)u?", allsrc)
            if dms != [want]:
                bad.append("%s is not ONE definition of %s (found %s) — the measured cadence: regular edges 56.4-61.7 ms apart, "
                           "stray ones 18-20 ms off; the safe retune window ends ~29 ms after the edge" % (nm, want, dms or "none"))
    # rule 12: THE channel setter's DMR retune carries the receive map across the DSP split (see the docstring)
    _ch = _pp.live_code(src.get("channels.inc.c", ""))
    sb = re.search(r"static int radio_set_channel_khz\(uint32_t khz, int tune_now\)\{.*?\n\}", _ch, re.S)
    if not sb or not re.search(r"if\(g_mode == MODE_ANALOG\)\{ rf_ana_rx_entry\(khz\); return rf_pll_locked\(\); \}\s*"
                               r"const uint32_t from = g_cur_khz;\s*const int lk = rf_tune\(khz\);\s*dmr_rx_band_landed\(from\);\s*"
                               r"return lk;\s*\}$", sb.group(0)):
        bad.append("radio_set_channel_khz's DMR branch retunes without the destination band's receive map (dmr_rx_band_landed "
                   "on the 300 MHz DSP split) — a channel change VHF<->UHF keeps the other band's 0x33/0x34 words, and nothing "
                   "after it can see the crossing (the retune already moved g_cur_khz): HW 83 % vs 98.7 % until the next full arm")
    # rule 19: a call's start does not move at a dwell edge (bfh_rv.h; see the docstring)
    if bt is not None:
        def _b19(name):
            m = re.search(r"static \w+ " + name + r"\(.*?\n\}", _md, re.S)
            return _pp.live_code(m.group(0)) if m else ""
        kb19, pk19, ht19 = _b19("bfh_khz"), _b19("bfh_park"), _b19("fh_hop_tick")
        if "uint32_t rv = bfh_rv_khz(burst, bfh_home_now(), fh_net_khz_at(rtc_read(), 0, 0));" not in kb19:
            bad.append("bfh_khz takes a rendezvous burst's channel from the RTC alone again — a dwell edge inside a call's "
                       "first visit moves both radios mid-header (the PI lost, 340 ms muted / a short tap lost); it goes through "
                       "bfh_rv_khz with the call's home (bfh_home_now)")
        if not re.search(r"const uint32_t hm = bfh_home_now\(\);\s*uint32_t k = hm \? hm : fh_net_khz_at\(rtc_read\(\), 0, 0\);", pk19):
            bad.append("bfh_park parks a receiver with no clock on the schedule, not on the call's home in its first visit")
        e_at, w_at, c_at = (ht19.find("if(ctr == g_fh_last_ctr) return;"),
                            ht19.find("const int _fw = fh_dwell_waits(g_tx_active, g_rl_sent, radio_rx_busy(), radio_rx_call_active(), "
                                      "!g_tx_active && bfh_home_now() != 0u);"),
                            ht19.find("g_fh_last_ctr = ctr;"))
        if e_at < 0 or w_at < 0 or c_at < 0 or not (e_at < w_at < c_at) or "g_fh_dwell_waited++; return; }" not in ht19 \
                or "if(g_enc_on && fh_edge_waits(g_fh_edge_deferred == ctr, _up, _fw)){" not in ht19 \
                or "g_fh_edge_deferred = ctr;" not in ht19 \
                or "if(!fh_deferred_due(esec * 1000u + ems, edw.t0 * 1000u)){ g_fh_dwell_waited++; return; }" not in ht19:
            bad.append("fh_hop_tick does not let the dwell edge WAIT (fh_dwell_waits, before `g_fh_last_ctr = ctr;` — "
                       "a waiting edge must not be consumed) through our header, a received onset and its first visit")
        # a deferred edge waits for the call start's fixed instant only while a call is UP (this radio's over keyed, or
        # a received call delivering); with no call up and nothing holding it, it is released (counted) and taken — all
        # between the edge test and the wait, in this order
        _o = [ht19.find(x) for x in ("const int _fw = fh_dwell_waits(",
                                     "const int _up = fh_call_up(g_tx_active, radio_rx_call_active(), g_bfh_home_rx == 2u && g_bfh_kept.on);",
                                     "if(g_enc_on && g_fh_edge_deferred == ctr && !fh_edge_waits(1, _up, _fw)){",
                                     "g_fh_edge_deferred = 0xFFFFFFFFu; g_fh_edge_early++;",
                                     "if(g_enc_on && fh_edge_waits(g_fh_edge_deferred == ctr, _up, _fw)){")]
        if min(_o) < 0 or _o != sorted(_o) or not (e_at < _o[0] and _o[-1] < c_at):
            bad.append("fh_hop_tick holds a deferred edge until edge + FH_EDGE_DEFER_MS after the call that deferred it has "
                       "ended (or drops the call-up instant for a call still up): `_up` = our over keyed or a received call delivering, "
                       "and a deferred edge with no call up and nothing holding it is released — the receiver sat 2.3-2.9 s on the "
                       "old channel after a control over / after its own park's false carrier while the other radio keyed the "
                       "schedule's channel (a3e2adc5: 1 quick re-key pair of 42, 2 of 3 failed range-test exchanges)")
        _stamp = "if(g_bfh_home_rx && !g_bfh_home_dlv_ms && radio_rx_call_active()) g_bfh_home_dlv_ms = k_ticks ? k_ticks : 1u;"
        _s_at, _live_at = ht19.find(_stamp), ht19.find("if(g_bfh_live) return;")
        if "g_bfh_home = g_cur_khz; g_bfh_home_rx = 0;" not in _b19("bfh_tx_reset") \
                or not re.search(r"g_dmr_rxtrans = 1; g_rx_promo1\+\+;\s*if\(hop_N\(\) && g_enc_on && !g_tx_active && !g_bfh_live\)\{ const int back = bfh_rx_kept_back\(\);\s*"
                                 r"g_bfh_home = g_cur_khz; g_bfh_home_rx = back \? 2u : 1u; g_bfh_home_dlv_ms = 0; g_bfh_kept.backs \+= \(uint8_t\)back; \}", _pp.live_code(_md)) \
                or _s_at < 0 or _live_at < 0 or _s_at > _live_at:
            bad.append("the call's home is not latched where it must be: our key (bfh_tx_reset), a received onset (the RX "
                       "FSM's state-1 promotion, any FH, encrypted) and the first-visit clock when that call goes active (fh_hop_tick, "
                       "ahead of its early returns)")
        # #200: the kept call's return is asked of the kept clock's prediction, and the clock ends with any call on the channel
        if "return el <= MP_PA_INTERLOCK_S * 1000u && bfh_rx_kept_visit(g_bfh_kept.iv, g_bfh_kept.sub, el);" not in _b19("bfh_rx_kept_back") \
                or "g_bfh_kept.on = 0u;" not in _b19("radio_call_end_note") or "g_bfh_kept.on = 0u;" not in _b19("bfh_tx_reset"):
            bad.append("#200: the onset's kept-call test is not bfh_rx_kept_visit on the kept clock (bfh_rx_kept_back), or the kept "
                       "clock outlives a heard terminator (radio_call_end_note) / our key (bfh_tx_reset) — a new call's onset "
                       "would then lose its first-visit hold for up to MP_PA_INTERLOCK_S after a call that faded out")
        # #200: a presumed return's home never governs; a voice header / PI on our slot makes it a new call's after all
        _lc = _pp.live_code(next((v for k, v in src.items() if k.endswith("sct.inc.c")), ""))
        _slot_at, _cs_at = _lc.find("g_lc_call_slot = slot; }"), _lc.find(
            "if(aesfh_lc_is_call_start(b, n)) bfh_rx_call_start_lc();")
        if "if(g_bfh_home_rx != 1u || !radio_rx_busy()) return 0u;" not in _b19("bfh_home_now") \
                or "if(g_bfh_home_rx == 2u){ g_bfh_home_rx = 1u; g_bfh_kept.on = 0u; g_bfh_kept.hdrs++; }" not in _b19("bfh_rx_call_start_lc") \
                or _slot_at < 0 or _cs_at < 0 or _cs_at < _slot_at:
            bad.append("#200: a presumed return's recorded home governs (bfh_home_now must take only g_bfh_home_rx == 1), or a "
                       "voice header / PI on our slot (lc77_note, after the slot filter, through aesfh_lc_is_call_start — never "
                       "the voice-header predicate, which also takes the returning call's own embedded LC 0x11) no longer "
                       "makes it, and only it, a new call's "
                       "(bfh_rx_call_start_lc: 2 -> 1, the kept clock dropped) — a new call taken for a return would lose its "
                       "first-visit hold when a dwell edge falls in it")
        # #203: a key in a dwell's last FH_KEY_EDGE_GUARD_MS waits for the edge (bfh_rv.h), on encrypted FH overs not parked
        # for pairing, BEFORE the key mark and the over's channel derivation — so the over keys on the next dwell's channel
        ov19 = _b19("dmr_over")
        _w = [ov19.find(x) for x in ("if(c->enc && hop_N() && !pair_hop_parked()){",
                                     "const uint32_t kw = fh_key_edge_wait_ms(ks * 1000u + kms, (kdw.t0 + kdw.len) * 1000u);",
                                     "if(kw){ ctl_add('W', (uint8_t)kw); rf_msdelay(kw + 2u); }",
                                     "fh_hop_tick(1);",
                                     "ctl_add('K', 0);",
                                     "const uint32_t nk = net_active_khz(c->khz);")]
        if min(_w) < 0 or _w != sorted(_w):
            bad.append("#203: dmr_over keys at once in a dwell's last FH_KEY_EDGE_GUARD_MS, or waits after deriving its channel, "
                       "or does not land the dwell its key falls in before it keys (fh_key_edge_wait_ms + rf_msdelay, then "
                       "fh_hop_tick(1), gated on an encrypted FH over not parked, ahead of ctl_add('K') and net_active_khz) — a "
                       "key 36 ms before the edge aired its whole first visit on the channel the receiver had just left "
                       "(s_f202c), and a key across a VHF/UHF edge keyed the old band (net_active_khz is taken only within the "
                       "tuned band): 6 of 6 unheard in s_f203a")
        if "ctl_add('H', at_key ? 4u : hk);" not in _b19("fh_hop_tick"):
            bad.append("#203: fh_hop_tick does not mark a landing made by the key as H4 — the bench reads the press from it "
                       "(vbert press_after_hop) and would take the key's own landing for the service's idle hop")
    if not re.search(r"if\(g_pttp_khz\)\{ const uint32_t from = g_cur_khz; rf_tune\(g_pttp_khz\); dmr_rx_band_landed\(from\);",
                     _pp.live_code(src.get("main.c", ""))):
        bad.append("`ptt arm`'s frequency override retunes without the destination band's receive map (dmr_rx_band_landed)")
    # rule 20: the burst-FH receiver's same-channel re-latch (see the docstring)
    if "static void bfh_rx_on_delivery(" in _md:
        def _b20(name):
            m = re.search(r"static \w+ " + name + r"\(.*?\n\}", _md, re.S)
            return _pp.live_code(m.group(0)) if m else ""
        rl20, dl20 = _b20("bfh_rx_relatch"), _b20("bfh_rx_on_delivery")
        g_at, h_at = rl20.find("if(g_tx_active || !g_cur_khz) return;"), rl20.find("if(rf_hop_fast(g_cur_khz)) g_bfh_relatch++;")
        if min(g_at, h_at) < 0 or g_at > h_at or rl20.count("rf_hop_fast(") != 1 or "bfh_retune(" in rl20 or "bfh_ring_put(" in rl20:
            bad.append("bfh_rx_relatch is not the receive-only same-frequency latch: it must return while keyed (g_tx_active) "
                       "BEFORE the latch, latch g_cur_khz and nothing else through rf_hop_fast (one call; not bfh_retune — it is "
                       "not a hop), and count g_bfh_relatch")
        nc_at = dl20.find("if(!aesfh_voice_rx_next_burst(&g_vrx, &nb)){ if(g_bfh_live) bfh_park(); return; }")
        nh_at = dl20.find("if(!k || k == g_cur_khz){ bfh_rx_relatch(); return; }")
        rt_at = dl20.find("bfh_retune(k, 'D'")
        if min(nc_at, nh_at, rt_at) < 0 or not (nc_at < nh_at < rt_at):
            bad.append("bfh_rx_on_delivery does not re-latch the receiver, unconditionally, on a delivery with no hop due "
                       "(after the lock test, before the burst retune), or re-latches a call head that has no clock yet — the "
                       "bursts that do not hop lose their first voice frame again (sustained 9.3 / 11.5 % against 4.1 / 6.0 %; "
                       "Burst 6 47-53 % against 1-5 %; real speech 0.34 pops /s against none)")
        calls = re.findall(r"[^\n]*\bbfh_rx_relatch\(\);", _md)
        if len(calls) != 1 or "g_rx_relatch" in _md:
            bad.append("bfh_rx_relatch must have ONE caller (the burst-FH no-hop return) and no switch: a fixed channel, a "
                       "clear call and the free-wheel are NOT adopted, and the bench switch went with 46602efa (found %d call "
                       "site(s)%s)" % (len(calls), ", and g_rx_relatch is back" if "g_rx_relatch" in _md else ""))
    # rule 21: the slot gate's hold (see the docstring)
    _rf21, _en21 = _pp.live_code(src.get("rf.inc.c", "")), _pp.live_code(src.get("engine.inc.c", ""))
    if "static void slotgate_tick(" in _rf21:
        def _b21(name):
            m = re.search(r"static \w+ " + name + r"\(.*?\n\}", _rf21, re.S)
            return m.group(0) if m else ""
        tk, ar, xs = _b21("slotgate_tick"), _b21("slotgate_arm"), _b21("rf_xband_slot_ok")
        e_at, s_at = tk.find("if(hi == g_slotgate_pd0) return;"), tk.find("g_slotgate_pd0 = hi;")
        r_at = tk.find("if(hi){ g_slotgate_last = 1; pin_pe6_antenna(1); pin_pc4_rx_frontend(0); dwt_delay_us(4u); dac0_apc(g_slotgate_apc); }")
        f_at = tk.find("else if(!g_slotgate_hold){ g_slotgate_last = 0; dac0_apc(0); dwt_delay_us(4u); pin_pc4_rx_frontend(1); pin_pe6_antenna(0); }")
        if min(e_at, s_at, r_at, f_at) < 0 or not (e_at < s_at < r_at < f_at) or len(re.findall(r"g_slotgate_last\s*=[^=]", tk)) != 2 \
           or tk.count("dac0_apc(") != 2 or tk.count("g_slotgate_hold") != 1:
            bad.append("slotgate_tick is not the gate with ONE difference under hold: the edge is detected on g_slotgate_pd0 "
                       "(the level seen), the rise always drives (g_slotgate_last = 1, PE6, PC4, 4 us, DAC0 = g_slotgate_apc) "
                       "and the fall drives ONLY when not holding (g_slotgate_last = 0, DAC0 = 0, 4 us, PC4, PE6) — otherwise "
                       "hold is inert, or it leaves g_slotgate_last low and every keyed hop waits for the slot (no lead-in), "
                       "or the stock gate's own edge order has changed")
        if "g_slotgate_pd0 = 1; g_slotgate_last = 1; g_slotgate_armed = 1;" not in ar:
            bad.append("slotgate_arm does not start BOTH levels keyed-on (g_slotgate_pd0 and g_slotgate_last): a level left "
                       "from the last over makes the first edge of this one a no-op or a spurious fall")
        if "g_slotgate_pd0 == 0" not in xs or "g_slotgate_last" in xs:
            bad.append("rf_xband_slot_ok must read the level SEEN (g_slotgate_pd0 == 0), not the level driven: under hold "
                       "g_slotgate_last never falls, so a keyed band change would never find its off-slot")
        _all21 = "\n".join(_pp.live_code(v) for v in src.values())
        _rh21, _sa21 = _pp.live_code(src.get("rtc_hop.inc.c", "")), _pp.live_code(src.get("settings_apply.inc.c", ""))
        wr = re.findall(r"g_slotgate_hold\s*=[^=][^;]*;", _all21)
        en_at, hw_at, am_at = ar.find("if(!g_dmr_slotgate) return;"), ar.find("g_slotgate_hold = slotgate_hold_policy();"), ar.find("g_slotgate_armed = 1;")
        if len(wr) != 2 or min(en_at, hw_at, am_at) < 0 or not (en_at < hw_at < am_at):
            bad.append("g_slotgate_hold must have ONE writer besides its declaration — slotgate_arm, from "
                       "slotgate_hold_policy(), before the gate is armed: it is THIS over's answer (a hold left from the last "
                       "over, or set mid-key, leaves the PA in whichever state the last edge drove); found %d assignment(s)" % len(wr))
        if "static uint8_t slotgate_hold_policy(void){ return txlead_hold_of(g_tx_leadin, g_tx_leadin_ovr, hop_N() != 0u); }" not in _rh21:
            bad.append("slotgate_hold_policy is not THE resolver's answer for the channel in use — txlead_hold_of(the "
                       "setting, the bench override, hop_N() != 0u): a fixed channel would hold its carrier (the operator: FH "
                       "modes only), or the bench override / the operator's Off would be ignored")
        ow = re.findall(r"g_tx_leadin_ovr\s*=[^=][^;]*;", _all21)
        hm = re.search(r"if\(g_tx_active\)\{ puts_\(\"REFUSED: TX is keyed\..*?return; \}\s*g_dmr_slotgate = streq\(argv\[2\],\"off\"\) \? 0u : 1u;\s*"
                       r"g_tx_leadin_ovr = streq\(argv\[2\],\"hold\"\) \? 1u : streq\(argv\[2\],\"gate\"\) \? 0u : BFH_OVR_NONE;", _en21, re.S)
        sw = re.findall(r"g_tx_leadin\s*=[^=][^;]*;", _all21)
        if len(ow) != 2 or not hm:
            bad.append("the bench override g_tx_leadin_ovr must have ONE writer besides its declaration — `hw slotgate "
                       "on|off|hold|gate`, after the keyed refusal (on / off drop it: a run's override must not outlive the "
                       "run's own restore); found %d assignment(s)%s" % (len(ow), "" if hm else ", and the handler is not that shape"))
        if len(sw) != 2 or "case SET_TX_LEADIN: if (c->val >= TXLEAD_N) return SETAP_BAD;" not in _sa21:
            bad.append("the operator's setting g_tx_leadin must be written by the settings apply alone, bounded by TXLEAD_N "
                       "(found %d assignment(s)): a second writer is a second place the mode can be switched from" % len(sw))
    return bad


def selftest():
    src = sources()
    from gateproof import code_mutant

    def _movek(t):
        """(t, t with dmr_over's #203 key-edge wait moved after its key mark): the block runs from its comment to the mark."""
        k = "    ctl_add('K', 0);                          /* timeline */\n"
        a = t.find("    /* #203: a key in a dwell's last FH_KEY_EDGE_GUARD_MS")
        b = t.find(k, a)
        assert a >= 0 and b > a, "SELFTEST BROKEN: dmr_over's #203 wait or its key mark not found"
        return t, t[:a] + k + t[a:b] + t[b + len(k):]
    def _cm(f, rx, repl, **kw):
        """(whole text of f, its code-anchored mutant): fits every (frm, to) loop below, comments never anchor."""
        return src[f], code_mutant(src[f], rx, repl, **kw)
    if check(src):
        print("selftest: the CURRENT tree already fails:")
        for b in check(src):
            print("   " + b)
        return 1
    rc = 0
    cases = []

    a = dict(src)
    a["mon.h"] = a["mon.h"] + "\n#define FH_LOCK_POLLS 400u\n"
    cases.append(("a poll-count bound reintroduced", a))

    b = dict(src)
    for k, v in b.items():
        if "FH_LOCK_US_MAX" in v and "#define" in v:
            b[k] = re.sub(r"(#define\s+FH_LOCK_US_MAX\s+)\d+", r"\g<1>2400", v)
            break
    cases.append(("the deadline widened past the guard interval", b))

    # Select the file by the string actually replaced, and prove the mutation landed. A looser search (the first file
    # holding both "rf_pll_locked()" and "rf_hop_fast") can be won by a prose comment that merely mentions
    # `rf_hop_fast(khz) && rf_pll_locked()`; the replace then matches nothing, check() correctly finds no fault, and the
    # selftest reports MISSED. An injection that silently does nothing makes a working gate look dead, and would as
    # happily make a dead gate look proven (R-C5).
    TARGET = "if(rf_pll_locked()){ locked = 1; break; }"
    c = dict(src)
    for k, v in c.items():
        hb = hop_body(v)
        if hb and TARGET in hb:
            # EVERY lock check in rf_hop_fast's own body: there is more than one (the keyed re-edge loop), and a
            # first-occurrence replace would leave the hop still "checking", so the injection would prove nothing.
            c[k] = v.replace(hb, hb.replace(TARGET, "locked = 1;"), 1)
            break
    else:
        print("  SELFTEST BROKEN: no file contains the string this case injects into (%r)" % TARGET)
        return 1
    assert c != src, "the injection did not change anything"
    cases.append(("the lock check removed from the hop", c))

    T5 = "} else if(khz == g_cur_khz){"
    e = dict(src)
    for k, v in e.items():
        if T5 in v:
            e[k] = v.replace(T5, "} else if(0){", 1); break
    else:
        print("  SELFTEST BROKEN: no file contains %r" % T5); return 1
    assert e != src
    cases.append(("the same-channel skip removed (re-latches an unchanged frequency)", e))

    T4 = "if(!apc_was && en == 0x0020u) rf_rx_bandpath(khz);"
    d = dict(src)
    for k, v in d.items():
        if T4 in v:
            d[k] = v.replace(T4, "", 1); break
    else:
        print("  SELFTEST BROKEN: no file contains %r" % T4); return 1
    assert d != src
    cases.append(("the receive band word dropped from the receive hop", d))
    e = dict(src)
    for k, v in e.items():
        if T4 in v:
            e[k] = v.replace(T4, "if(en == 0x0040u) rf_rx_bandpath(khz);", 1); break
    cases.append(("the receive band word applied on the KEYED hop instead", e))
    g = dict(src)
    for k, v in g.items():
        if T4 in v:
            g[k] = v.replace(T4, "if(en == 0x0020u) rf_rx_bandpath(khz);", 1); break
    cases.append(("keyed-ness read from 0x30 (a keyed hop in a TDMA gap writes the RX band word)", g))

    for nm, t1, t2 in (("the repair owes the operator's level", "uint8_t a = g_slotgate_apc ? g_slotgate_apc : (uint8_t)((REG(0x40007408u) >> 4) & 0xFFu);",
                        "uint8_t a = rf_apc_eff(g_cur_khz);"),
                       ("the keyed repair waits for the next tick to repay",
                        *_cm("rf.inc.c", r"pll_repair_keyed\(r30\);\s*\{ uint32_t l0 = DWT_CYCCNT;\s*while\(\(\(DWT_CYCCNT - l0\) / CYC_PER_US\) < FH_LOCK_US_MAX\)"
                                         r"(?P<x>\{ if\(rf_pll_locked\(\)\)\{ \(void\)pll_repay_owed\(\); break; \} \} \})", "{ if(rf_pll_locked()){ break; } } }")),
                       ("the fast hop keeps the old sub-band filter", "    at1846_write(0x05, rf_band05(khz));\n", ""),
                       ("the keyed hop keeps the old gpio7", "    if(apc_was){ uint16_t w7 = rf_gpio7_tx(g_rf1f, khz, 1);",
                        "    if(0){ uint16_t w7 = rf_gpio7_tx(g_rf1f, khz, 1);"),
                       ("the keyed PLL repair keeps the drive live", "    g_slotgate_apc = 0u; dac0_apc(0u);\n    __asm__", "    __asm__"),
                       ("the AT1846N keyed repair keeps the drive live", "\n                           pll_hold_drive(); }", " }"),
                       ("a zero drive owed as the operator's level", "    if(!g_hop_drive_owed && a) g_hop_drive_owed = a;\n#else",
                        "    if(!a) a = rf_apc_eff(g_cur_khz);\n    if(!g_hop_drive_owed) g_hop_drive_owed = a;\n#else"),
                       ("the AT1846N repair in a TDMA gap keeps the drive live", "const int ov = (r30 & 0x0040u) || g_tx_active;",
                        "const int ov = (r30 & 0x0040u);"),
                       ("mode 2 re-keys after a trip", "        if(g_tx_off_gen != offgen0 || g_pa_tripped) return;\n#endif\n        at1846_write(0x30, (uint16_t)(base | 0x0006u));",
                        "#endif\n        at1846_write(0x30, (uint16_t)(base | 0x0006u));"),
                       ("mode 2 idles the chip after a trip", "        if(g_tx_off_gen != offgen0 || g_pa_tripped) return;\n#endif\n        at1846_write(0x30, (uint16_t)(base | 0x0006u));                 /* idle again */\n",
                        "        at1846_write(0x30, (uint16_t)(base | 0x0006u));                 /* idle again */\n        if(g_tx_off_gen != offgen0 || g_pa_tripped) return;\n#endif\n"),
                       ("the fallthrough re-keys after a trip",
                        *_cm("rf.inc.c", r"(?P<x>if\(g_tx_off_gen != offgen0 \|\| g_pa_tripped\) return;)\s*at1846_write\(0x30, \(uint16_t\)\(r30 \|  0x0002u\)\)", "")),
                       ("the cold landing's result thrown away", "        if(!land_ok && (g_fh_redrive_ctr[rb] != ctr || g_fh_redrive_khz[rb] != (uint32_t)khz)){\n            g_fh_redrive_ctr[rb] = ctr; g_fh_redrive_khz[rb] = (uint32_t)khz; g_fh_last_ctr = 0xFFFFFFFFu; return; }\n", "        (void)land_ok;\n"),
                       ("the re-drive unbounded (every tick)", "        if(!land_ok && (g_fh_redrive_ctr[rb] != ctr || g_fh_redrive_khz[rb] != (uint32_t)khz)){\n            g_fh_redrive_ctr[rb] = ctr; g_fh_redrive_khz[rb] = (uint32_t)khz; g_fh_last_ctr = 0xFFFFFFFFu; return; }\n", "        if(!land_ok){ g_fh_last_ctr = 0xFFFFFFFFu; return; }\n"),
                       ("the re-drive latched on the dwell only", "if(!land_ok && (g_fh_redrive_ctr[rb] != ctr || g_fh_redrive_khz[rb] != (uint32_t)khz)){", "if(!land_ok && (g_fh_redrive_ctr[rb] != ctr)){"),
                       ("the receive hop trusts a 0x30 with tx_on up", "    if(!apc_was && (r & 0x0040u)){ g_hop_bad30++; r = (uint16_t)((r & ~0x0040u) | 0x0020u); }\n", "    if(0){ }\n"),
                       ("a stray tx_on kept", "        r30 = (uint16_t)((r30 & ~0x0040u) | 0x0020u);\n        at1846_write(0x30, r30);\n", "        (void)0;\n"),
                       ("the keyed repair chosen from 0x30 alone", "    if((r30 & 0x0040u) && g_tx_active){   /* KEYED", "    if(r30 & 0x0040u){   /* KEYED"),
                       ("a console sweep leaves the service's landing", "    dmr_rx_band_landed(from_khz);\n    g_fh_last_ctr = 0xFFFFFFFFu;\n", "    dmr_rx_band_landed(from_khz);\n"),
                       ("`hop step` skips the restore", "rf_ensure(); hop_one(); hop_console_done(from_khz); }", "rf_ensure(); hop_one(); (void)from_khz; }"),
                       ("`hop auto`'s restore moved ahead of its loop",
                        *_cm("rtc_hop.inc.c", r"\(void\)wait_ms_or_key\(10\);\s*g_heartbeat\+\+; console_loop_alive\(\);\s*(?P<x>\}\s*hop_console_done\(from_khz\);)",
                             "hop_console_done(from_khz);\n        }")),
                       ("`hop run`'s keypress leaves before the restore", "            if(io_rx_ready()){ (void)io_getc(); break; }\n            hop_one();", "            if(io_rx_ready()){ (void)io_getc(); return; }\n            hop_one();"),
                       ("`hop tx`'s restore made conditional", *_cm("rtc_hop.inc.c", r"(?P<x>hop_console_done\(from_khz\);)\s*puts_\(\"hop-tx done, \"\)", "if(g_never) hop_console_done(from_khz);")),
                       ("`hop tx`'s restore shadowed", *_cm("rtc_hop.inc.c", r"(?P<x>hop_console_done\(from_khz\);)\s*puts_\(\"hop-tx done, \"\)", "{ const uint32_t from_khz = g_cur_khz; hop_console_done(from_khz); }")),
                       ("`hop tx`'s restore inside a braced condition", *_cm("rtc_hop.inc.c", r"(?P<x>hop_console_done\(from_khz\);)\s*puts_\(\"hop-tx done, \"\)", "if(g_never){ hop_console_done(from_khz); }")),
                       ("`hop tx`'s restore behind a literal brace", *_cm("rtc_hop.inc.c", r"(?P<x>hop_console_done\(from_khz\);)\s*puts_\(\"hop-tx done, \"\)", "if(g_never){ puts_(\"}\"); hop_console_done(from_khz); }")),
                       ("`hop tx`'s restore under a macro head", *_cm("rtc_hop.inc.c", r"(?P<x>hop_console_done\(from_khz\);)\s*puts_\(\"hop-tx done, \"\)", "IF_NEVER(1){ hop_console_done(from_khz); }")),
                       ("`hop run`'s keypress jumps past the restore", "            if(io_rx_ready()){ (void)io_getc(); break; }\n            hop_one();", "            if(io_rx_ready()){ (void)io_getc(); goto skip_r; }\n            hop_one();"),
                       ("the DSP block back on the cal split", "        if(xdsp && g_mode == MODE_DMR) digital_rx_dsp_block(", "        if(xb && g_mode == MODE_DMR) digital_rx_dsp_block("),
                       ("the mid-call hop crosses the DSP split as a fast hop", "              || (((khz < RX_DSP_SPLIT_KHZ) != (g_cur_khz < RX_DSP_SPLIT_KHZ)) && !(g_tx_active && !g_slotgate_armed));", "              || 0;"),
                       ("the mid-call DSP-split rule satisfied by a commented-out copy", "              || (((khz < RX_DSP_SPLIT_KHZ) != (g_cur_khz < RX_DSP_SPLIT_KHZ)) && !(g_tx_active && !g_slotgate_armed));", "              || 0;\n//    return ((khz >= RF_BAND_SPLIT_KHZ) != (g_cur_khz >= RF_BAND_SPLIT_KHZ))\n//              || (((khz < RX_DSP_SPLIT_KHZ) != (g_cur_khz < RX_DSP_SPLIT_KHZ)) && !(g_tx_active && !g_slotgate_armed));"),
                       ("a keyed DSP-split-only hop refused without the slot gate", "              || (((khz < RX_DSP_SPLIT_KHZ) != (g_cur_khz < RX_DSP_SPLIT_KHZ)) && !(g_tx_active && !g_slotgate_armed));", "              || ((khz < RX_DSP_SPLIT_KHZ) != (g_cur_khz < RX_DSP_SPLIT_KHZ));"),
                       ("the TX map back on the cal split", "        digital_tx_at1846_fork(khz < RX_DSP_SPLIT_KHZ, narrow);", "        digital_tx_at1846_fork(khz < RF_BAND_SPLIT_KHZ, narrow);"),
                       ("the fork back on the cal split", "        if(xdsp && g_mode == MODE_DMR) digital_rx_at1846_fork(1);", "        if(xb && g_mode == MODE_DMR) digital_rx_at1846_fork(1);"),
                       ("`hop tx` skips the restore", *_cm("rtc_hop.inc.c", r"(?P<x>hop_console_done\(from_khz\);)\s*puts_\(\"hop-tx done, \"\)", "(void)from_khz;")),
                       ("one re-drive latch for both bands (two-band search re-drives every flip)", "        const uint8_t rb = fhb_band((uint32_t)khz);\n", "        const uint8_t rb = 0u;\n"),
                       ("the skipped-entry over keys a stale channel", "        if(nk && (nk >= RF_BAND_SPLIT_KHZ) == (g_cur_khz >= RF_BAND_SPLIT_KHZ)) c->khz = nk; }", "        (void)nk; }"),
                       ("the over's band judged on the stale caller channel", "(nk >= RF_BAND_SPLIT_KHZ) == (g_cur_khz >= RF_BAND_SPLIT_KHZ)) c->khz = nk; }", "(nk >= RF_BAND_SPLIT_KHZ) == (c->khz >= RF_BAND_SPLIT_KHZ)) c->khz = nk; }"),
                       ("the refused hop consumed, a correct copy under #if 0", "        if(!rf_xband_keyed(khz) && g_cur_khz != (uint32_t)khz) return -1;\n", "        rf_xband_keyed(khz);\n#if 0\n        if(!rf_xband_keyed(khz) && g_cur_khz != (uint32_t)khz) return -1;\n#endif\n"),
                       ("the refused cross-band hop consumed", "        if(!rf_xband_keyed(khz) && g_cur_khz != (uint32_t)khz) return -1;\n", "        (void)rf_xband_keyed(khz);\n"),
                       ("the cold landing fast-hops across the 0x05 class", "if(khz == g_cur_khz || rf_band05(khz) != rf_band05(g_cur_khz)) same_band = 0;", "if(khz == g_cur_khz) same_band = 0;"),
                       ("the cold landing re-latches an unlocked same channel", "if(khz == g_cur_khz || rf_band05(khz) != rf_band05(g_cur_khz)) same_band = 0;", "if(rf_band05(khz) != rf_band05(g_cur_khz)) same_band = 0;"),
                       ("the trip witness taken late (after the hold drive)", "    const uint32_t offgen0 = g_tx_off_gen;\n", "    uint32_t offgen0;\n"),
                       ("the stand-off judges g_tx_active (true at the key-up relock)", "        if(g_tx_off_gen != offgen0 || g_pa_tripped) return;\n#endif\n        at1846_write(0x30, (uint16_t)(base | 0x0006u));", "        if(!g_tx_active || g_pa_tripped) return;\n#endif\n        at1846_write(0x30, (uint16_t)(base | 0x0006u));"),
                       ("the park never expires with FH off", "    if(!hop_N()){ (void)pair_hop_parked(); return; }\n#else", "    if(!hop_N()) return;\n#else"),
                       ("the data over keys the stale rendezvous", "        if (g_pair_park_restored != pr0) c.khz = net_active_khz(g_cur_khz);\n", ""),
                       ("the pr_over snapshot taken at the re-arm (always equal)", "    const uint32_t pr_over = g_pair_park_restored;", ""),
                       ("the band map also re-run while keyed", "if(g_mode == MODE_DMR && !g_tx_active && ((from_khz", "if(g_mode == MODE_DMR && ((from_khz"),
                       ("the park arm without the band map", "      dmr_rx_band_landed(from);\n#endif\n      } k_mutex_unlock", "#endif\n      } k_mutex_unlock"),
                       ("the over re-arms on the stale rendezvous", "        if(g_pair_park_restored != pr_over) rc = dmr_rx_ctx(g_cur_khz);\n", ""),
                       ("the repay moved out of the dwell loop",
                        "                if(g_hop_drive_owed && rf_pll_locked()) (void)pll_repay_owed();\n#ifndef HOPTX_FAULT_NO_WATCHDOG     /* R-C3 */\n                pll_watchdog_tx_tick();\n#endif\n                if(g_keydown_tripped || g_pa_tripped || !g_tx_active) break;\n            }\n",
                        "#ifndef HOPTX_FAULT_NO_WATCHDOG     /* R-C3 */\n                pll_watchdog_tx_tick();\n#endif\n                if(g_keydown_tripped || g_pa_tripped || !g_tx_active) break;\n            }\n            if(g_hop_drive_owed && rf_pll_locked()) (void)pll_repay_owed();\n"),
                       ("the sweep never repays mid-dwell", "                if(g_hop_drive_owed && rf_pll_locked()) (void)pll_repay_owed();", ""),
                       ("the restore is not counted", "g_pair_park_khz = 0u; g_pair_park_restored++;", "g_pair_park_khz = 0u;"),
                       ("net_active_khz returns the stale fallback", "    if (g_pair_park_restored != pr0) fallback_khz = g_cur_khz;", ""),
                       ("the RX arm tunes the stale rendezvous", "        if(g_pair_park_restored != pr0) tune_khz = g_cur_khz;", ""),
                       ("the locked hop keeps a stale owed drive",
                        *_cm("rf.inc.c", r"g_hop_drive_owed = 0u;", "", scope=r"static \w+ rf_hop_fast\s*\(")),
                       ("the locked cross-band re-key keeps a stale owed drive", "g_slotgate_apc = (uint8_t)a; g_hop_drive_owed = 0u; }", "g_slotgate_apc = (uint8_t)a; }")):
        m = dict(src)
        for k, v in m.items():
            if t1 in v:
                m[k] = v.replace(t1, t2, 1); break
        else:
            print("  SELFTEST BROKEN: %r not found" % t1); return 1
        cases.append((nm, m))

    TR = "g_slotgate_apc = a; g_hop_drive_owed = 0u;\n    if(!g_slotgate_armed || g_slotgate_last) dac0_apc(a);"   # pll_repay_owed()
    r9 = dict(src)
    for k, v in r9.items():
        if TR in v:
            r9[k] = v.replace(TR, "g_slotgate_apc = a; g_hop_drive_owed = 0u;", 1); break
    else:
        print("  SELFTEST BROKEN: owed-repay text not found"); return 1
    cases.append(("owed drive repaid to the slot-gate cache only", r9))
    T6 = "if(!g_slotgate_armed || g_slotgate_last) dac0_apc(a);"
    f6 = dict(src)
    for k, v in f6.items():
        if T6 in v:
            f6[k] = v.replace(T6, "dac0_apc(a);", 1); break
    else:
        print("  SELFTEST BROKEN: no file contains %r" % T6); return 1
    cases.append(("keyed hop restore re-drives on the off slot", f6))
    T7 = "g_slotgate_apc = 0u; dac0_apc(0);"
    f7 = dict(src)
    for k, v in f7.items():
        if T7 in v:
            f7[k] = v.replace(T7, "dac0_apc(0);", 1); break
    else:
        print("  SELFTEST BROKEN: no file contains %r" % T7); return 1
    cases.append(("keyed hop leaves the slot-gate APC live across the retune", f7))

    for name, frm, to in (("key-up ramps unlocked again",
                           "    if(!rf_pll_locked()){\n        g_hop_drive_owed = (uint8_t)(apc > 0xFFu ? 0xFFu : apc);",
                           "    if(0){\n        g_hop_drive_owed = (uint8_t)(apc > 0xFFu ? 0xFFu : apc);"),
                          ("slot gate arms an owed key",
                           "g_slotgate_apc = g_hop_drive_owed ? 0u : apc;", "g_slotgate_apc = apc;"),
                          ("re-key retunes with the slot-gate APC live",
                           *_cm("rf.inc.c", r"(?P<x>g_slotgate_apc = 0u;)\s*dac0_apc\(0\);\s*g_tune_from_tx = 1;", "")),
                          ("re-key drives off-slot",
                           "        if(g_slotgate_last) dac0_apc(apc);", "        dac0_apc(apc);"),
                          ("re-key switches PC4 off-slot",
                           "      if(!g_slotgate_armed || g_slotgate_last) pin_pc4_rx_frontend(0);", "      pin_pc4_rx_frontend(0);"),
                          ("re-key switches PE6 off-slot",
                           "      if(!g_slotgate_armed || g_slotgate_last) pin_pe6_antenna(1);", "      pin_pe6_antenna(1);")):
        m8 = dict(src)
        for k, v in m8.items():
            if frm in v:
                m8[k] = v.replace(frm, to, 1); break
        else:
            print("  SELFTEST BROKEN: no file contains %r" % frm); return 1
        cases.append((name, m8))

    # rule 10 mutants (only where the burst-FH engine exists)
    if any("static void bfh_tx_tick(" in v for v in src.values()):
        for name, frm, to in (("TX retunes for the encrypt pointer again",
                               "    uint32_t b = bfh_burst_plus(g_bfh_tx_b, -(int8_t)BFH_SCT_TX_DEPTH)",
                               "    uint32_t b = aesfh_bfh_burst(g_vtx.v3_iv, g_vtx.sub) - 1u"),
                              ("TX retunes for the sent burst itself (SCT depth ignored)",
                               "    uint32_t b = bfh_burst_plus(g_bfh_tx_b, -(int8_t)BFH_SCT_TX_DEPTH)",
                               "    uint32_t b = (g_bfh_tx_b)"),
                              ("SCT transmit depth changed from the measured 2",
                               "#define BFH_SCT_TX_DEPTH 2u", "#define BFH_SCT_TX_DEPTH 1u"),
                              ("ring frame tagged AFTER the encrypt", src["mode_dmr.inc.c"],
                               code_mutant(code_mutant(src["mode_dmr.inc.c"],
                                   r"(?P<x>g_txr_burst\[g_txr_w\] = aesfh_bfh_burst\(g_vtx\.v3_iv, g_vtx\.sub\);)\s*g_txr_len\[g_txr_w\]", ""),
                                   r"g_txr_len\[g_txr_w\] = \(uint8_t\)dmr_relay_encrypt\(fr, g, g_txr\[g_txr_w\]\);",
                                   r"\g<0>\n        g_txr_burst[g_txr_w] = aesfh_bfh_burst(g_vtx.v3_iv, g_vtx.sub);"))):
            m10 = dict(src)
            for k, v in m10.items():
                if frm in v:
                    m10[k] = v.replace(frm, to, 1); break
            else:
                print("  SELFTEST BROKEN: no file contains %r" % frm); return 1
            cases.append((name, m10))

    # rule 11 mutants + the dwell's half of the refused-crossing rule (fh_hop_tick turns "not now" into "not consumed")
    if any("static int bfh_retune(" in v for v in src.values()):
        for name, frm, to in (("burst picks from the whole plan again (other-band picks refused)",
                               "        const uint32_t n = hop_band_count(band);\n",
                               "        const uint32_t n = hop_N();\n"),
                              ("a delivered burst retunes with rf_hop_fast directly (a band change refused)",
                               "    if(bfh_retune(k, 'D', 0u) > 0){ g_bfh_rx_hops++; aesfh_voice_rx_atrisk(&g_vrx, b); }",
                               "    if(rf_hop_fast(k)){ g_bfh_rx_hops++; aesfh_voice_rx_atrisk(&g_vrx, b); }"),
                              ("bfh_retune never takes the cross-band retune",
                               "    if(fh_xband_needed(k)){\n        int r = fh_xband_midcall(k);",
                               "    if(0){\n        int r = fh_xband_midcall(k);"),
                              ("the TX drops a band change that must wait for the off-slot",
                               "    if(r < 0) return;\n", ""),
                              ("the park refuses the other band's rendezvous again",
                               "    if(k && k != g_cur_khz) (void)bfh_retune(k, 'P', 0u);",
                               "    if(k && k != g_cur_khz && !rf_hop_fast(k)) g_bfh_fail++;"),
                              ("fh_hop_tick consumes a dwell whose keyed re-band was not done",
                               "        if(xr < 0){ g_fh_last_ctr = prev_ctr; return; }", "")):
            m11 = dict(src)
            for k, v in m11.items():
                if frm in v:
                    m11[k] = v.replace(frm, to, 1); break
            else:
                print("  SELFTEST BROKEN: no file contains %r" % frm); return 1
            assert m11 != src
            cases.append((name, m11))
    # rule 19 mutants: each part of the call-start rule removed in turn must FAIL
    if any("static uint32_t bfh_home_now(void)" in v for v in src.values()):
        for name, frm, to in (("bfh_khz's rendezvous from the RTC alone (the shipped behaviour)",
                               "    uint32_t rv = bfh_rv_khz(burst, bfh_home_now(), fh_net_khz_at(rtc_read(), 0, 0));",
                               "    uint32_t rv = fh_net_khz_at(rtc_read(), 0, 0);"),
                              ("bfh_park ignores the call's home",
                               "    uint32_t k = hm ? hm : fh_net_khz_at(rtc_read(), 0, 0);",
                               "    uint32_t k = fh_net_khz_at(rtc_read(), 0, 0); (void)hm;"),
                              ("the dwell edge never waits",
                               "    const int _fw = fh_dwell_waits(g_tx_active, g_rl_sent, radio_rx_busy(), radio_rx_call_active(), !g_tx_active && bfh_home_now() != 0u);",
                               "    const int _fw = 0;"),
                              ("#200 a presumed return's onset does not wait (s_f200a: a new over's header lost to the edge)",
                               "radio_rx_call_active(), !g_tx_active && bfh_home_now() != 0u);",
                               "radio_rx_call_active(), !g_tx_active && bfh_home_now() != 0u) && !(g_bfh_home_rx == 2u && g_bfh_kept.on);"),
                              ("#200 the kept call's return holds a deferred edge (the receiver held through its sender's edge)",
                               "radio_rx_call_active(), g_bfh_home_rx == 2u && g_bfh_kept.on);",
                               "radio_rx_call_active(), 0);"),
                              ("#200 a stale return (the kept clock dropped) holds no deferred edge for the next call",
                               "radio_rx_call_active(), g_bfh_home_rx == 2u && g_bfh_kept.on);",
                               "radio_rx_call_active(), g_bfh_home_rx == 2u);"),
                              ("#200 a presumed return's home governs (the receiver held through its sender's edge)",
                               "    if(g_bfh_home_rx != 1u || !radio_rx_busy()) return 0u;",
                               "    if(!g_bfh_home_rx || !radio_rx_busy()) return 0u;"),
                              ("#200 a header no longer makes a presumed return a new call",
                               "    if(g_bfh_home_rx == 2u){ g_bfh_home_rx = 1u; g_bfh_kept.on = 0u; g_bfh_kept.hdrs++; }",
                               "    (void)0;"),
                              ("#200 the header's say leaves the kept clock on",
                               "    if(g_bfh_home_rx == 2u){ g_bfh_home_rx = 1u; g_bfh_kept.on = 0u; g_bfh_kept.hdrs++; }",
                               "    if(g_bfh_home_rx == 2u){ g_bfh_home_rx = 1u; g_bfh_kept.hdrs++; }"),
                              ("#200 lc77_note never asks (the call-start note removed)",
                               "        if(aesfh_lc_is_call_start(b, n)) bfh_rx_call_start_lc();   /* #200: a call's start on our slot, never its embedded LC */\n",
                               ""),
                              ("#200 the returning call's own embedded LC 0x11 makes it a new call (the voice-header predicate)",
                               "        if(aesfh_lc_is_call_start(b, n)) bfh_rx_call_start_lc();",
                               "        if(aesfh_lc_is_voice_header(b, n) || (b[1] & 0x4Fu) == 0x00u) bfh_rx_call_start_lc();"),
                              ("#200 the kept clock outlives a heard terminator",
                               "    g_bfh_kept.on = 0u;                  /* #200: a call ended on this channel: the kept one is not coming back */\n",
                               ""),
                              ("#200 the kept clock outlives our key",
                               "                                g_bfh_kept.on = 0u;   /* #200: we keyed: no received call is still coming back */\n",
                               ""),
                              ("#200 the kept-call test ignores where the kept call is now",
                               "    return el <= MP_PA_INTERLOCK_S * 1000u && bfh_rx_kept_visit(g_bfh_kept.iv, g_bfh_kept.sub, el);",
                               "    return el <= MP_PA_INTERLOCK_S * 1000u;"),
                              ("the deferral waits out the instant whatever became of its call (the shipped behaviour)",
                               "    if(g_enc_on && fh_edge_waits(g_fh_edge_deferred == ctr, _up, _fw)){",
                               "    if(g_enc_on && (g_fh_edge_deferred == ctr || _fw)){"),
                              ("a call is never up (the call-up instant lost: each radio releases when its own hold ends)",
                               "    const int _up = fh_call_up(g_tx_active, radio_rx_call_active(), g_bfh_home_rx == 2u && g_bfh_kept.on);   /* our over, or a received call delivering: not the kept call's return (#200) */",
                               "    const int _up = 0;"),
                              ("our own over is not a call up (the sender leaves its deferral mid-over)",
                               "    const int _up = fh_call_up(g_tx_active, radio_rx_call_active(), g_bfh_home_rx == 2u && g_bfh_kept.on);   /* our over, or a received call delivering: not the kept call's return (#200) */",
                               "    const int _up = radio_rx_call_active();"),
                              ("the release leaves the edge marked deferred",
                               *_cm("mode_dmr.inc.c", r"(?P<x>g_fh_edge_deferred = 0xFFFFFFFFu; )g_fh_edge_early\+\+;", "")),
                              ("a deferred edge is released when this radio's own hold ends (misaligned), not at edge + D",
                               "        g_fh_edge_deferred = ctr;\n", ""),
                              ("#203 a key just before the edge keys at once (the wait removed)",
                               "            if(kw){ ctl_add('W', (uint8_t)kw); rf_msdelay(kw + 2u); }",
                               "            (void)kw;"),
                              ("#203 the key-edge wait never runs (its gate always false)",
                               "    if(c->enc && hop_N() && !pair_hop_parked()){",
                               "    if(0){"),
                              ("#203 the key mark taken before the wait (K no longer marks the key: the bench reads the press there)",
                               *_movek(src["mode_dmr.inc.c"])),
                              ("#203 the key lands no dwell (a VHF/UHF edge keys the old band: s_f203a, 6 of 6 unheard)",
                               "        fh_hop_tick(1);\n", ""),
                              ("#203 the key's landing marked as the service's (the bench takes it for the idle hop)",
                               "    ctl_add('H', at_key ? 4u : hk);", "    ctl_add('H', hk);"),
                              ("our key latches no home",
                               "                                g_bfh_home = g_cur_khz; g_bfh_home_rx = 0; g_bfh_home_dlv_ms = 0;",
                               "                                g_bfh_home_dlv_ms = 0;"),
                              ("a received onset latches no home",
                               "g_bfh_home = g_cur_khz; g_bfh_home_rx = back ? 2u : 1u; g_bfh_home_dlv_ms = 0; g_bfh_kept.backs += (uint8_t)back; }",
                               "}"),
                              ("#70 a kept call re-acquired mid-hop re-latches its home on the hop channel",
                               "if(hop_N() && g_enc_on && !g_tx_active && !g_bfh_live){ const int back",
                               "if(hop_N() && g_enc_on && !g_tx_active){ const int back"),
                              ("the first-visit clock never starts (the window never closes: the receiver holds the whole call)",
                               "    if(g_bfh_home_rx && !g_bfh_home_dlv_ms && radio_rx_call_active()) g_bfh_home_dlv_ms = k_ticks ? k_ticks : 1u;\n",
                               "")):
            m19 = dict(src)
            for k, v in m19.items():
                if frm in v:
                    m19[k] = v.replace(frm, to, 1); break
            else:
                print("  SELFTEST BROKEN: no file contains %r" % frm[:80]); return 1
            cases.append((name, m19))

    # rule 20 mutants: the re-latch lost, made while keyed, made as a hop, on an unlocked head, behind a switch again,
    # and a second caller (a fixed channel, a clear call, the free-wheel)
    if any("static void bfh_rx_relatch(void){" in v for v in src.values()):
        for name, frm, to in (("no re-latch on a delivery with no hop due",
                               "    if(!k || k == g_cur_khz){ bfh_rx_relatch(); return; }",
                               "    if(!k || k == g_cur_khz){ return; }"),
                              ("the re-latch runs while keyed",
                               "    if(g_tx_active || !g_cur_khz) return;\n    if(rf_hop_fast(g_cur_khz)) g_bfh_relatch++;",
                               "    if(!g_cur_khz) return;\n    if(rf_hop_fast(g_cur_khz)) g_bfh_relatch++;"),
                              ("the re-latch made as a burst retune (counted as a hop, traced in the ring)",
                               "    if(rf_hop_fast(g_cur_khz)) g_bfh_relatch++;",
                               "    if(bfh_retune(g_cur_khz, 'D', 0u) > 0) g_bfh_relatch++;"),
                              ("a call head with no clock is re-latched (the first cut)",
                               "    if(!aesfh_voice_rx_next_burst(&g_vrx, &nb)){ if(g_bfh_live) bfh_park(); return; }",
                               "    if(!aesfh_voice_rx_next_burst(&g_vrx, &nb)){ if(g_bfh_live) bfh_park(); else bfh_rx_relatch(); return; }"),
                              ("the re-latch behind a switch again (off by a knob)",
                               "    if(!k || k == g_cur_khz){ bfh_rx_relatch(); return; }",
                               "    if(!k || k == g_cur_khz){ if(g_rx_relatch) bfh_rx_relatch(); return; }"),
                              ("a fixed channel re-latches (not adopted)",
                               "    if(!bfh_enabled()){ if(g_bfh_live) bfh_park(); return; }",
                               "    if(!bfh_enabled()){ if(g_bfh_live) bfh_park(); else if(g_vrx.v3_locked) bfh_rx_relatch(); return; }"),
                              ("a clear call re-latches (not adopted)",
                               "                memcpy(ou, fr, (unsigned)n);                                          /* PLAIN: verbatim */",
                               "                bfh_rx_relatch(); memcpy(ou, fr, (unsigned)n);"),
                              ("the free-wheel re-latches too (unmeasured)",
                               "    if(!g_bfh_live || g_tx_active) return;\n",
                               "    if(!g_bfh_live || g_tx_active) return;\n    bfh_rx_relatch();\n")):
            m20 = dict(src)
            for k, v in m20.items():
                if frm in v:
                    m20[k] = v.replace(frm, to, 1); break
            else:
                print("  SELFTEST BROKEN: no file contains %r" % frm[:80]); return 1
            assert m20 != src
            cases.append((name, m20))

    # rule 21 mutants: hold inert (the fall always driven), the driven level falling under hold (no lead-in), the edge
    # detected on the driven level, the off-slot test on the driven level, a stale level at arm, the switch usable while
    # keyed, a second writer, and the stock gate's fall order changed
    if any("static volatile uint8_t g_slotgate_hold" in v for v in src.values()):
        F21 = "    else if(!g_slotgate_hold){ g_slotgate_last = 0; dac0_apc(0); dwt_delay_us(4u); pin_pc4_rx_frontend(1); pin_pe6_antenna(0); }\n"
        for name, frm, to in (("hold is inert: the fall edge always drops the drive", F21,
                               "    else { g_slotgate_last = 0; dac0_apc(0); dwt_delay_us(4u); pin_pc4_rx_frontend(1); pin_pe6_antenna(0); }\n"),
                              ("under hold the DRIVEN level still falls (a keyed hop waits for the slot: no lead-in)", F21,
                               "    else { g_slotgate_last = 0; if(!g_slotgate_hold){ dac0_apc(0); dwt_delay_us(4u); pin_pc4_rx_frontend(1); pin_pe6_antenna(0); } }\n"),
                              ("the edge detected on the driven level (under hold every tick in the off-slot is an edge)",
                               "    if(hi == g_slotgate_pd0) return;", "    if(hi == g_slotgate_last) return;"),
                              ("the off-slot test reads the driven level (no band change ever runs under hold)",
                               *_cm("rf.inc.c", r"(?P<x>g_slotgate_pd0) == 0\s*&& \(uint32_t\)\(DWT_CYCCNT - g_sgi_prev\)", "g_slotgate_last")),
                              ("slotgate_arm leaves the seen level from the last over",
                               "    g_slotgate_pd0 = 1; g_slotgate_last = 1; g_slotgate_armed = 1;\n", "    g_slotgate_last = 1; g_slotgate_armed = 1;\n"),
                              ("the bench override switchable while keyed (the handler's refusal no longer returns)",
                               "\" PA in whichever state the last edge drove.\\n\"); return; }",
                               "\" PA in whichever state the last edge drove.\\n\"); }"),
                              ("a second writer of the hold (set outside the arm, mid-key)",
                               "    if(hi == g_slotgate_pd0) return;", "    g_slotgate_hold = 1u;\n    if(hi == g_slotgate_pd0) return;"),
                              ("the hold is not taken at the arm (the last over's, or never)",
                               "    g_slotgate_hold = slotgate_hold_policy();", ""),
                              ("a FIXED channel holds its carrier too (the policy ignores hop_N)",
                               "txlead_hold_of(g_tx_leadin, g_tx_leadin_ovr, hop_N() != 0u); }", "txlead_hold_of(g_tx_leadin, g_tx_leadin_ovr, 1); }"),
                              ("the policy ignores the bench override (no control arm)",
                               "txlead_hold_of(g_tx_leadin, g_tx_leadin_ovr, hop_N() != 0u); }", "txlead_hold_of(g_tx_leadin, BFH_OVR_NONE, hop_N() != 0u); }"),
                              ("`hw slotgate on` leaves a bench override in force",
                               "            g_tx_leadin_ovr = streq(argv[2],\"hold\") ? 1u : streq(argv[2],\"gate\") ? 0u : BFH_OVR_NONE;",
                               "            if(streq(argv[2],\"hold\") || streq(argv[2],\"gate\")) g_tx_leadin_ovr = streq(argv[2],\"hold\") ? 1u : 0u;"),
                              ("a second writer of the operator's setting (outside the settings apply)",
                               "    g_slotgate_pd0 = 1; g_slotgate_last = 1; g_slotgate_armed = 1;\n",
                               "    g_slotgate_pd0 = 1; g_slotgate_last = 1; g_slotgate_armed = 1; g_tx_leadin = TXLEAD_FULL;\n"),
                              ("the fall edge switches the antenna before dropping the drive (undone)", F21,
                               "    else if(!g_slotgate_hold){ g_slotgate_last = 0; pin_pc4_rx_frontend(1); pin_pe6_antenna(0); dwt_delay_us(4u); dac0_apc(0); }\n")):
            m21 = dict(src)
            for k, v in m21.items():
                if frm in v:
                    m21[k] = v.replace(frm, to, 1); break
            else:
                print("  SELFTEST BROKEN: no file contains %r" % frm[:80]); return 1
            assert m21 != src
            cases.append((name, m21))

    # rule 14 mutants (the glue; the clock's arithmetic has its own nine in bfhtxclkhost): the stray edge hops again, it
    # moves the burst, no slot clock, the clock hops for the anchor's burst, the anchor survives the reset, a second
    # (diverging) tolerance definition
    if any("static void bfh_tx_tick(" in v for v in src.values()):
        ST = "        if(!bfh_txclk_on_cadence(g_bfh_tx_anch, (now - g_bfh_tx_anc_t) / CYCLES_PER_MS)){ g_bfh_tx_offcad++; bfh_stray_note(now); }\n"
        EL = "        else{\n"
        for name, frm, to in (("an edge off the cadence is a hop trigger again", ST + EL, "        {\n"),
                              ("the stray edge still moves the burst", ST, "        g_bfh_tx_b = g_txr_sent_burst;\n" + ST),
                              ("the stray edge still moves the anchor (the accepted edge's lines left the else)",
                               ST + EL, "        g_bfh_tx_anc_t = now;\n" + ST + EL),
                              ("a stray edge ends its pass again (the retune already due waits for the next record)",
                               ST + EL, ST.replace("bfh_stray_note(now); }", "bfh_stray_note(now); return; }") + "        {\n"),
                              ("a stray edge ends its pass again, kept in the else form",
                               ST, ST.replace("bfh_stray_note(now); }", "bfh_stray_note(now); return; }")),
                              ("no slot clock (a missing edge's slot is not hopped)",
                               "        if(m){ g_bfh_tx_due = 2u;", "        if(0){ g_bfh_tx_due = 2u;"),
                              ("the slot clock hops for the anchor's burst, not one slot on",
                               ") + g_bfh_tx_wheel;   /* the burst on air next", ");   /* the burst on air next"),
                              ("the reset keeps the last over's anchor",
                               " g_bfh_tx_anch = 0; g_bfh_tx_wheel = 0;\n", "\n"),
                              ("the free-wheel's live/keyed guard deleted (a find() of -1 passed rule 15)",
                               "    if(!g_bfh_live || g_tx_active) return;\n", "\n"),
                              ("the receiver free-wheels past the terminator again",
                               "    case BFH_FW_TERM:   g_bfh_term_ended++; bfh_park(); return;\n", ""),
                              ("the terminator never reaches the follow decision",
                               "switch(bfh_rx_follow(radio_call_ended(), el)){", "switch(bfh_rx_follow(0, el)){"),
                              ("#70 a loss parks at once again (Carrier Park, retired)",
                               "    switch(bfh_rx_follow(radio_call_ended(), el)){",
                               "    if(g_bfh_cl){ bfh_park(); return; }\n    switch(bfh_rx_follow(radio_call_ended(), el)){"),
                              ("#70 the follow's end no longer parks",
                               "        g_bfh_fw_expired++; bfh_park();", "        g_bfh_fw_expired++;"),
                              ("a delivery does not clear the carrier-lost evidence (a stale one parks a live call)",
                               "g_bfh_fw_done = 0; g_bfh_cl = 0u;", "g_bfh_fw_done = 0;"),
                              ("lost sync no longer parks (ridden for 1 s again)",
                               "if(ev == 0x08u && g_bfh_live && !g_bfh_cl) g_bfh_cl = 2u;", "if(0) g_bfh_cl = 2u;"),
                              ("lost sync taken even when no call is live",
                               "if(ev == 0x08u && g_bfh_live && !g_bfh_cl) g_bfh_cl = 2u;", "if(ev == 0x08u && !g_bfh_cl) g_bfh_cl = 2u;"),
                              ("the carrier lost is taken even when no call is live",
                               "if(g_bfh_live){ g_bfh_rehunts++; g_bfh_cl = 1u; }", "g_bfh_cl = 1u; if(g_bfh_live){ g_bfh_rehunts++; }"),
                              ("a second tolerance definition (two sources of one constant)",
                               "#define BFH_TX_CADENCE_TOL_MS 8u", "#define BFH_TX_CADENCE_TOL_MS 8u\n#define BFH_TX_CADENCE_TOL_MS 22u")):
            m14 = dict(src)
            for k, v in m14.items():
                if frm in v:
                    m14[k] = v.replace(frm, to, 1); break
            else:
                print("  SELFTEST BROKEN: no file contains %r" % frm); return 1
            assert m14 != src
            cases.append((name, m14))

    # rule 13 mutants: the trim dropped, and the trim moved behind the latch (after the frequency)
    END13 = "    }   /* (the latch: keyed order above, receive order here) */\n"
    KEY22 = "        at1846_pulse30((uint16_t)(r & ~en), r);            /* drop + raise: ONE masked pair on the fast clock, nothing between */\n"
    PAIR22 = "    at1846_word_fast(0x300000u | off); RF_NOP4(); at1846_word_fast(0x300000u | on);   /* drop + raise: nothing between */\n"
    for name, frm, to in (("the fast hop keeps the last full retune's trim",
                           "    if(!g_bfh_live) rf_trim(khz);\n    if(apc_was){", "    if(apc_was){"),
                          ("the fast hop trims after the latch, not first",
                           "    if(!g_bfh_live) rf_trim(khz);\n    if(apc_was){", "    if(apc_was){"),
                          ("the fast hop re-trims on every burst hop (0543f383, measured worse)",
                           "    if(!g_bfh_live) rf_trim(khz);\n", "    rf_trim(khz);\n"),
                          # rule 22 mutants: the gap reopened (a delay between drop and raise), the old order back on a
                          # keyed hop (the drop first, the words inside the gap), the keyed order given to RECEIVE hops
                          # too, the sub-band filter dropped from the keyed order
                          ("the keyed drop and raise back on the ordinary clock (two full writes: about 3x the gap, +10 dB of click)", KEY22,
                           "        at1846_write(0x30, (uint16_t)(r & ~en)); at1846_write(0x30, r);\n"),
                          ("a delay between the fast pair's two words (the gap that makes the click)", PAIR22,
                           "    at1846_word_fast(0x300000u | off); rf_delay(); at1846_word_fast(0x300000u | on);\n"),
                          ("a statement slipped between the fast pair's two words", PAIR22,
                           "    at1846_word_fast(0x300000u | off); RF_NOP4(); g_hop_bad30++; at1846_word_fast(0x300000u | on);\n"),
                          ("the fast pair sent with interrupts live (an ISR between the words stretches the gap)",
                           "    uint32_t _pm; __asm__ volatile(\"mrs %0, primask\\n\\tcpsid i\" : \"=r\"(_pm) :: \"memory\");\n    rf_sda_out();\n    at1846_word_fast(0x300000u | off);",
                           "    uint32_t _pm; __asm__ volatile(\"mrs %0, primask\" : \"=r\"(_pm) :: \"memory\");\n    rf_sda_out();\n    at1846_word_fast(0x300000u | off);"),
                          ("the fast word's clock-high phase on the slow DWT delay", "        RFB_BSRR = RF_SCL; RF_NOP4();\n",
                           "        RFB_BSRR = RF_SCL; rf_delay();\n"),
                          ("the fast word's phases shortened to two nops (inside nothing the datasheet promises on this board)",
                           "#define RF_NOP4() __asm__ volatile(\"nop\\n\\tnop\\n\\tnop\\n\\tnop\")", "#define RF_NOP4() __asm__ volatile(\"nop\\n\\tnop\")"),
                          ("the keyed hop drops tx_on FIRST again (the words inside the gap)",
                           "    if(apc_was){\n", "    if(0){\n"),
                          ("the keyed order on RECEIVE hops too (measured not to move the receiver)",
                           "    if(apc_was){\n", "    if(1){\n"),
                          ("the keyed order without the sub-band filter write",
                           *_cm("rf.inc.c", r"(?P<x>        at1846_write\(0x05, rf_band05\(khz\)\);)\s*at1846_write\(0x29,", ""))):
        m13 = dict(src)
        if frm not in m13.get("rf.inc.c", ""):
            print("  SELFTEST BROKEN: rf.inc.c does not contain %r" % frm); return 1
        m13["rf.inc.c"] = m13["rf.inc.c"].replace(frm, to, 1)
        if name.startswith("the fast hop trims after"):          # ...and the trim put back BEHIND the latch
            if END13 not in m13["rf.inc.c"]:
                print("  SELFTEST BROKEN: rf.inc.c does not contain %r" % END13); return 1
            m13["rf.inc.c"] = m13["rf.inc.c"].replace(END13, END13 + "    if(!g_bfh_live) rf_trim(khz);\n", 1)
        cases.append((name, m13))

    # rule 17 mutants: the send dropped, the OLD band's cal sent, the channel-entry (waiting) sender used mid-relay, and
    # the paced sender given an ACK wait
    SEND17 = "        if(modcal_struct_base(khz) != modcal_struct_base(xfrom) && dmr_send_modcal_paced(khz)) g_fh_xband_modcal++;\n"
    PACED17 = '    sct_field_send_m(0x00, buf, 13, g_mode, "modcal-xb", 0u);\n'
    for name, fil, frm, to in (("the over keeps its key-up band's modulator cal", "mode_dmr.inc.c", SEND17, ""),
                               ("the OLD band's 0x39 sent", "mode_dmr.inc.c", "dmr_send_modcal_paced(khz)) g_fh_xband_modcal++;",
                                "dmr_send_modcal_paced(xfrom)) g_fh_xband_modcal++;"),
                               ("the waiting channel-entry sender mid-relay", "mode_dmr.inc.c", "dmr_send_modcal_paced(khz)) g_fh_xband_modcal++;",
                                "dmr_send_modcal(khz)) g_fh_xband_modcal++;"),
                               ("the paced sender waits for the ACK", "voice.inc.c", PACED17,
                                '    sct_field_send_m(0x00, buf, 13, g_mode, "modcal-xb", SCTW_WAIT);\n')):
        m17 = dict(src)
        if frm not in m17.get(fil, ""):
            print("  SELFTEST BROKEN: %s does not contain %r" % (fil, frm)); return 1
        m17[fil] = m17[fil].replace(frm, to, 1)
        cases.append((name, m17))
    # rule 18 mutants: the edge branch returns (via its own fault macro), the hop decision ignores the band change, the
    # old wait restored in front of it, the one-band pre-check dropped, and the unguarded lag
    HOP18 = "    if(!bfh_txclk_hop_now(k && fh_xband_needed(k), since_us)) return;\n"
    for name, frm, to in (("the edge branch returns: a band change waits for the 15-20 ms pass (the shipped rule)",
                           "#ifdef BFH_FAULT_XBAND_WAITS_FOR_PASS", "#if 1"),
                          ("the hop decision ignores the band change", HOP18,
                           "    if(!bfh_txclk_hop_now(0, since_us)) return;\n"),
                          ("the old BFH_TX_HOP_US wait restored ahead of the decision", HOP18,
                           "    if(since_us < BFH_TX_HOP_US) return;\n" + HOP18),
                          ("a one-band plan computes the burst channel at the edge pass",
                           "    if(!bfh_txclk_hop_now(fh_two_bands(), since_us)) return;\n", ""),
                          ("the burst channel derived on every pass (no once-per-due cache)",
                           "    if(g_bfh_tx_kt != g_bfh_tx_due_t){", "    if(1){"),
                          ("the retune lag wraps for a hop that ran early",
                           "const uint32_t lag = since_us > BFH_TX_HOP_US ? since_us - BFH_TX_HOP_US : 0u;",
                           "const uint32_t lag = (now - g_bfh_tx_due_t) / CYC_PER_US - BFH_TX_HOP_US;")):
        m18 = dict(src)
        if frm not in m18.get("mode_dmr.inc.c", ""):
            print("  SELFTEST BROKEN: mode_dmr.inc.c does not contain %r" % frm); return 1
        m18["mode_dmr.inc.c"] = m18["mode_dmr.inc.c"].replace(frm, to, 1)
        cases.append((name, m18))
    # rule 16 mutants: the map after the edge, the map for the OLD channel, a duplicate (a block before AND the fork
    # after: twice the crossing's time), and the pre-edge map dead (#if 0)
    PRE16 = "    digital_rx_at1846_fork_at(1, khz);\n"
    TUNE16 = "    if(!rf_tune(khz)) g_fh_xband_fail++;\n"
    for name, frm, to in (("the crossing's map after rf_tune's rx_on edge (the shipped order)", PRE16 + TUNE16,
                           TUNE16 + "    digital_rx_at1846_fork(1);\n"),
                          ("the crossing's map written for the OLD channel", PRE16, "    digital_rx_at1846_fork_at(1, g_cur_khz);\n"),
                          ("H4's duplicate: the fork rewritten after the edge too", PRE16 + TUNE16,
                           PRE16 + TUNE16 + "    digital_rx_at1846_fork(1);\n"),
                          ("the crossing's pre-edge map is dead code (#if 0)", PRE16, "#if 0\n" + PRE16 + "#endif\n")):
        m16 = dict(src)
        if frm not in m16.get("mode_dmr.inc.c", ""):
            print("  SELFTEST BROKEN: mode_dmr.inc.c does not contain %r" % frm); return 1
        m16["mode_dmr.inc.c"] = m16["mode_dmr.inc.c"].replace(frm, to, 1)
        cases.append((name, m16))
    # rule 12 mutants: the bare retune, the map run before the retune moved g_cur_khz (it can never see the crossing),
    # and the map dropped behind a dead `#if 0` arm (live_code must not read it)
    for name, frm, to in (("the DMR channel setter retunes bare again (no band map)",
                           "    const uint32_t from = g_cur_khz;\n    const int lk = rf_tune(khz);\n    dmr_rx_band_landed(from);\n    return lk;\n",
                           "    return rf_tune(khz);\n"),
                          ("the band map runs before the retune (compares g_cur_khz with itself)",
                           "    const int lk = rf_tune(khz);\n    dmr_rx_band_landed(from);\n",
                           "    dmr_rx_band_landed(from);\n    const int lk = rf_tune(khz);\n"),
                          ("`ptt arm`'s override retunes bare again",
                           "rf_tune(g_pttp_khz); dmr_rx_band_landed(from);", "rf_tune(g_pttp_khz);"),
                          ("the band map is dead code (#if 0)",
                           "    dmr_rx_band_landed(from);\n    return lk;\n",
                           "#if 0\n    dmr_rx_band_landed(from);\n#endif\n    return lk;\n")):
        m12 = dict(src)
        f12 = next((k for k in ("channels.inc.c", "main.c") if frm in m12.get(k, "")), None)
        if not f12:
            print("  SELFTEST BROKEN: neither channels.inc.c nor main.c contains %r" % frm); return 1
        m12[f12] = m12[f12].replace(frm, to, 1)
        cases.append((name, m12))

    for name, mutated in cases:
        if check(mutated):
            print("  caught: %s" % name)
        else:
            print("  MISSED: %s" % name); rc = 1
    print("selftest: %s" % ("PASS" if rc == 0 else "FAIL"))
    return rc


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad = check(sources())
    if bad:
        print("check_fh_timing FAILED:")
        for b in bad:
            print("   " + b)
        return 1
    m = re.search(r"#define\s+FH_LOCK_US_MAX\s+(\d+)", "\n".join(sources().values()))
    print("fh timing: cal-free hop checks PLL lock, bounded by a %s us DWT deadline "
          "(DMR guard %d us)" % (m.group(1), GUARD_US))
    return 0


if __name__ == "__main__":
    sys.exit(main())
