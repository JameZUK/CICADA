"""vbert — STREAMING voice-channel BERT soak: known data end to end, both directions, encrypted and clear, FH off and on.

Why: streaming data quality over a period of time, end to end. `kp` (paircap) is
one percentage per ≤30 s over from a repeating fixture. This sends a stream whose every sub-frame's 49 info bits are a
known function of its position in the over (`hw txpat 6`, firmware vbert.inc.c), through the normal transmit path
(encryption on or off, hopping on or off), and the receiver (`dmr2 vbert`) scores every recovered sub-frame: matched,
muted, unmatched, lost, duplicated, reordered, and the bit errors, per info-bit position. This recipe polls the receiver
every `poll` s DURING the over (a pure-memory read; it never takes g_bus) to build the time series.

ARMS (default, control first AND last, R-P3): clear-fixed, enc-fixed, clear-fh, enc-fh, clear-fixed.
  clear = TX `dmr2 tx dN plain`, RX `ptt enc 0` (restored)  ·  enc = the product path (v3 AES)
  fixed = both radios on 440.000 (the preflight's hop clear)  ·  fh = both `plan load stored ; hop on` (digests must match)
Each arm runs BOTH directions (dir=both): rx2tx then tx2rx (rx2tx = the RX-role radio sends to the TX-role radio,
tx2rx the reverse; benchlib roles, sender/receiver named explicitly, so no role swap is needed). dir=matrix runs every
ORDERED pair of the bench's members instead (three radios: six directions, named tx2rx, rx2tx, tx-m2, m2-tx, rx-m2,
m2-rx), every member prepared, on the arm's FH state and on one plan; it needs every member healthy (ALL_MEMBERS) and
each sender's own link level. The SENDER is capped at its link level (benchlib.LINK_APC):
at Low or above the bench overloads the receiver, and that is not what this measures.
A LINK LEVEL IS A NUMBER FOR THE FREQUENCIES IT WAS MEASURED ON: the cap is looked up for what the arm
transmits on (the radio's own `hop` ranges, or its tuned channel), and an arm on frequencies the level was never measured
on is REFUSED with the reason; it does not run at a 440 MHz number. (The fixed-channel value on the stored two-band plan
is too weak for one radio: quick re-key 4 of 12 against 12 of 12 at txapc=vlow.)

OUTPUT: run.log — per over: sent (sender's txp), received, ok, muted, unmatched, lost, dup, reord, BER over accepted
frames, frames-ok %, first-lock ms, worst poll window, the per-bit-position error table, burst histogram, and for FH arms
the per-channel table; then a per-arm/direction summary and the enc−clear BER delta. vbert_<arm>_<dir>.csv = the
per-poll time series (t_s, khz, sf, ok, muted, unmatched, lost, dup, biterr, rssi = the receiver's 0x1B hi byte).

Args: arms=clear-fixed,enc-fixed,clear-fh,enc-fh,clear-fixed  dir=both|rx2tx|tx2rx|matrix  secs=290 (< MP_PA_INTERLOCK_S)
      (dir=c2d / d2c, the older names, are accepted as rx2tx / tx2rx)
      members=tx,rx,m2 (dir=matrix: only these bench radios — a net that is not every radio on the bench; joinota
      passes the radios that hold the net's key. Default: every member)
      overs=1 (per arm+direction)  poll=5  freq=440000  txpat=6 (0 = the NEGATIVE CONTROL: real AMBE, the receiver
      must report ~all unmatched)  txapc=link  rxcap=1 (dump the receiver's raw delivered sub-frames of each over to
      rxcap_<arm>_<dir>.txt — 256 sub-frames, PRE-decrypt: on a clear arm, shows what the non-carried positions hold)
      rxcap_at=<s> (with rxcap=1: arm the capture this many seconds INTO the over instead of at its start; the ring fills
      once, so this is how a failure late in a long over is seen: a 290 s soak can stop matching at ~51 s)
      interrupt=<s> — LATE ENTRY: the receiver keys a 2 s plain over of its own <s> seconds into each over and
      must rejoin the call already in progress (no call head, so no PI): what a background ACK/reply does to it.
      tsync=<s> — the receiver runs `rtc sync req` (its own ask over; the master replies with a control message) and the
      over keys <s> s later: the background time-sync exchange that preceded every deaf over in a soak.
      headkey=1 — LATE ENTRY BY THE HEAD: the receiver keys 3 s of its own and the sender starts 1 s into it, so
      the receiver misses the voice header and the over's one PI.
      prectl=<s> — the sender airs a broadcast control message (`ctl send 8`) and keys the over <s> s later: the data
      message that preceded every lost call head in a soak.
      rxtape=1 — with rekey=: the receiver's HPI wire from CALL 2's carrier (`sct tape rx` armed inside call 1)
      -> rxtape_rekey_<arm>_<dir>_g<gap>_<k>.txt + its frame summary, per pair. With tsync=: tape the receiver's HPI wire (fill-once) from its time-sync ask to the voice onset; without tsync:
      the END OF EVERY OVER: a wrap ring armed 15 s before the end and stopped TAPE_AFTER_S after the over's NOMINAL end
      (t0 + secs; the sender's key entry puts the real unkey ~0.5-1 s later), so it holds the last ~2.2 s of wire up to there (the carrier-lost 0x0d, or the junk tail's onset). Either way log
      every frame with its wire time (for lost call heads).
QUIET: nothing is sent to the receiver from QUIET_S before the unkey until the tape stop (the instrument must not
      perturb the call end it measures). TAIL (every over): after the unkey the receiver is polled until its sub-frame count stops growing; the report gives
      the sub-frames past the sender's count and when the last arrived, flagged "JUNK TAIL" above TAIL_FLAG_SF.
      txcap=1 — the SENDER logs the sub-frames it AIRS each over (`dmr2 rxcap tx`, post-crypt, first 256) to
      txlog_<over>.txt beside the receiver's rxcap: an undecodable over is then told apart as "aired wrong" vs "received wrong".
      txtape=1 — the SENDER's HPI wire across each over's TX arm (`sct tape key`, fill-once from the arm) -> txtape_<over>.txt,
      and its crypto-init blob (the arm's first outbound CHAN_D `1b`+27 bytes = 3 sub-frames) beside the receiver's FIRST 3
      sub-frames (needs rxcap=1): carried-bit distance per sub-frame (of 45), and the same blob against the receiver's sub-frames
      3-5 as the control. The question: every over airs 3 sub-frames ahead of the first one we relay; is that burst our blob?
      txtape=tail — the SENDER's wire across each over's UN-KEY instead (`sct tape unkey`: wrap, frozen 400 bytes
      after the un-key's leave) -> txtail_<over>.txt, plus its last relays against the receiver's capture (needs rxcap=1 and
      rxcap_at= late enough that the receiver's ring holds the over's END, e.g. rxcap_at=6 for secs=10): for each of the
      over's last relayed CHAN_D frames, when it was handed over relative to the terminator (0x43 02) and whether the
      receiver got its 3 sub-frames; plus terminator -> WORK_MODE 0. The question: the last 1-2 relayed bursts never air;
      which side of the terminator were they handed over on? The boot fault watch (`sct tape fault`) is re-armed after.
      keyat=<ms>[,<ms>...] — each over's sender key goes out at this offset from the next key-slot edge (host UTC; the
      edge is the first 8 s dwell start past a 30 s mark: voice_key_slot's rule),
      cycling the list: with headkey=1 a late joiner whose key-down estimate straddles the boundary (the IV's slot bit case).
      keyedge=<ms>[,<ms>...] — each over keyed so the SENDER's next FH dwell edge lands <ms> after its key (DECIMAL; read
      from its own `hop` edge-in= straight before, anchored on the command's send time), cycling the list. For a change of
      the slow-FH channel at a chosen point of an over: e.g. with the fade hook, inside the visit a faded call comes back in
      (#200). Not with keyat=.
      key=button — the SENDER keys through the FRONT-PANEL path (`ptt sim <ms>`: the ONE PTT reader -> radio_over
      -> dmr_over) instead of `dmr2 tx`, so the front-panel path is scored (R-U1). txpat 6 still applies: both paths
      share dmr_relay_encrypt. ENC ARMS ONLY: the button follows the radio's own encryption setting, so a `clear` arm
      cannot be forced through it and is refused. The key is proven by the sender's own txp (sub-frames it stamped).
      rekey=<gap_ms>[,<gap_ms>...] (needs key=button) — THE QUICK RE-KEY: each over is TWO presses, the second <gap_ms>
      after the first is released (`ptt sim <ms> <gap> <ms>`, timed by the sender's own clock: exact, where two host
      commands over a remote host's SSH jitter by 100-300 ms). Per pair: how many overs the sender keyed (`hw txlast` seq), its
      `ptt stats` deltas (presses / keyed / ignored by the lockout or an over in progress), and the receiver's vbert across
      both (reset first): BOTH (two calls, the 2nd's frames matched), MISSED (keyed, nothing more arrived), MERGED (frames
      arrived but never matched: the receiver did not end the 1st call), NOT KEYED, PARTIAL. `overs=` pairs per gap.
      With rxcap=1 the verdict is the RECEIVER'S CAPTURE's (_rekey_capverdict), the counters' kept beside it: BOTH
      (both overs reached the SCT output whole and decoded), ERRORS (both whole, < 90 % matched), CUT 1/2 (that over
      arrived short), MISSED 1/2 (it never arrived), SPLIT (an over broke into two), NONE (nothing arrived). On a burst-FH
      arm every pair also logs both radios' channel before the press and their `hop burst` retune traces after it.
      rekey_hold=<ms1>[,<ms2>] — the two presses' holds instead of secs= each: short presses are the case that must be
      OK, and UNEQUAL holds (e.g. 1500,2500) let the receiver's capture say WHICH over arrived when it delivered only one:
      the run is an over only if it fits that over's air span (stamped x 20 ms), so a lone run that fits both is '?'
      and the counters' verdict stands (#188; a fade that cuts the longer over must leave it longer than the shorter
      over's span, or the run is '?'). With rxcap=1 the
      receiver's raw capture runs across the pair (rxcap_rekey_<pair>.txt): its delivery bursts (start, length, count,
      SCT event tags); keep ms1 + ms2 under ~4.5 s so both overs fit the 256-sub-frame ring.
      taps=<ms>,<gap>,<ms>[,<gap>,<ms>...][/<schedule>...] (needs key=button) — A HUMAN ON THE BUTTON (very short clicks,
      keying, un-keying and keying again quickly): a click shorter than
      the key-up, a double tap, a burst of taps, a release blip mid-talk. Each schedule is ONE `ptt sim` (up to 8 presses,
      decimal ms, timed by the sender's own clock), run `overs=` times per direction; a gap of 0 joins two presses into one.
      Scored per burst on both radios' counters as deltas (R-M1): the presses the button reader saw / keyed / ignored (lockout,
      an over in progress), the overs the sender aired (`hw txlast` seq) and its last over's PA-hot time, and the receiver's
      vbert (reset first: sub-frames delivered / matched, calls ended) + per-call counters. Verdict (_tap_verdict): OK (every
      press seen, keyed, aired, and ended at the receiver), LOST <seen>/<n> (a press the reader never saw: it fell inside an
      over's un-key), EXTRA (more presses than were made), IGNORED (a press keyed nothing), NOT AIRED (keyed, never reached
      the PA), RX HEARD <k>/<aired> (the receiver heard fewer calls than were aired; tap_rx_calls: vbert's boundaries + 1). Presses 50 ms .. the PA interlock, gaps
      0 or 50 ms .. 60 s (a 1-49 ms gap sits inside the release debounce, so no verdict could be drawn); taps_of().
      duel=<A>@<off>:<B>[/<A>@<off>:<B>...] (needs key=button) — THE TWO-SIDED TORTURE MODE (on burst FH,
      successive keying, instant re-keys and keying while the other radio keys can make the receiver fail to lock / decrypt, PLAY
      ENCRYPTED AUDIO, or miss a key). Radio A runs schedule <A> and radio B runs <B> starting <off> ms after A's (schedules in
      taps= syntax, decimal ms; off 0 .. 60000). Both radios stamp the pattern and both run the BERT, so each is scored as SENDER
      (overs aired, `hw txlast`) and as RECEIVER (calls heard, muted, and `garble`: frames played with the speaker open that were
      not the sender's; the longest run ≥ DUEL_GARBLE_RUN is undecrypted audio). dir=both runs each scenario both ways round
      (A = each radio); overs= repeats. Verdict per direction (_duel_verdict): GARBLE, MISSED k/n (with "(overlap)" when the two
      schedules overlapped as sent: a collision, not expected to be heard, but never to garble), EXTRA, OK. B is started by the
      HOST after <off> (a remote host's SSH adds 100-300 ms): the lateness is measured and logged, and each radio's own timeline (its
      keys, and the peer's call as IT saw it) is logged per scenario. E.g. a reply 150 ms after A lets go: 3000@3150:3000; B
      keying 1 s into A's over: 4000@1000:2000; B inside A's un-key: 3000@3050:2000.
      nibguard=<0|1> (any mode) — every arm runs with both radios' NIBBLE GUARD forced off / on (`dmr2 nibguard
      off|on`, RAM only, back to `default` after; refused on firmware without it): a locked decrypt whose sub-frames' clear IV nibbles stop agreeing (4 in a row: the
      air left its IV stream, e.g. a new over after a missed call end) is muted until they agree again or it re-locks.
      busy=<0|1> (with duel=) — both radios' BUSY HOLD forced off / on for the run (`ptt busy off|on`, RAM only,
      back to `ptt busy default` after; refused on firmware without it): a press made while the radio receives a call waits
      until the call ends + a guard, then keys. Each garbled run that reached a superframe is also logged with the receiver's
      decrypt snapshot (`vbert garble-snap`: PI or blind lock, re-acquires, desyncs, burst FH live).
      duel_rand=<n>[,<seed>] — n SEEDED RANDOM scenarios (duel_rand_of: 1-3 presses of 300-4000 ms, gaps
      150-1500 ms, B's offset 0-6 s) appended to duel=; the same seed always makes the same scenarios, so a failure replays.
      taps_edge=<lead_ms>[,<lead_ms>...] (with taps=; up to 7990: a lead past half the 8 s dwell
      reads as AFTER the edge: 7950 = 50 ms after, the receiver's own idle retune just before the call) — each burst's first press is sent <lead> ms before the
      SENDER's next FH dwell edge (`hop` edge-in=, read just before), so the receiver's call onset (carrier e0c / call start e10
      .. its first delivery D, ~340-460 ms) spans a dwell edge on purpose: the firing case of the dwell-hop-in-onset
      loss; a lead of several seconds is its control. Every burst reports the receiver's onsets and how many held a dwell hop
      (`H` on the call timeline: firmware with the 'H' event; older firmware reads 0/n, which is why the lead is logged too).
      Time it from the bench host's own radio (dir=tx2rx): a command to a radio on a remote host jitters 100-300 ms over SSH,
      the size of the window.
      bg=1 — leave background time sync RUNNING (the bench pauses it for every run): radios in use run it,
      and its asks/replies key the PA and step the RTC that FH and the key both follow.
      bfh=<0|1|2|3|6> — the FH arms also run BURST FH at that interval (the bench override `hop burst on` + `hop burst
      every <n>`, as txtransport; dropped with `hop burst chan` when the arm ends; benchctl's restore_fh drops it too).
      bfh=0 forces burst FH OFF (`hop burst off`): the slow-FH control on a channel whose own setting is Burst FH.
      net2=<kHz>[,<cc>] (DECIMAL) — the FH arms put the RX radio on ANOTHER channel (that frequency and/or colour
      code) after `hop on`: each channel is its own net, so nothing should be heard; put back after every FH arm.
      Every over / pair / burst also reports `garble`: frames the receiver PLAYED (speaker open) that were not
      the sender's (undecrypted audio) and the longest unbroken run of them ("?" on firmware without it).
      conceal=<0|1> — the FH arms run with burst-FH concealment forced OFF/ON (the bench override `hop burst conceal
      off|on`, RAM only, dropped with `hop burst chan` like bfh=); absent = the radios' own Security > Hop Conceal (default On).
      clip=<bench-host path> — the HEARING instrument for the burst-FH clicks: real speech instead of the BERT pattern.
      The first 256 AMBE frames of a dsd-fme -Z log (`AMBE <14 hex>` lines, e.g. a chancap air run's air_dsd.txt) are loaded into
      the SENDER before every over (`dmr2 rxcap put`, the rxcap ring) and played looped pre-crypt (`hw txpat 7`); vbert's own
      scores are then meaningless. Needs rxcap=voc + rxcap_at= (the sender is never touched mid-over, so its clip survives).
      rxcap=voc — the receiver's capture records what it RE-INJECTS to its vocoder (`dmr2 rxcap voc`: decrypted, concealed,
      muted or a silence fill; ev fd / fc) instead of what was delivered. `tools/ambe_resynth.py synth|frames` reads the dump.
      screen=1 — the RECEIVER's front panel stays ON (`dash on` after the prep's `dash off`) and its `display text`
      is read before the key (between calls), mid-over (the 2nd poll) and after the tail -> screen_<over>.txt; the log
      gives each snapshot's hop row (UI_R_HOP): what the radio's glass said about the hop/burst state at that moment.
      autocap=1 — the RECEIVER arms its own raw capture the moment the BERT loses tracking mid-over (`dmr2 vbert autocap 1`;
      firmware vbert_rx) and the recipe saves it if it fired: an intermittent failure is caught whenever it happens.
STRUCTURAL POSITIONS (measured on hardware): b5.0, b5.1, b5.2 and b6.7 were wrong in ~50 % of frames in every arm
and direction, clear and encrypted alike: not carried. The report therefore splits the 49 positions: any position wrong
in > 25 % of accepted frames is listed as NOT CARRIED, and the BER is quoted over the CARRIED positions as well as all 49.
      txapc=<vlow|low|...|hex>[,...] a comma list SWEEPS the sender's DAC0 cap, one over per value per direction (a
      receive-threshold sweep on ONE run); a single value / `link` behaves as before.
      target=rx the receiver (the RX-role radio) is on STOCK firmware (no console): benchctl skips its preflight (STOCK_TARGET)
      and the run is SENDER-ONLY: the TX-role radio keys a clear `dmr2 tx` over (txpat 6) per txapc step, `gap=` s apart.
      The receiver must run the INSTRUMENTED stock image (re/build_sctcap_d878_iocap.py BASE=uvii STREAM=1 TRIG=full):
      it STREAMS (stocktx.stream_start, on its host) for the whole sweep, and the recipe bins stock's own 0x1B RSSI reads
      and its inbound voice deliveries per second (stock_rx_bins.csv, stock_rx.txt) beside the step times. One arm
      covers ~275 s, so caps x (secs + gap + ~20 s) must fit (it refuses otherwise). arm=60 (s before the first key).
      freqs=<kHz>,<kHz>... (DECIMAL) runs every cap at every listed frequency: WHERE stock is listening.
      target=oracle the same sender-only steps with the RX-role radio SENDING (txpat 6) and the bench's STOCK ORACLE (iocap
           stream image, its own codeplug channel = freq=) RECEIVING; the stock receiver's inbound voice sub-frames are scored
           against the pattern (STOCK-RX BER, tools/refber.py): a stock receiver's view of that sender, beside our
           firmware's receiver's.
           enc=1: the sender keys ENCRYPTED: ~1.5-2 ms after a CLEAR call's voice LC the stock oracle goes to PM=0x82,
           MUTES HPL and re-arms idle RX (it REJECTS the clear call), so only an encrypted call puts voice frames on its
           HPI (field 0x01).
           ref=hackrf [lna= vga=]: a HackRF capture per step is the reference; with enc=1 the relayed frames are CIPHERTEXT
           (a 0x1b marker + three 9-byte sub-frames, type 0x20 field 0x01), scored as STOCK-RX REF-BER per step.
           ref=txlog: the SENDER's own log of the sub-frames it AIRED (`dmr2 rxcap tx`, post-crypt, the first 256 = ~5 s of
           each step) is the reference: no HackRF, so it works for a sender the HackRF cannot hear cleanly. ref=hackrf,txlog
           takes both and scores the HackRF decode against the txlog: the txlog's own proof (must agree to the HackRF floor).
           from=tx: the TX-role radio is the sender instead: the oracle's control (is the floor the sender's or the receiver's?).
      rxwalk=<reg>:<val>,... (HEX) during each over the RECEIVER gets one `rf wv reg val` per step (1 s settle, two
      polls of its 0x1B + ok); after the over it is re-tuned (`rf freq`) to restore the RX state. Which register state
      lets the same signal in, e.g. a walk of the 0x1F GPIO word (external LNA / filter / T-R path).
           A step may hold SEVERAL writes joined by `+` (30:4006+29:6b+2a:6c08+30:4026), sent back to back with no
           settle between them: the AT1846S latches a frequency word only on a receive-enable edge, so this re-latches
           the receiver on an OFFSET frequency (0x2A's LSB = 62.5 Hz) mid-call: the frequency-offset sweep. Such a step
           settles 3 s (the call is re-acquired), measures rxdwell= seconds (DECIMAL, default 1) and then READS 0x29/0x2A
           back: proof the word is still the one written (a re-tune by the receive service would have replaced it).
           A step may also READ: `rd:<reg>` is one `rf r` (logged `r22=b653`), `rd:all` is `rf page0`: all of bank 0 in one
           bus hold, logged as `pg0` + 128 words. A step of reads alone changes nothing and is not a re-latch. Which status
           register follows the receive offset: rxwalk=<re-latch at +1 kHz>,rd:all+rd:all+rd:all,<re-latch at 0>,rd:all+...
           (a TDMA call is on air half the time, so one read lands in a burst or a gap: take several per offset).
      rxpre=<reg>:<val>+...,... (HEX) ONE such write step on the RECEIVER just BEFORE each over's key (no dwell), read
           back after the capture window: a whole over, and its rxcap, on an offset receiver, with no mid-call re-latch (that
           can drop the call). With several steps and overs=N, over k takes step k (cycling): a sweep
           in one run. The receiver is re-tuned (`rf freq`) after every over, so each over starts from the same state.
           (A `bias:<hex>` item, the firmware's retired receive-hop offset, is refused: a receive offset is not the
           burst-FH fix.)
           A write `sct:<type>.<id>.<byte>...` (hex, dots) is ONE RAW baseband frame on the receiver (`sct <type> ...`:
           no dirty-field gate, no per-unit substitution), e.g. the gain record with another DC-filter mode,
           sct:00.6b.08.00.08.00.80.00.80.00.03.00.00.00. The field is write-only, so there is no read-back: the proof is
           the arms themselves (the stock value first and last). A receive re-arm that re-sends the field undoes it.
      rxfg=1 the RECEIVER takes the over in a FOREGROUND `dmr2 rx d<secs+8>[ plain]` listen (the path hrfsens'
           replays are scored in) instead of the armed background RX service. No mid-over polls (the listen owns the
           receiver's console); one vbert read after. A/B: same sender, same bits, only the receive path differs.
      pacheck=1 is the receiver's PA ever live while it RECEIVES (FH on or off)? Every poll also reads the receiver's
      GPIOE ODR (PE5 = external-PA enable) and DAC0 (APC drive) with `rw` (raw memory reads, no bus, so the call is not
      perturbed) and its own-key counters (`hw txstat` PA-hot seq + `ctl` data overs since boot) are read before and
      after each over: any PE5=1 / DAC0!=0 sample, or a key counted on the RECEIVER, is reported per over. Plus an idle
      window (pa_idle=30 s, 2 s samples, both radios) after each arm's FH set-up, before the first over.
      ampcheck=1 does the RECEIVER treat the over as a call while it is on the air? Every poll also reads its amp gate
      PA7 (GPIOA ODR bit 7, raw `rw`, no bus) and its `dmr2 clearrx` line (self-decode call up, call-active), and the line is
      read before and after each over for the self-decode opens/closes/unanswered-requests deltas. The consumer-level proof
      for Clear RX = Stock, where the SCT plays the call itself and no delivery exists to show it (relay arms: call-active
      follows the deliveries, so the same samples are the control).
      tinysa=1 the TinySA watches every over: a floor sweep before the key, a peak per sweep during it (+ a screen
      mid-over, tinysa_<arm>_mid.png), and two sweeps AFTER the unkey that must be back at the floor: an independent
      PA-off check. Fixed arms: the channel ±30 kHz @1 kHz; FH arms: 400-480 MHz, RBW auto (presence, not level).
      ref=hackrf the HackRF records every over (oraclecap's capture, the sender's gains, capqual-gated) and dsd-fme's
           decode of it is the REFERENCE: the receiver's rxcap window (forced on; rxcap_at= places it) is scored against
           it (tools/refber.py), a BER that needs no known payload. With txpat 6 on a clear arm two cross-checks prove
           the instrument: HackRF-vs-pattern (the reference's own errors) and rxcap-vs-pattern (must agree with REF-BER).
           secs <= 60 (the IQ is 8 MB/s). lna= vga= override the capture gains (both, or neither): at Low the HackRF beside
           a radio clips on the link-level table entry (use e.g. lna=0 vga=4, the stock eye-test setting).
      target=rx sender=stock the RX-role radio on STOCK firmware is the SENDER, keyed by hand at the prompt (hold
           ~secs, talk or count; stock channel = freq=, CC1, clear), into the TX-role radio on ours: REF-BER per over with
           the SAME instrument as ref=hackrf on our sender: our TX firmware vs the unit. overs= presses; rxcap_at= (default
           8 s after the receiver first counts sub-frames). CALL-TRIGGERED: each over waits up to STOCK_WAIT_S for the key
           and the HackRF starts when the receiver first counts sub-frames (a relayed prompt can lag ~60 s). Flash the
           RX-role radio to stock first (stockflash who=rx).
Safety: KEYS THE PA for secs per over; dummy loads (encrypted + hopping emissions, charter / Part 97).
"""
import os, re, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
if __name__ == "__main__":                       # the offline --selftest from the REPO layout (the bench host deploys flat)
    _here = os.path.dirname(os.path.abspath(__file__))
    sys.path[1:1] = [os.path.dirname(_here), os.path.join(os.path.dirname(os.path.dirname(_here)), "tools")]
import _common as C

RX_REQUIRED = True
# rx2tx: the RX-role radio sends, the TX-role radio receives; tx2rx the reverse (C.dir_label names every direction)
DIR_ALIASES = {"c2d": "rx2tx", "d2c": "tx2rx"}   # the names older bench scripts pass for the same two directions


def _dirs(dmode, rxr, txr, aliases=DIR_ALIASES, members=None):
    """dir= -> [(sender, receiver)] in run order, or None for a name that is not a direction. matrix = every ordered pair
    of `members` (default the pair)."""
    return {"rx2tx": [(rxr, txr)], "tx2rx": [(txr, rxr)], "both": [(rxr, txr), (txr, rxr)],
            "matrix": C.pairs(members or [txr, rxr])}.get(aliases.get(dmode, dmode))


def members_of(spec, ids=None):
    """members= (dir=matrix) -> [serial] in the bench's order, or None when not given: a comma list of bench names (tx, rx,
    m2, ...). A name that is not a radio of this bench raises BenchError, so a misspelling cannot silently shrink the
    matrix; fewer than two radios is refused for the same reason. `ids`: [(tag, serial)], default benchctl.bench_ids()."""
    if not spec:
        return None
    ids = list(C.B.bench_ids() if ids is None else ids)
    want = [t.strip() for t in str(spec).split(",") if t.strip()]
    bad = [t for t in want if C.by_tag(t, ids) is None]
    if bad:
        raise C.B.BenchError("members=: %s %s not a radio of this bench (%s)" % (", ".join(bad), "is" if len(bad) == 1 else "are",
                                                                            ", ".join(t for t, _ in ids)))
    out = [sid for tag, sid in ids if tag in want]
    if len(out) < 2:
        raise C.B.BenchError("members=: a matrix needs two radios, got %s" % (", ".join(want) or "none"))
    return out


ALL_MEMBERS = lambda args: DIR_ALIASES.get(args.get("dir", "both"), args.get("dir", "both")) == "matrix"   # matrix drives every member
KEEP_TIMESYNC = lambda args: bool(args.get("tsync")) or args.get("bg", "0") not in ("0", "")   # tsync= arms run `rtc sync req`; bg=1 keeps background sync running
STOCK_TARGET = True          # target=rx: the receiver is on stock; benchctl skips ITS preflight; the run is sender-only


g_relayed_total = [0]   # relayed sub-frames over the run (the record()'s provenance)

def _stock_rx_steps(ctx, snd, freq, secs, caps, gap, arm=60, freqs=None, stream_target="rx"):
    """SENDER-ONLY with the STOCK receiver STREAMING: the receiver runs the instrumented stock image
    (build_sctcap_d878_iocap.py BASE=uvii STREAM=1 TRIG=full) and streams every record while the sender keys one clear
    over per cap. Stock's OWN reads of AT1846S 0x1B (its RSSI, the S-meter's source, ~10 ms) and its inbound SCT
    deliveries (HPI-RX field 0x01 = an AMBE voice payload handed to the MCU) are then binned per second beside the
    step times, so the stock receiver's raw RSSI and decode can be laid against our firmware's at the same steps."""
    import stocktx
    _prep_tx = (("dash off", 8), ("rf full", 25), ("rf freq %d" % freq, 12), ("rf pwr low", 8), ("sct boot 0", 40))
    for c, rs in _prep_tx:
        C.B.mon(snd, c, read_secs=rs, idle_gap=(30 if c.startswith("sct") else 8))
    C.B.mon(snd, "hop clear", read_secs=8)
    C.B.mon(snd, "rf freq %d" % freq, read_secs=12)
    C.B.mon(snd, "ptt enc %d" % (1 if STOCK_ENC else 0), read_secs=6)   # enc=1: stock relays voice to its MCU only for encrypted calls
    C.B.mon(snd, "hw txpat 6", read_secs=6)
    # One arm window covers the sweep: iocap_stream arms for at most 255 s (one CPS chunk), from ~25 s in.
    # freqs=: every cap at every listed frequency: WHERE the stock receiver is listening (its RSSI/sync), not only how well.
    plan = [(f, c) for f in (freqs or [freq]) for c in caps]
    win = arm + len(plan) * (secs + gap + 20) + 15
    if not stocktx.stream_fits(ctx, win, "%d steps of %d s + %d s gaps" % (len(plan), secs, gap)):   # one constant
        return 1
    h = stocktx.stream_start(ctx, stream_target, win, "stock_rx")   # None = the bench's stock ORACLE
    if h is None:
        return 1
    steps, refs, pend, tlogs = [], [], [], {}
    try:                              # from the start: a stop during the arm wait also ends the stream
        ctx.log("  arming the stock receiver's stream (~%d s)…" % arm)
        time.sleep(arm)
        ctx.log("=== SENDER-ONLY: %s keys %d s clear DMR at %d kHz per step, %d s apart; the STOCK receiver streams ==="
                % (snd, secs, freq, gap))
        return _stock_rx_run(ctx, snd, freq, secs, gap, plan, h, steps, refs, pend, tlogs)
    finally:
        for _n, hrf in pend:          # every capture not decoded (an early return, a raise) is removed
            _ref_discard(hrf)
        stocktx.stream_abort(ctx, h)  # a VOID return never reaches stream_finish: the remote stream would keep running


def _stock_rx_run(ctx, snd, freq, secs, gap, plan, h, steps, refs, pend, tlogs):
    """The keyed steps + scoring of _stock_rx_steps. A decoded capture leaves `pend`; whatever is still
    there when this returns or raises is discarded by the caller. The per-step cap and the TX log are undone in the
    finally (an exception mid-step must not leave the cap and an armed `dmr2 rxcap tx`)."""
    capped = rxcap_armed = False
    try:
        cur = freq
        for n, (fk, cap) in enumerate(plan, 1):
            if fk != cur:
                r = " ".join((C.B.mon(snd, "rf freq %d" % fk, read_secs=12) or "").split())
                if "PLL LOCKED" not in r:
                    ctx.log("  ⛔ sender did not lock on %d kHz (%s) — stopping" % (fk, r[:60])); break
                cur = fk
            ok_, applied = C.txapc_cap(ctx, cap, snd)     # LINK-AFTER-HOP: the step's `rf freq` above has set what it transmits on
            capped = bool(cap)
            if not ok_:
                return 1
            hrf = _ref_start(ctx, snd, fk, secs + 8, "oracle_s%d" % n) if "hackrf" in STOCK_REF else None
            if hrf:
                pend.append((n, hrf))     # decoded AFTER the stream: a ~70 s decode here pushes later steps past its window
            if "txlog" in STOCK_REF:      # the sender logs the first RXCAP_SF sub-frames it AIRS (post-crypt) this step
                C.B.mon(snd, "dmr2 rxcap tx", read_secs=6); rxcap_armed = True
            t_on = time.time()
            import benchlib as BL
            ctx.log("  ▶ STEP %d of %d: %d kHz txapc=%s = APC cap %s — keying %d s (UTC %s)" % (n, len(plan), fk, cap,
                    BL.apc_fmt(applied) if applied else "none", secs, time.strftime("%H:%M:%S", time.gmtime(t_on))))
            e = C.B.mon(snd, "dmr2 tx d%d%s" % (secs, "" if STOCK_ENC else " plain"), read_secs=secs + 40, idle_gap=10.0) or ""
            m = re.search(r"relayed=(\d+)\s+keyed=(\d+)ms", e)
            # a step whose over REFUSED or never keyed is VOID, not a measured step (its epilogue can
            #   carry the previous over's relayed=): no epilogue → excluded from the bins and the relayed sum
            if m and not (C.over_keyed(e) and int(m.group(2)) > 0):
                ctx.log("    STEP %d VOID: the over refused or never keyed (%s)" % (n, " ".join(e.split())[-120:]))
                m = None
            steps.append((n, "%d/%s" % (fk, cap), t_on, time.time(), m.groups() if m else None))
            if "txlog" in STOCK_REF:
                txl = _txlog_take(ctx, snd, "oracle_s%d" % n); rxcap_armed = False   # _txlog_take disarms it
                tlogs[n] = txl
                ctx.log("    txlog: %s logged %d aired sub-frames" % (snd, len(txl)))
            ctx.log("    STEP %d done %s (%s)" % (n, time.strftime("%H:%M:%S", time.gmtime(steps[-1][3])), ("relayed=%s keyed=%sms" % m.groups()) if m else "no epilogue"))
            if capped:
                # a failed restore between steps keys the next (uncapped) step still capped and
                #   scores it as full power: stop the run, it is not a measurement
                if not C.txapc_restore(ctx, snd):
                    ctx.log("  ⛔ VOID: the APC cap did not restore on %s after step %d — stopping" % (snd, n)); return 1
                capped = False
            if n < len(plan):
                time.sleep(gap)
    finally:
        C.B.mon(snd, "hw txpat 0", read_secs=6)
        C.B.mon(snd, "ptt enc 1", read_secs=6)
        if rxcap_armed:
            C.B.mon(snd, "dmr2 rxcap 0", read_secs=6)
        if capped:
            C.txapc_restore(ctx, snd)
    import stocktx
    nrec = stocktx.stream_finish(ctx, h)
    ctx.log("  stock receiver: %d records streamed" % nrec)
    if not nrec:
        ctx.log("  ⛔ NOTHING STREAMED — the stock image never armed; no stock-side result this run"); return 1
    import refber as RB
    while pend:
        n_, hrf = pend.pop(0)
        txt = _ref_decode(ctx, hrf[0], hrf[1], "oracle_s%d" % n_)
        refs.append((n_, "HackRF", RB.ref_frames(RB.parse_dsd(txt)) if txt else None))
        if txt and tlogs.get(n_):
            # the txlog's own proof: the HackRF's decode of the SAME air vs the frames the sender says it aired.
            # Independent paths (an RF capture + mbelib vs the sender's RAM); they must agree to the HackRF's own floor.
            hx = RB.score(RB.ref_frames(RB.parse_dsd(txt)), tlogs[n_])
            ctx.log("    txlog check step %d: HackRF vs txlog aligned %d (unaligned %d) · carried %s (%d/%d)"
                    % (n_, hx["aligned"], hx["unaligned"], "%.2e" % (hx["cerr"] / hx["cbits"]) if hx["cbits"] else "?",
                       hx["cerr"], hx["cbits"]))
    refs += [(n_, "txlog", f) for n_, f in sorted(tlogs.items())]
    rc = _stock_rx_bins(ctx, h["raw"], steps)
    _stock_rx_ber(ctx, h["raw"], refs)
    return rc


def _chand_blob(frames):
    """The crypto-init blob in a sender's TX-arm tape: the FIRST outbound CHAN_D record `1b` + 27 bytes (field 0x01),
    the bracket's middle send, ahead of every relayed burst. -> 27 bytes, or None."""
    for d, _ty, fld, val, _i in frames:
        if d == "O" and fld == 0x01 and val[:2] == "1b" and len(val) == 56:
            return bytes.fromhex(val[2:])
    return None


def _blob_vs_lead(blob, rx):
    """Carried-bit distance (of 45, refber's NOT_CARRIED excluded) of the receiver's sub-frames 0-2 to the blob's three
    9-byte sub-frames, and (the control) of its sub-frames 3-5 to the same blob. -> (lead[3], control[3]) or None."""
    import refber as RB
    if not blob or len(blob) != 27 or len(rx) < 6:
        return None
    pos = [p for p in range(49) if (p // 8, 7 - p % 8) not in RB.NOT_CARRIED]
    def dist(a, b):
        A, B = RB._bits(a), RB._bits(b)
        return sum(A[p] != B[p] for p in pos)
    sub = [blob[k * 9:k * 9 + 7] for k in range(3)]
    return [dist(rx[k], sub[k]) for k in range(3)], [dist(rx[k + 3], sub[k]) for k in range(3)]


def _txtape_take(ctx, snd, tag, rxcap_path):
    """Dump the sender's TX-arm tape to txtape_<tag>.txt, disarm it, and log its blob against the receiver's lead burst."""
    import refber as RB
    dump = C.B.mon(snd, "sct tape dump 0 d3000", read_secs=90, idle_gap=8.0) or ""
    C.B.mon(snd, "sct tape off", read_secs=6)
    open(ctx.artifact("txtape_%s.txt" % tag), "w").write(dump)
    blob = _chand_blob(C.hpi_frames(dump))
    if blob is None:
        ctx.log("      txtape: ⛔ no `1b`+27 CHAN_D record in the sender's tape — the arm was not captured (VOID)")
        return
    rx = RB.parse_rxcap(open(rxcap_path).read()) if rxcap_path and os.path.exists(rxcap_path) else []
    cmp_ = _blob_vs_lead(blob, rx)
    ctx.log("      txtape: blob %s" % blob.hex())
    if cmp_ is None:
        ctx.log("      txtape: no receiver capture to compare (rxcap=1 needed)")
        return
    lead, ctl = cmp_
    ctx.log("      txtape: receiver sub-frames 0-2 vs the blob: %s of 45 bits   (control, sub-frames 3-5: %s)%s"
            % (lead, ctl, "   ⇒ THE LEAD BURST IS OUR BLOB" if max(lead) <= 6 and min(ctl) > 12 else ""))


TAPE_LINE = re.compile(r"\s*(\d+)\s+(\d+)\s+([OI])\s+([0-9a-fA-F]{2})\s*$")   # `sct tape dump`: idx dt_us dir byte


def _tail_rows(dump, rx):
    """The un-key window of a sender tape. -> (rows, term_ms, wm0_ms) or None, where rows are the outbound relays
    (CHAN_D `1b` + 27 bytes, 3 sub-frames) in wire order as (t_ms_vs_terminator, [d0, d1, d2]): each sub-frame's least
    carried-bit distance (of 45) to any sub-frame of the receiver's capture `rx` (refber.parse_rxcap). The terminator is
    the LAST outbound 0x43 burst with frame-prop 02; wm0_ms the first WORK_MODE 0 after it (None if not taped)."""
    import refber as RB
    times, t = [], 0
    for ln in (dump or "").replace("\r", "\n").splitlines():
        m = TAPE_LINE.match(ln)
        if m:
            t += int(m.group(2)); times.append(t / 1000.0)
    fr = C.hpi_frames(dump)
    terms = [f for f in fr if f[0] == "O" and f[2] == 0x43 and f[3][:2] == "02"]
    if not terms:
        return None
    T = times[terms[-1][4]]
    wm = [times[f[4]] - T for f in fr if f[0] == "O" and f[2] == 0x18 and f[3][:2] == "00" and times[f[4]] >= T]
    pos = [p for p in range(49) if (p // 8, 7 - p % 8) not in RB.NOT_CARRIED]
    RX = [RB._bits(r) for r in (rx or [])]
    def best(sub):                                     # None without a receiver capture: the timeline still stands
        if not RX:
            return None
        B = RB._bits(sub)
        return min(sum(A[p] != B[p] for p in pos) for A in RX)
    rows = []
    for f in fr:
        if f[0] == "O" and f[2] == 0x01 and f[3][:2] == "1b" and len(f[3]) == 56:
            b = bytes.fromhex(f[3][2:])
            rows.append((times[f[4]] - T, [best(b[k * 9:k * 9 + 7]) for k in range(3)]))
    return rows, T, (wm[0] if wm else None)


def _tail_rdy43(dump):
    """Ms from the terminator to the first INBOUND `20 43` (the SCT took it: its ready-for-next), or None.
    TYPE 0x20 only, as stock (sct_hpi_reply_field_parser) and the firmware's count: a `05 43 05` is the SCT
    REFUSING the terminator, not taking it."""
    times, t = [], 0
    for ln in (dump or "").replace("\r", "\n").splitlines():
        m = TAPE_LINE.match(ln)
        if m:
            t += int(m.group(2)); times.append(t / 1000.0)
    fr = C.hpi_frames(dump)
    terms = [f for f in fr if f[0] == "O" and f[2] == 0x43 and f[3][:2] == "02"]
    if not terms:
        return None
    T = times[terms[-1][4]]
    after = [times[f[4]] - T for f in fr if f[0] == "I" and f[1] == 0x20 and f[2] == 0x43 and times[f[4]] >= T]
    return after[0] if after else None


def _txtail_take(ctx, snd, tag, rxcap_path, rxcap_at=0):
    """Dump the sender's un-key tape to txtail_<tag>.txt, re-arm the boot fault watch, and log the over's last relays
    (handed over before / after the terminator) against what the receiver captured."""
    import refber as RB
    st = C.B.mon(snd, "sct tape stat", read_secs=6) or ""
    dump = C.B.mon(snd, "sct tape dump 0 d3000", read_secs=90, idle_gap=8.0) or ""
    C.B.mon(snd, "sct tape fault", read_secs=6)       # back to the boot default: the SCT fault watch
    open(ctx.artifact("txtail_%s.txt" % tag), "w").write(st + "\n" + dump)
    if "FROZEN after the un-key" not in st:
        ctx.log("      txtail: ⛔ the tape did not freeze at the un-key (%s) — VOID" % " ".join(st.split())[:100])
        return
    rx = RB.parse_rxcap(open(rxcap_path).read()) if rxcap_path and os.path.exists(rxcap_path) else []
    # the receiver's ring (256 sub-frames) is FILL-ONCE from its arm: without rxcap_at= it holds the over's START, and
    # every end-of-over relay would be compared against unrelated frames (distances ~11-15 of 45 = chance) and printed
    # "lost". Those verdicts are VOID; the timeline stays.
    if rx and not rxcap_at:
        ctx.log("      txtail: ⛔ aired? VOID — no rxcap_at=, so the receiver's capture holds the over's START, not its end "
                "(use rxcap_at=6 for secs=10); the timeline below is still the sender's own")
        rx = []
    r = _tail_rows(dump, rx)
    if r is None:
        ctx.log("      txtail: ⛔ no terminator (0x43 02) in the tape — VOID")
        return
    rows, _T, wm0 = r
    r43 = _tail_rdy43(dump)
    ctx.log("      txtail: SCT ready-for-next (inbound `20 43`) after the terminator: %s"
            % (("%+.1f ms" % r43) if r43 is not None else "NONE before the tape froze — the SCT never took it"))
    AIRED = 8                                          # of 45 carried bits: the link floor is ~1.6 mean, ~20 max
    tail = rows[-10:]
    ctx.log("      txtail: terminator -> WORK_MODE 0 %s ms; the over's last %d relays (t vs the terminator, ms: aired?):"
            % ("%.0f" % wm0 if wm0 is not None else "?", len(tail)))
    for t_ms, d in tail:
        verdict = "?" if d[0] is None else ("AIRED" if max(d) <= AIRED else ("lost" if min(d) > AIRED else "partial"))
        ctx.log("        %+8.1f  %-8s %s" % (t_ms, verdict, "" if d[0] is None else d))
    if rx:
        lost_pre = sum(1 for t_ms, d in tail if t_ms < 0 and min(d) > AIRED)
        lost_post = sum(1 for t_ms, d in tail if t_ms >= 0 and min(d) > AIRED)
        ctx.log("      txtail: lost relays handed over BEFORE the terminator %d, AFTER it %d (of the last %d)" % (lost_pre, lost_post, len(tail)))
    else:
        ctx.log("      txtail: (no receiver capture — the timeline above only; the over's sent/recv line carries the count)")


REKEY_JUNK_SF = 30    # sub-frames a receiver counts that no over stamped: the lead crypto burst (3) + ~10 after each
                      # carrier drop (unmatched 13-17 per over, measured), so 30 = two overs' worth


def _rekey_verdict(keyed, sf, ok, per, per1=None):
    """One quick re-key pair from its counters: keyed = overs the SENDER keyed (`hw txlast` seq delta; 2 wanted),
    sf / ok = the RECEIVER's vbert sub-frames delivered / matched across both overs (reset before), per = sub-frames the
    sender stamped in its LAST (2nd) over, per1 = in its 1st (default per: equal holds; else _rekey_per1). -> NOT KEYED
    (the 2nd press never keyed: the sender's side), BOTH (matched more than either over alone can explain), MISSED (keyed,
    but no more than ~one over's frames reached the receiver), MERGED (they arrived but did not match: the receiver never
    ended the 1st call, so the 2nd's position-0 frames were judged against the 1st's end), PARTIAL.
    Thresholds are on the LONGER over (hi) plus a share of the shorter (lo), so unequal holds score like equal ones."""
    if per1 is None:
        per1 = per
    if keyed < 2:
        return "NOT KEYED"
    if per <= 0 or per1 <= 0:
        return "PARTIAL"
    hi, lo = max(per, per1), min(per, per1)
    if ok >= hi + 0.5 * lo:
        return "BOTH"
    if sf < hi + 0.3 * lo + REKEY_JUNK_SF:
        return "MISSED"
    if ok < hi + 0.3 * lo:
        return "MERGED"
    return "PARTIAL"


REKEY_WHOLE = 0.75    # a delivery cluster is its WHOLE over at >= this share of what the sender stamped in it. Measured:
                      # whole overs 0.88-0.99 (the receiver never gets the arm lead's ~15 stamps), cut 0.11-0.39
REKEY_OK = 0.90       # matched / delivered for a clean decode (same run: clean 0.92-0.97, garbled 0.80-0.84)


def _rekey_capverdict(cl, which, sf, ok, per, per1, min_n=10):
    """A re-key pair's verdict FROM THE RECEIVER'S CAPTURE (what reached its SCT output, over by over) instead of
    from counter thresholds. _rekey_verdict assumes the receiver gets what the sender stamped (per + per1) and calls a pair
    MISSED below hi + 0.3 lo + junk: a pair that delivered both overs WHOLE (72 + 126 = 198 of 91 + 141 stamped) sits at
    198 < 198.3 and reads MISSED in both directions (measured, gap 2000). cl/which: _rekey_clusters /
    _rekey_which; sf/ok: the receiver's vbert delivered/matched; per/per1: stamped in the 2nd/1st over. -> BOTH, ERRORS
    (both whole, < REKEY_OK matched), CUT <over>, MISSED <over>, SPLIT (more clusters than overs), NONE; or None when the
    capture cannot say (which over is '?', the ring was full, no stamped count) — the counter verdict then stands."""
    real = [c for c in (cl or []) if c["n"] >= min_n]
    if not real:
        return "NONE" if cl is not None else None
    if which is None or "?" in which or per <= 0 or per1 <= 0:
        return None
    if len(real) > 2:
        return "SPLIT"
    got = dict(zip(which, real))
    want = {"1": per1, "2": per}
    for o in ("1", "2"):
        if o not in got:
            return "MISSED " + o
    cut = [o for o in ("1", "2") if got[o]["n"] < REKEY_WHOLE * want[o]]
    if cut:
        return "CUT " + ",".join(cut)
    return "BOTH" if sf > 0 and ok >= REKEY_OK * sf else "ERRORS"


RT_LINE = re.compile(r"^\s*rt (\d+) (\S)(?: at=([+-]?[\d.]+))?", re.M)


def _rt_trace(text):
    """A radio's `hop burst` retune trace (its last 16 burst retunes, oldest first) -> 'D441.800@-16942 ...':
    why (T/t/W = TX, D/F/P = RX) + MHz + ms against that radio's own last terminator send. Channels are comparable across
    the two radios without a common clock: a receiver one burst off the sender shows the sender's sequence shifted."""
    return " ".join("%s%.3f@%s" % (w, int(k) / 1000.0, (a or "?").split(".")[0]) for k, w, a in RT_LINE.findall(text or ""))


def _rekey_per1(per2, hold1_ms, hold2_ms):
    """The sub-frames the sender stamped in its 1st over, from the 2nd's count: a press stamps one sub-frame per
    20 ms after the same arm lead on both presses (the lead = hold2 - 20 * per2), so per1 = (hold1 - lead) / 20. The
    sender's txp resets at every over, so after the pair only the 2nd's count is left to read."""
    if hold1_ms == hold2_ms:
        return per2
    lead = hold2_ms - 20 * per2
    return max(0, int(round((hold1_ms - lead) / 20.0)))


RXCAP_T = re.compile(r"^RXCAP \d+: [0-9a-fA-F]{18} ev=([0-9a-fA-F]{2}) t=([0-9a-fA-F]{4})")


def _rekey_clusters(txt, split_ms=300):
    """The receiver's raw capture (`dmr2 rxcap dump`: one line per delivered sub-frame, its k_ticks low 16 bits)
    split into deliveries separated by more than split_ms: one cluster per over that reached the SCT's output (inside
    an over sub-frames arrive in threes every 60 ms; a re-key gap of 250 ms is >= ~420 ms on the receiver, since the 2nd
    over's first voice is ~170 ms after its key). -> [{t0, dur, n, ev}] with t0 ms after the first delivery."""
    out, prev, acc = [], None, 0
    for ln in txt.splitlines():
        m = RXCAP_T.match(ln.strip())
        if not m:
            continue
        t, ev = int(m.group(2), 16), m.group(1).lower()
        if prev is not None:
            acc += (t - prev) & 0xFFFF                       # the stamp is 16 bits of a ms clock: it wraps every 65.5 s
        prev = t
        if not out or acc - (out[-1]["t0"] + out[-1]["dur"]) > split_ms:
            out.append({"t0": acc, "dur": 0, "n": 0, "ev": set()})
        c = out[-1]
        c["dur"] = acc - c["t0"]; c["n"] += 1; c["ev"].add(ev)
    return out


REKEY_RUN_SLACK_MS = 100   # a delivery run (first..last sub-frame) against the over's air span, per stamped x 20 ms:
                           # the last 60 ms burst's three sub-frames share one stamp, plus the receiver's tick jitter


def _rekey_which(clusters, per1, per2, min_n=10):
    """Which press each delivery cluster was: two or more real clusters -> in time order. ONE -> the over it CAN be,
    by what the sender could have aired: a run lasts no longer than its over's air span (per x 20 ms: the sender stamps
    one sub-frame per 20 ms, including the ~240 ms it keeps airing after the release). No sub-frame count is checked:
    sub-frames arrive at most three per 60 ms burst, so a run inside the span cannot carry more than its over stamped
    (+ the last burst). Exactly one over fits -> that over; both or neither -> '?'.
    Never the press its length is NEARER to (#188): a 2.5 s first over cut by a fade at 1.7 s delivered 1800-1920 ms,
    nearer the 1.5 s second press, and was called over 2 in 4 of 6 lone runs (s_f70b, 2026-12-13). Those runs sit only
    60-180 ms past over 2's 1740 ms span, so a run inside a span stays '?' rather than be guessed.
    per1 / per2: sub-frames stamped in over 1 / 2 (unknown -> '?'). Clusters of < min_n sub-frames are junk, not an
    over. -> a label per real cluster, e.g. ['1', '2'], ['1'] or ['?']."""
    real = [c for c in clusters if c["n"] >= min_n]
    if len(real) >= 2:
        return [str(i + 1) for i in range(len(real))]
    if len(real) == 1:
        c = real[0]
        if not per1 or not per2 or per1 <= 0 or per2 <= 0:
            return ["?"]
        fits = [o for o, per in (("1", per1), ("2", per2)) if c["dur"] <= per * 20 + REKEY_RUN_SLACK_MS]
        return fits if len(fits) == 1 else ["?"]
    return []


REKEY_RXCTR = (("crypto-arms", r"crypto-arms=(\d+)"), ("svc-reenter", r"svc-reenter=(\d+)"), ("pi-bursts", r"pi-bursts=(\d+)"),
               ("parks", r"parks=(\d+)"), ("fw-hops", r"fw-hops=(\d+)"), ("rx-hops", r" rx-hops=(\d+)"),
               # the RX FSM's own re-hunts: a burst-FH carrier loss mid-call (rehunts) and the lost-sync
               # PM=82 hunt (slotlost-rehunts): where a quick re-key's call 2 can be dropped by the receiver itself
               ("rehunts", r"(?<![-\w])rehunts=(\d+)"), ("slotlost", r"slotlost-rehunts=(\d+)"),
               # a free-wheel that ran out with no delivery (a call's end MISSED) and a park a heard terminator
               # made: per pair, which call ends the receiver heard
               ("fw-expired", r"fw-expired=(\d+)"), ("term-ended", r"term-ended=(\d+)"),
               # overs this radio KEYED off the slow-FH schedule channel (its home), read on the
               # SENDER of a pair (`hop burst` home-off-sched=, with the last cur/sched pair after it)
               ("home-off", r"home-off-sched=(\d+)"),
               # the nibble guard's work on the RECEIVER, since boot (`dmr2 stat` nibguard:)
               ("nib-trips", r"since-boot trips=(\d+)"), ("nib-muted", r"since-boot trips=\d+ muted=(\d+)"))
# counters that RESET per call: `pi-bursts` is g_lcpi.bursts, which aesfh_lc_pi_reset() zeroes at every crypto
# arm (dmr_rx_crypto_arm): a LEVEL for the latest call. Differenced as since-boot (R-M1) it prints negative "deltas".
REKEY_PER_CALL = ("pi-bursts",)
HOMEOFF = re.compile(r"home-off-sched=(\d+)(?: (\d+)/(\d+))?")
# the receiver's last live burst-FH call end, timed (`hop burst`): why + ms after the last delivery
LASTEND = re.compile(r"last end \((\d+) since boot\): why=(\S) [^\n]*?tick-gap-max=\d+")


def _last_end(text):
    """The `hop burst` "last end:" line (the last live burst-FH call end, timed), or None (an older firmware)."""
    m = LASTEND.search(text or "")
    return m.group(0) if m else None


def _rekey_rxctr(text):
    """The receiver's per-call counters a re-key pair moves (since boot; the caller takes DELTAS, R-M1): crypto-arms
    (every per-call decrypt reset, `dmr2 stat`), svc-reenter, pi-bursts, and burst FH's parks / free-wheel hops / RX hops
    (`hop burst`). -> {name: int}; a counter whose line did not read is absent (never 0)."""
    out = {}
    for k, pat in REKEY_RXCTR:
        m = re.search(pat, text or "")
        if m:
            out[k] = int(m.group(1))
    return out


def _rekey_delta(rx0, rx1):
    """Pure (--selftest): the receiver counters for one pair / tap / duel direction: since-boot ones as DELTAS (R-M1),
    per-call ones (REKEY_PER_CALL) as the LAST call's value. A counter not read on both sides (deltas) / after (levels) is left out."""
    return {k: (rx1[k] if k in REKEY_PER_CALL else rx1[k] - rx0[k]) for k in rx1 if k in REKEY_PER_CALL or k in rx0}


def _rekey_fmt(d):
    """Pure: a _rekey_delta() dict for the log: `k +n` for a delta, `k=n (last call)` for a per-call level."""
    return " ".join(("%s=%d (last call)" if k in REKEY_PER_CALL else "%s +%d") % (k, d[k]) for k, _p in REKEY_RXCTR if k in d)


def _rekey_rxstate(rcv):
    """One read of the receiver's counters + its call timeline (`dmr2 stat` is a memory read; `hop burst` prints).
    -> (counters, timeline, the `hop burst` text: its retune trace)."""
    hb = C.B.mon(rcv, "hop burst", read_secs=6) or ""
    t = (C.B.mon(rcv, "dmr2 stat", read_secs=10) or "") + "\n" + hb
    m = re.search(r"call-timeline[^:]*:([^\r\n]*)", t)
    return _rekey_rxctr(t), (m.group(1).strip() if m else ""), hb


def _rekey_pair(ctx, snd, rcv, secs, gap_ms, tag, hold=None, rxcap_path=None, trace=False, rxtape_path=None):
    """One press pair on the sender's button path, the 2nd <gap_ms> after the 1st's release; scored on both radios'
    counters (deltas, R-M1). hold = (ms1, ms2) the two presses (default secs each). rxcap_path: the receiver's raw
    capture across the pair -> which over reached its SCT output, and when (the counters alone cannot say which).
    trace (the burst-FH arms): log both radios' channel before the press and their `hop burst` traces after it
    (and the sender's own call timeline: its keys/un-keys and any dwell hop between the two presses).
    rxtape_path: the receiver's HPI wire from CALL 2's carrier: `sct tape rx` (fill-once from the next SCT
    carrier event 0x0C) armed REKEY_TAPE_ARM_S into the 1st over, after its onset and well clear of its end (the QUIET
    rule: nothing is sent to the receiver near the call end being measured); a clean call raises no carrier event
    mid-call, so the next one is call 2's, and one that fires inside call 1 is itself the finding. Dumped by _tapelog
    after the pair.
    -> a result dict, or None when the instrument could not run (VOID)."""
    h1, h2 = hold or (secs * 1000, secs * 1000)
    C.B.mon(rcv, "dmr2 vbert reset", read_secs=6)
    C.B.mon(rcv, "dmr2 vbert on", read_secs=6)
    if rxcap_path:
        C.B.mon(rcv, "dmr2 rxcap 1", read_secs=6)          # arms + zeroes; records from the first carrier event on
    rx0, _tl0, _hb0 = _rekey_rxstate(rcv)
    ho0 = HOMEOFF.search(C.B.mon(snd, "hop burst", read_secs=6) or "")   # the sender's off-schedule keys
    if trace:                                            # where each radio sits before the press (vbert show khz=)
        pr, ps = _show(rcv), _show(snd)
        ctx.log("      rekey %s: before the press — sender on %s kHz, receiver on %s kHz%s"
                % (tag, ps["khz"] if ps else "?", pr["khz"] if pr else "?",
                   "  ⚠ NOT THE SAME CHANNEL" if ps and pr and ps["khz"] != pr["khz"] else ""))
    seq0 = C.txlast_seq(snd)
    st0 = PTTSTATS.search(C.B.mon(snd, "ptt stats", read_secs=6) or "")
    t_sim = time.time()
    out = C.B.mon(snd, "ptt sim %d %d %d" % (h1, gap_ms, h2), read_secs=8) or ""
    if "then held" not in out:
        ctx.log("      rekey %s: ⛔ the sender's `ptt sim` took no second press (an older firmware?) — VOID" % tag)
        C.B.mon(snd, "ptt sim 0", read_secs=6)
        if rxcap_path:
            C.B.mon(rcv, "dmr2 rxcap 0", read_secs=6)
        return None
    if rxtape_path and h1 / 1000.0 > REKEY_TAPE_ARM_S + 1.0:   # arm for call 2's carrier, inside call 1
        time.sleep(max(0.0, t_sim + REKEY_TAPE_ARM_S - time.time()))
        C.B.mon(rcv, "sct tape rx", read_secs=4)
    elif rxtape_path:
        ctx.log("      rekey %s: rxtape not armed — the 1st hold %d ms is too short to arm it inside call 1" % (tag, h1))
        rxtape_path = None
    time.sleep(max(0.0, t_sim + (h1 + gap_ms + h2) / 1000.0 + 4.0 - time.time()))   # both holds + the gap + the 2nd un-key
    fin = _show(rcv)
    sen = _show(snd)
    seq1 = C.txlast_seq(snd)
    st1 = PTTSTATS.search(C.B.mon(snd, "ptt stats", read_secs=6) or "")
    rx1, tl1, hb1 = _rekey_rxstate(rcv)
    if rxtape_path:                                      # call 2's start on the receiver's wire, then the boot default
        _tapelog(ctx, rcv, rxtape_path)
        C.B.mon(rcv, "sct tape fault", read_secs=6)
    if trace:                                            # both radios' last 16 burst retunes (channels comparable)
        _txc, tls, hbs = _rekey_rxstate(snd)             # the same read on the sender: its `hop burst` + its own
        hbs = hbs or ""                                  # call timeline (K/U its keys, H its dwell hops between them)
        tl = re.search(r"TX last over:([^\r\n]*)", hbs)
        ctx.log("      rekey %s: rx trace %s" % (tag, _rt_trace(hb1) or "(none)"))
        ctx.log("      rekey %s: rx %s" % (tag, _last_end(hb1) or "last end: (not printed — an older firmware)"))
        ctx.log("      rekey %s: tx trace %s · TX last over:%s" % (tag, _rt_trace(hbs) or "(none)",
                                                                    tl.group(1).rstrip() if tl else " (unread)"))
        ctx.log("      rekey %s: tx timeline %s" % (tag, " ".join(tls.split()[-30:]) or "(none)"))
    rxd = _rekey_delta(rx0, rx1)                         # deltas, the per-call counters as levels
    ho1 = HOMEOFF.search(C.B.mon(snd, "hop burst", read_secs=6) or "")
    if ho0 and ho1 and int(ho1.group(1)) > int(ho0.group(1)):   # an over of this pair keyed off the schedule
        ctx.log("      rekey %s: sender home-off-sched +%d (last keyed on %s kHz, the schedule said %s)"
                % (tag, int(ho1.group(1)) - int(ho0.group(1)), ho1.group(2), ho1.group(3)))
    ctx.log("      rekey %s: receiver %s · timeline %s"
            % (tag, _rekey_fmt(rxd) or "(counters unread)",
               " ".join(tl1.split()[-30:]) or "(none)"))
    which, cl = None, None
    if rxcap_path:
        dump = C.B.mon(rcv, "dmr2 rxcap dump", read_secs=25, idle_gap=6.0) or ""
        C.B.mon(rcv, "dmr2 rxcap 0", read_secs=6)
        txt = "\n".join(l for l in dump.splitlines() if l.startswith("RXCAP")) + "\n"
        open(rxcap_path, "w").write(txt)
        cl = _rekey_clusters(txt)
        per_ = sen["txp"] if sen else 0                  # stamped in the 2nd over (the 1st from it): what each over aired
        which = _rekey_which(cl, _rekey_per1(per_, h1, h2), per_)
        n = sum(c["n"] for c in cl)
        ctx.log("      rekey %s: receiver capture %d sub-frame(s)%s in %d delivery burst(s): %s -> over(s) %s"
                % (tag, n, " — RING FULL, a later over may be cut (VOID for which)" if n >= 256 else "", len(cl),
                   "; ".join("+%d ms %d ms n=%d ev=%s" % (c["t0"], c["dur"], c["n"], "/".join(sorted(c["ev"]))) for c in cl)
                   or "none", ",".join(which) or "none"))
        if n >= 256:
            which = None
    if fin is None or sen is None or seq0 is None or seq1 is None or not st0 or not st1:
        ctx.log("      rekey %s: ⛔ a counter did not read (receiver vbert %s, sender vbert %s, txlast %s->%s, ptt stats %s/%s) — VOID"
                % (tag, fin is not None, sen is not None, seq0, seq1, bool(st0), bool(st1)))
        return None
    d = [int(b) - int(a) for a, b in zip(st0.groups(), st1.groups())]
    keyed = voice_aired(seq1 - seq0, d[1])               # the VOICE overs (a control over in the pair is not a press)
    per = sen["txp"]
    per1 = _rekey_per1(per, h1, h2)
    vctr = _rekey_verdict(keyed, fin["sf"], fin["ok"], per, per1)
    vcap = _rekey_capverdict(cl, which, fin["sf"], fin["ok"], per, per1) if (rxcap_path and keyed >= 2) else None
    v = vcap or vctr                                     # the capture says what arrived; the counters only infer it
    if vcap and vcap != vctr:
        ctx.log("      rekey %s: verdict from the receiver's capture %s (the counters alone read %s)" % (tag, vcap, vctr))
    ctx.log("      rekey %s gap %d ms: %-9s sender keyed %d over(s) (presses +%d keyed +%d ignored: lockout +%d tx-active +%d) · "
            "receiver sf %d ok %d unmatched %d muted %d garble %s calls-ended %d (overs stamp %d + %d sub-frames)"
            % (tag, gap_ms, v, keyed, d[0], d[1], d[2], d[3], fin["sf"], fin["ok"], fin["unmatched"], fin["muted"],
               (("%d (longest %d)" % (fin["garble"], fin["garble_max"])) if fin.get("garble") is not None else "?"), fin["overs"], per1, per))
    for sn in fin.get("snaps") or []:                       # why a garbled run reached a superframe
        ctx.log("      %s gap %d ms: garble-snap %s" % (tag, gap_ms, sn))
    return {"gap": gap_ms, "verdict": v, "verdict_ctr": vctr, "keyed": keyed, "sf": fin["sf"], "ok": fin["ok"], "per": per, "per1": per1,
            "garble": fin.get("garble"), "garble_max": fin.get("garble_max"),
            "hold": [h1, h2], "lockout": d[2], "txactive": d[3], "which": which, "rx": rxd,
            "bursts": [{"t0": c["t0"], "dur": c["dur"], "n": c["n"]} for c in cl] if cl is not None else None}


TAPS_MIN_MS = 50          # a press or a gap inside the button's ~30 ms debounce (3 polls) may or may not be seen
TAPS_MAX_PRESSES = 8      # the firmware's PTT_SIM_N (panel.inc.c): `ptt sim` takes the first 8 presses


def taps_of(s):
    """taps=<sched>[/<sched>...] -> [[ms, gap, ms, ...], ...] (decimal ms), or None when any schedule is malformed: an even
    count of numbers, more than TAPS_MAX_PRESSES presses, a press outside TAPS_MIN_MS .. the PA interlock - 5 s, or a gap
    neither 0 (joined) nor TAPS_MIN_MS .. 60 s."""
    out = []
    for part in (s or "").split("/"):
        try:
            v = [int(x) for x in part.split(",")]
        except ValueError:
            return None
        if len(v) % 2 != 1 or len(v) > 2 * TAPS_MAX_PRESSES - 1:
            return None
        if not all(TAPS_MIN_MS <= p <= (C.B.PA_INTERLOCK_S - 5) * 1000 for p in v[0::2]):
            return None
        if not all(g == 0 or TAPS_MIN_MS <= g <= 60000 for g in v[1::2]):
            return None
        out.append(v)
    return out or None


def taps_presses(sched):
    """The presses a schedule makes as the button reader sees them: a 0 gap joins its two presses into one."""
    return 1 + sum(1 for g in sched[1::2] if g > 0)


def prerel_loss(relpos, pexp):
    """The speech lost BEFORE the release, in sub-frames: positions are stamped on DELIVERY to the SCT, so of the never-
    matched tail, the part below the release point (relpos) was speech said before letting go; above it is what
    the vocoder encoded after the release. pexp = the receiver's next expected position (its last match + 1). The ONE
    arithmetic for _report and _tap_burst."""
    return max(0, relpos - pexp)




def tl_onsets(timeline):
    """The receiver's call ONSETS on a call timeline and the dwell hops inside them. An onset opens at a carrier or
    call-start event taken outside a call (`e0c` / `e10`) and closes at the first delivery `D` (the call is up) or at a carrier /
    slot loss before it (`e0d` / `e08` / `e11`: no call). -> (onsets that reached D, of them with an `H` inside, aborted onsets
    with an `H` inside). An `H` with no open onset (idle) counts nowhere; H3 (a landing on the channel it was already on: the
    per-call re-arm's forced re-land) is not a retune and counts nowhere either."""
    up = hit = abort_hit = 0
    open_, h = False, False
    for k, v, _dt in C.TL_TOK.findall(timeline or ""):
        if k == "e" and v in ("0c", "10"):
            if not open_:
                open_, h = True, False
        elif k == "H" and v in ("1", "2"):                # a real retune (H3 = the channel it was already on: nothing moved)
            if open_:
                h = True
        elif k == "D":
            if open_:
                up += 1; hit += 1 if h else 0
                open_, h = False, False
        elif k in ("e", "E") and v in ("0d", "08", "11"):
            if open_:
                abort_hit += 1 if h else 0
                open_, h = False, False
    return up, hit, abort_hit


def tap_rx_calls(overs, ok):
    """The calls a receiver's vbert HEARD across a burst: `overs` counts over BOUNDARIES (vb_over_end runs when a NEW over
    begins at position 0 — vbert.inc.c), so the last over is still open: + 1 when anything matched."""
    return overs + (1 if ok > 0 else 0)


DUEL_GARBLE_RUN = 18     # a played-not-decrypted RUN this long (one superframe, 360 ms) is undecrypted audio;
                         # shorter runs are hop-damaged / over-edge frames (the measured background: runs <= 14, 72 re-key pairs)


def duel_of(s):
    """duel=<A>@<off>:<B>[/...] -> [(sched_a, off_ms, sched_b), ...], or None when any part is malformed (a
    schedule taps_of refuses, or an offset outside 0 .. 60000 ms)."""
    out = []
    for part in (s or "").split("/"):
        try:
            a, rest = part.split("@", 1)
            off, b = rest.split(":", 1)
            off = int(off)
        except ValueError:
            return None
        sa, sb = taps_of(a), taps_of(b)
        if not sa or not sb or len(sa) != 1 or len(sb) != 1 or not 0 <= off <= 60000:
            return None
        out.append((sa[0], off, sb[0]))
    return out or None


def duel_rand_of(n, seed):
    """n seeded random scenarios: each side 1-3 presses of 300-4000 ms with gaps 150-1500 ms, B's offset 0-6 s.
    The same (n, seed) always gives the same list: a failure replays exactly."""
    import random
    rnd = random.Random(seed)
    def one():
        v = [rnd.randint(300, 4000)]
        for _ in range(rnd.randint(0, 2)):
            v += [rnd.randint(150, 1500), rnd.randint(300, 4000)]
        return v
    return [(one(), rnd.randint(0, 6000), one()) for _ in range(n)]


def duel_spans(sched, start_ms):
    """The press intervals [(t0, t1), ...] of a schedule that starts at start_ms (a 0 gap joins two presses)."""
    spans, t, i = [], start_ms, 0
    while i < len(sched):
        p0, dur = t, sched[i]
        while i + 2 < len(sched) and sched[i + 1] == 0:   # joined
            dur += sched[i + 2]; i += 2
        spans.append((p0, p0 + dur)); t = p0 + dur
        if i + 1 < len(sched):
            t += sched[i + 1]
        i += 2
    return spans


def duel_overlap(sa, off_ms, sb):
    """Did any press of A overlap any press of B, as sent (B starting off_ms after A)? A collision."""
    return any(a0 < b1 and b0 < a1 for a0, a1 in duel_spans(sa, 0) for b0, b1 in duel_spans(sb, off_ms))


def _duel_verdict(aired, heard, garble_max, overlap, held_never=0):
    """One direction of a duel: aired = the sender's overs (`hw txlast` delta), heard = the calls the receiver's
    BERT heard (tap_rx_calls), garble_max = its longest played-not-decrypted run, overlap = the schedules collided as sent.
    Undecrypted audio outranks everything; a collision explains a miss but never a garble. held_never = the
    sender's presses the BUSY HOLD held and that never keyed (`ptt stats` busy held - keyed-after): the designed refusal, said
    as HELD: not a miss (nothing aired), not hidden inside OK."""
    if garble_max is not None and garble_max >= DUEL_GARBLE_RUN:
        return "GARBLE"
    if held_never > 0 and heard >= aired:
        return "HELD %d" % held_never
    if heard < aired:
        return "MISSED %d/%d%s" % (aired - heard, aired, " (overlap)" if overlap else "")
    if heard > aired:
        return "EXTRA"
    return "OK"


def voice_aired(seq_delta, ptt_keyed):
    """THE VOICE OVERS a sender aired: the ONE rule for _duel, _rekey_pair and _tap_burst. `hw txlast` seq
    counts every over the radio keyed, a background control over (time sync's reply at the asker's end of call, `C` in the timeline)
    too; the presses that keyed (`ptt stats` keyed) bound it. Without it the re-key pair scores a second press that
    never keyed as MISSED (a control over makes seq +2), and the tap burst a control over as a voice over the receiver 'did not hear'."""
    return min(seq_delta, ptt_keyed)


def _tap_verdict(n, d, aired, rx_heard):
    """One tap burst: n presses made, d = `ptt stats` deltas (presses, keyed, lockout, tx-active), aired = the
    sender's `hw txlast` seq delta, rx_heard = the calls the receiver's vbert heard (tap_rx_calls). The FIRST failing stage
    names it."""
    seen, keyed = d[0], d[1]
    if seen < n:
        return "LOST %d/%d" % (seen, n)
    if seen > n:
        return "EXTRA %d/%d" % (seen, n)
    if keyed < seen:
        return "IGNORED"
    if aired < keyed:
        return "NOT AIRED"
    if rx_heard < aired:
        return "RX HEARD %d/%d" % (rx_heard, aired)
    return "OK"


EDGEIN = re.compile(r"edge-in=(\d+)ms")


def _duel(ctx, a, b, sa, off_ms, sb, tag):
    """One TWO-SIDED scenario (duel=): radio a runs sa, radio b runs sb starting off_ms after a's; both stamp
    the pattern and both run the BERT. Scored per radio as sender (overs aired) and as receiver (calls heard, muted, garble and
    its longest run) on deltas (R-M1). -> {"dirs": {"a->b": {...}, "b->a": {...}}, ...} or None (VOID)."""
    st = {}
    for r in (a, b):
        C.B.mon(r, "dmr2 vbert reset", read_secs=6)
        C.B.mon(r, "dmr2 vbert on", read_secs=6)
        rx0, _t, _h = _rekey_rxstate(r)
        st[r] = {"rx0": rx0, "seq0": C.txlast_seq(r), "pt0": PTTSTATS.search(C.B.mon(r, "ptt stats", read_secs=6) or "")}
    t_a = time.time()
    out_a = C.B.mon(a, "ptt sim %s" % " ".join(str(x) for x in sa), read_secs=8) or ""
    time.sleep(max(0.0, t_a + off_ms / 1000.0 - time.time()))
    t_b = time.time()
    out_b = C.B.mon(b, "ptt sim %s" % " ".join(str(x) for x in sb), read_secs=8) or ""
    late = int((t_b - t_a) * 1000) - off_ms              # how late the host started b's schedule (a's echo + a remote host's SSH)
    if "held for" not in out_a or "held for" not in out_b:
        ctx.log("      duel %s: ⛔ a `ptt sim` did not take its schedule — VOID (a: %s | b: %s)"
                % (tag, " ".join(out_a.split())[:80], " ".join(out_b.split())[:80]))
        for r in (a, b):
            C.B.mon(r, "ptt sim 0", read_secs=6)
        return None
    time.sleep(max(0.0, max(t_a + sum(sa) / 1000.0, t_b + sum(sb) / 1000.0) + 4.0 - time.time()))
    fin = {}
    for r in (a, b):
        sh = _show(r)
        seq1 = C.txlast_seq(r)
        pt1 = PTTSTATS.search(C.B.mon(r, "ptt stats", read_secs=6) or "")
        rx1, tl1, _hb1 = _rekey_rxstate(r)
        if sh is None or seq1 is None or st[r]["seq0"] is None or not pt1 or not st[r]["pt0"]:
            ctx.log("      duel %s: ⛔ a counter on %s did not read — VOID" % (tag, r))
            return None
        bh_, bk_ = busy_delta(st[r]["pt0"].string, pt1.string)   # absent on older builds -> 0, 0
        fin[r] = {"show": sh, "aired": seq1 - st[r]["seq0"], "tl": tl1,
                  "busy": [bh_, bk_] if bh_ is not None else [0, 0],
                  "ptt": [int(y) - int(x) for x, y in zip(st[r]["pt0"].groups(), pt1.groups())],
                  "rx": _rekey_delta(st[r]["rx0"], rx1)}
    ov = duel_overlap(sa, off_ms + max(0, late), sb)
    res = {"sa": sa, "off": off_ms, "sb": sb, "late": late, "overlap": ov, "dirs": {}}
    for snd, rcv in ((a, b), (b, a)):
        sh = fin[rcv]["show"]
        heard = tap_rx_calls(sh["overs"], sh["ok"])
        bh, bk = fin[snd]["busy"]
        # the VOICE overs only: `hw txlast` seq counts every over the radio keyed, a background control over
        # (time sync's reply at the asker's end of call, `C` in the timeline) too, which would be scored as a voice
        # over the receiver "missed" (aired 4 = 3 presses + 1 control, heard 3). A voice over is a keyed press.
        av = voice_aired(fin[snd]["aired"], fin[snd]["ptt"][1])
        v = _duel_verdict(av, heard, sh.get("garble_max"), ov, held_never=max(0, bh - bk))
        res["dirs"]["%s->%s" % (snd, rcv)] = {"verdict": v, "aired": av, "aired_all": fin[snd]["aired"], "heard": heard, "sf": sh["sf"],
                                              "ok": sh["ok"], "muted": sh["muted"], "garble": sh.get("garble"),
                                              "garble_max": sh.get("garble_max"), "presses": fin[snd]["ptt"][0],
                                              "keyed": fin[snd]["ptt"][1], "busy_held": bh, "busy_keyed": bk,
                                              "rx": fin[rcv]["rx"]}
        ctx.log("      duel %s %s->%s: %-16s A=[%s] B@%d(+%d late)=[%s]%s · sender pressed +%d keyed +%d (busy held +%d, of them keyed +%d) aired %d · receiver heard %d "
                "sf %d ok %d muted %d garble %s · %s"
                % (tag, snd, rcv, v, ",".join(str(x) for x in sa), off_ms, late, ",".join(str(x) for x in sb),
                   " OVERLAP" if ov else "", fin[snd]["ptt"][0], fin[snd]["ptt"][1], bh, bk, fin[snd]["aired"], heard, sh["sf"], sh["ok"],
                   sh["muted"], ("%d (longest %d)" % (sh["garble"], sh["garble_max"])) if sh.get("garble") is not None else "?",
                   _rekey_fmt(fin[rcv]["rx"]) or "(counters unread)"))
        for sn in sh.get("snaps") or []:                    # why a run reached a superframe
            ctx.log("      duel %s %s->%s: garble-snap %s" % (tag, snd, rcv, sn))
    for r in (a, b):
        ctx.log("      duel %s: %s timeline %s" % (tag, r, " ".join(fin[r]["tl"].split()[-30:]) or "(none)"))
    return res


def _tap_burst(ctx, snd, rcv, sched, tag, lead=None):
    """One tap schedule on the sender's button path (`ptt sim <ms> [<gap> <ms>]...`), scored like _rekey_pair on
    both radios' counters (deltas, R-M1). -> a result dict, or None when the instrument could not run (VOID)."""
    n = taps_presses(sched)
    C.B.mon(rcv, "dmr2 vbert reset", read_secs=6)
    C.B.mon(rcv, "dmr2 vbert on", read_secs=6)
    rx0, _tl0, _hb0 = _rekey_rxstate(rcv)
    ho0 = HOMEOFF.search(C.B.mon(snd, "hop burst", read_secs=6) or "")   # the sender's off-schedule keys
    seq0 = C.txlast_seq(snd)
    st0 = PTTSTATS.search(C.B.mon(snd, "ptt stats", read_secs=6) or "")
    edge = None
    corr = 0
    start_in = None
    if lead is not None:                                 # time the first press <lead> ms before the sender's dwell edge
        # AIMED ON THE SENDER'S OWN HOP, CORRECTED BY MEASUREMENT, STARTED BY THE RADIO'S OWN CLOCK. The radio's console
        # does not answer while its idle dwell hop holds the bus, so a command sent into the first ~400 ms after the hop
        # waits that long (s_f202b CTLa 2026-12-16: every press meant for +50..+103 ms went out 409-416 ms late, 5 of 5;
        # every other one 9-16 ms late, 7 of 7). So the press is SENT TAP_PRESEND_S ahead, while the console answers,
        # and the radio starts it (tap_sim_cmd); the `hop` read that anchors it is redone when it landed just after an
        # edge (its reply may have waited the same way). The run's unheld presses then measure what is left
        # (press_after_hop, tap_aim_error) and every later press is aimed by their median.
        corr = tap_aim_correction(_TAP_AIM)
        dwell_ms = 8000                                  # FH_DWELL_S (mode_dmr.inc.c) — only to pick the NEXT edge if this one is too near
        for _try in (1, 2):
            t0 = time.time()
            m = EDGEIN.search(C.B.mon(snd, "hop", read_secs=6, idle_gap=1.0) or "")
            if not m:
                ctx.log("      taps %s: ⛔ the sender's `hop` printed no edge-in= (FH off, or firmware before it) — VOID" % tag)
                return None
            edge = int(m.group(1))
            if edge <= TAP_EDGE_SETTLED_MS:
                break
            time.sleep(1.0)                              # read just after an edge: read again, clear of the hop
        target = t0 + (edge - lead - corr) / 1000.0
        while target - time.time() < TAP_PRESEND_S + 0.2:
            target += dwell_ms / 1000.0
        time.sleep(target - TAP_PRESEND_S - time.time())
        start_in = int(round((target - time.time()) * 1000))
    out = C.B.mon(snd, tap_sim_cmd(sched, start_in), read_secs=8) or ""
    if "held for" not in out or out.count("then held") != len(sched) // 2 + (start_in is not None):
        ctx.log("      taps %s: ⛔ the sender's `ptt sim` did not take the whole schedule (%d presses; firmware before the tap "
                "schedule?) — VOID: %s" % (tag, len(sched) // 2 + 1, " ".join(out.split())[:160]))
        C.B.mon(snd, "ptt sim 0", read_secs=6)
        return None
    if start_in is not None:
        time.sleep(start_in / 1000.0)                    # the press starts on the radio's clock
    time.sleep(sum(sched) / 1000.0 + 4.0)                # every press + gap, then the last un-key and the receiver's call end
    fin = _show(rcv)
    sen = _show(snd)                                     # txp = what the sender stamped in its LAST over
    tl = C.B.mon(snd, "hw txlast", read_secs=15) or ""   # ONE read: seq, PA-hot and the release point describe one key
    seq1 = C.txlast_seq_of(tl)
    hm_ = C.TXLAST_KEYED.search(tl)
    hot = int(hm_.group(1)) if hm_ else None
    rel = TXREL.search(tl)
    st1 = PTTSTATS.search(C.B.mon(snd, "ptt stats", read_secs=6) or "")
    rx1, tl1, _hb1 = _rekey_rxstate(rcv)
    if fin is None or seq0 is None or seq1 is None or not st0 or not st1:
        ctx.log("      taps %s: ⛔ a counter did not read (receiver vbert %s, txlast %s->%s, ptt stats %s/%s) — VOID"
                % (tag, fin is not None, seq0, seq1, bool(st0), bool(st1)))
        return None
    d = [int(b) - int(a) for a, b in zip(st0.groups(), st1.groups())]
    bh, bk = busy_delta(st0.string, st1.string)          # the BUSY HOLD's own count: did the press wait? (#202)
    aired = voice_aired(seq1 - seq0, d[1])               # the VOICE overs (a control over in the burst is not a press)
    rxd = _rekey_delta(rx0, rx1)                         # deltas, the per-call counters as levels
    ho1 = HOMEOFF.search(C.B.mon(snd, "hop burst", read_secs=6) or "")
    if ho0 and ho1 and int(ho1.group(1)) > int(ho0.group(1)):   # (as _rekey_pair)
        ctx.log("      taps %s: sender home-off-sched +%d (last keyed on %s kHz, the schedule said %s)"
                % (tag, int(ho1.group(1)) - int(ho0.group(1)), ho1.group(2), ho1.group(3)))
    v = _tap_verdict(n, d, aired, tap_rx_calls(fin["overs"], fin["ok"]))
    ons, ons_h, ab_h = tl_onsets(tl1)                    # the receiver's onsets in the timeline it printed after the burst
    after_hop = None
    if lead is not None:                                 # the sender's own timeline (K .. U, its dwell hops) — timed bursts only
        _sc, stl, _shb = _rekey_rxstate(snd)
        ctx.log("      taps %s: sender timeline %s" % (tag, " ".join(stl.split()[-14:]) or "(none)"))
        # WHERE THE FIRST PRESS LANDED against the sender's idle hop: its key is the d[1]-th from last K. K is written
        # after the press waited for the bus (main.c panel poll -> dmr_over), so a one-press burst takes that wait off,
        # from the `hw txlast` read above (it describes the last over: here, the only one). A press the Busy Hold held
        # keyed late, so its K is not the press — it is reported, and never used to correct the aim.
        aimed = (8000 - lead) % 8000
        k_after = press_after_hop(stl, d[1]) if d[1] > 0 else None
        bw = BUSWAIT.search(tl) if n == 1 else None
        if k_after is None:
            ctx.log("      taps %s: aim — no key with an idle hop before it in the sender's timeline (aimed +%d ms after"
                    " the hop, correction %d ms) — the press's place is unread" % (tag, aimed, corr))
        elif bh == 0:
            after_hop = k_after - (int(bw.group(1)) if bw else 0)
            _TAP_AIM.append(tap_aim_error(after_hop, aimed, corr))
            ctx.log("      taps %s: aim — pressed +%d ms after the sender's idle hop (K +%d less %s; aimed +%d, correction"
                    " %d ms; the run's aim error now %d ms from %d unheld presses)"
                    % (tag, after_hop, k_after, ("a bus wait of %s ms" % bw.group(1)) if bw else "no bus wait read",
                       aimed, corr, tap_aim_correction(_TAP_AIM), len(_TAP_AIM)))
        elif bh is None:
            after_hop = k_after
            ctx.log("      taps %s: aim — busy counters unread (firmware before the hold): key +%d ms after the sender's idle"
                    " hop, aimed +%d, correction %d ms — not used for the aim" % (tag, k_after, aimed, corr))
        else:
            after_hop = k_after
            ctx.log("      taps %s: aim — HELD (busy-held +%d): aimed +%d ms after the sender's idle hop (correction %d ms"
                    " from %d unheld presses); its key came +%d ms after the hop, so its press is not read"
                    % (tag, bh, aimed, corr, len(_TAP_AIM), k_after))
    # the LAST over's speech before the release that never matched (positions restart every over)
    relpos = int(rel.group(1)) if (rel and aired) else None
    pre = prerel_loss(relpos, fin["pexp"]) if (relpos is not None and fin.get("pexp")) else None
    ctx.log("      taps %s [%s]: %-13s presses %d: seen +%d keyed +%d ignored (lockout +%d tx-active +%d) · busy-held +%s keyed-after +%s"
            " · aired %d, last PA-hot %s ms"
            " · last over: stamped %s, released at %s, pre-release lost %s · receiver heard %d call(s) sf %d ok %d muted %d garble %s · %s"
            " · onsets %d (dwell hop inside %d, in an aborted one %d)%s · timeline %s"
            % (tag, ",".join(str(x) for x in sched), v, n, d[0], d[1], d[2], d[3], "?" if bh is None else bh,
               "?" if bk is None else bk, aired, hot if hot is not None else "?",
               (sen or {}).get("txp", "?"), relpos if relpos is not None else "?",
               ("%d (%d ms)" % (pre, 20 * pre)) if pre is not None else "?",
               tap_rx_calls(fin["overs"], fin["ok"]), fin["sf"], fin["ok"], fin["muted"], (("%d (longest %d)" % (fin["garble"], fin["garble_max"])) if fin.get("garble") is not None else "?"),
               _rekey_fmt(rxd) or "(counters unread)",
               ons, ons_h, ab_h, ((" · pressed %d ms before the sender's dwell edge (edge-in read %d ms)" % (lead, edge)) if lead <= 4000
                                  else (" · pressed %d ms AFTER the sender's dwell edge (edge-in read %d ms)" % (8000 - lead, edge)))
               if lead is not None else "", " ".join(tl1.split()[-20:]) or "(none)"))
    for sn in fin.get("snaps") or []:                       # why a garbled run reached a superframe
        ctx.log("      taps: garble-snap %s" % sn)
    return {"sched": sched, "verdict": v, "presses": n, "seen": d[0], "keyed": d[1], "lockout": d[2], "txactive": d[3],
            "aired": aired, "pa_hot": hot, "relpos": relpos, "prerel": pre, "txp": (sen or {}).get("txp"), "rx_heard": tap_rx_calls(fin["overs"], fin["ok"]),
            "lead": lead, "onsets": ons, "onsets_h": ons_h, "aborted_h": ab_h, "sf": fin["sf"], "ok": fin["ok"], "muted": fin["muted"],
            "busy_held": bh, "busy_keyed": bk, "rx": rxd, "after_hop": after_hop, "aim_corr": corr}


def _txlog_take(ctx, snd, tag):
    """The sender's TX log (`dmr2 rxcap tx`, armed before the key): dumped to txlog_<tag>.txt, then disarmed.
    -> the aired sub-frames' first 7 bytes, in air order: a reference for any receiver's BER, encrypted or clear."""
    import refber as RB
    dump = C.B.mon(snd, "dmr2 rxcap dump", read_secs=25, idle_gap=6.0) or ""
    C.B.mon(snd, "dmr2 rxcap 0", read_secs=6)
    txt = "\n".join(l for l in dump.splitlines() if l.startswith("RXCAP")) + "\n"
    open(ctx.artifact("txlog_%s.txt" % tag), "w").write(txt)
    fr = RB.parse_rxcap(txt)
    bad = sum(1 for l in txt.splitlines() if RB.RXC.match(l.strip()) and " ev=fe" not in l.lower())   # sub-frame lines only
    if fr and bad:
        ctx.log("    ⛔ txlog %s: %d of %d records are not TX (ev!=fe) — the ring was armed for RX" % (tag, bad, len(fr)))
        return []
    return fr


def _stock_rx_ber(ctx, raw, refs=()):
    """THE STOCK RECEIVER'S OWN BER: every inbound HPI frame the stock SCT handed its MCU, split into 9-byte voice
    sub-frames and scored against the sender's txpat-6 pattern (tools/refber.py, the same matcher/aligner as REF-BER).
    A record holds a whole 34-byte voice frame (sync 3 + len 2 + type + field + 27 AMBE), so nothing is truncated.
    The (type, field, payload-length) histogram is logged so the voice field is identified by the data, not assumed."""
    import iocap_decode as D, refber as RB
    from collections import Counter
    recs, _rs = D.flat_records(open(raw, "rb").read())
    hist, sfs = Counter(), []
    for _n, r in recs:
        tag = r[0]
        if tag & 0x80 or not (6 <= tag <= 0x27) or r[1:4] != b"\x84\xa9\x61":
            continue
        pkt = r[1:1 + tag]
        if len(pkt) < 7:
            continue
        pay = pkt[7:]
        hist[(pkt[5], pkt[6], len(pay))] += 1
        if len(pay) % 9 == 1 and pay[0] in (0x1b, 0x24):
            pay = pay[1:]            # the relayed CHAN_D voice frame (type 0x20 field 0x01): a 0x1b/0x24 marker byte +
                                     #   27 = three 9-byte sub-frames as received (measured on the oracle, encrypted channel)
        if len(pay) >= 9 and len(pay) % 9 == 0:
            sfs.extend(bytes(pay[o:o + 7]) for o in range(0, len(pay), 9))
    ctx.log("  ── stock receiver BER: inbound HPI frames by (type, field, payload bytes): %s"
            % ", ".join("%02x/%02x/%d x%d" % (k[0], k[1], k[2], v) for k, v in hist.most_common(8)))
    if not sfs:
        ctx.log("     ⛔ no inbound voice sub-frames in the stream — nothing to score"); return None
    for n_, kind, ref in refs:
        # an ENCRYPTED over: the relayed frames are ciphertext, so the reference is the SAME step's air (the HackRF's
        # decode of it, or the sender's own TX log, txlog): REF-BER; frames of the other steps simply do not align
        # (counted unaligned, not as bit errors).
        if not ref:
            ctx.log("     STEP %d: no %s reference" % (n_, kind)); continue
        sc = RB.score(sfs, ref)
        ctx.log("     STOCK-RX REF-BER step %d vs %s: aligned %d of %d · carried %s (%d/%d) · all-49 %s"
                % (n_, kind, sc["aligned"], len(sfs), "%.2e" % (sc["cerr"] / sc["cbits"]) if sc["cbits"] else "?",
                   sc["cerr"], sc["cbits"], "%.2e" % (sc["err"] / sc["bits"]) if sc["bits"] else "?"))
    if refs:
        return None
    pats = [RB.vb_pat(p_) for p_ in range(len(sfs) + 3000)]
    sc = RB.score(sfs, pats)
    ctx.log("     STOCK-RX BER vs pattern: %d sub-frames, aligned %d, unaligned %d · carried %s (%d/%d) · all-49 %s"
            % (len(sfs), sc["aligned"], sc["unaligned"], "%.2e" % (sc["cerr"] / sc["cbits"]) if sc["cbits"] else "?",
               sc["cerr"], sc["cbits"], "%.2e" % (sc["err"] / sc["bits"]) if sc["bits"] else "?"))
    top = sorted(range(49), key=lambda p_: -sc["pos"][p_])[:8]
    ctx.log("     per position (top 8): " + "  ".join("%s=%d" % (POS_NAME[p_], sc["pos"][p_]) for p_ in top if sc["pos"][p_]))
    return sc


LINE = re.compile(r"^\s*([\d.]+)\s+\d+\s+(\S+)\s+(.*)$")


def _stock_rx_bins(ctx, raw, steps):
    """Per second of the stream: stock's 0x1B reads (hi byte = its raw RSSI, as our rf.inc.c reads it), 0x1C/0x21, and its
    inbound deliveries; then ONE ROW PER STEP over that step's own window.
    THE CLOCK: the DWT stamp is NOT usable here (the decoder's unwrap can spread a 255 s stream over 740 s). Each STATS
    record carries stock's RTC, which on this radio is UTC Unix seconds, so every record is timed by interpolating its
    position between the STATS records around it, and the host's step times (UTC) index it."""
    import subprocess
    d = subprocess.run(["python3", os.path.join(C.HOME, "iocap_decode.py"), "--flat", raw],
                       capture_output=True, text=True)
    with open(ctx.artifact("stock_rx.txt"), "w") as f:
        f.write((d.stdout or "") + (d.stderr or ""))
    recs, anchors = [], []
    for ln in (d.stdout or "").splitlines():
        m = LINE.match(ln)
        if not m:
            continue
        kind, rest = m.group(2), m.group(3)
        if kind == "STATS":
            r = re.search(r"rtc=(\d+)s", rest)
            if r:
                anchors.append((len(recs), int(r.group(1))))
        recs.append((kind, rest))
    if len(anchors) < 2:
        ctx.log("  ⛔ fewer than 2 STATS/RTC anchors in the stream — no clock; see stock_rx.txt"); return 1

    def t_of(i):
        for (i0, r0), (i1, r1) in zip(anchors, anchors[1:]):
            if i <= i1 or (i1, r1) == anchors[-1]:
                return r0 + (i - i0) * (r1 - r0) / float(max(1, i1 - i0))
        return float(anchors[-1][1])

    ev = []                    # (utc, kind, value)
    for i, (kind, rest) in enumerate(recs):
        if kind == "RF-RD":
            r = re.match(r"reg (1b|1c|21) -> ([0-9a-f]{4})", rest)
            if r:
                ev.append((t_of(i), r.group(1), int(r.group(2), 16)))
        elif kind == "HPI-RX":
            f = re.search(r"field=([0-9a-f]{2})", rest)
            ev.append((t_of(i), "f" + (f.group(1) if f else "??"), 0))

    def summ(lo, hi):
        e = [x for x in ev if lo <= x[0] < hi]
        r = sorted(v >> 8 for t, k, v in e if k == "1b")
        c = [v for t, k, v in e if k == "1c"]
        return {"n1b": len(r), "min": r[0] if r else None, "med": r[len(r) // 2] if r else None, "max": r[-1] if r else None,
                "sync1c": sum(1 for v in c if v != 0x2000), "n1c": len(c),
                "rx": sum(1 for x in e if x[1].startswith("f")), "f01": sum(1 for x in e if x[1] == "f01"),
                "f77": sum(1 for x in e if x[1] == "f77")}

    t0, t1 = int(ev[0][0]), int(ev[-1][0]) + 1
    with open(ctx.artifact("stock_rx_bins.csv"), "w") as f:
        f.write("utc,n_1b,rssi_min,rssi_med,rssi_max,n_1c_not2000,hpi_rx,f01,f77\n")
        for t in range(t0, t1):
            s_ = summ(t, t + 1)
            f.write("%d,%d,%s,%s,%s,%d,%d,%d,%d\n" % (t, s_["n1b"], s_["min"], s_["med"], s_["max"], s_["sync1c"],
                                                     s_["rx"], s_["f01"], s_["f77"]))
    idle = summ(t0, t0 + 20)
    ctx.log("  ── stock receiver, per STEP (UTC window = the key; 0x1B hi byte DECIMAL; 1c!=2000 = reads where 0x1C left idle) ──")
    ctx.log("     idle (first 20 s of stream): 1b n=%d med %s · 1c!=2000 %d/%d · HPI-RX %d"
            % (idle["n1b"], idle["med"], idle["sync1c"], idle["n1c"], idle["rx"]))
    rows = []
    for n, cap, a_, b_, ep in steps:
        if not ep:
            ctx.log("    STEP %d %-12s VOID (no keyed over) — not binned" % (n, cap)); continue
        s_ = summ(a_, b_)
        rows.append((n, cap, s_))
        ctx.log("    STEP %d %-12s 1b n=%4d min/med/max %3s %3s %3s · 1c!=2000 %4d/%4d · HPI-RX %3d v01 %3d f77 %2d  %s"
                % (n, cap, s_["n1b"], s_["min"], s_["med"], s_["max"], s_["sync1c"], s_["n1c"], s_["rx"], s_["f01"], s_["f77"],
                   ("keyed=%sms" % ep[1]) if ep else "(no epilogue)"))
    # relayed = what the sender's epilogues reported (0 when every key refused), not a literal 1
    rel = sum(int(ep[0]) for _n, _c, _a, _b, ep in steps if ep)
    ctx.record(rx_required=False, kind="vbert-stock-rx", relayed=rel, sub_frames=sum(r[2]["f01"] for r in rows),
               steps=[{"n": n, "step": c, **s_} for n, c, s_ in rows])
    return 0


SHOW = re.compile(r"vbert: (on|off) sf=(\d+) ok=(\d+) muted=(\d+) unmatched=(\d+) lost=(\d+) dup=(\d+) reord=(\d+) "
                  r"bitframes=(\d+) biterr=(\d+) overs=(\d+) lock_ms=(\d+) trk=(\d+) pexp=(\d+) khz=(\d+) t=(\d+) txp=(\d+)")
KEYS = ("on", "sf", "ok", "muted", "unmatched", "lost", "dup", "reord", "bitframes", "biterr", "overs", "lock_ms",
        "trk", "pexp", "khz", "t", "txp")
POS = re.compile(r"vbert pos:((?: \d+)+)")
GARBLE = re.compile(r" garble=(\d+) garble-max=(\d+)")   # the undecrypted-audio detector (`dmr2 vbert show`)
GARBLE_SNAP = re.compile(r"vbert garble-snap: ([^\r\n]*)")    # the decrypt state when a run reached a superframe
BURST = re.compile(r"vbert burst:((?: \d+)+)")
SLOT = re.compile(r"vbert slot:((?: \d+){12})")   # per slot in the burst: clean, bit-err, unmatched, muted x 3 (absent on older builds)
POS_NAME = ["b%d.%d" % (i // 8, 7 - i % 8) for i in range(49)]   # byte.bit, byte 0 bit 7 first


def _show(sid):
    t = C.B.mon(sid, "dmr2 vbert show", read_secs=8) or ""
    m = SHOW.search(t)
    if not m:
        return None
    d = {k: (v if k == "on" else int(v)) for k, v in zip(KEYS, m.groups())}
    r = re.search(r" rssi=(\d+)", t)                        # receiver's published 0x1B hi byte (absent on older builds)
    d["rssi"] = int(r.group(1)) if r else None
    p = POS.search(t); b = BURST.search(t)
    d["pos"] = [int(x) for x in p.group(1).split()] if p else []
    d["burst"] = [int(x) for x in b.group(1).split()] if b else []
    sl = SLOT.search(t)
    d["slot"] = [int(x) for x in sl.group(1).split()] if sl else []
    g = GARBLE.search(t)                                    # played while not decrypted (absent on older builds)
    d["garble"], d["garble_max"] = (int(g.group(1)), int(g.group(2))) if g else (None, None)
    d["snaps"] = [" ".join(x.split()) for x in GARBLE_SNAP.findall(t)]   # [] when none (or older firmware)
    return d


GPIOE_ODR, DAC0_DHR = 0x4001180C, 0x40007408      # PE5 = bit 5 of GPIOE ODR; DAC0 12-bit right-aligned holding reg
GPIOA_ODR = 0x4001080C                             # PA7 = bit 7 of GPIOA ODR: the DMR amp gate (mon.h pin_pa7_audio_get)
CLEARRX_RE = re.compile(r"self-decode calls: opens=(\d+) closes=(\d+) up=([01])\s+unanswered-requests=(\d+)\s+call-active=([01])")
CLEARRX_MODE_RE = re.compile(r"Clear RX = (\w+)")   # the receiver's Security > Clear RX setting (`dmr2 clearrx`'s first line)
RW_RE = re.compile(r"([0-9A-Fa-f]{8}): ([0-9A-Fa-f]{8})")
PAHOT_SEQ = re.compile(r"PA hot on the LAST key \(ANY path\): \d+ ms  seq=(\d+)")
DKEYS = re.compile(r"history \(level\+1, oldest first, of (\d+) since boot\)")
PACHECK = False
AMPCHECK = False  # ampcheck=1: the receiver's amp gate PA7 + `dmr2 clearrx` call state at every poll (see the docstring)
KEYAT = []        # keyat=<ms>[,<ms>...]: each over's sender key lands at this offset (ms) from a 30 s key-slot boundary
_keyat_i = [0]    # which keyat offset the next over takes (cycles)
KEYEDGE = []      # keyedge=<ms>[,<ms>...]: each over keyed so the SENDER's next FH dwell edge lands <ms> after its key
_keyedge_i = [0]  # which keyedge offset the next over takes (cycles)


def _edge_key_time(t_send, edge_in_ms, after_ms, lead_s, now, dwell_s=8.0, margin_s=3.0):
    """When to start the over (host time) so the sender's FH dwell edge lands after_ms after its key (keyedge=).
    The edge is anchored on the `hop` command's SEND time (t_send) plus the edge-in= it printed: the radio computes
    edge-in as it handles the command, and the REPLY's arrival is no anchor (a lab-local port's read returns at its 0.4 s
    timeout, which is where a 0.39 s 'clock skew' between two synced radios came from, #201). Edges recur every dwell_s,
    so the key moves on by whole dwells until it is at least margin_s away once the fixed pre-key delays (lead_s) are
    allowed for. Returns the key instant; the caller sleeps until it minus lead_s."""
    t_key = t_send + edge_in_ms / 1000.0 - after_ms / 1000.0
    while t_key - lead_s - now < margin_s:
        t_key += dwell_s
    return t_key
SLOT_S = 30       # = HOP_SLOT_SECONDS (rtc_hop.inc.c): the voice key's slot epoch
DWELL_S = 8       # = FH_ACQ_S with FH_SHORT_N 0 (uniform dwells): voice_key_slot(t) = (dwell t0) / SLOT_S
# both are a GATED mirror (R-S1): check_hop_slot.py fails the build when they drift from rtc_hop.inc.c


def _next_slot_edge(now):
    """The next instant the voice key slot changes: mirrors voice_key_slot() = fh_slot_of(fh_dwell_at(t)) for the uniform
    schedule: slot(t) = (DWELL_S * floor(t / DWELL_S)) // SLOT_S, so it changes at the first DWELL_S multiple at or past a SLOT_S
    multiple, NOT at the SLOT_S multiple itself (a key aimed there never straddles: 12/12 kdamb 0, kdpar 0)."""
    slot = lambda t: (DWELL_S * (int(t) // DWELL_S)) // SLOT_S
    t = (int(now) // DWELL_S + 1) * DWELL_S
    while slot(t) == slot(now):
        t += DWELL_S
    return float(t)
BFH = None        # bfh=<n>: FH arms run burst FH at every <n> bursts (bench override, dropped after the arm); 0 = OFF
NET2 = None       # net2=<kHz>[,<cc>]: the RX radio on ANOTHER channel for the FH arms (each channel its own net)
NET2_CC0 = [None] # its colour code before the run, read once, put back after every FH arm and at the end
CONCEAL = None    # conceal=<0|1>: FH arms force burst-FH concealment off/on (bench override, dropped after the arm)
CLIP = None       # clip=: the sender's real-speech frames (18-hex rxcap records), or None (the BERT pattern)
RXCAP_MODE = "1"  # rxcap=voc: capture the receiver's vocoder input (`dmr2 rxcap voc`) instead of its deliveries
CLIP_N = 256      # the rxcap ring (mode_dmr.inc.c RXCAP_SF)
AMBE_LINE = re.compile(r"AMBE ([0-9A-Fa-f]{14})")


def clip_frames(text):
    """A dsd-fme -Z log -> its first CLIP_N AMBE frames as 18-hex rxcap records: the 14 hex are the 49 info bits MSB-first
    then << 7 (the SCT sub-frame's own bytes 0-6, refber.py), and bytes 7-8 are left 00 (hw txpat 7 keeps the sender's own)."""
    return [m.group(1).lower() + "0000" for m in AMBE_LINE.finditer(text)][:CLIP_N]


def clip_load(ctx, snd):
    """Load CLIP into the sender's rxcap ring, 3 frames a line (the console line is 96 chars); -> True when it reads n back."""
    for i in range(0, len(CLIP), 3):
        r = C.B.mon(snd, "dmr2 rxcap put %d %s" % (i, " ".join(CLIP[i:i + 3])), read_secs=4) or ""
        if "bad frame" in r:
            ctx.log("      clip: %s refused the frame at %d — VOID" % (snd, i)); return False
    r = C.B.mon(snd, "dmr2 rxcap", read_secs=4) or ""
    m = re.search(r"\bn=(\d+)", r)
    if not m or int(m.group(1)) != len(CLIP):
        ctx.log("      clip: %s holds %s frames, not %d — VOID" % (snd, m.group(1) if m else "?", len(CLIP))); return False
    return True


def net2_of(v):
    """net2=<kHz>[,<cc>] (DECIMAL) -> (kHz or None, cc or None): the RX radio's OTHER channel for the FH arms, to
    prove each channel is its own net (the hop sequence is keyed by the channel's frequency + colour code). None = refused: not
    decimal, kHz outside 136000-520000, cc outside 0-15, more than two parts, or neither given."""
    if v is None:
        return None
    p = v.split(",")
    if len(p) > 2:
        return None
    try:
        khz = int(p[0]) if p[0].strip() else None
        cc = int(p[1]) if len(p) == 2 and p[1].strip() else None
    except ValueError:
        return None
    if (khz is not None and not 136000 <= khz <= 520000) or (cc is not None and not 0 <= cc <= 15) or (khz is None and cc is None):
        return None
    return (khz, cc)


def _net2_apply(ctx, freq):
    """net2=: move the RX radio onto its other channel. False = cannot restore -> skip.
    Note: `dmr2 cc <n>` is the menu's setter, a channel field that store-on-change SAVES ~2 s later, so the moved colour
    code is persisted at once (running it after `hop on` does not keep it out of a save). _net2_restore puts it back on the
    normal path; benchctl's teardown (restore_cc, from the value mon() noted before this write) puts it back on every other path."""
    r2, (khz2, cc2) = C.B.RX_ID, NET2
    if cc2 is not None and NET2_CC0[0] is None:
        m = re.search(r"colour code (\d+)", C.B.mon(r2, "dmr2 cc", read_secs=6) or "")
        NET2_CC0[0] = int(m.group(1)) if m else None
        if NET2_CC0[0] is None:
            ctx.log("    ⛔ net2: %s's colour code did not read — it could not be put back; arm skipped" % r2)
            return False
    if khz2:
        C.B.mon(r2, "rf freq %d" % khz2, read_secs=12)
    if cc2 is not None:
        C.B.mon(r2, "dmr2 cc %d" % cc2, read_secs=6)
    ctx.log("    net2: %s on %d kHz / colour code %s, the other radio on %d kHz / %s — ANOTHER NET (expect nothing heard)"
            % (r2, khz2 or freq, cc2 if cc2 is not None else "(its own)", freq,
               NET2_CC0[0] if NET2_CC0[0] is not None else "its own colour code"))
    return True


def _net2_restore(ctx, freq):
    """Put the RX radio back on the run's channel (and colour code) — before any later `hop on` could save the moved one."""
    if not NET2:
        return
    C.B.mon(C.B.RX_ID, "rf freq %d" % freq, read_secs=12)
    if NET2[1] is not None and NET2_CC0[0] is not None:
        C.B.mon(C.B.RX_ID, "dmr2 cc %d" % NET2_CC0[0], read_secs=6)
    ctx.log("    net2: %s back on %d kHz / colour code %s" % (C.B.RX_ID, freq, NET2_CC0[0] if NET2[1] is not None else "(unchanged)"))


def conceal_cmd(v):
    """conceal=<0|1> -> the bench override command for the FH arms (`hop burst conceal on|off`, RAM only: `hop burst
    chan` and every boot drop it); None = not 0 or 1 (the run refuses it)."""
    return {"1": "hop burst conceal on", "0": "hop burst conceal off"}.get(str(v))
SCREEN = False    # screen=1: the receiver's `display text` before / mid / after each over -> screen_<over>.txt
REKEY = []        # rekey=<gap_ms>[,...] (key=button): each over is two presses, the 2nd <gap_ms> after the 1st's release
TAPS = None       # taps=<schedule>[/...] (key=button): a human's tap bursts, one `ptt sim` each (taps_of)
DUEL = None       # duel=<A>@<off>:<B>[/...] + duel_rand=<n>[,<seed>] (key=button): two-sided scenarios (duel_of)
BUSY = None       # busy=<0|1> (with duel=): both radios' busy hold forced off/on (`ptt busy`, back to default after)
NIBGUARD = None   # nibguard=<0|1> (any mode): every arm forces both radios' nibble guard off/on (`dmr2 nibguard`)
TAPS_EDGE = [None]  # taps_edge=<lead_ms>[,...]: each burst pressed <lead> ms before the sender's dwell edge; None = untimed
REKEY_HOLD = None  # rekey_hold=<ms1>[,<ms2>]: the two presses' holds (default secs each); unequal holds tell the overs apart
REKEY_TAPE_ARM_S = 1.5   # rxtape=1 with rekey=: when the receiver's call-2 tape is armed, s after the 1st press is sent
PTTSTATS = re.compile(r"presses=(\d+) keyed=(\d+) ignored: lockout=(\d+) tx-active=(\d+)")
BUSYSTATS = re.compile(r"\| busy: (on|off) held=(\d+) keyed-after=(\d+)")   # `ptt stats`


def busy_delta(s0, s1):
    """The BUSY HOLD's own counts across a run, from two `ptt stats` texts: (presses it held, held presses that keyed
    after), as deltas (R-M1) — the ONE reading for _duel and _tap_burst. (None, None) when either line has no busy
    counters (firmware before the hold): unread, never 0."""
    b0, b1 = BUSYSTATS.search(s0 or ""), BUSYSTATS.search(s1 or "")
    if not (b0 and b1):
        return None, None
    return int(b1.group(2)) - int(b0.group(2)), int(b1.group(3)) - int(b0.group(3))


BUSWAIT = re.compile(r"PTT press -> RF: \d+ ms  = bus-wait (\d+)")   # `hw txlast`: the press's wait for the bus before its K
TLTOK = re.compile(r"(?<![A-Za-z0-9])([A-Za-z])([0-9a-fA-F]*)\+(\d+)")   # a call-timeline entry: kind, value, +ms since the last


def press_after_hop(tl, nth=1):
    """ms from the sender's last idle dwell hop before its nth-from-last key to that key, from its call timeline (`dmr2
    stat`: entries are +ms since the previous one). The hop is H1 — a cold landing on a NEW channel, the one the SCT
    answers with a false 0x0c (#202); H3 (a landing on the channel it is already on) is not one. The key is K, written
    as the over starts, so for a press the Busy Hold did not hold it is the press — unless the over did work first
    (#203), each written before its K: W (it waited W ms for the dwell edge) and/or H4 (it landed the dwell the clock had
    reached before the service did). The press is the first of them: W if there is one, else H4 (written after the
    landing, so it reads a landing's few ms late). None when the timeline holds fewer keys, or no H1 before the one asked
    for (the ring keeps 64 entries)."""
    toks = TLTOK.findall(tl or "")
    t, at = 0, []
    for k, v, dt in toks:
        t += int(dt)
        at.append((k, v, t))
    ks = [i for i, (k, _v, _t) in enumerate(at) if k == "K"]
    if nth < 1 or len(ks) < nth:
        return None
    i = ks[-nth]
    if i > 0 and at[i - 1][0] == "H" and at[i - 1][1] == "4":
        i -= 1
    if i > 0 and at[i - 1][0] == "W":
        i -= 1
    hs = [j for j in range(i) if at[j][0] == "H" and at[j][1] == "1"]
    return at[i][2] - at[hs[-1]][2] if hs else None


def tap_aim_error(after_hop, aimed_after, applied):
    """The aim's own error for one unheld timed press, in ms: where it landed after the hop, less where it was aimed,
    plus the correction that was already applied to it — wrapped into one dwell (-4000 .. 3999), so a press that came
    just BEFORE its hop (after_hop ~7980) reads as early, not as 8 s late."""
    return (after_hop - aimed_after + applied + 4000) % 8000 - 4000


def tap_aim_correction(errs):
    """The correction for the next timed press: the median of the run's measured aim errors (ms), 0 before any."""
    s = sorted(errs)
    return 0 if not s else (s[len(s) // 2] if len(s) % 2 else (s[len(s) // 2 - 1] + s[len(s) // 2]) // 2)


TAP_PRESEND_S = 1.5       # taps_edge=: the press is sent this far ahead of its moment and started by the radio (tap_sim_cmd)
TAP_EDGE_SETTLED_MS = 7300   # taps_edge=: an edge-in= above this was read within ~0.7 s after an edge — read again


def tap_sim_cmd(sched, start_in_ms=None):
    """The `ptt sim` command for a tap schedule. start_in_ms = when its first press starts, on the radio's own clock:
    a 1 ms lead-in press and a gap carry it. The lead-in is never a press: the panel poll takes 3 consecutive pressed
    polls (~30 ms, main.c) before it sees one, and 1 ms holds at most one. So the command can go out while the
    console answers, ahead of a moment it could not reach in time (the first ~400 ms after the radio's own hop)."""
    pre = [] if start_in_ms is None else [1, max(1, int(start_in_ms) - 1)]
    return "ptt sim " + " ".join(str(x) for x in pre + list(sched))


_TAP_AIM = []   # taps_edge=: this run's aim errors (tap_aim_error) from unheld timed presses — reset at every run's start
TXREL = re.compile(r"release: pos=(\d+) backlog=(\d+)")   # `hw txlast`: positions delivered when the un-key began + ring backlog
TXHOLD = re.compile(r"release: pos=\d+ backlog=\d+ hold=(\d+)ms/(\d+)")   # the release hold: ms / deliveries (stock's release -> stop is 75 ms)
KEY = "dmr2"      # key=button: the sender keys the front-panel path (`ptt sim`), not `dmr2 tx` (see the docstring)
TXTAPE = False    # txtape=1: the SENDER's wire across the TX arm -> txtape_<over>.txt + its blob vs the receiver's lead burst
TXTAIL = False    # txtape=tail: the SENDER's wire across the UN-KEY -> txtail_<over>.txt + its last relays vs the receiver's tail
TXCAP = False     # txcap=1: the SENDER logs the sub-frames it AIRS each over (`dmr2 rxcap tx`) -> txlog_<over>.txt
RXFG = False   # rxfg=1: the receiver takes the over in a FOREGROUND `dmr2 rx` listen (hrfsens' path), not the background service


def _pa_sample(sid):
    """(pe5, dac0) from raw memory reads (`rw`, no bus); None for a value the radio did not answer."""
    out = []
    for a in (GPIOE_ODR, DAC0_DHR):
        m = RW_RE.search(C.B.mon(sid, "rw 0x%x" % a, read_secs=4) or "")
        out.append(int(m.group(2), 16) if m and int(m.group(1), 16) == a else None)
    odr, dac = out
    return (None if odr is None else (odr >> 5) & 1), (None if dac is None else dac & 0xFFF)


def _clearrx(sid):
    """(opens, closes, up, unanswered, call_active) from the receiver's `dmr2 clearrx` line; None when it did not print it."""
    m = CLEARRX_RE.search(C.B.mon(sid, "dmr2 clearrx", read_secs=6) or "")
    return tuple(int(x) for x in m.groups()) if m else None


SCREEN_ROW = re.compile(r"^\|(.*)\|\r?$", re.M)   # `display text`: one |...| line per LCD text row (UI_ROWS of them)
SCREEN_BIG = re.compile(r'^\s*big: "([^"]*)"', re.M)   # `display text`: the big 2x frequency (pixels, so printed apart)
# the hop row's INDEX is the firmware's, and the dump SAYS it: `display text` prints "rows: chan=4 call=5 hop=6 ..."
# (ui.inc.c UI_R_*). A build whose main screen has no channel row and call row prints no `rows:` line and its hop row
# IS row 5: the layout of the build that drew it, never a guess.
SCREEN_ROWS = re.compile(r"^\s*rows: chan=\d+ call=\d+ hop=(\d+)", re.M)
SCREEN_HOP_ROW_PRE441 = 5
def _hop_row(dump):
    m = SCREEN_ROWS.search(dump)
    return int(m.group(1)) if m else SCREEN_HOP_ROW_PRE441


def _screen(ctx, sid, path, when):
    """One `display text` snapshot of the radio's glass, appended to path; logs the hop row (UI_R_HOP: on a burst channel
    `Burst E<n> · <bands>` + Ready / `<n> hops/s`, else `Hopping · <bands>` + n/N, mixed case, the dot printed as a
    space) and the hero frequency (pixels, printed as `big: "..."`). Returns the hop row, or None when the read did not answer."""
    t = C.B.mon(sid, "display text", read_secs=8) or ""
    rows = SCREEN_ROW.findall(t)
    with open(path, "a") as f:
        f.write("=== %s (%s) ===\n%s\n" % (when, sid, t.strip()))
    hr = _hop_row(t)
    hop = rows[hr].strip() if len(rows) > hr else None
    big = SCREEN_BIG.search(t)
    ctx.log("      screen %-6s hop row: %s  big: %s" % (when, repr(hop) if hop is not None else "UNREAD",
                                                      repr(big.group(1)) if big else "UNREAD"))
    return hop


def _clearrx_state(sid):
    """(mode, counters) from ONE `dmr2 clearrx` read: mode = the receiver's
    Clear RX setting ("Stock" / "relay"), counters as _clearrx. None where the radio did not print it. Every CLEAR arm reads
    it before and after its over (not only ampcheck=1): with Clear RX = Stock the SCT plays a clear call itself and NO frame
    reaches the MCU, so vbert's frame counts are 0 by design (a run can print "ok 0.00%" for all six clear overs while the
    receiver's self-decode opens/closes count every one, 11/11). An instrument that cannot see a path must
    say so, not score it as dead (R-D6)."""
    t = C.B.mon(sid, "dmr2 clearrx", read_secs=6) or ""
    m, c = CLEARRX_MODE_RE.search(t), CLEARRX_RE.search(t)
    return (m.group(1) if m else None), (tuple(int(x) for x in c.groups()) if c else None)


def _amp_sample(sid):
    """(pa7, sd_up, call_active) mid-call: PA7 from a raw read (`rw`, no bus), the call state from `dmr2 clearrx`.
    A value the radio did not answer is None, never read as "closed"."""
    m = RW_RE.search(C.B.mon(sid, "rw 0x%x" % GPIOA_ODR, read_secs=4) or "")
    pa7 = ((int(m.group(2), 16) >> 7) & 1) if m and int(m.group(1), 16) == GPIOA_ODR else None
    c = _clearrx(sid)
    return pa7, (c[2] if c else None), (c[4] if c else None)


def _own_keys(sid):
    """(PA-hot un-key seq, data overs since boot): the radio's OWN keys, by two independent counters."""
    a = PAHOT_SEQ.search(C.B.mon(sid, "hw txstat", read_secs=8) or "")   # the PA-hot line is txstat's (engine.inc.c)
    b = DKEYS.search(C.B.mon(sid, "ctl", read_secs=8) or "")
    return (int(a.group(1)) if a else None), (int(b.group(1)) if b else None)


def _pa_idle(ctx, sids, secs, tag):
    """The IDLE case: both radios receiving nothing (FH as the arm set it), PE5/DAC0 sampled every 2 s."""
    k0 = {s_: _own_keys(s_) for s_ in sids}
    live, n, t0 = {s_: 0 for s_ in sids}, {s_: 0 for s_ in sids}, time.time()
    while time.time() - t0 < secs:
        for s_ in sids:
            pe5, dac = _pa_sample(s_)
            if pe5 is not None and dac is not None:
                n[s_] += 1
                live[s_] += 1 if (pe5 or dac) else 0
        time.sleep(2.0)
    for s_ in sids:
        k1 = _own_keys(s_)
        ctx.log("    idle %s %s: %d samples, PA live in %d; own keys (PA-hot seq, data overs) %s -> %s"
                % (tag, s_, n[s_], live[s_], k0[s_], k1))


STOCK_REF = set()    # target=oracle ref=hackrf[,txlog]: per-step references (needed for enc=1 ciphertext); see the docstring
STOCK_ENC = False    # target=oracle enc=1: the sender keys ENCRYPTED (~2 ms after a CLEAR call's voice LC stock goes to
                     # PM=0x82 and REJECTS the call (HPL mute + idle re-arm), so its SCT hands the MCU no voice frames;
                     # only an encrypted call is relayed)
STOCK_WAIT_S = 300   # sender=stock: how long each over waits for the key by hand (call-triggered capture)
REF_GAIN = None   # lna=/vga= override the reference capture's gains (the sender's table entry is set at link level;
                  # at Low the HackRF beside a radio CLIPS 32 % on l24/g24)


def _ref_start(ctx, snd, freq, secs, tag):
    """ref=hackrf: start the HackRF capture of the over (oraclecap's run-owned capture, the sender's gains). -> (iq, proc)"""
    import oraclecap as OC, benchlib as BL
    lna, vga = REF_GAIN or BL.gain_for(snd)
    iq = os.path.join(OC.LAB, "captures", "refber_%s.iq" % tag)
    return iq, OC._hackrf_start(ctx, iq, secs, lna, vga, khz=freq)


def _ref_discard(hrf):
    """An UNDECODED _ref_start capture is removed, never left: each is ~8 MB/s x (secs+8), and kept captures fill the
    disk (tens of GB). Kills the capture if it is still running. Never raises."""
    iq, proc = hrf
    try:
        if proc is not None and proc.poll() is None:
            # benchctl.kill_proc: the group AND the capture inside the toolbox container (a group kill of the `toolbox
            # run` client never reaches hackrf_transfer, which keeps the HackRF busy until its own timeout). Killing the
            # group rather than the leader is not enough on its own.
            import benchctl
            benchctl.kill_proc(proc)
    except Exception:
        pass
    try:
        os.remove(iq)
    except OSError:
        pass


def _ref_decode(ctx, iq, proc, tag):
    """Wait for a _ref_start capture, capqual-gate it, dsd-fme -Z it (artifact refdsd_<tag>.txt). -> text or None.
    The IQ is removed on EVERY path (a capture that did not end must not leave its file behind)."""
    import oraclecap as OC
    try:
        proc.wait(timeout=120)
    except Exception:
        ctx.log("      ⛔ ref: HackRF capture did not end"); _ref_discard((iq, proc)); return None
    try:
        if not OC.capqual(ctx, iq):
            ctx.log("      ⛔ ref: capture VOID by capqual (gain/offset/clip) — no reference this over"); return None
        txt = OC._hackrf_decode(ctx, iq)
    finally:
        try:
            os.remove(iq)
        except OSError:
            pass
    open(ctx.artifact("refdsd_%s.txt" % tag), "w").write(txt)
    return txt


def _ref_score(ctx, iq, proc, rxcap_path, tag, pattern):
    """The HackRF's decode of the over is the REFERENCE: capqual-gated, dsd-fme -Z frames, then the receiver's
    rxcap window scored against it (tools/refber.py). pattern=True (txpat 6) adds two cross-checks that prove the
    instrument: the reference vs the known pattern (the HackRF's own errors) and the rxcap vs the pattern (vbert's
    answer for the same window). -> dict or None."""
    import refber as RB
    txt = _ref_decode(ctx, iq, proc, tag)
    if txt is None:
        return None
    dsd = RB.parse_dsd(txt)
    g = RB.golay(dsd)
    ref = RB.ref_frames(dsd)
    rx = RB.parse_rxcap(open(rxcap_path).read()) if rxcap_path and os.path.exists(rxcap_path) else []
    out = {"ref_frames": g[0], "ref_golay_frames": g[1], "ref_golay_bits": g[2], "rx_frames": len(rx)}
    ctx.log("      ref (HackRF dsd-fme): %d AMBE frames, Golay corrections in %d frames (%d bits) — the reference's own channel"
            % g)
    if not ref or not rx:
        ctx.log("      ⛔ ref: %s — no score" % ("no AMBE frames decoded" if not ref else "no rxcap frames")); return out
    s = RB.score(rx, ref)
    out.update(s)
    ctx.log("      REF-BER receiver vs HackRF: %d rxcap frames, aligned %d, unaligned %d · carried %s (%d/%d) · all-49 %s"
            % (len(rx), s["aligned"], s["unaligned"], "%.2e" % (s["cerr"] / s["cbits"]) if s["cbits"] else "?",
               s["cerr"], s["cbits"], "%.2e" % (s["err"] / s["bits"]) if s["bits"] else "?"))
    top = sorted(range(49), key=lambda p_: -s["pos"][p_])[:8]
    ctx.log("      REF-BER per position (top 8): " + "  ".join("%s=%d" % (POS_NAME[p_], s["pos"][p_]) for p_ in top if s["pos"][p_]))
    if pattern:
        pats = [RB.vb_pat(p_) for p_ in range(max(len(ref), len(rx)) + 400)]
        h = RB.score(ref, pats)
        r = RB.score(rx, pats)
        out["ref_vs_pat"], out["rx_vs_pat"] = h, r
        ctx.log("      instrument check (txpat 6): HackRF ref vs pattern carried %s (%d/%d, unaligned %d) · rxcap vs pattern "
                "carried %s (%d/%d) — REF-BER must agree with rxcap-vs-pattern when the reference is clean"
                % ("%.2e" % (h["cerr"] / h["cbits"]) if h["cbits"] else "?", h["cerr"], h["cbits"], h["unaligned"],
                   "%.2e" % (r["cerr"] / r["cbits"]) if r["cbits"] else "?", r["cerr"], r["cbits"]))
    return out


def _stock_tx_ref(ctx, rcv, snd, freq, secs, overs, rxcap_at):
    """The STOCK-SENDER control: `snd` on STOCK firmware, keyed by hand (stock has no console key), into `rcv` on our
    firmware. Nobody knows stock's voice bits in advance, so the HackRF's decode of the same over is the reference
    (ref=hackrf, tools/refber.py) and `rcv`'s raw delivered sub-frames (`dmr2 rxcap`) are scored against it.
    rxcap arms rxcap_at s after the receiver first counts sub-frames (vbert's sf: a real call is arriving)."""
    C.B.mon(rcv, "hop clear", read_secs=8)
    C.B.mon(rcv, "rf freq %d" % freq, read_secs=12)
    C.B.mon(rcv, "ptt enc 0", read_secs=6)
    C.B.mon(rcv, "dmr2 rx d2 plain", read_secs=25, idle_gap=6.0)
    res = []
    for k in range(overs):
        tag = "stock_rx2tx_%d" % (k + 1)
        rxc = ctx.artifact("rxcap_%s.txt" % tag)
        C.B.mon(rcv, "dmr2 vbert reset", read_secs=6)
        C.B.mon(rcv, "dmr2 vbert on", read_secs=6)
        C.B.mon(rcv, "dmr2 rxcap 0", read_secs=6)
        # CALL-TRIGGERED, not a fixed window: the person keying may read the prompt through a relay that lags ~60 s, so
        # a 75 s window starting at the prompt can catch 13 s of one over and none of the next. So the receiver is
        # watched for up to WAIT_S; the HackRF starts the moment it counts sub-frames (its decode only needs to cover
        # the rxcap window, armed rxcap_at s later), so the press can come any time inside WAIT_S.
        ctx.log("")
        ctx.log("  ██  OVER %d/%d: KEY THE STOCK RADIO (the rx radio) — any time in the next %d s; hold PTT ~%d s, talk or count aloud.  ██"
                % (k + 1, overs, STOCK_WAIT_S, secs))
        t0, seen, armed, iq, proc = time.time(), None, False, None, None
        while time.time() - t0 < STOCK_WAIT_S:
            sh = _show(rcv)
            if sh and sh["sf"] > 0 and seen is None:
                seen = time.time(); ctx.log("      receiver counting sub-frames at %.0f s after the prompt" % (seen - t0))
                iq, proc = _ref_start(ctx, snd, freq, rxcap_at + 20, tag)
            if seen and not armed and time.time() - seen >= rxcap_at:
                C.B.mon(rcv, "dmr2 rxcap 1", read_secs=6); armed = True
                ctx.log("      rxcap armed %.0f s into the call" % (time.time() - seen))
            if armed and time.time() - seen >= rxcap_at + 8:
                break                                     # 256 sub-frames = ~5.1 s of voice: the ring is full
            time.sleep(1.0)
        if not seen:
            ctx.log("      ⛔ NO CALL REACHED THE RECEIVER in %d s — was the PTT pressed, and is stock on %d kHz / CC1 / clear?"
                    % (STOCK_WAIT_S, freq))
            continue
        dump = C.B.mon(rcv, "dmr2 rxcap dump", read_secs=25, idle_gap=6.0) or ""
        C.B.mon(rcv, "dmr2 rxcap 0", read_secs=6)
        open(rxc, "w").write("\n".join(l for l in dump.splitlines() if l.startswith("RXCAP")) + "\n")
        ctx.log("      waiting for the release and the end of the HackRF window …")
        r = _ref_score(ctx, iq, proc, rxc, tag, pattern=False)
        if r and r.get("cbits"):
            res.append(r)
        ctx.log("      over %d done — RELEASE PTT now if still keyed" % (k + 1))
    C.B.mon(rcv, "dmr2 vbert off", read_secs=6)
    C.B.mon(rcv, "ptt enc 1", read_secs=6)
    ctx.log("")
    ctx.log("── SUMMARY stock rx -> tx (REF-BER vs HackRF; same instrument as ref=hackrf on our sender) ──")
    for i, r in enumerate(res, 1):
        ctx.log("  over %d: carried %.2e (%d/%d) all-49 %.2e · HackRF Golay frames %d/%d"
                % (i, r["cerr"] / r["cbits"], r["cerr"], r["cbits"], r["err"] / r["bits"], r["ref_golay_frames"], r["ref_frames"]))
    ctx.record(rx_required=True, kind="vbert-stocktx", relayed=len(res), sub_frames=sum(r["aligned"] for r in res),
               rx_answered=bool(res))
    return 0 if res else 1


def _prep(ctx, sids, freq):
    """Both radios into a known DMR state (paircap._service_prep's sequence, for named radios), RX service armed."""
    for sid in sids:
        for c, rs in (("dash off", 8), ("rf full", 25), ("rf freq %d" % freq, 12), ("rf pwr low", 8), ("sct boot 0", 40)):
            C.B.mon(sid, c, read_secs=rs, idle_gap=(30 if c.startswith("sct") else 8))
    for sid in sids:
        C.B.mon(sid, "dmr2 rx d2", read_secs=25, idle_gap=6.0)   # enter + handback -> the background service is armed


def _fh(ctx, sids, on, freq):
    if on:
        digs = {}
        for sid in sids:
            C.B.mon(sid, "plan load stored", read_secs=10)  # the STORED plan (runtime `plan load` keeps a newer live one)
            C.B.mon(sid, "hop on", read_secs=8)
            m = re.search(r"digest=([0-9a-f]+)", C.B.mon(sid, "plan", read_secs=10) or "")
            digs[sid] = m.group(1) if m else None
        ctx.log("    FH on: plan digests %s" % digs)
        if len(set(digs.values())) != 1 or None in digs.values():
            ctx.log("    ⛔ the radios' hop plans DIFFER (or unreadable) — they would hop apart; arm skipped")
            return False
        if BFH:                                             # burst FH on top of the plan (txtransport's override)
            for sid in sids:
                if BFH == "0":                              # bfh=0: burst FH forced OFF, the slow-FH control arm
                    C.B.mon(sid, "hop burst off", read_secs=6)
                else:
                    C.B.mon(sid, "hop burst on", read_secs=6)
                    C.B.mon(sid, "hop burst every %s" % BFH, read_secs=6)
                ctx.log("    %s %s" % (sid, " ".join((C.B.mon(sid, "hop burst", read_secs=6) or "").split())[:160]))
        if NET2 and not _net2_apply(ctx, freq):             # the RX radio on another channel (each channel its own net)
            return False
        if CONCEAL is not None:                             # concealment forced for the arm (the bench override)
            for sid in sids:
                C.B.mon(sid, conceal_cmd(CONCEAL), read_secs=6)
                ctx.log("    %s %s" % (sid, " ".join((C.B.mon(sid, "hop burst", read_secs=6) or "").split())[:160]))
    else:
        for sid in sids:
            if BFH or CONCEAL is not None:
                C.B.mon(sid, "hop burst chan", read_secs=6)  # drop the override: the channel's own Burst FH again (+ conceal)
            C.B.mon(sid, "hop clear", read_secs=8)
            C.B.mon(sid, "rf freq %d" % freq, read_secs=12)
    if NIBGUARD is not None:                                # the nibble guard forced for the arm (every arm)
        want = "dmr2 nibguard %s" % ("on" if NIBGUARD == "1" else "off")
        for sid in sids:
            r = C.B.mon(sid, want, read_secs=6) or ""
            if want not in r:
                ctx.log("    ⛔ %s did not take `%s` (firmware before B1?) — the arm cannot test it" % (sid, want))
                return False
            ctx.log("    %s nibble guard forced %s" % (sid, "on" if NIBGUARD == "1" else "off"))
    return True


def _slotlog(ctx, sid, tag):
    """Which 30 s key slot the radio holds, and the call-start timeline (PI = L00, crypto arm = A1/A2, first
    delivery = D). `dmr2 stat` is a pure memory read, safe mid-over. A crypto arm AFTER the over's one PI resets the
    receiver to its own clock's slot — the whole-over wrong-key suspect."""
    t = C.B.mon(sid, "dmr2 stat", read_secs=10) or ""
    t += C.B.mon(sid, "dmr2 svcprof", read_secs=10) or ""
    # WHY A RECEIVER MUTED: an over muted whole (14517/14517, key slot matching) is not explained by the lines above
    # alone. The decrypt report (`decrypt:` matched/muted/locks/desyncs, `acquire:` pi_anchors/pi_gaveup/first_sync)
    # and the PI report (pi-seeds/pi-blocked) are already in `dmr2 stat`; they are cumulative per arm, so the @15s and
    # end lines of one over give its deltas. Also the receiver's terminator count (lc77 term=), its SCT event histogram
    # and the sender's relay report: for an over-delivered over (junk AFTER the unkey, RSSI at the floor), did a
    # terminator go out, and was it seen?
    for pat in (r"svc-ticks=[^\r\n]*", r"REARM mid-call[^\r\n]*", r"REARM-BY[^\r\n]*",
                r"key-slot:[^\r\n]*", r"decrypt: matched=[^\r\n]*", r"acquire: pi_anchors=[^\r\n]*",
                r"pi-bursts[^\r\n]*", r"lc77-bursts=[^\r\n]*", r"ev-hist:[^\r\n]*", r"nibguard: [^\r\n]*",   # aside=
                r"tx-relay \(last over\)[^\r\n]*", r"call-timeline[^:]*:([^\r\n]*)"):
        m = re.search(pat, t)
        ctx.log("      %s %s: %s" % (tag, sid, (m.group(1) if m.lastindex else m.group(0)).strip() if m else "(no line)"))


TAPE_AFTER_S = 1.5   # the end-of-over wrap tape stops this long after the over's NOMINAL end t0+secs; the real unkey
                     # is ~0.5-1 s later (key entry), so the ring spans it. Waiting for the sender's PROMPT is too late:
                     # it returns ~2.2 s after the unkey, so the ring (2.2 s) begins after it and never shows a loop's onset
QUIET_S = 3.0        # no receiver console traffic from this long before the unkey until the tape stop: the instrument
                     # must not perturb the call end it measures (polling ~1/s across the unkey: 2/2 overs looped, vs 0
                     # of 22 normal ends with a recipe that is quiet there)


def _tape_stop(ctx, rcv, t_ref):
    """Stop the end-of-over WRAP tape TAPE_AFTER_S after t_ref (the over's nominal end, t0 + secs): the ring then
    holds the last ~2.2 s of the receiver's HPI traffic up to that moment, across the real unkey. Logs where it actually
    stopped (a late stop is visible, not silent). The ONE receiver command inside the quiet window."""
    time.sleep(max(0.0, TAPE_AFTER_S - (time.time() - t_ref)))
    C.B.mon(rcv, "sct tape off", read_secs=4)
    ctx.log("      rxtape stopped %.1f s after the over's nominal end" % (time.time() - t_ref))


TAIL_FLAG_SF = 50    # sub-frames past the sender's count (~1 s of voice): 22 normal overs ran +6..+12, 2 tails +498


def _tail(rcv, t_end, limit=30.0):
    """THE TAIL, MEASURED: poll the receiver (pure memory reads) after the sender's unkey until its sub-frame count
    has stopped growing, so an over that keeps 'delivering' after its sender stopped is a named number with a length,
    not something hidden inside `unmatched`. Returns (last show, {"tail_sf", "tail_s"}): sub-frames received after the
    first post-unkey poll, and when the last of them arrived (s after the unkey; None = none arrived)."""
    first = prev = None
    grew_at = None
    while time.time() - t_end < limit:
        s = _show(rcv)
        if s:
            if first is None:
                first = s
            elif s["sf"] > prev["sf"]:
                grew_at = time.time() - t_end
            elif time.time() - t_end >= 3.0:
                prev = s
                break                                     # stable for one poll, and past the normal end
            prev = s
        time.sleep(1.0)
    if prev is None:
        return None, {}
    return prev, {"tail_sf": prev["sf"] - first["sf"], "tail_s": grew_at}


def _echo(fr):
    """IS THE RECEIVER HEARING ITS OWN RE-INJECTS? On two caught tails every SCT delivery (I 20:01, 0x1b..) carried in
    each 9-byte sub-frame the FEC bytes 7-8 of the frame WE re-injected (O 00:01) 10 re-injects earlier on the wire
    (the latest = 1), 28/28 and 27/28, and each re-inject those of the delivery 3 before it: a 12-frame loop through
    the SCT (a period-12 cycle), not a signal. Encryption rewrites only the 49 info bits, so bytes 7-8 survive our
    decrypt and identify the frame. fr = C.hpi_frames(). Returns (lag, hits, of) for the lag (1..40) at which the most
    deliveries match an earlier re-inject, or (None, 0, n) when none do."""
    def tails(v):
        b = bytes.fromhex(v)[1:]
        return tuple(b[k * 9 + 7:k * 9 + 9] for k in range(len(b) // 9))
    seq = [(d, tails(v)) for d, ty, fld, v, _i in fr
           if fld == 0x01 and ((d == "I" and ty == 0x20 and len(v) > 4) or (d == "O" and ty == 0x00))]
    best = (None, 0, sum(1 for d, _ in seq if d == "I"))
    for lag in range(1, 41):    # one radio loops at 10, another at 18 (its ring runs 6 deep)
        hits = of = 0
        for k, (d, t) in enumerate(seq):
            if d != "I" or not t:
                continue
            prev = [tt for dd, tt in seq[:k] if dd == "O"]
            if len(prev) >= lag:
                of += 1
                hits += prev[-lag] == t
        if hits > best[1]:
            best = (lag, hits, of)
    return best


def _tapelog(ctx, sid, path):
    """The receiver's HPI wire (`sct tape`, fill-once, 3000 bytes) from the time-sync reply to the voice onset:
    every frame with its wire time — our arm commands (O) and the SCT's events/LC bursts/deliveries (I)."""
    dump = C.B.mon(sid, "sct tape dump 0 d3000", read_secs=90, idle_gap=8.0) or ""
    open(path, "w").write(dump)
    t = 0
    for ln in dump.replace("\r", "\n").splitlines():
        m = re.match(r"\s*(\d+)\s+(\d+)\s+([OI])\s+[0-9a-fA-F]{2}\s*$", ln)
        if m:
            t += int(m.group(2))
    fr = C.hpi_frames(dump)
    ctx.log("      rxtape %s: %d frames over %.2f s -> %s" % (sid, len(fr), t / 1e6, os.path.basename(path)))
    lag, hits, of = _echo(fr)
    ctx.log("      rxtape echo: %s" % (("%d of %d deliveries carry the FEC of our re-inject %d earlier%s"
                                              % (hits, of, lag, "   ⚠ RE-INJECT LOOP" if of and hits * 2 > of else ""))
                                             if lag else "no delivery matches an earlier re-inject"))
    for _ms, ln in C.tape_frame_lines(dump):              # the ONE formatter (_common)
        ctx.log("        " + ln)


TSA = None   # set per arm by run() when tinysa=1: {"start": Hz, "stop": Hz, "rbw": kHz|"auto", "tag": str}


def _tsa_scan_peak(d, w):
    import tinysa as T
    vals = []
    for ln in T.scan_cmd(d, w["start"], w["stop"]).splitlines():
        try: vals.append(float(ln.split()[0]))
        except (ValueError, IndexError): pass
    return max(vals) if len(vals) >= 16 else None


def _tsa_watch(ctx, w, tx_alive, box):
    """THE TINYSA WATCHES EVERY OVER: an instrument that shares nothing with the radios. One sweep before
    the key (floor), sweeps for the whole over (one peak each) + a screen mid-over, and two sweeps AFTER the unkey that
    must be back at the floor: the independent check that the PA really stopped. Results in box; logged by the caller."""
    import tinysa as T, benchlib as BL
    tp = BL.tinysa_port()
    if not tp:
        box["err"] = "TinySA not enumerated"; return
    d = T.TinySA(tp)
    try:
        d.cmd("pause"); d.cmd("rbw %s" % w["rbw"]); d.cmd("calc off")
        box["pre"] = _tsa_scan_peak(d, w)
        box["ready"] = True
        while not box.get("started"):                         # the caller sets it only once the TX thread is running
            time.sleep(0.05)
        peaks, t0, shot = [], time.time(), False
        while tx_alive():
            pk = _tsa_scan_peak(d, w)
            if pk is not None:
                peaks.append((round(time.time() - t0, 1), pk))
            if not shot and time.time() - t0 > 60:
                n = T.capture_png(d, ctx.artifact("tinysa_%s_mid.png" % w["tag"])); shot = True
                box["shot"] = n
        box["during"] = peaks
        time.sleep(1.5)                                       # past the unkey ramp
        box["post"] = [_tsa_scan_peak(d, w) for _ in range(2)]
        d.cmd("resume")
    except Exception as e:
        box["err"] = repr(e)
    finally:
        d.close()


def _tsa_log(ctx, box, w):
    if box.get("err"):
        ctx.log("      TinySA: ⚠ %s" % box["err"]); return None
    pre, during, post = box.get("pre"), box.get("during") or [], box.get("post") or []
    if pre is None or not during or None in post:
        ctx.log("      TinySA: ⚠ incomplete (pre=%s, %d sweeps, post=%s)" % (pre, len(during), post)); return None
    on = [p for _, p in during if p > pre + 20.0]
    pk = [p for _, p in during]
    ok_off = max(post) < pre + 10.0
    ctx.log("      TinySA %s: pre-key %.1f dBm | over %d sweeps, carrier in %d (peak %.1f..%.1f dBm) | after unkey %s -> %s"
            % (w["tag"], pre, len(during), len(on), min(pk), max(pk), ", ".join("%.1f" % p for p in post),
               "PA OFF (back at floor)" if ok_off else "⛔ CARRIER STILL ON AIR AFTER THE UNKEY"))
    return {"pre": pre, "sweeps": len(during), "on": len(on), "min": min(pk), "max": max(pk), "post": post, "off": ok_off}


def _walk_parse(spec):
    """rxwalk= / rxpre= -> a list of STEPS, each a list of (reg, val) AT1846S writes (HEX): `,` separates steps, `+` joins
    the writes of one step (sent back to back). Pure (--selftest). A field that is not reg:val in hex raises ValueError —
    a half-parsed re-latch (the enable dropped and never raised) would leave the receiver deaf for the over."""
    steps = []
    for st in (x.strip() for x in (spec or "").split(",")):
        if not st:
            continue
        ws = []
        for w in st.split("+"):
            reg, sep, val = w.strip().partition(":")
            if not sep:
                raise ValueError("rxwalk/rxpre: %r is not <reg>:<val>" % w)
            if reg.strip().lower() == "sct":            # one RAW baseband frame (`sct <type> <field bytes>`): type.id.byte...
                try:
                    fr = tuple(int(x, 16) for x in val.strip().split("."))
                except ValueError:
                    raise ValueError("rxwalk/rxpre: %r is not sct:<type>.<id>.<byte>... in hex" % w)
                if not (2 <= len(fr) <= 20 and all(0 <= x <= 0xFF for x in fr)):
                    raise ValueError("rxwalk/rxpre: %r — a frame is 2..20 hex bytes (type, field id, payload)" % w)
                ws.append(("sct", fr))
                continue
            if reg.strip().lower() == "rd":             # a READ, never a write: rd:<reg> = `rf r`, rd:all = `rf page0`
                v = val.strip().lower()
                if v != "all":
                    try:
                        v = int(v, 16)
                    except ValueError:
                        raise ValueError("rxwalk/rxpre: %r is not rd:<reg> in hex, or rd:all" % w)
                    if not 0 <= v <= 0x7F:
                        raise ValueError("rxwalk/rxpre: %r — a register is 0..7F" % w)
                ws.append(("rd", v))
                continue
            r, v = int(reg, 16), int(val, 16)
            if not (0 <= r <= 0x7F and 0 <= v <= 0xFFFF):
                raise ValueError("rxwalk/rxpre: %r out of range (reg 0..7F, value 0..FFFF)" % w)
            ws.append((r, v))
        steps.append(ws)
    return steps


def _pre_for(steps, k):
    """rxpre=: the ONE write step over k (0-based) takes: step k, cycling; [] when rxpre= was not given. Pure (--selftest)."""
    return [steps[k % len(steps)]] if steps else []


def _walk_cmd(w):
    """The monitor command for ONE write of a step: a register write, or (reg == "sct") one raw baseband frame.
    Pure (--selftest). A register write's arguments are HEX with the 0x prefix (R-M5)."""
    if w[0] == "sct":                                   # un-prefixed two-digit hex: 14 bytes must fit the console's line
        return "sct " + " ".join("%02x" % b for b in w[1])
    if w[0] == "rd":                                    # a read: one register, or the whole of bank 0 in one bus hold
        return "rf page0" if w[1] == "all" else "rf r 0x%x" % w[1]
    return "rf wv 0x%x 0x%x" % w


def _walk_name(w):
    """One write, as the log names it."""
    if w[0] == "sct":
        return "sct=" + ".".join("%02x" % b for b in w[1])
    if w[0] == "rd":
        return "rd=all" if w[1] == "all" else "rd=%02x" % w[1]
    return "%02x=%04x" % w


def _walk_read(w, reply):
    """What a READ item returned, as the log carries it: one register -> `r22=b653`; rd:all -> `pg0` and the 128 words of
    bank 0 in register order (`pg0 0000 1846 ...`). None when the reply does not hold exactly that: a short or foreign reply
    is never scored as a read. Pure (--selftest)."""
    if w[1] == "all":
        rows = re.findall(r"^\s*([0-9a-fA-F]{2}):((?: [0-9a-fA-F]{4}){8})\s*$", reply or "", re.M)
        if [int(a, 16) for a, _ in rows] != list(range(0, 0x80, 8)):
            return None
        return "pg0" + "".join(b for _, b in rows).lower()
    m = re.search(r"reg ([0-9a-fA-F]{2}) = ([0-9a-fA-F]{4})", reply or "")
    return "r%02x=%s" % (w[1], m.group(2).lower()) if m and int(m.group(1), 16) == w[1] else None


def _walk_is_relatch(ws):
    """A step with several WRITES re-latches the receiver (3 s settle + a read-back of the word); reads do not count:
    a step of reads only changes nothing and is sampled at once. Pure (--selftest)."""
    return sum(1 for w in ws if w[0] != "rd") > 1


def _relatch_parse(text):
    """The receiver's since-boot same-channel re-latch count, from its `hop burst` since-boot line (` relatch=N`), or None
    when the line is not there (firmware before the adopted re-latch: the over is then simply not annotated). Pure
    (--selftest). The count is since boot: the caller takes the over's DELTA (R-M1). (There is no bench switch: the
    re-latch is unconditional on burst FH.)"""
    m = re.search(r"(?<![-\w])relatch=(\d+)", text or "")
    return int(m.group(1)) if m else None


def _walk_apply(ctx, rcv, ws, tag):
    """One step's writes on the receiver, back to back (`rf wv`: each write read back by the monitor). -> the replies."""
    out = []
    for w in ws:
        raw = C.B.mon(rcv, _walk_cmd(w), read_secs=6) or ""
        if w[0] == "rd":                                # the value itself (or the whole bank) goes to the log
            out.append(_walk_read(w, raw) or "%s NOT READ" % _walk_name(w))
            continue
        reply = " ".join(raw.split())
        out.append(reply[-96:] if w[0] == "sct" else reply[-14:])
    ctx.log("      %s %s  -> %s" % (tag, "+".join(_walk_name(w) for w in ws), " | ".join(out)))
    return out


def _walk_readback(ctx, rcv, tag):
    """The receiver's frequency word as the chip holds it NOW (0x29 high, 0x2A low; 1 LSB = 62.5 Hz). -> int or None."""
    v = []
    for reg in (0x29, 0x2A):
        reply = C.B.mon(rcv, "rf r 0x%x" % reg, read_secs=6) or ""
        m = re.search(r"reg [0-9a-fA-F]{2} = ([0-9a-fA-F]{4})", reply)      # the monitor echoes the register it read
        v.append(int(m.group(1), 16) if m else None)
    word = None if None in v else ((v[0] & 0x3FFF) << 16) | v[1]
    ctx.log("      %s readback: 0x29=%s 0x2A=%s%s" % (tag, *("%04x" % x if x is not None else "?" for x in v),
                                                    "" if word is None else "  -> %d.%04d kHz" % (word // 16, (word % 16) * 625)))
    return word


def _over(ctx, snd, rcv, secs, poll, plain, csv_path, rxcap_path=None, rxcap_at=0, autocap=False, interrupt=0, tsync=0, headkey=0, prectl=None, rxtape=False,
          rxwalk=None, freq=None, on_key=None, screen_path=None, rxpre=None, rxdwell=1.0):
    if tsync:
        # a lost-head trigger, made deterministic: the receiver asks the master for time (its own short over) and the
        # master's reply (a control message) lands on it just before the voice over keys
        ctx.log("      tsync: receiver `rtc sync req`, keying the over %d s later" % tsync)
        C.B.mon(rcv, "rtc sync req", read_secs=6)
        if rxtape:
            C.B.mon(rcv, "sct tape", read_secs=4)   # FILL-ONCE from here: the master's reply -> the voice onset
        time.sleep(tsync)
        _slotlog(ctx, rcv, "pre RX")
    C.B.mon(rcv, "dmr2 vbert reset", read_secs=6)
    C.B.mon(rcv, "dmr2 vbert on", read_secs=6)
    C.B.mon(rcv, "dmr2 vbert autocap %d" % (1 if autocap else 0), read_secs=6)
    rl0 = _relatch_parse(C.B.mon(rcv, "hop burst", read_secs=6))   # the receiver's re-latch count before the over (R-M1)
    if rxcap_path and not rxcap_at and not autocap:
        C.B.mon(rcv, "dmr2 rxcap 1", read_secs=6)
    if TXCAP:
        # armed HERE, before any headkey/prectl/tsync step: arming it straight before the key delays the key ~1 s and
        # turns a headkey late entry into a normal call head (12/12 overs caught the PI; the effect vanished)
        C.B.mon(snd, "dmr2 rxcap tx", read_secs=6)
    if TXTAPE:
        C.B.mon(snd, "sct tape key", read_secs=6)   # fill-once from the TX ARM (tape_trig_fire), so the blob is in it
    if TXTAIL:
        C.B.mon(snd, "sct tape unkey", read_secs=6)  # wrap from here, frozen 400 B after the un-key's leave (tape_note_unkey)
    rows, out = [], {}
    k0 = _own_keys(rcv) if PACHECK else None      # the RECEIVER's own keys before the over
    cr0 = _clearrx(rcv) if AMPCHECK else None     # the receiver's self-decode counters before the over (R-M1: deltas)
    crx0 = _clearrx_state(rcv) if plain else None  # a CLEAR arm: Clear RX mode + self-decode counters before the over
    scr = {"pre": _screen(ctx, rcv, screen_path, "pre")} if screen_path else None   # between calls
    ks0 = _own_keys(snd) if PACHECK else None     # CONTROL: the SENDER's; must advance, or the counter proves nothing
    armed = not (rxcap_path and rxcap_at) or autocap
    seq0 = C.txlast_seq(snd) if KEY == "button" else None   # the key's proof is `hw txlast`'s OWN seq moving
    def _tx():
        if KEY == "button":
            # `ptt sim` answers at once and the over runs in the UI thread: wait the hold out here, so t_end is the unkey
            out["tx"] = C.B.mon(snd, "ptt sim %d" % (secs * 1000), read_secs=8) or ""
            time.sleep(secs + 1.5)
        else:
            out["tx"] = C.B.mon(snd, "dmr2 tx d%d%s" % (secs, " plain" if plain else ""), read_secs=secs + 40, idle_gap=10.0) or ""
        out["t_end"] = time.time()                        # the sender's over ended = the unkey
    th = threading.Thread(target=_tx, daemon=True)
    if prectl is not None:
        # a CONTROL MESSAGE straight before the voice over: a receiver that has just taken a data message can decode
        # the next voice head as CRC-failed data blocks (L48) until a late onset re-arm
        e = C.B.mon(snd, "ctl send 8", read_secs=12, idle_gap=4.0) or ""
        ctx.log("      prectl: sender aired a control message (%s), keying the over %.1f s later"
                % ("OK" if "ok" in e.lower() else "⚠ " + " ".join(e.split())[:60], prectl))
        time.sleep(prectl)
    tsa_box, tsa_th = {}, None
    if TSA:
        tsa_th = threading.Thread(target=_tsa_watch, args=(ctx, TSA, th.is_alive, tsa_box), daemon=True)
        tsa_th.start()
        for _ in range(100):                              # its pre-key floor sweep finishes before the key
            if tsa_box.get("ready") or tsa_box.get("err"): break
            time.sleep(0.2)
    # AIM LAST. An aim that comes FIRST and allows for headkey's 1 s only lets the TinySA's pre-key sweep (up to 20 s)
    # and rxfg's 3 s settle land AFTER t_key, so the key misses the edge it was aimed at. So the variable wait (TSA) is
    # done before the aim, and `lead` is every fixed delay between the aim's sleep and the key.
    lead = (3.0 if RXFG else 0.0) + (1.0 if headkey else 0.0)
    if KEYAT:
        # AIM THE KEY AT A SLOT BOUNDARY: the sender's `dmr2 tx` goes out at the next key-slot edge (_next_slot_edge) + off
        # ms, host UTC (the radios run UTC to within the preflight's 1 s — sweep offsets to cover it). A late joiner's key-down
        # estimate is +-700 ms (v3slot.h), so offsets inside that straddle the boundary — the case the IV's slot bit resolves.
        off = KEYAT[_keyat_i[0] % len(KEYAT)]; _keyat_i[0] += 1
        now = time.time()
        edge = _next_slot_edge(now)
        while edge + off / 1000.0 - lead - now < 3.0:
            edge = _next_slot_edge(edge + 0.5)
        t_key = edge + off / 1000.0
        ctx.log("      keyat: sender keys %+d ms from the slot boundary at %s UTC (waiting %.1f s)"
                % (off, time.strftime("%H:%M:%S", time.gmtime(round(t_key - off / 1000.0))), t_key - lead - now))
        time.sleep(max(0.0, t_key - lead - time.time()))
    elif KEYEDGE:
        # AIM THE KEY AT THE SENDER'S OWN DWELL EDGE: the edge lands <after> ms after the key. Read on the sender's clock
        # (`hop` edge-in=, anchored on the command's send time), so it needs neither the host's UTC nor the preflight's 1 s.
        after = KEYEDGE[_keyedge_i[0] % len(KEYEDGE)]; _keyedge_i[0] += 1
        t_send = time.time()
        m = EDGEIN.search(C.B.mon(snd, "hop", read_secs=6, idle_gap=1.0) or "")
        if not m:
            return {"void": "keyedge: the sender's `hop` printed no edge-in= (FH off, or a firmware before it); the over "
                            "was not keyed"}, None, rows, 0
        t_key = _edge_key_time(t_send, int(m.group(1)), after, lead, time.time())
        ctx.log("      keyedge: sender keys so its dwell edge lands %d ms after the key (edge-in %s ms read; waiting %.1f s)"
                % (after, m.group(1), t_key - lead - time.time()))
        time.sleep(max(0.0, t_key - lead - time.time()))
    lt = None
    if RXFG:                                              # the foreground listen, started before the key
        lt = threading.Thread(target=lambda: C.B.mon(rcv, "dmr2 rx d%d%s" % (secs + 8, " plain" if plain else ""),
                                                     read_secs=secs + 45, idle_gap=12.0), daemon=True)
        lt.start(); time.sleep(3.0)
    if headkey:
        # MISS THE CALL HEAD ON PURPOSE: the receiver keys 3 s of its own and the sender starts 1 s into it, so the
        # receiver hears the over only from ~2 s in, without the voice header and the over's one PI (late entry)
        ctx.log("      headkey: receiver keys 3 s, the sender starts 1 s into it")
        hk = threading.Thread(target=lambda: C.B.mon(rcv, "dmr2 tx d3 plain", read_secs=16, idle_gap=6.0), daemon=True)
        hk.start(); time.sleep(1.0)
    for ws in (rxpre or []):                              # the receiver's state for the WHOLE over, set before the key
        _walk_apply(ctx, rcv, ws, "rxpre")
    # the chip's word is read back only for REGISTER steps (a raw baseband frame changes no AT1846S register)
    pre_regs = any(w[0] not in ("sct", "rd") for ws in (rxpre or []) for w in ws)
    if pre_regs:
        _walk_readback(ctx, rcv, "rxpre")
    pre_read = not pre_regs
    if on_key is not None:
        on_key()                                          # ref=hackrf: the HackRF capture starts here, just before the key
    t0 = time.time()
    th.start()
    tsa_box["started"] = True                             # AFTER start: the watcher loops on th.is_alive()
    if lt is not None:                                    # joined AFTER `started`: joined before it, a
        th.join(timeout=secs + 60); lt.join(timeout=secs + 60)   # tinysa=1 watcher sees a dead TX and sweeps nothing
    if headkey:
        hk.join(timeout=40)                               # ONE user of the receiver's port at a time: polls start after it
    walk = list(rxwalk or [])
    if walk:
        time.sleep(3.0)                                   # let the receiver lock on the call before the first step
    tape_on = False
    while th.is_alive():
        quiet = time.time() - t0 >= secs - QUIET_S       # nothing below may reach the receiver once this is True
        if rxtape and not tsync and not tape_on and not quiet and time.time() - t0 >= secs - 15:
            # END-OF-OVER WIRE, as a WRAP ring stopped just after the sender's unkey (see _tape_stop). A FILL-ONCE tape
            # armed at the 5 s poll after rxcap_at lands 291-299 s in, so whenever it lands after the over has ended it
            # tapes a silent wire (0 frames on 19 of 24 overs), which reads as a broken instrument. A wrap ring armed 15 s
            # early cannot be late; stopping it on the unkey keeps the last ~2.2 s of traffic up to there: the
            # carrier-lost 0x0d on a normal end, the tail's onset on a junk tail.
            C.B.mon(rcv, "sct tape wrap", read_secs=4); tape_on = True
            ctx.log("      rxtape armed (wrap) at %.0f s into the over (end-of-over wire)" % (time.time() - t0))
        if not armed and not quiet and time.time() - t0 >= min(rxcap_at, secs - QUIET_S - 2):
            C.B.mon(rcv, "dmr2 rxcap %s" % RXCAP_MODE, read_secs=6); armed = True   # voc: the vocoder's input
            ctx.log("      rxcap %s armed at %.0f s into the over" % (RXCAP_MODE, time.time() - t0))
        if rxpre and not pre_read and not quiet and armed and time.time() - t0 >= min(rxcap_at, secs - QUIET_S - 2) + 7:
            _walk_readback(ctx, rcv, "rxpre (after the capture window)"); pre_read = True
        if walk and not quiet:
            # rxwalk: one AT1846S write on the RECEIVER per step, mid-call, then two samples of its published 0x1B
            # and the ok count: which register state lets the same signal in. Restored by a retune after the over.
            ws = walk.pop(0)
            multi = _walk_is_relatch(ws)                  # several writes = a re-latch: the call is re-acquired after it
            r = _walk_apply(ctx, rcv, ws, "rxwalk")
            time.sleep(3.0 if multi else 1.0)
            a = _show(rcv); time.sleep(rxdwell); b = _show(rcv)
            if a and b:
                rows.extend([(round(time.time() - t0, 1), a), (round(time.time() - t0, 1), b)])
                s0 = (b["slot"][2] - a["slot"][2]) if len(a.get("slot") or []) == 12 and len(b.get("slot") or []) == 12 else None
                ctx.log("      rxwalk %s  %-14s rssi %s,%s  sf +%d  ok +%d  unmatched +%d  slot-0 unmatched %s  (%.1f s)"
                        % ("+".join(_walk_name(w) for w in ws)[:40], r[-1][:14], a.get("rssi"), b.get("rssi"), b["sf"] - a["sf"],
                           b["ok"] - a["ok"], b["unmatched"] - a["unmatched"], "?" if s0 is None else "+%d" % s0, rxdwell))
            if multi:
                _walk_readback(ctx, rcv, "rxwalk")
            continue
        if quiet or time.time() - t0 >= secs - QUIET_S:
            if tape_on:
                _tape_stop(ctx, rcv, t0 + secs)           # the one command inside the window, timed against t0 (not th)
            th.join(timeout=secs + 60)                    # QUIET across the unkey: nothing sent to the receiver
            break
        th.join(timeout=min(poll, max(0.1, t0 + secs - QUIET_S - time.time())))   # wakes AT the quiet window / unkey
        if not th.is_alive() or time.time() - t0 >= secs - QUIET_S:
            continue
        s = _show(rcv)
        if s:
            if PACHECK:
                s["pe5"], s["dac0"] = _pa_sample(rcv)   # raw reads, no bus
            if AMPCHECK:
                s["pa7"], s["sdup"], s["cact"] = _amp_sample(rcv)   # mid-call: amp gate + the call predicate
            rows.append((round(time.time() - t0, 1), s))
        if interrupt and time.time() - t0 >= interrupt:
            # LATE ENTRY: the receiver keys a 2 s plain over of its own (as a background ACK/reply would) and must
            # rejoin the sender's call already in progress, without its head, and so without the over's one PI
            ctx.log("      interrupt: receiver keys 2 s at %.0f s into the over" % (time.time() - t0))
            C.B.mon(rcv, "dmr2 tx d2 plain", read_secs=14, idle_gap=6.0)
            interrupt = 0
        if len(rows) == 2:
            _slotlog(ctx, rcv, "@%.0fs RX" % (time.time() - t0))
            if scr is not None:
                scr["mid"] = _screen(ctx, rcv, screen_path, "mid")   # the call in progress
    th.join(timeout=60)
    if TXCAP:
        txl = _txlog_take(ctx, snd, os.path.splitext(os.path.basename(csv_path))[0])
        ctx.log("      txcap: %s logged %d aired sub-frames" % (snd, len(txl)))
    if out.get("t_end"):
        ctx.log("      sender's prompt returned %.1f s after the over's nominal end" % (out["t_end"] - t0 - secs))
    if tsa_th is not None:
        tsa_th.join(timeout=60)
        out["tsa"] = _tsa_log(ctx, tsa_box, TSA)
    if rl0 is not None:
        # THE RE-LATCH'S FIRING PROOF, per over: how many deliveries of this over latched the SAME frequency again (the
        # bursts that did not hop). Burst FH: ~a quarter of the bursts (more under Burst 3 / 6); a fixed channel or a clear
        # call: 0, the non-firing case.
        rl1 = _relatch_parse(C.B.mon(rcv, "hop burst", read_secs=6))
        if rl1 is not None:
            out["relatch"] = rl1 - rl0
            ctx.log("      re-latch: +%d same-channel re-latches this over (receiver, since-boot count %d -> %d)" % (out["relatch"], rl0, rl1))
    if (rxwalk or rxpre) and freq:
        r = " ".join((C.B.mon(rcv, "rf freq %d" % freq, read_secs=12) or "").split())
        ctx.log("      rxwalk: receiver re-tuned to restore its RX state -> %s" % r[:60])
    fin, tail = _tail(rcv, out.get("t_end") or time.time())
    if fin:
        fin.update(tail)
    if scr is not None:
        scr["post"] = _screen(ctx, rcv, screen_path, "post")         # after the tail: back between calls
        if fin:
            fin["screen"] = scr
    if plain and fin:                                 # the clear path the receiver actually took (see _clearrx_state)
        crx1 = _clearrx_state(rcv)
        c0, c1 = (crx0 or (None, None))[1], crx1[1]
        fin["clearrx"] = {"mode": crx1[0] or (crx0 or (None,))[0],
                          "opens": (c1[0] - c0[0]) if c0 and c1 else None, "closes": (c1[1] - c0[1]) if c0 and c1 else None}
    sen = _show(snd)                                  # the SENDER's txp = sub-frames it stamped this over
    if fin:
        rows.append((round(time.time() - t0, 1), fin))
    if PACHECK:
        smp = [r for _t, r in rows if r.get("pe5") is not None and r.get("dac0") is not None]
        live = [(t, r["khz"], r["pe5"], r["dac0"]) for t, r in rows if r.get("pe5") or r.get("dac0")]
        k1, ks1 = _own_keys(rcv), _own_keys(snd)
        ctx.log("      control: sender's PA-hot seq %s -> %s (%s)" % (ks0 and ks0[0], ks1 and ks1[0],
                "advanced — the counter sees a key" if ks0 and ks1 and None not in (ks0[0], ks1[0]) and ks1[0] > ks0[0]
                else "⛔ did NOT advance — the receiver's unchanged count proves nothing"))
        ctx.log("      receiver PA during the over: %d samples over %d channel(s), PA live in %d %s; receiver's own keys "
                "(PA-hot seq, data overs) %s -> %s%s"
                % (len(smp), len({r["khz"] for r in smp}), len(live), live[:6], k0, k1,
                   "" if k0 == k1 else "  ⚠ THE RECEIVER KEYED during the over"))
    if AMPCHECK:
        am = [r for _t, r in rows if r.get("pa7") is not None and r.get("cact") is not None]
        cr1 = _clearrx(rcv)
        d = ([b - a for a, b in zip(cr0, cr1)] if cr0 and cr1 else None)
        ctx.log("      receiver mid-call: %d samples — call-active in %d, self-decode up in %d, amp PA7 open in %d; "
                "self-decode opens/closes/unanswered-requests %s (after: up=%s call-active=%s)"
                % (len(am), sum(r["cact"] for r in am), sum(r["sdup"] or 0 for r in am), sum(r["pa7"] for r in am),
                   ("+%d/+%d/+%d" % (d[0], d[1], d[3])) if d else "UNREAD", cr1 and cr1[2], cr1 and cr1[4]))
    _slotlog(ctx, rcv, "end RX")
    _slotlog(ctx, snd, "end TX")
    if rxtape:
        _tapelog(ctx, rcv, csv_path.replace("vbert_", "rxtape_").replace(".csv", ".txt"))
    capt = re.search(r"capt=(\d+)", C.B.mon(rcv, "dmr2 vbert show", read_secs=8) or "")
    if autocap:
        ctx.log("      autocap: %s" % (("FIRED at receiver t=%s ms (tracking lost mid-over)" % capt.group(1))
                                      if capt and capt.group(1) != "0" else "did not fire (tracking never lost)"))
    # A CAPTURE THAT WAS NEVER ARMED IS VOID, NOT A FILE. With rxcap_at= the ring is armed inside the poll loop, at the
    # first pass after that point (in practice 16-21 s into the over, after the first poll), and never once the quiet
    # tail has begun. A 20 s over with rxcap_at=8 therefore ends un-armed, and dumping the receiver's ring anyway writes
    # the PREVIOUS run's 256 frames under this run's name: two probe captures then read to 0.1 dB like an earlier one
    # (R-P1: an instrument that reads the same on both outcomes). Refuse it.
    if rxcap_path and rxcap_at and not armed and not autocap:
        ctx.log("      ⛔ rxcap VOID — the capture was never armed (rxcap_at=%s in a %s s over: the arm point comes after the "
                "first poll, ~16-21 s in, and not in the last %.0f s). No capture file written; use a longer over."
                % (rxcap_at, secs, QUIET_S))
    elif rxcap_path and (not autocap or (capt and capt.group(1) != "0")):
        dump = C.B.mon(rcv, "dmr2 rxcap dump", read_secs=25, idle_gap=6.0) or ""
        C.B.mon(rcv, "dmr2 rxcap 0", read_secs=6)
        open(rxcap_path, "w").write("\n".join(l for l in dump.splitlines() if l.startswith("RXCAP")) + "\n")
    if TXTAPE:
        _txtape_take(ctx, snd, os.path.splitext(os.path.basename(csv_path))[0], rxcap_path)
    if TXTAIL:
        _txtail_take(ctx, snd, os.path.splitext(os.path.basename(csv_path))[0], rxcap_path, rxcap_at)
    with open(csv_path, "w") as f:
        f.write("t_s,khz,sf,ok,muted,unmatched,lost,dup,biterr,rssi,pe5,dac0\n")
        for t, s in rows:
            f.write("%s,%d,%d,%d,%d,%d,%d,%d,%d,%s,%s,%s\n" % (t, s["khz"], s["sf"], s["ok"], s["muted"], s["unmatched"],
                                                               s["lost"], s["dup"], s["biterr"], s.get("rssi"),
                                                               s.get("pe5"), s.get("dac0")))
    m = re.search(r"relayed=(\d+)", out.get("tx", ""))
    # a refused / unkeyed over relayed NOTHING, whatever its epilogue's (stale) relayed= said
    if KEY == "button":                               # no `dmr2 tx` epilogue: the sender's stamped count IS the key proof
        # ...ONLY if this press keyed: a refused press never reaches dmr_over's txp reset, so txp still holds the
        # PREVIOUS over's count and a never-keyed over would be scored "sent N, ok 0 %". `hw txlast`'s seq moves on
        # every key; unchanged (or unreadable) = no key -> 0 = VOID.
        tl = C.B.mon(snd, "hw txlast", read_secs=15) or ""   # ONE read: the seq and the release point describe one key
        seq1 = C.txlast_seq_of(tl)                            # 0 = not keyed since boot; None = unreadable
        keyed = seq0 is not None and seq1 is not None and seq1 != seq0
        txp_b = ((sen or {}).get("txp") or 0) if keyed else 0
        rel = TXREL.search(tl) if keyed else None             # where the release fell in the stamped stream
        if fin is not None and rel:
            fin["relpos"], fin["relbacklog"] = int(rel.group(1)), int(rel.group(2))
            hm = TXHOLD.search(tl)                            # absent on a build without the hold: not printed
            if hm:
                fin["hold_ms"], fin["hold_dlv"] = int(hm.group(1)), int(hm.group(2))
        if not keyed:
            ctx.log("      key=button: `hw txlast` seq %s -> %s — the press did NOT key (VOID, not scored)" % (seq0, seq1))
        return fin, txp_b, rows, txp_b                # 'relayed' = what it stamped; 0 = never keyed -> VOID
    if not C.over_keyed(out.get("tx", "")):
        return fin, (sen or {}).get("txp"), rows, 0
    return fin, (sen or {}).get("txp"), rows, (int(m.group(1)) if m else None)


def _signed(v):
    return "UNREAD" if v is None else "%+d" % v


def _report(ctx, tag, fin, txp, rows):
    if fin and fin.get("void"):                       # the over was refused before it keyed, and says why
        ctx.log("    %s: ⛔ %s" % (tag, fin["void"]))
        return None
    if not fin:
        ctx.log("    %s: ⛔ the receiver's `dmr2 vbert show` did not answer — no result" % tag)
        return None
    ok, bits = fin["ok"], fin["ok"] * 49
    ber = (fin["biterr"] / bits) if bits else None
    pos = fin["pos"] or [0] * 49
    nc = [i for i in range(49) if ok and pos[i] > 0.25 * ok]            # NOT CARRIED (see the module docstring)
    cbits = ok * (49 - len(nc))
    cerr = fin["biterr"] - sum(pos[i] for i in nc)
    cber = (cerr / cbits) if cbits else None
    pct = (100.0 * ok / txp) if txp else None
    crx = fin.get("clearrx") or {}
    if crx.get("mode") == "Stock" and not fin["sf"]:
        ctx.log("    %s: sent %s — Clear RX = Stock on the receiver: the SCT played this clear call itself (self-decode opens "
                "%s closes %s); no frame reaches the MCU, so there is no BER on this path. `dmr2 clearrx relay` on the receiver "
                "measures it." % (tag, txp, _signed(crx.get("opens")), _signed(crx.get("closes"))))
        return {"ber": None, "cber": None, "cerr": 0, "cbits": 0, "nc": [], "ok_pct": None, "lost": 0, "unmatched": 0,
                "dup": 0, "reord": 0, "lock": 0, "txp": txp, "ok": 0, "biterr": 0, "tail": None,
                "sct_played": (crx.get("opens"), crx.get("closes"))}
    ctx.log("    %s: sent %s  recv sf %d  ok %d (%s of sent)  muted %d  unmatched %d  garble %s  lost %d  dup %d  reord %d  "
            "biterr %d / %d bits = BER %s  lock %d ms%s"
            % (tag, txp, fin["sf"], ok, ("%.2f%%" % pct) if pct is not None else "?", fin["muted"], fin["unmatched"],
               (("%d (longest %d)" % (fin["garble"], fin["garble_max"])) if fin.get("garble") is not None else "?"),
               fin["lost"], fin["dup"], fin["reord"], fin["biterr"], bits, ("%.2e" % ber) if ber is not None else "?",
               fin["lock_ms"],
               # where the receiver's tracking ENDED: pexp = the position after the last one it accepted, so
               # txp - pexp sub-frames at the over's END never matched (12 on every button over on an older build)
               ("  end: last position %d of %d (%d never matched)" % (fin["pexp"] - 1, txp, txp - fin["pexp"]))
               if txp and fin.get("pexp") else ""))
    if fin.get("relpos") is not None and fin.get("pexp"):
        # positions are stamped on DELIVERY, so the release point splits the never-matched tail: below it was speech
        # the SCT delivered BEFORE the release (lost speech); above it is what the vocoder encoded after the release
        ctx.log("      release at position %d (relay ring backlog %d): speech before the release NOT received %d sub-frames "
                "(%d ms); after the release %d"
                % (fin["relpos"], fin["relbacklog"], prerel_loss(fin["relpos"], fin["pexp"]), 20 * prerel_loss(fin["relpos"], fin["pexp"]),
                   max(0, txp - max(fin["relpos"], fin["pexp"]))))
        if fin.get("hold_ms") is not None:
            ctx.log("      release hold before the terminator (DMR_UNKEY_RELEASE_HOLD_MS; stock 75 ms): %d ms, %d deliveries taken in"
                    % (fin["hold_ms"], fin["hold_dlv"]))
    if "tail_sf" in fin:
        tsf = (fin["sf"] - txp) if txp else fin["tail_sf"]     # sub-frames past the sender's count (else: since the 1st poll)
        ctx.log("      tail after the unkey: %+d sub-frames past the sender's %s (last arrived %s)%s"
                % (tsf, txp, ("%.1f s after the unkey" % fin["tail_s"]) if fin["tail_s"] is not None else "before the first poll",
                   "   ⚠ JUNK TAIL" if tsf > TAIL_FLAG_SF else ""))
    ctx.log("      CARRIED positions %d of 49: %d bit errors / %d bits = BER %s   NOT carried (>25 %% wrong): %s"
            % (49 - len(nc), cerr, cbits, ("%.2e" % cber) if cber is not None else "?",
               " ".join("%s=%.0f%%" % (POS_NAME[i], 100.0 * pos[i] / ok) for i in nc) or "none"))
    rs = sorted(s["rssi"] for _, s in rows if s.get("rssi") is not None)
    if rs:
        ctx.log("      receiver 0x1B hi (DECIMAL, %d polls): min %d med %d max %d" % (len(rs), rs[0], rs[len(rs) // 2], rs[-1]))
    # worst poll window (deltas between consecutive polls)
    worst = None
    for (t1, a), (t2, b) in zip(rows, rows[1:]):
        dok, dbe = b["ok"] - a["ok"], b["biterr"] - a["biterr"]
        dbad = (b["unmatched"] - a["unmatched"]) + (b["lost"] - a["lost"])
        if dok + dbad > 0:
            w = (dbad + (dbe / 49.0)) / (dok + dbad)
            if worst is None or w > worst[0]:
                worst = (w, t2, dok, dbe, dbad, b["khz"])
    if worst:
        ctx.log("      worst window ending %.0f s (%d kHz): ok +%d, bit errors +%d, unmatched+lost +%d"
                % (worst[1], worst[5], worst[2], worst[3], worst[4]))
    if fin["pos"] and sum(fin["pos"]):
        top = sorted(range(49), key=lambda i: -fin["pos"][i])[:8]
        ctx.log("      bit-position errors (byte.bit, top 8): %s   bytes 0-4 %d · byte 5 %d · byte 6 bit 7 %d"
                % ("  ".join("%s=%d" % (POS_NAME[i], fin["pos"][i]) for i in top if fin["pos"][i]),
                   sum(fin["pos"][:40]), sum(fin["pos"][40:48]), fin["pos"][48]))
    if fin["burst"] and sum(fin["burst"]):
        ctx.log("      error-frame runs 1,2,3,4,5-8,9-16,17-32,>32: %s" % " ".join(str(x) for x in fin["burst"]))
    # WHERE IN THE BURST: a burst-FH hop damages the burst's first half and the concealment checks slot 0
    if len(fin.get("slot") or []) == 12 and sum(fin["slot"]):
        sl = fin["slot"]; parts = []
        for i in range(3):
            c, e, u, m = sl[4 * i:4 * i + 4]; n = c + e + u + m
            parts.append("slot %d: clean %d · bit-err %d · unmatched %d · muted %d (%s not clean)"
                         % (i, c, e, u, m, ("%.1f%%" % (100.0 * (e + u + m) / n)) if n else "?"))
        ctx.log("      by slot in the burst (position %% 3): " + " | ".join(parts))
    chans = {}
    for (t1, a), (t2, b) in zip(rows, rows[1:]):
        c = chans.setdefault(b["khz"], [0, 0, 0])
        c[0] += b["ok"] - a["ok"]; c[1] += b["biterr"] - a["biterr"]; c[2] += (b["lost"] - a["lost"]) + (b["unmatched"] - a["unmatched"])
    if len(chans) > 2:
        bad = sorted(chans.items(), key=lambda kv: -(kv[1][2] + kv[1][1] / 49.0) / max(1, kv[1][0] + kv[1][2]))[:5]
        ctx.log("      channels seen %d; worst 5 (kHz: ok/biterr/lost+unmatched): %s"
                % (len(chans), "  ".join("%d: %d/%d/%d" % (k, *v) for k, v in bad)))
    return {"ber": ber, "cber": cber, "cerr": cerr, "cbits": cbits, "nc": [POS_NAME[i] for i in nc], "ok_pct": pct, "lost": fin["lost"], "unmatched": fin["unmatched"], "dup": fin["dup"],
            "reord": fin["reord"], "lock": fin["lock_ms"], "txp": txp, "pexp": fin.get("pexp"), "ok": ok, "biterr": fin["biterr"],
            "tail": (fin["sf"] - txp) if txp else None}


def run(ctx, args):
    global REF_GAIN
    arms  = [a.strip() for a in args.get("arms", "clear-fixed,enc-fixed,clear-fh,enc-fh,clear-fixed").split(",") if a.strip()]
    secs  = max(10, min(int(args.get("secs", "290")), C.B.PA_INTERLOCK_S - 5))   # from the interlock, not a literal
    overs = max(1, int(args.get("overs", "1")))
    poll  = max(2, int(args.get("poll", "5")))
    freq  = int(args.get("freq", "440000"))
    txpat = args.get("txpat", "6")
    dmode = DIR_ALIASES.get(args.get("dir", "both"), args.get("dir", "both"))
    rxr, txr = C.B.RX_ID, C.B.TX_ID                    # the RX-role and TX-role radios (benchlib roles)
    if dmode == "matrix" and (args.get("target") or "net2" in args):
        ctx.log("dir=matrix drives every member: target= (one radio on stock) and net2= (the RX radio on another net) are "
                "pair modes"); return 1
    caps  = [c.strip() for c in args.get("txapc", "link").split(",") if c.strip()]
    # rxwalk=<reg>:<val>,... (HEX): mid-over AT1846S writes on the RECEIVER, one per step; see _over.
    try:
        rxwalk = _walk_parse(args.get("rxwalk", "")); rxpre = _walk_parse(args.get("rxpre", ""))   # `+` joins one step's writes
        rxdwell = float(args.get("rxdwell", "1"))
    except ValueError as e:
        ctx.log("%s" % e); return 1
    if args.get("target"):
        if args["target"] not in ("rx", "oracle"):
            ctx.log("target= must be rx (the rx radio on stock; the tx radio sends) or oracle (the lab's stock oracle; the rx radio sends)"); return 1
        global STOCK_ENC, STOCK_REF
        STOCK_ENC = args.get("enc", "0") not in ("0", "")
        STOCK_REF = {r for r in args.get("ref", "").split(",") if r}
        if STOCK_REF - {"hackrf", "txlog"}:
            ctx.log("ref= takes hackrf, txlog or hackrf,txlog"); return 1
        REF_GAIN = (args["lna"], args["vga"]) if "lna" in args and "vga" in args else None
        if args["target"] == "oracle":                   # the stock ORACLE receives the RX-role radio's txpat-6 over
            fl = [int(x) for x in args.get("freqs", "").split(",") if x.strip()]
            osnd = txr if args.get("from") == "tx" else rxr   # from=tx: the TX-role radio sends instead (the oracle's own control)
            return _stock_rx_steps(ctx, osnd, freq, secs, caps, max(5, int(args.get("gap", "15"))), int(args.get("arm", "60")),
                                   fl or None, stream_target=None)
        if args.get("sender") == "stock":                # the RX-role radio on stock is the SENDER (keyed by hand)
            REF_GAIN = (args["lna"], args["vga"]) if "lna" in args and "vga" in args else None
            return _stock_tx_ref(ctx, txr, rxr, freq, max(10, min(secs, 60)), overs, int(args.get("rxcap_at", "8")))
        fl = [int(x) for x in args.get("freqs", "").split(",") if x.strip()]   # DECIMAL kHz, like freq=
        return _stock_rx_steps(ctx, txr, freq, secs, caps, max(5, int(args.get("gap", "15"))), int(args.get("arm", "60")), fl or None)
    try:
        mem = members_of(args.get("members")) if dmode == "matrix" else None
    except C.B.BenchError as e:
        ctx.log("%s" % e); return 1
    mem = mem or C.members()
    dirs = _dirs(dmode, rxr, txr, members=mem)
    if not dirs:
        ctx.log("dir= must be both, rx2tx, tx2rx or matrix (or the older c2d / d2c)"); return 1
    for a in arms:
        if a not in ("clear-fixed", "enc-fixed", "clear-fh", "enc-fh"):
            ctx.log("unknown arm %r" % a); return 1
    sids = tuple(mem) if dmode == "matrix" else (C.B.TX_ID, C.B.RX_ID)
    global PACHECK, AMPCHECK, RXFG, TXCAP, TXTAPE, TXTAIL, KEYAT, KEYEDGE, KEY, BFH, SCREEN, REKEY, REKEY_HOLD, CONCEAL, NET2, TAPS, TAPS_EDGE, DUEL, BUSY, NIBGUARD
    if "net2" in args:
        NET2 = net2_of(args["net2"])
        if NET2 is None:
            ctx.log("net2=%s — <kHz>[,<colour code>] DECIMAL (136000-520000, 0-15), e.g. net2=433000 or net2=440000,2" % args["net2"])
            return 1
    BFH = args.get("bfh") or None
    CONCEAL = args.get("conceal")
    if CONCEAL is not None and conceal_cmd(CONCEAL) is None:
        ctx.log("conceal= must be 0 or 1 (burst-FH concealment off / on for the FH arms)"); return 1
    global CLIP, RXCAP_MODE
    RXCAP_MODE = "voc" if args.get("rxcap") == "voc" else "1"
    CLIP = None
    if args.get("clip"):
        if RXCAP_MODE != "voc" or not args.get("rxcap_at"):
            ctx.log("clip= needs rxcap=voc and rxcap_at=<s> (the sender's clip shares the ring the TX log would overwrite)"); return 1
        try:
            CLIP = clip_frames(open(os.path.expanduser(args["clip"])).read())
        except OSError as e:
            ctx.log("clip=: %s" % e); return 1
        if len(CLIP) < 50:
            ctx.log("clip=: only %d AMBE frames in %s" % (len(CLIP), args["clip"])); return 1
        ctx.log("clip: %d real-speech AMBE frames from %s (looped by the sender, `hw txpat 7`)" % (len(CLIP), args["clip"]))
    NIBGUARD = args.get("nibguard")
    if NIBGUARD is not None and NIBGUARD not in ("0", "1"):
        ctx.log("nibguard= must be 0 or 1 (the nibble guard off / on for every arm)"); return 1
    if args.get("clpark") is not None:   # retired with Hopping > Carrier Park (#70, 2026-12-14): refused, never ignored
        ctx.log("clpark= is retired: the firmware no longer has a carrier-lost park (`hop burst clpark` is gone); "
                "a burst-FH receiver follows a fade for 2 s"); return 1
    if BFH and BFH not in ("0", "1", "2", "3", "6"):
        ctx.log("bfh= must be 1, 2, 3 or 6 (the Burst FH Every values)"); return 1
    if BFH and not any(a == "enc-fh" for a in arms):
        ctx.log("  ⚠ bfh=%s: burst FH needs the ENCRYPTED v3 call — only an enc-fh arm runs it (clear-fh shows it set, not running)" % BFH)
    SCREEN = args.get("screen", "0") not in ("0", "")
    KEY = args.get("key", "dmr2")
    if KEY not in ("dmr2", "button"):
        ctx.log("key= must be dmr2 or button"); return 1
    REKEY = [int(x) for x in args.get("rekey", "").split(",") if x.strip()]
    if REKEY and KEY != "button":
        ctx.log("  ⛔ rekey= drives the BUTTON path's second press — it needs key=button"); return 1
    TAPS = None
    TAPS_EDGE = [None]
    del _TAP_AIM[:]                                      # this run's aim is measured afresh (tap_aim_correction)
    if "taps_edge" in args:                              # time each burst against the sender's dwell edge
        try:
            TAPS_EDGE = [int(x) for x in args["taps_edge"].split(",") if x.strip()]
        except ValueError:
            TAPS_EDGE = []
        # up to 7990: a lead past the next edge rolls to the following one (the wait loop adds a dwell), so 7950 =
        # pressed 50 ms AFTER an edge: the receiver's own idle retune (a false carrier) just before the call's onset
        if not TAPS_EDGE or "taps" not in args or not all(0 <= x <= 7990 for x in TAPS_EDGE):
            ctx.log("  ⛔ taps_edge=<lead_ms>[,...] needs taps= and each lead 0 .. 7990 ms (DECIMAL; > the dwell's half = after the "
                    "edge: 7950 = 50 ms after)"); return 1
    if "taps" in args:                                   # a human on the button (the docstring)
        TAPS = taps_of(args["taps"])
        if not TAPS or KEY != "button" or REKEY:
            ctx.log("  ⛔ taps=<ms>,<gap>,<ms>...[/...] needs key=button and no rekey=; presses %d ms .. the PA interlock, gaps 0 or "
                    "%d ms .. 60 s, at most %d presses (odd count of numbers)" % (TAPS_MIN_MS, TAPS_MIN_MS, TAPS_MAX_PRESSES))
            return 1
    DUEL = None
    if "duel" in args or "duel_rand" in args:            # the two-sided torture mode (the docstring)
        DUEL = duel_of(args["duel"]) if "duel" in args else []
        if "duel_rand" in args:
            try:
                nr = [int(x) for x in args["duel_rand"].split(",")]
                DUEL = (DUEL or []) + duel_rand_of(nr[0], nr[1] if len(nr) > 1 else 1) if 0 < nr[0] <= 200 else None
            except (ValueError, IndexError):
                DUEL = None
        BUSY = args.get("busy")
        if BUSY is not None and BUSY not in ("0", "1"):
            DUEL = None

        if not DUEL or KEY != "button" or REKEY or TAPS:
            ctx.log("  ⛔ duel=<A>@<off>:<B>[/...] / duel_rand=<n>[,<seed>] need key=button and neither rekey= nor taps=; each side a "
                    "taps= schedule, off 0 .. 60000 ms, n 1 .. 200; busy= 0 or 1"); return 1
    REKEY_HOLD = None
    if "rekey_hold" in args:
        hv = [int(x) for x in args["rekey_hold"].split(",") if x.strip()]
        hv = (hv * 2)[:2] if len(hv) == 1 else hv
        if not REKEY or len(hv) != 2 or not all(500 <= h <= (C.B.PA_INTERLOCK_S - 5) * 1000 for h in hv):
            ctx.log("  ⛔ rekey_hold=<ms1>[,<ms2>] needs rekey= and each hold in 500 ms .. the PA interlock"); return 1
        REKEY_HOLD = tuple(hv)
    if KEY == "button" and any(a.startswith("clear") for a in arms):
        ctx.log("  ⛔ key=button cannot force a clear arm (the button follows the radio's encryption setting) — use enc arms")
        return 1
    PACHECK = args.get("pacheck", "0") not in ("0", "")
    AMPCHECK = args.get("ampcheck", "0") not in ("0", "")
    TXCAP = args.get("txcap", "0") not in ("0", "")
    TXTAIL = args.get("txtape", "0") == "tail"
    TXTAPE = args.get("txtape", "0") not in ("0", "", "tail")
    KEYAT = [int(x) for x in args.get("keyat", "").split(",") if x.strip()]
    KEYEDGE = [int(x) for x in args.get("keyedge", "").split(",") if x.strip()]
    _keyedge_i[0] = 0
    if KEYEDGE and (KEYAT or not all(0 <= x <= 60000 for x in KEYEDGE)):
        ctx.log("  ⛔ keyedge=<ms>[,...] takes 0 .. 60000 ms (DECIMAL) and cannot be combined with keyat= (two aims for one key)")
        return 1
    RXFG = args.get("rxfg", "0") not in ("0", "")
    ref = args.get("ref", "") == "hackrf"
    REF_GAIN = (args["lna"], args["vga"]) if "lna" in args and "vga" in args else None
    if ref and secs > 60:
        ctx.log("ref=hackrf: secs must be <= 60 (the IQ is 8 MB/s)"); return 1
    if RXFG and args.get("headkey", "0") not in ("0", ""):
        # both are a command on the RECEIVER's console across the key (`dmr2 rx` foreground vs headkey's `dmr2 tx d3`):
        # the second one waits behind the first, so neither measures what it says. One user of a port at a time.
        ctx.log("rxfg=1 and headkey=1 both hold the receiver's console across the key — run them separately"); return 1
    ctx.log("=== vbert: arms %s · dir %s · %d × %d s per arm+direction · poll %d s · txpat %s ===" % (arms, dmode, overs, secs, poll, txpat))
    if dmode == "matrix":
        ctx.log("  matrix: %d members (%s), %d directions: %s" % (len(sids), ", ".join("%s=%s" % (C.member_tag(x), x) for x in sids),
                                                                 len(dirs), " ".join(C.dir_label(a_, b_) for a_, b_ in dirs)))
    if any(a.startswith("enc") for a in arms):
        for sid in sids:
            m = re.search(r"LIVE:.*?\benc=(\w+)", C.B.mon(sid, "cfg show", read_secs=8) or "")
            if not m or m.group(1) != "AES":
                ctx.log("  ⛔ %s is not provisioned for AES (enc=%s) — encrypted arms would read garbage for the wrong reason"
                        % (sid, m.group(1) if m else "?")); return 1
    _prep(ctx, sids, freq)
    if SCREEN:
        for sid in sids:
            C.B.mon(sid, "dash on", read_secs=6)      # the glass must paint to be read (the prep paused it)
    results = []
    rekey_results = []      # rekey= pairs
    tap_results = []        # taps= bursts
    duel_results = []       # duel= scenarios
    g_relayed_total[0] = 0
    for ai, arm in enumerate(arms, 1):   # ai: an arm can repeat (enc-fixed x5); artifacts must not overwrite
        plain, fh = arm.startswith("clear"), arm.endswith("fh")
        global TSA
        if args.get("tinysa", "0") not in ("0", ""):
            # fixed: the channel, 1 kHz RBW · fh: the whole UHF hop range (2000 x 40 kHz), RBW auto — presence only
            TSA = ({"start": 400000000, "stop": 480000000, "rbw": "auto", "tag": arm} if fh else
                   {"start": freq * 1000 - 30000, "stop": freq * 1000 + 30000, "rbw": "1", "tag": arm})
        ctx.log("")
        ctx.log("── ARM %s ──" % arm)
        # Note: `hop on` SAVES THE RADIO'S CONFIG TO FLASH (enc included): run while a clear arm has `ptt enc 0` live, it
        # leaves the radio persisted enc=CLEAR. So every arm puts the provisioned AES state back BEFORE touching FH, and
        # only then switches the arm's encryption.
        for sid in sids:
            C.B.mon(sid, "ptt enc 1", read_secs=6)
        if not _fh(ctx, sids, fh, freq):
            continue
        for sid in sids:
            C.B.mon(sid, "ptt enc %d" % (0 if plain else 1), read_secs=6)
        if PACHECK:
            _pa_idle(ctx, sids, int(args.get("pa_idle", "30")), arm)
        if DUEL:                                            # the two-sided scenarios replace the direction loop
            capped = []
            try:
                for sid in sids:                            # BOTH radios send: both stamp the pattern, both at the run's cap
                    C.B.mon(sid, "hw txpat 6", read_secs=6)
                    if BUSY is not None:                    # the busy hold forced for the run
                        r = C.B.mon(sid, "ptt busy %s" % ("on" if BUSY == "1" else "off"), read_secs=6) or ""
                        if ("ptt busy " + ("on" if BUSY == "1" else "off")) not in r:
                            ctx.log("    ⛔ %s did not take `ptt busy` (firmware before B1?) — the run cannot test it" % sid)
                            return 1
                        ctx.log("    %s busy hold forced %s" % (sid, "on" if BUSY == "1" else "off"))
                    ok_, cap = C.txapc_cap(ctx, caps[0], sid)   # LINK-AFTER-HOP: _fh() above has set what this arm transmits on
                    if not ok_:
                        return 1
                    if cap:
                        capped.append(sid)
                for si, (sa, off, sb) in enumerate(DUEL):
                    for a_, b_ in dirs:                     # dir=both: each radio takes the A role in turn
                        for k in range(overs):
                            dr = _duel(ctx, a_, b_, sa, off, sb, "%s s%d A=%s #%d" % (arm, si + 1, a_, k + 1))
                            if dr:
                                duel_results.append((arm, si, a_, dr))
            finally:
                for sid in sids:
                    C.B.mon(sid, "hw txpat 0", read_secs=6)
                    if BUSY is not None:
                        C.B.mon(sid, "ptt busy default", read_secs=6)   # back to the radio's own setting
                for sid in capped:
                    C.txapc_restore(ctx, sid)
        for snd, rcv, capv in (() if DUEL else ((s_, r_, c_) for s_, r_ in dirs for c_ in caps)):   # one over per cap per direction
            tag_dir = "%s->%s%s" % (snd, rcv, "" if len(caps) == 1 else " @%s" % capv)
            ok_, cap = C.txapc_cap(ctx, capv, snd)    # LINK-AFTER-HOP: _fh() above has set what this arm transmits on
            if not ok_:
                return 1
            if CLIP and not clip_load(ctx, snd):              # the real-speech clip, reloaded for every over
                return 1
            C.B.mon(snd, "hw txpat %s" % ("7" if CLIP else txpat), read_secs=6)
            if TAPS:                                        # the tap bursts replace the scored over
                try:
                    for si, sched in enumerate(TAPS):
                        for lead in TAPS_EDGE:
                            for k in range(overs):
                                tr = _tap_burst(ctx, snd, rcv, sched, "%s %s s%d #%d%s" % (arm, tag_dir, si + 1, k + 1,
                                                "" if lead is None else " edge-%d" % lead), lead)
                                if tr:
                                    tap_results.append((arm, C.dir_label(snd, rcv), si, tr))
                finally:
                    C.B.mon(snd, "hw txpat 0", read_secs=6)
                    if cap:
                        C.txapc_restore(ctx, snd)
                continue
            if REKEY:                                       # the quick re-key replaces the scored over
                try:
                    for gap in REKEY:
                        for k in range(overs):
                            rkc = ctx.artifact("rxcap_rekey_a%d_%s_%s_g%d_%d.txt" % (ai, arm, C.dir_label(snd, rcv),
                                                                                     gap, k + 1)) \
                                if args.get("rxcap", "0") not in ("0", "") else None
                            rkt = ctx.artifact("rxtape_rekey_a%d_%s_%s_g%d_%d.txt" % (ai, arm, C.dir_label(snd, rcv),
                                                                                      gap, k + 1)) \
                                if args.get("rxtape", "0") not in ("0", "") else None
                            rr = _rekey_pair(ctx, snd, rcv, secs, gap, "%s %s pair %d" % (arm, tag_dir, k + 1),
                                             REKEY_HOLD, rkc, trace=("fh" in arm and BFH != "0"), rxtape_path=rkt)
                            if rr:
                                rekey_results.append((arm, C.dir_label(snd, rcv), rr))
                finally:
                    C.B.mon(snd, "hw txpat 0", read_secs=6)
                    if cap:
                        C.txapc_restore(ctx, snd)
                continue
            try:
                for k in range(overs):
                    csv = ctx.artifact("vbert_a%d_%s_%s_%d.csv" % (ai, arm, C.dir_label(snd, rcv), k + 1))
                    rxc = ctx.artifact("rxcap_a%d_%s_%s_%d.txt" % (ai, arm, C.dir_label(snd, rcv), k + 1)) \
                        if args.get("rxcap", "0") not in ("0", "") or ref else None
                    rtag = "a%d_%s_%s_%d" % (ai, arm, C.dir_label(snd, rcv), k + 1)
                    hrf = {}
                    def _key(): hrf["iq"], hrf["p"] = _ref_start(ctx, snd, freq, secs + 15, rtag)
                    fin, txp, rows, relayed = _over(ctx, snd, rcv, secs, poll, plain, csv, rxc, int(args.get("rxcap_at", "0")),
                                                    args.get("autocap", "0") not in ("0", ""), int(args.get("interrupt", "0")),
                                                    int(args.get("tsync", "0")), args.get("headkey", "0") not in ("0", ""),
                                                    float(args["prectl"]) if "prectl" in args else None,
                                                    args.get("rxtape", "0") not in ("0", ""), rxwalk, freq,
                                                    on_key=_key if ref else None,
                                                    screen_path=ctx.artifact("screen_%s.txt" % rtag) if SCREEN else None,
                                                    rxpre=_pre_for(rxpre, k), rxdwell=rxdwell)
                    try:
                        g_relayed_total[0] += int(relayed or 0)   # the keyed overs, for record()'s proof the TX keyed
                    except (TypeError, ValueError):
                        pass
                    r = _report(ctx, "%s %s over %d (relayed %s)" % (arm, tag_dir, k + 1, relayed), fin, txp, rows)
                    if not relayed:   # the over never keyed: VOID, not a result
                        ctx.log("    %s %s over %d: VOID — the sender's over refused or never keyed" % (arm, tag_dir, k + 1))
                        r = None
                    if ref and hrf.get("p"):
                        rr = _ref_score(ctx, hrf["iq"], hrf["p"], rxc, rtag, pattern=(txpat == "6" and plain))
                        if r is not None:
                            r["ref"] = rr
                    if r:
                        results.append((arm, C.dir_label(snd, rcv), r))
            finally:
                C.B.mon(snd, "hw txpat 0", read_secs=6)
                if cap:
                    C.txapc_restore(ctx, snd)
        if NET2 and fh:
            _net2_restore(ctx, freq)                         # before the next arm's `hop on` could save it
    for sid in sids:
        C.B.mon(sid, "dmr2 vbert off", read_secs=6)
        if BFH:
            C.B.mon(sid, "hop burst chan", read_secs=6)   # the override never outlives the run
        if NIBGUARD is not None:
            C.B.mon(sid, "dmr2 nibguard default", read_secs=6)   # ...nor does the nibble guard's
        C.B.mon(sid, "ptt enc 1", read_secs=6)       # the provisioned state (radios persist DMR + AES)
        m = re.search(r"FLASH:.*?\benc=(\w+)", C.B.mon(sid, "cfg show", read_secs=8) or "")
        if not m or m.group(1) != "AES":
            ctx.log("  ⛔ %s PERSISTED enc=%s after the run — restore with `voice enc on ; cfg save`"
                    % (sid, m.group(1) if m else "?"))

    ctx.log("")
    if DUEL:
        ctx.log("── DUEL SUMMARY (per scenario, per direction — garble = a played-not-decrypted run >= %d) ──" % DUEL_GARBLE_RUN)
        allv = []
        for si, (sa, off, sb) in enumerate(DUEL):
            for arm_ in arms:
                rows = {}
                for a_, s_, A, r in duel_results:
                    if a_ == arm_ and s_ == si:
                        for dname, dv in r["dirs"].items():
                            rows.setdefault(dname, []).append(dv["verdict"]); allv.append(dv["verdict"])
                for dname, vs in sorted(rows.items()):
                    ctx.log("  %-8s s%d A=[%s] B@%d=[%s] %s: %s" % (arm_, si + 1, ",".join(str(x) for x in sa), off,
                            ",".join(str(x) for x in sb), dname,
                            "  ".join("%s %d/%d" % (v, vs.count(v), len(vs)) for v in sorted(set(vs)))))
        kinds = [v.split(" ")[0] for v in allv]
        ctx.log("  ALL: %d direction(s) scored — %s" % (len(allv), "  ".join("%s %d" % (k, kinds.count(k)) for k in sorted(set(kinds)))))
        ctx.record(rx_required=True, kind="vbert-duel", relayed=sum(d["aired"] for _a, _s, _A, r in duel_results for d in r["dirs"].values()),
                   scenarios=[{"arm": a, "sched_i": s_, "a": A, **{k: v for k, v in r.items()}} for a, s_, A, r in duel_results])
        return 0 if duel_results else 1
    if TAPS:
        ctx.log("── TAPS SUMMARY (verdict counts per arm, direction and schedule — presses as the reader sees them) ──")
        for arm_, dr in sorted({(a_, d_) for a_, d_, _s, _r in tap_results}, key=lambda x: (arms.index(x[0]), x[1])):
            for si, sched in enumerate(TAPS):
              for lead in sorted({r["lead"] for a_, d_, s_, r in tap_results if a_ == arm_ and d_ == dr and s_ == si},
                                 key=lambda x: -1 if x is None else x):
                rs = [r for a_, d_, s_, r in tap_results if a_ == arm_ and d_ == dr and s_ == si and r["lead"] == lead]
                vs = [r["verdict"] for r in rs]
                if vs:
                    ctx.log("  %-10s %s s%d [%s]%s (%d press%s): %s · receiver ok %s · last over pre-release lost %s · onsets with a "
                            "dwell hop %d/%d" % (
                        arm_, dr, si + 1, ",".join(str(x) for x in sched), "" if lead is None else " edge-%d ms" % lead,
                        taps_presses(sched), "" if taps_presses(sched) == 1 else "es",
                        "  ".join("%s %d/%d" % (v, vs.count(v), len(vs)) for v in sorted(set(vs))),
                        "/".join(str(r["ok"]) for r in rs), "/".join("?" if r["prerel"] is None else str(r["prerel"]) for r in rs),
                        sum(r["onsets_h"] for r in rs), sum(r["onsets"] for r in rs)))
        ctx.record(rx_required=True, kind="vbert-taps", relayed=sum(r["aired"] for _a, _d, _s, r in tap_results),
                   bursts=[{"arm": a, "dir": d_, "sched_i": s_, **r} for a, d_, s_, r in tap_results])
        return 0 if tap_results else 1
    if REKEY:
        ctx.log("── REKEY SUMMARY (verdict counts per direction and gap; holds %s ms) ──"
                % ("%d + %d" % REKEY_HOLD if REKEY_HOLD else "%d each" % (secs * 1000)))
        for arm_, dr in sorted({(a_, d_) for a_, d_, _r in rekey_results}, key=lambda x: (arms.index(x[0]), x[1])):
            for gap in REKEY:                               # per ARM too: a sweep pooled across arms mixes enc-fixed with enc-fh
                rs = [r for a_, d_, r in rekey_results if a_ == arm_ and d_ == dr and r["gap"] == gap]
                vs = [r["verdict"] for r in rs]
                if vs:
                    odd = ["pair %d %s (receiver got over(s) %s)" % (i + 1, r["verdict"],
                                                                    ",".join(r["which"]) if r["which"] else "unknown")
                           for i, r in enumerate(rs) if r["verdict"] != "BOTH"]
                    ctx.log("  %-10s %s gap %5d ms: %s%s" % (arm_, dr, gap, "  ".join("%s %d/%d" % (v, vs.count(v), len(vs))
                                                                         for v in sorted(set(vs))),
                                                       ("   — " + "; ".join(odd)) if odd else ""))
        ctx.record(rx_required=True, kind="vbert-rekey", relayed=sum(r["per"] * r["keyed"] for _a, _d, r in rekey_results),
                   pairs=[{"arm": a, "dir": d_, **r} for a, d_, r in rekey_results])
        return 0 if rekey_results else 1
    ctx.log("── SUMMARY (per arm and direction; BER over accepted frames; ok%% of frames SENT) ──")
    for arm, d, r in results:
        if r.get("sct_played"):
            o, c = r["sct_played"]
            ctx.log("  %-12s %s  SCT-played (receiver Clear RX = Stock): self-decode opens %s closes %s — no relay, no BER"
                    % (arm, d, _signed(o), _signed(c)))
            continue
        ctx.log("  %-12s %s  ok %6s  BER carried %9s (all 49: %9s)  lost %5d  unmatched %5d  dup %d  reord %d  lock %d ms  not-carried %s"
                % (arm, d, ("%.2f%%" % r["ok_pct"]) if r["ok_pct"] is not None else "?",
                   ("%.2e" % r["cber"]) if r["cber"] is not None else "?",
                   ("%.2e" % r["ber"]) if r["ber"] is not None else "?", r["lost"], r["unmatched"], r["dup"], r["reord"],
                   r["lock"], ",".join(r["nc"]) or "-"))
    for fh in ("fixed", "fh"):
        for d in dict.fromkeys(dd for _a, dd, _r in results):     # every direction that ran, in run order
            cl = [r for a, dd, r in results if a == "clear-" + fh and dd == d and r["ber"] is not None]
            en = [r for a, dd, r in results if a == "enc-" + fh and dd == d and r["ber"] is not None]
            if cl and en:
                bc = sum(x["cerr"] for x in cl) / max(1, sum(x["cbits"] for x in cl))
                be = sum(x["cerr"] for x in en) / max(1, sum(x["cbits"] for x in en))
                ctx.log("  enc − clear carried BER (%s, %s): %.2e − %.2e = %+.2e   (crypto must add ≈ 0)" % (fh, d, be, bc, be - bc))
    # the RELAYED count that happened, not a literal 1: benchctl's record() reads it as the proof the TX keyed
    ctx.record(rx_required=True, kind="vbert", relayed=g_relayed_total[0], sub_frames=sum(r["ok"] for _a, _d, r in results), rx_answered=bool(results))
    return 0 if results else 1


def _selftest():
    """R-C3: the end-of-over instruments on a FAKE receiver and a fake clock, each case also run against the
    mutant it replaces, which must FAIL. (1) _tail must follow a junk tail to its end and give its length: a single
    read straight after the unkey (mutant A) sees nothing, one read 2 s later (mutant B) cannot say how
    long it lasted. (2) a normal end must NOT be flagged. (3) _tape_stop must stop the ring TAPE_AFTER_S after the
    unkey however late it is called. (4) the end-of-over tape must be a WRAP ring (a fill-once tape records silence)."""
    clk = {"t": 1000.0}
    sent = []

    class FakeTime:
        def time(self): return clk["t"]
        def sleep(self, s): clk["t"] += max(0.0, s)

    def scenario(rate, until):
        """the receiver's sf: txp + 6 at the unkey (t=1000), then `rate` sub-frames/s until `until` s after it."""
        def mon(sid, cmd, **kw):
            sent.append((round(clk["t"] - 1000.0, 2), cmd))
            clk["t"] += 0.3                                         # every console round trip costs time
            dt = min(max(0.0, clk["t"] - 1000.0), until)
            sf = 14505 + 6 + int(rate * dt)
            return ("vbert: on sf=%d ok=14502 muted=0 unmatched=%d lost=0 dup=0 reord=0 bitframes=1 biterr=1 overs=1 "
                    "lock_ms=5 trk=1 pexp=1 khz=440000 t=1 txp=0" % (sf, sf - 14502))
        return mon

    class FakeB:
        mon = None
    real_time, real_B = time, C.B
    g = globals()
    g["time"] = FakeTime(); C.B = FakeB()
    logs = []

    class Ctx:
        def log(self, m): logs.append(m)

    def tail_with(fn, rate, until):
        clk["t"] = 1000.0; FakeB.mon = staticmethod(scenario(rate, until))
        fin, tail = fn("rx", 1000.0)
        fin.update(tail)
        logs[:] = []
        _report(Ctx(), "case", fin, 14505, [])
        line = [l for l in logs if "tail after the unkey" in l]
        return fin, (line[0] if line else "")

    def mut_first_poll(rcv, t_end):              # A: one read straight after the unkey
        s = _show(rcv); return s, {"tail_sf": 0, "tail_s": None}

    def mut_old_2s(rcv, t_end):                  # B: the old `time.sleep(2.0); fin = _show(rcv)`
        time.sleep(2.0); s = _show(rcv); return s, {"tail_sf": 0, "tail_s": None}

    bad = 0
    def check(name, cond, mutants):
        nonlocal bad
        caught = [m for m, mc in mutants if not mc]
        ok = cond and len(caught) == len(mutants)
        print("  %-52s %s%s" % (name, "ok" if cond else "*** WRONG ***",
                                "" if len(caught) == len(mutants) else "  *** mutant(s) NOT caught: %s" %
                                ", ".join(m for m, mc in mutants if mc)))
        bad += 0 if ok else 1

    def junk_ok(fn):
        fin, line = tail_with(fn, 50.0, 10.0)
        return "JUNK TAIL" in line and fin.get("tail_s") is not None and 9.0 <= fin["tail_s"] <= 12.0
    check("junk tail (50 sf/s for 10 s): flagged, length ~10 s", junk_ok(_tail),
          [("A first-poll", junk_ok(mut_first_poll)), ("B old 2 s read", junk_ok(mut_old_2s))])

    def normal_ok(fn):
        fin, line = tail_with(fn, 0.0, 0.0)
        return line != "" and "JUNK" not in line and fin["sf"] - 14505 == 6
    check("normal end (+6): reported, NOT flagged", normal_ok(_tail), [])

    def stop_at(fn_late):
        clk["t"] = 1000.0 + fn_late; sent[:] = []; FakeB.mon = staticmethod(scenario(0.0, 0.0))
        _tape_stop(Ctx(), "rx", 1000.0)
        offs = [t for t, c in sent if c == "sct tape off"]
        return bool(offs) and offs[0] >= TAPE_AFTER_S - 1e-6 and (offs[0] <= TAPE_AFTER_S + 0.01 or fn_late > TAPE_AFTER_S)
    check("tape stops TAPE_AFTER_S after the unkey (called 0.2 s late)", stop_at(0.2), [])
    check("tape stop called 4 s late: stops at once, never before", stop_at(4.0), [])

    def frames(loop):
        """a synthetic tape: re-inject k = (delivery k-3 decrypted); delivery k = (re-inject k-9) when looping."""
        import random
        rnd = random.Random(7); D, R, fr = [], [], []
        for k in range(40):
            fresh = bytes(rnd.randrange(256) for _ in range(27))
            src = R[k - 9] if loop and k >= 9 else fresh
            d = bytes((x ^ rnd.randrange(256)) if (i % 9) < 6 else x for i, x in enumerate(src))   # info bits change
            r = bytes((x ^ rnd.randrange(256)) if (i % 9) < 6 else x for i, x in enumerate(D[k - 3])) if k >= 3 else bytes(rnd.randrange(256) for _ in range(27))
            R.append(r); fr.append(("O", 0x00, 0x01, ("1b" + r.hex()), 2 * k))
            D.append(d); fr.append(("I", 0x20, 0x01, ("1b" + d.hex()), 2 * k + 1))
        return fr
    lp = _echo(frames(True)); nl = _echo(frames(False))
    check("echo: the loop is found at wire lag 10 (a captured run)", lp[0] == 10 and lp[1] == lp[2] > 20, [])
    check("echo: fresh deliveries match no re-inject", nl[1] == 0, [])

    # the PA sampler: PE5 decoded from GPIOE ODR bit 5, DAC0 from its 12 bits, and a reply that is not the address
    # asked for (a stale/other line) must read as UNANSWERED, never as "PA off". Mutant: bit 4 instead of bit 5.
    def pa_mon(odr, dac, echo_ok=True):
        def mon(sid, cmd, **kw):
            a = int(cmd.split()[1], 16)
            v = odr if a == GPIOE_ODR else dac
            return "%08X: %08X\n" % (a if echo_ok else a + 4, v)
        return mon
    C.B.mon = pa_mon(0x0000800B, 0)                   # stock RX-audio state (PE3 only) — PA off
    check("pa: stock RX state 0x800b -> PE5 0, DAC0 0", _pa_sample("x") == (0, 0), [])
    C.B.mon = pa_mon(0x0000802B, 0x3B)                # PE5 high + APC 0x3b — PA live
    check("pa: PE5 set + APC -> live", _pa_sample("x") == (1, 0x3B), [])
    C.B.mon = pa_mon(0x00000010, 0)                   # PE4 only: a bit-4 mutant would call this live
    check("pa: PE4 alone is NOT PE5 (bit-4 mutant fails here)", _pa_sample("x")[0] == 0, [])
    C.B.mon = pa_mon(0x0000802B, 0x3B, echo_ok=False)
    check("pa: a reply for another address -> unanswered, not 'off'", _pa_sample("x") == (None, None), [])
    mut = lambda odr: (odr >> 4) & 1
    check("pa: the bit-4 mutant DOES misread PE4 (the case above can fail)", mut(0x10) == 1, [])

    # the amp sampler: PA7 = GPIOA ODR bit 7 (bit 6 is NOT it), the call state from `dmr2 clearrx`'s own format,
    # and an unanswered read is None (never "closed"). The format half is pinned against mode_dmr.inc.c's puts_ calls.
    CRX = "Clear RX = Stock  encryption=off  wanted=self-decode  armed=self-decode\n  self-decode calls: opens=%d closes=%d up=%d  unanswered-requests=%d  call-active=%d\n"
    def amp_mon(odr, crx, echo_ok=True):
        def mon(sid, cmd, **kw):
            if cmd.startswith("rw "):
                a = int(cmd.split()[1], 16)
                return "%08X: %08X\n" % (a if echo_ok else a + 4, odr)
            return crx
        return mon
    C.B.mon = amp_mon(0x00000080, CRX % (3, 2, 1, 40, 1))
    check("amp: PA7 set + a self-decoded call up -> (1, 1, 1)", _amp_sample("x") == (1, 1, 1), [])
    C.B.mon = amp_mon(0x00000040, CRX % (3, 3, 0, 40, 0))
    check("amp: PA6 alone is NOT PA7 (bit-6 mutant fails here) and the idle state parses", _amp_sample("x") == (0, 0, 0), [])
    C.B.mon = amp_mon(0x00000080, "dmr2: unknown\n", echo_ok=False)
    check("amp: an unanswered read and a missing clearrx line -> None, not 'closed'", _amp_sample("x") == (None, None, None), [])
    C.B.mon = amp_mon(0, CRX % (7, 5, 0, 1234, 1))
    check("amp: the counters parse in order (opens, closes, up, unanswered, call-active)", _clearrx("x") == (7, 5, 0, 1234, 1), [])
    mdr = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "firmware", "monitor", "src", "radio", "mode_dmr.inc.c")).read()
    # a CLEAR over on a Clear RX = Stock receiver is SCT-played (no frames by design), never "ok 0.00%"; the
    # same 0 frames on a RELAY receiver stays a real 0 % (the failure it is). And the mode parses from the firmware's line.
    C.B.mon = amp_mon(0, CRX % (12, 11, 0, 0, 0))
    check("clearrx: mode + counters from one read", _clearrx_state("x") == ("Stock", (12, 11, 0, 0, 0)), [])
    class _Q:
        def log(self, *_a): pass
    fin0 = {"ok": 0, "biterr": 0, "pos": [0] * 49, "burst": [0] * 8, "sf": 0, "muted": 0, "unmatched": 0, "lost": 0,
            "dup": 0, "reord": 0, "lock_ms": 0}
    r_st = _report(_Q(), "t", dict(fin0, clearrx={"mode": "Stock", "opens": 1, "closes": 1}), 3015, [])
    check("clearrx: Stock + 0 frames -> SCT-played, no ok%", bool(r_st) and r_st.get("sct_played") == (1, 1)
          and r_st["ok_pct"] is None, [])
    r_rl = _report(_Q(), "t", dict(fin0, clearrx={"mode": "relay", "opens": 0, "closes": 0}), 3015, [])
    r_sf = _report(_Q(), "t", dict(fin0, sf=40, ok=30, clearrx={"mode": "Stock", "opens": 1, "closes": 1}), 3015, [])
    check("clearrx: Stock but frames DID reach the MCU -> scored as frames", bool(r_sf) and not r_sf.get("sct_played")
          and r_sf["ok_pct"] is not None and r_sf["ok_pct"] > 0, [])
    check("clearrx: relay + 0 frames stays a real 0 %", bool(r_rl) and not r_rl.get("sct_played") and r_rl["ok_pct"] == 0.0, [])
    # `display text` -> the hop row (UI_R_HOP), CRLF or LF; an unanswered read -> None; and the firmware still prints
    # the |...| frame the regex reads (the dump is the contract, R-S1 in both directions)
    import tempfile
    _fd, _sp = tempfile.mkstemp(); os.close(_fd)
    def scr_mon(row5, eol="\r\n", hop=6):
        rows = ["|%s|" % (" " * 26)] * 16
        rows[hop] = "|%-26s|" % row5
        rows[5 if hop == 6 else 6] = "|%-26s|" % " CC 1  TS 1  TG 9"      # the OTHER candidate row must not be what is read
        tail = ['  banner: ""'] + (["  rows: chan=4 call=5 hop=6 sec=7 band=9"] if hop == 6 else [])
        return lambda _sid, _cmd, **_k: eol.join(["--- LCD as the operator sees it ---"] + rows + tail)
    C.B.mon = scr_mon(" BURST E1 UHF       READY")
    check("screen: CRLF dump -> the hop row the dump names", _screen(_Q(), "x", _sp, "t") == "BURST E1 UHF       READY", [])
    C.B.mon = scr_mon(" BURST E1 UHF       READY", hop=5)
    check("screen: an older dump (no rows: line) -> row 5", _screen(_Q(), "x", _sp, "t") == "BURST E1 UHF       READY", [])
    C.B.mon = scr_mon(" BURST E1 U+V   17 HOPS/S", "\n")
    check("screen: LF dump -> the hop row", _screen(_Q(), "x", _sp, "t") == "BURST E1 U+V   17 HOPS/S", [])
    C.B.mon = lambda *_a, **_k: ""
    check("screen: unanswered -> None", _screen(_Q(), "x", _sp, "t") is None, [])
    os.unlink(_sp)
    _msc = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "firmware", "monitor", "src", "console", "misc_cmds.inc.c")).read()
    check("screen: the firmware's dump frames each row in | |", "putc_('|');" in _msc and 'puts_("|\\n");' in _msc, [])
    _ui = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "firmware", "monitor", "src", "ui", "ui.inc.c")).read()
    check("screen: the firmware's dump prints the rows: line the parser reads, from UI_R_HOP",
          'puts_(" hop="); putdec(UI_R_HOP);' in _msc and "ui_rec(UI_R_HOP," in _ui
          and SCREEN_ROWS.search("  rows: chan=4 call=5 hop=6 sec=7 band=9\r\n") is not None, [])
    check("screen: the firmware prints the big frequency as the parser reads it",
          'puts_("  big: \\""); puts_(g_ui_freq_last);' in _msc and SCREEN_BIG.search('  big: "441.360"\r\n') is not None, [])
    check("amp: dmr2 clearrx prints the line the parser reads",
          'puts_("Clear RX = ")' in mdr and all(t in mdr for t in ('puts_("  self-decode calls: opens=")', 'puts_(" closes=")', 'puts_(" up=")',
                                 'puts_("  unanswered-requests=")', 'puts_("  call-active=")')), [])

    # the own-key parser against the FIRMWARE's own format: `hw txlast` never prints the PA-hot line, so a parser that
    # asks it reads None on every radio and the control proves nothing. Pin both halves.
    eng = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "firmware", "monitor", "src", "radio", "engine.inc.c")).read()
    blk = eng.split('if(streq(s,"txstat")){', 1)[1].split('if(streq(s,', 1)[0] if 'if(streq(s,"txstat")){' in eng else ""
    check("own keys: txstat prints the PA-hot line the parser reads",
          'puts_("PA hot on the LAST key (ANY path): ")' in blk and 'puts_(" ms  seq="); putdec(g_pahot_seq)' in blk, [])
    check("own keys: a txstat line parses to its seq",
          PAHOT_SEQ.search("PA hot on the LAST key (ANY path): 1234 ms  seq=7  rf_tx_on x1") is not None, [])
    srcp = open(os.path.abspath(__file__)).read().split("def _selftest", 1)[0]
    check("own keys: _own_keys asks `hw txstat`", re.search(r'PAHOT_SEQ\.search\(C\.B\.mon\(sid, "hw txstat"', srcp) is not None, [])

    g["time"] = real_time; C.B = real_B
    src = open(os.path.abspath(__file__)).read().split("def _selftest", 1)[0]
    wrap = re.search(r'C\.B\.mon\(rcv, "sct tape wrap"', src) is not None
    fill = re.search(r'not tsync[^\n]*\n(?:[^\n]*\n){0,8}?\s*C\.B\.mon\(rcv, "sct tape", ', src) is not None
    check("end-of-over tape is a WRAP ring (not the fill-once arm)", wrap and not fill, [])
    q = re.search(r"if quiet or time\.time\(\) - t0 >= secs - QUIET_S:\n\s*if tape_on:\n\s*_tape_stop\(ctx, rcv, t0 \+ secs\)[^\n]*\n"
                  r"\s*th\.join\(timeout=secs \+ 60\)[^\n]*\n\s*break", src)
    check("quiet window: only the tape stop, then a full join", q is not None, [])
    # an undecoded oracle capture is REMOVED (and a running one killed) on every exit path
    import tempfile, subprocess as _sp
    fd, tiq = tempfile.mkstemp(suffix=".iq"); os.close(fd)
    pr = _sp.Popen([sys.executable, "-c", "import time; time.sleep(60)"], start_new_session=True)   # as C.hackrf_rx
    # the grandchild shape: a capture inside the session survives a leader-only kill; the group kill gets it
    sh = _sp.Popen(["sh", "-c", "%s -c 'import time; time.sleep(60)' & wait" % sys.executable], start_new_session=True)
    # the CONTAINER shape (which the grandchild case does not model): podman/conmon spawns hackrf_transfer, so it is
    # in NO group of ours (a separate session here) and only its `-r <iq>` pattern finds it (_common.hackrf_rx tags it)
    fd2, tiq2 = tempfile.mkstemp(suffix=".iq"); os.close(fd2)
    # a STAND-IN for the in-container process (sleeps; its argv only carries the name the pattern matches — built so
    # check_recipe_commands' raw-Popen rule does not read this fixture as a real capture start)
    inner = _sp.Popen([sys.executable, "-c", "import time; time.sleep(60)", "hackrf" + "_transfer", "-r", tiq2],
                      start_new_session=True)
    client = _sp.Popen([sys.executable, "-c", "import time; time.sleep(60)"], start_new_session=True)
    client.inner_pat = "[h]ackrf_transfer -r " + re.escape(tiq2)
    time.sleep(0.5)
    _ref_discard((tiq, pr)); _ref_discard(("/nonexistent.iq", sh)); _ref_discard((tiq2, client))
    # A killed grandchild whose parent died too is reparented to PID 1. Where PID 1 never reaps (a CI job container runs
    # `tail -f /dev/null` as PID 1 and each step through `docker exec`), it stays a zombie: dead, but still listed by
    # pgrep. So only LIVE group members count. And wait for the kills to land, up to 10 s, instead of a fixed pause; a
    # discard that kills nothing still fails every check below once the 10 s are up.
    def _live(pids):
        out = []
        for p in pids:
            try:
                state = open("/proc/%s/stat" % p).read().rsplit(")", 1)[1].split()[0]
            except (OSError, IndexError):
                continue                                   # gone between pgrep and the read: not alive
            if state != "Z":
                out.append(p)
        return out
    _until = time.time() + 10.0
    while True:
        kids = _live(_sp.run(["pgrep", "-g", str(sh.pid)], stdout=_sp.PIPE, text=True).stdout.split())
        if (not kids and not os.path.exists(tiq) and pr.poll() is not None and inner.poll() is not None
                and client.poll() is not None) or time.time() > _until:
            break
        time.sleep(0.1)
    check("B3 _ref_discard removes the IQ and kills the capture", not os.path.exists(tiq) and pr.poll() is not None, [])
    check("B2-8 _ref_discard kills the capture's whole GROUP (the process inside, not just the leader)", not kids, [])
    check("B3-2 _ref_discard kills the capture INSIDE the container (no group of ours; found by its -r path)",
          inner.poll() is not None and client.poll() is not None, [])
    try: inner.kill()                                  # KILL-OK: a host stand-in in a selftest, not a capture
    except Exception: pass
    wrapper = re.search(r"return _stock_rx_run\(ctx, [^\n]*\n\s*finally:\s*\n\s*for _n, hrf in pend:[^\n]*\n\s*_ref_discard\(hrf\)", src)
    check("B3 _stock_rx_steps discards every pending capture in a finally", wrapper is not None, [])
    b166 = re.search(r"_ref_discard\(hrf\)\s*\n\s*stocktx\.stream_abort\(ctx, h\)", src)
    check("B16-6 _stock_rx_steps ends a stream it never finished (an early VOID) in the finally", b166 is not None, [])
    b9 = re.search(r"if rxcap_armed:\s*\n\s*C\.B\.mon\(snd, \"dmr2 rxcap 0\"[^\n]*\n\s*if capped:\s*\n\s*C\.txapc_restore\(ctx, snd\)", src)
    check("B9 the per-step cap + armed TX log are undone in the finally", b9 is not None, [])
    # a capture that was never armed must not be dumped: the dump step is the `elif` of the un-armed refusal
    stale = re.search(r"if rxcap_path and rxcap_at and not armed and not autocap:\s*\n\s*ctx\.log\(\"      ⛔ rxcap VOID[^\n]*\n[^\n]*\n[^\n]*\n\s*"
                      r"elif rxcap_path and \(not autocap or \(capt and capt\.group\(1\) != \"0\"\)\):\s*\n\s*dump = C\.B\.mon\(rcv, \"dmr2 rxcap dump\"", src)
    check("an un-armed rxcap_at capture is VOID: the stale ring is never dumped into this run's file", stale is not None, [])
    # (R-C3) the blob comparison: a receiver whose lead burst IS the blob reads ~0 and its control ~half; a lead burst of
    # other bits must NOT read as the blob; a tape with no 1b+27 record yields no blob (never a false comparison).
    import random as _r
    _r.seed(357)
    blob = bytes(_r.randrange(256) for _ in range(27))
    other = [bytes(_r.randrange(256) for _ in range(7)) for _ in range(6)]
    same = [blob[k * 9:k * 9 + 7] for k in range(3)] + other[3:]
    got = _blob_vs_lead(blob, same)
    check("a lead burst equal to the blob reads 0/0/0, its control far", got is not None and got[0] == [0, 0, 0]
          and min(got[1]) > 12, [])
    got_m = _blob_vs_lead(blob, other)
    check("MUTANT: a lead burst of other bits does not read as the blob", got_m is not None and min(got_m[0]) > 6, [])
    # an INBOUND delivery of the same shape first (the SCT's own 1b+27, which the sender's tape also holds) must be skipped
    fr = [("I", 0x00, 0x01, "1b" + (other[1] + other[2] + other[3] + other[4][:6]).hex(), 0), ("O", 0x00, 0x01, "ff83", 1),
          ("O", 0x00, 0x01, "1b" + blob.hex(), 2), ("O", 0x20, 0x01, "1b" + other[0].hex() * 4, 3)]
    check("_chand_blob takes the FIRST 1b+27 outbound record", _chand_blob(fr) == blob, [])
    check("MUTANT: no 1b+27 record -> no blob", _chand_blob([f for f in fr if f[4] != 2]) is None, [])
    # (R-C3) the un-key tape: relays A, B, then the terminator, then relay C, then WORK_MODE 0: a receiver that got A
    # and B reads both AIRED before the terminator and C lost after it; one that lost B reads B lost (a matcher that calls
    # everything aired fails here); a tape with no terminator is None (never a comparison against the wrong anchor).
    def _tape(frames):
        out, k = [], 0
        for dt_us, ty, fld, val in frames:
            body = bytes([0x84, 0xA9, 0x61, 0, len(val) + 1, ty, fld]) + val
            for j, by in enumerate(body):
                out.append("%d %d O %02x" % (k, dt_us if j == 0 else 1, by)); k += 1
        return "\n".join(out)
    rl = [bytes(_r.randrange(256) for _ in range(27)) for _ in range(3)]
    tp = [(0, 0x20, 0x01, b"\x1b" + rl[0]), (60000, 0x20, 0x01, b"\x1b" + rl[1]), (20000, 0x05, 0x43, b"\x02\x09" + bytes(10)),
          (20000, 0x20, 0x01, b"\x1b" + rl[2]), (30000, 0x05, 0x18, b"\x00\x00\x00")]
    rxab = [x[k * 9:k * 9 + 7] for x in rl[:2] for k in range(3)] + other
    tr = _tail_rows(_tape(tp), rxab)
    okt = tr is not None and len(tr[0]) == 3 and max(tr[0][0][1]) == 0 and max(tr[0][1][1]) == 0 and min(tr[0][2][1]) > 8 \
          and tr[0][1][0] < 0 < tr[0][2][0] and tr[2] is not None and 45 < tr[2] < 55
    if not okt:
        print("    got: %r" % (tr and ([(round(t_, 1), d) for t_, d in tr[0]], tr[2]),))
    check("the un-key tape: A, B aired before the terminator, C lost after it; terminator -> WORK_MODE 0 50 ms", okt, [])
    tr_b = _tail_rows(_tape(tp), rxab[:3] + other)
    check("MUTANT: a receiver that lost B reads B lost", tr_b is not None and min(tr_b[0][1][1]) > 8, [])
    check("MUTANT: no terminator in the tape -> None", _tail_rows(_tape([f for f in tp if f[2] != 0x43]), rxab) is None, [])
    tn = _tail_rows(_tape(tp), [])
    check("no receiver capture: the timeline still stands (3 relays, distances None)",
          tn is not None and len(tn[0]) == 3 and tn[0][0][1] == [None, None, None] and tn[2] is not None, [])
    def _tape_io(frames):                              # (dt_us, dir, ty, fld, val)
        out, k = [], 0
        for dt_us, dr, ty, fld, val in frames:
            body = bytes([0x84, 0xA9, 0x61, 0, len(val) + 1, ty, fld]) + val
            for j, by in enumerate(body):
                out.append("%d %d %s %02x" % (k, dt_us if j == 0 else 1, dr, by)); k += 1
        return "\n".join(out)
    t43 = [(0, "O", 0x05, 0x43, b"\x02\x09" + bytes(10)), (5000, "I", 0x20, 0x01, b"\x00"), (300000, "I", 0x20, 0x43, b"")]
    got43 = _tail_rdy43(_tape_io(t43))
    check("the SCT's ready-for-next after the terminator is timed (~300 ms)", got43 is not None and 295 < got43 < 310, [])
    check("MUTANT: no inbound 0x43 -> None (never taken)", _tail_rdy43(_tape_io(t43[:2])) is None, [])
    # a refusal (05 43 05) first is NOT the SCT taking it: the 20 43 later is the answer, and a refusal alone is None
    tref = t43[:2] + [(100000, "I", 0x05, 0x43, b"\x05")] + t43[2:]
    gref = _tail_rdy43(_tape_io(tref))
    check("a 05 43 05 refusal before the 20 43 is skipped (~400 ms, not ~105)", gref is not None and 395 < gref < 410, [])
    check("MUTANT: a refusal alone -> None (never taken)", _tail_rdy43(_tape_io(tref[:3])) is None, [])
    # the quick re-key verdicts, each against the mutant that would mislabel it
    check("rekey: 2 keyed, ~2 overs matched -> BOTH", _rekey_verdict(2, 400, 390, 200) == "BOTH", [])
    # the voice overs, in all three scorers: a control over is not a press
    import inspect as _insp
    _src = _insp.getsource(sys.modules[__name__])
    _bodies = {f: _src.split("def %s(" % f, 1)[1].split("\ndef ", 1)[0] for f in ("_duel", "_rekey_pair", "_tap_burst")}
    check("voice_aired: a control over in the pair (seq +3, 2 presses keyed) counts 2; a press that never keyed counts out",
          voice_aired(3, 2) == 2 and voice_aired(2, 1) == 1 and voice_aired(1, 2) == 1,
          [("the raw seq delta (control overs counted)", min(3, 99) == 2)])
    check("_duel, _rekey_pair and _tap_burst all score through voice_aired (a raw `seq1 - seq0` is a control over counted as voice)",
          all("voice_aired(" in b for b in _bodies.values()) and "keyed = seq1 - seq0" not in _bodies["_rekey_pair"]
          and "aired = seq1 - seq0" not in _bodies["_tap_burst"],
          [("_rekey_pair back on the raw delta", "voice_aired(" in _bodies["_rekey_pair"].replace("voice_aired(seq1 - seq0, d[1])", "seq1 - seq0"))])
    check("rekey: 2 keyed, one over delivered -> MISSED", _rekey_verdict(2, 205, 190, 200) == "MISSED", [])
    check("rekey: 2 keyed, two overs delivered, one matched -> MERGED", _rekey_verdict(2, 400, 195, 200) == "MERGED", [])
    check("rekey: the 2nd press never keyed -> NOT KEYED (not a receiver verdict)", _rekey_verdict(1, 200, 195, 200) == "NOT KEYED", [])
    check("rekey: a late-joined 2nd over (1.45 overs matched) -> PARTIAL, not BOTH", _rekey_verdict(2, 330, 290, 200) == "PARTIAL", [])
    check("rekey: no sender count -> PARTIAL (never BOTH on per=0)", _rekey_verdict(2, 400, 390, 0) == "PARTIAL", [])
    # short UNEQUAL holds (1500 + 2500 ms): per1 from the 2nd's count, verdicts on the longer over, junk allowed
    p1 = _rekey_per1(116, 1500, 2500)
    check("rekey: per1 from the 2nd over's count (2500 ms stamped 116 -> 1500 ms stamped 66)", p1 == 66,
          [("per1 = per2 (holds ignored)", 116 == 66)])
    def mut_noj(keyed, sf, ok, per, per1):              # MUTANT: no junk allowance in MISSED
        hi, lo = max(per, per1), min(per, per1)
        if ok >= hi + 0.5 * lo: return "BOTH"
        if sf < hi + 0.3 * lo: return "MISSED"
        if ok < hi + 0.3 * lo: return "MERGED"
        return "PARTIAL"
    check("rekey: unequal holds, both overs matched (end loss 12 each) -> BOTH", _rekey_verdict(2, 190, 158, 116, p1) == "BOTH",
          [("per1 = per2 (BOTH needs 174)", _rekey_verdict(2, 190, 158, 116, 116) == "BOTH")])
    check("rekey: unequal holds, only the 2nd over + its junk arrived -> MISSED", _rekey_verdict(2, 140, 104, 116, p1) == "MISSED",
          [("no junk allowance (reads MERGED)", mut_noj(2, 140, 104, 116, p1) == "MISSED")])
    def cap(segs):                                       # segs: [(t0 ms, n sub-frames)] -> rxcap dump lines, 3 per 60 ms burst
        ls, k = [], 0
        for t0, n in segs:
            for i in range(n):
                ls.append("RXCAP %d: %s ev=10 t=%04x rs=7b" % (k, "00" * 9, (t0 + (i // 3) * 60) & 0xFFFF)); k += 1
        return "\n".join(ls)
    two = cap([(0xFFF0, 66), (0xFFF0 + 1500 + 600, 116)])   # wraps the 16-bit stamp inside the 1st over
    cl2 = _rekey_clusters(two)
    def mut_nowrap(txt):                                 # MUTANT: subtract the raw 16-bit stamps (no wrap)
        out, prev = [], None
        for ln in txt.splitlines():
            m = RXCAP_T.match(ln)
            t = int(m.group(2), 16)
            if prev is None or abs(t - prev) > 300: out.append(0)
            prev = t
        return out
    check("rekey: two delivery bursts across a 16-bit stamp wrap -> 2 clusters, 66 + 116 sub-frames, 1260 + 2280 ms",
          [(c["n"], c["dur"]) for c in cl2] == [(66, 1260), (116, 2280)],
          [("no wrap handling", len(mut_nowrap(two)) == 2)])
    check("rekey: two bursts -> overs 1,2", _rekey_which(cl2, 87, 137) == ["1", "2"], [])
    def mut_nearer(cl, h1, h2):                          # MUTANT (#188, the old rule): a lone run is the press it is nearer to
        d = [c for c in cl if c["n"] >= 10][0]["dur"]
        return ["1" if abs(d - h1) < abs(d - h2) else "2"]
    one2 = _rekey_clusters(cap([(5000, 116)]))           # 2280 ms, 116 sub-frames: past over 1's 87 x 20 = 1740 ms span
    check("rekey: one 2.3 s run, holds 1500/2500 (87 + 137 stamped) -> over 2 (over 1 aired only 1740 ms)",
          _rekey_which(one2, 87, 137) == ["2"], [("labels by order only", ["1"] == ["2"])])
    check("rekey: one run, equal holds -> '?' (either over could have aired it)", _rekey_which(one2, 137, 137) == ["?"], [])
    check("rekey: a junk-only burst (5 sub-frames) is not an over", _rekey_which(_rekey_clusters(cap([(0, 5)])), 87, 137) == [], [])
    # #188, s_f70b CTLa (2026-12-13): holds 2500/1500 (137 + 87 stamped), over 1 cut by the fade at 1.7 s
    cut1 = _rekey_clusters(cap([(0, 96)]))               # 1860 ms, 96 sub-frames — measured 1862 ms n=96
    check("rekey #188: over 1 cut to 1.86 s (holds 2500/1500) -> over 1, not the nearer-length over 2",
          _rekey_which(cut1, 137, 87) == ["1"] and cut1[0]["dur"] == 1860,
          [("the nearer-press rule (reads over 2)", mut_nearer(cut1, 2500, 1500) == ["1"])])
    cut1b = _rekey_clusters(cap([(0, 93)]))              # 1800 ms, 93: inside over 2's 1740 + 100 ms span -> cannot tell
    check("rekey #188: over 1 cut to 1.80 s, inside over 2's air span -> '?' (not guessed)",
          _rekey_which(cut1b, 137, 87) == ["?"], [("the nearer-press rule (a guess)", mut_nearer(cut1b, 2500, 1500) == ["?"])])
    whole2 = _rekey_clusters(cap([(0, 72)]))             # over 2 whole, alone: measured 1381 ms n=72 (6 of 6)
    check("rekey #188: a lone whole over 2 (1.38 s) fits either over -> '?'",
          _rekey_which(whole2, 137, 87) == ["?"], [("the nearer-press rule (a guess)", mut_nearer(whole2, 2500, 1500) == ["?"])])
    def mut_noslack(cl, per1, per2):                     # MUTANT: the bare span (no allowance for the last burst / jitter)
        c = [x for x in cl if x["n"] >= 10][0]
        f = [o for o, p in (("1", per1), ("2", per2)) if c["dur"] <= p * 20]
        return f if len(f) == 1 else ["?"]
    edge = _rekey_clusters(cap([(0, 90)]))               # 1740 + 60: a whole over 2 whose last burst lands past its span
    edge[0]["dur"] = 87 * 20 + 60
    check("rekey #188: a run 60 ms past over 2's span still fits over 2 -> '?' (the last burst + jitter)",
          _rekey_which(edge, 137, 87) == ["?"], [("no slack (reads over 1)", mut_noslack(edge, 137, 87) == ["?"])])
    check("rekey #188: no stamped count -> '?' (never a guess); a run past both spans -> '?'",
          _rekey_which(cut1, 0, 87) == ["?"] and _rekey_which(_rekey_clusters(cap([(0, 150)])), 87, 87) == ["?"], [])
    # the CAPTURE verdict, on a real run's numbers, each against the mutant that would mislabel it
    def cl_of(*ns):                                      # one delivery cluster per over, n sub-frames each, 2 s apart
        return [{"t0": i * 2000, "dur": n * 20, "n": n, "ev": {"10"}} for i, n in enumerate(ns)]
    def mut_nowhole(cl, which, sf, ok, per, per1):       # MUTANT: any cluster counts as its over, whole
        real = [c for c in cl if c["n"] >= 10]
        if not real: return "NONE"
        if len(real) == 1: return "MISSED 2"
        return "BOTH" if ok >= REKEY_OK * sf else "ERRORS"
    def mut_nook(*a):                                    # MUTANT: delivered whole = BOTH, decoded or not
        v = _rekey_capverdict(*a)
        return "BOTH" if v == "ERRORS" else v
    check("rekey capture: both overs whole (72 + 126 of 91 + 141 stamped) -> BOTH, where the counters read MISSED",
          _rekey_capverdict(cl_of(72, 126), ["1", "2"], 198, 186, 141, 91) == "BOTH" and _rekey_verdict(2, 198, 186, 141, 91) == "MISSED",
          [("the counter verdict", _rekey_verdict(2, 198, 186, 141, 91) == "BOTH")])
    check("rekey capture: the 2nd over cut at 901 ms (48 of 123) -> CUT 2",
          _rekey_capverdict(cl_of(72, 48), ["1", "2"], 120, 69, 123, 73) == "CUT 2",
          [("no whole-over test", mut_nowhole(cl_of(72, 48), ["1", "2"], 120, 69, 123, 73) == "CUT 2")])
    check("rekey capture: the 1st over cut (27 of 91), the 2nd whole -> CUT 1",
          _rekey_capverdict(cl_of(27, 126), ["1", "2"], 153, 123, 141, 91) == "CUT 1",
          [("no whole-over test", mut_nowhole(cl_of(27, 126), ["1", "2"], 153, 123, 141, 91) == "CUT 1")])
    check("rekey capture: both whole, 151 of 180 matched -> ERRORS (delivered, not decoded)",
          _rekey_capverdict(cl_of(72, 108), ["1", "2"], 180, 151, 120, 70) == "ERRORS",
          [("no decode test", mut_nook(cl_of(72, 108), ["1", "2"], 180, 151, 120, 70) == "ERRORS")])
    check("rekey capture: nothing delivered -> NONE", _rekey_capverdict([], [], 0, 0, 120, 70) == "NONE", [])
    check("rekey capture: only the 1st over arrived -> MISSED 2", _rekey_capverdict(cl_of(72), ["1"], 72, 70, 141, 91) == "MISSED 2", [])
    check("rekey capture: an over broken in two -> SPLIT",
          _rekey_capverdict(cl_of(72, 60, 60), ["1", "2", "3"], 192, 180, 141, 91) == "SPLIT",
          [("first two clusters taken as the overs", mut_nowhole(cl_of(72, 60, 60), ["1", "2", "3"], 192, 180, 141, 91) == "SPLIT")])
    check("rekey capture: which over is '?' -> None (the counter verdict stands)",
          _rekey_capverdict(cl_of(126), ["?"], 126, 120, 141, 141) is None, [])
    hbt = ("  TX last over: strays=2 [...]\n  retune trace (oldest first; ...):\n   rt 429560 D at=-16942.2\n"
           "   rt 441800 T at=+12.3 edge=+0.4\n   rt 456600 P at=-16083.2\n")
    check("rt trace: why + MHz + ms, both signs, edge field ignored",
          _rt_trace(hbt) == "D429.560@-16942 T441.800@+12 P456.600@-16083",
          [("a counter line taken as a retune", _rt_trace("since boot: tx-hops=700 rx-hops=681") != "")])
    st_txt = ("  svc-ticks=104096 svc-state=ran carr-arm=7174 svc-reenter=124 svc-rxrearm=8\n"
              "  key-slot: tx=59810186 rx-local=59810193 crypto-arms=153 v3=59810193\n"
              "  pi-bursts=7 pi-short=0\n  since boot: tx-hops=11 rx-hops=905 fw-hops=42 skipped=3 parks=19 tx-late=0\n"
              "  concealed=0 rehunts=5 slotlost-rehunts=2 rx-lat-max-us=3680\n"
              "  free-wheel: gaps bridged, bursts lost: 1:0 2:0 3:0 4:0 5:0 6:0 7-8:0 9-11:0 12-16:0 >16:0  fw-expired=3 term-ended=11"
              " home-off-sched=0")
    rc = _rekey_rxctr(st_txt)
    check("rekey: receiver counters parse (crypto-arms 153, rx-hops 905 not tx-hops 11, parks 19, fw-hops 42)",
          rc == {"crypto-arms": 153, "svc-reenter": 124, "pi-bursts": 7, "parks": 19, "fw-hops": 42, "rx-hops": 905,
                 "rehunts": 5, "slotlost": 2, "fw-expired": 3, "term-ended": 11, "home-off": 0},
          [("rehunts read from slotlost-rehunts (an unanchored pattern)",
            re.search(r"rehunts=(\d+)", "slotlost-rehunts=2 rehunts=5").group(1) == "5"),
           ("the anchored pattern misses a line-leading rehunts=",
            re.search(r"(?<![-\w])rehunts=(\d+)", "rehunts=5") is None)])
    dz = duel_of("3000@3150:3000/4000,200,1000@0:2000")
    check("duel= parses (a reply 150 ms after A lets go; a simultaneous start)",
          dz == [([3000], 3150, [3000]), ([4000, 200, 1000], 0, [2000])],
          [("an offset past 60 s accepted", duel_of("3000@60001:3000") is not None),
           ("a malformed side accepted", duel_of("3000,200@100:3000") is not None),
           ("a missing offset accepted", duel_of("3000:3000") is not None)])
    check("duel overlap: a reply after A's release is not a collision; B 1 s into A's over is",
          not duel_overlap([3000], 3150, [3000]) and duel_overlap([4000], 1000, [2000])
          and not duel_overlap([1000, 500, 1000], 1100, [300]) and duel_overlap([1000, 500, 1000], 1600, [300]),
          [("spans ignore the gap", duel_spans([1000, 500, 1000], 0) == [(0, 1000), (1000, 2000)]),
           ("a 0 gap not joined", duel_spans([1000, 0, 1000], 0) != [(0, 2000)])])
    check("duel verdicts: garble outranks a miss; a miss names a collision; equal heard = OK",
          _duel_verdict(1, 1, 53, False) == "GARBLE" and _duel_verdict(2, 1, 6, True) == "MISSED 1/2 (overlap)"
          and _duel_verdict(1, 0, None, False) == "MISSED 1/1" and _duel_verdict(1, 1, 17, False) == "OK"
          and _duel_verdict(1, 2, 0, False) == "EXTRA",
          [("a 17-frame run called GARBLE", _duel_verdict(1, 1, 17, False) == "GARBLE"),
           ("an 18-frame run passed", _duel_verdict(1, 1, 18, False) == "OK")])
    r1, r2 = duel_rand_of(5, 7), duel_rand_of(5, 7)
    check("duel_rand: the same seed makes the same scenarios, all valid",
          r1 == r2 and len(r1) == 5 and all(taps_of(",".join(map(str, a))) and taps_of(",".join(map(str, b))) and 0 <= o <= 6000
                                             for a, o, b in r1),
          [("a different seed gives the same list", duel_rand_of(5, 8) == r1)])
    check("duel: a press the busy hold kept off the air is HELD, not MISSED and not OK",
          _duel_verdict(0, 0, 3, False, held_never=1) == "HELD 1" and _duel_verdict(1, 1, 3, False) == "OK"
          and _duel_verdict(1, 0, 3, True, held_never=0).startswith("MISSED") and _duel_verdict(0, 0, 30, False, held_never=1) == "GARBLE",
          [("a held press scored OK", _duel_verdict(0, 0, 3, False) == "HELD 1")])
    bs = BUSYSTATS.search("ptt front-panel: presses=3 keyed=2 ... | fm_over: overs=0 by-release=0 | busy: on held=4 keyed-after=1")
    check("the busy counters parse from `ptt stats`", bool(bs) and bs.groups() == ("on", "4", "1"),
          [("a pre-B1 line taken as held 0", BUSYSTATS.search("ptt front-panel: presses=3 keyed=2 | fm_over: overs=0 by-release=0") is not None)])
    _b0 = "ptt front-panel: presses=3 keyed=2 | fm_over: overs=0 by-release=0 | busy: on held=4 keyed-after=1"
    _b1 = "ptt front-panel: presses=5 keyed=4 | fm_over: overs=0 by-release=0 | busy: on held=6 keyed-after=4"
    _bold = "ptt front-panel: presses=3 keyed=2 | fm_over: overs=0 by-release=0"
    check("busy_delta: the hold's held / keyed-after as deltas; unread (None) when a line has no busy counters",
          busy_delta(_b0, _b1) == (2, 3) and busy_delta(_bold, _b1) == (None, None) and busy_delta(_b0, None) == (None, None),
          [("totals reported, not deltas", busy_delta(_b0, _b1) == (6, 4)),
           ("held and keyed-after swapped", busy_delta(_b0, _b1) == (3, 2)),
           ("a pre-B1 line read as 0 held", busy_delta(_bold, _b1) == (0, 0))])
    # taps_edge= aim (#202): the press placed against the sender's own idle hop, from its timeline. The first is s_f202a
    # CTLa #1's (2026-12-16): K 4+0+139+177+186 = 506 ms after H1 — aimed at +50, it missed the hop's false carrier.
    _tl1 = "H1+7679 e0c+4 A2+0 e0d+139 H3+177 K+186 U+1989 H3+39 H1+5449 e0c+4 A2+0 e0d+139 H3+177"
    _tl2 = "H1+0 e0c+4 K+100 U+1500 H1+6400 D+20 E0d+5 K+60 U+1500 H3+39"
    check("press_after_hop: K from the last H1 before it (not H3, not after it); nth-from-last key; None without one",
          press_after_hop(_tl1) == 506 and press_after_hop(_tl2, 1) == 85 and press_after_hop(_tl2, 2) == 104
          and press_after_hop("H3+0 K+100 U+1500") is None and press_after_hop(_tl1, 2) is None and press_after_hop("") is None,
          [("H3 taken as the idle hop", press_after_hop(_tl1) == 186),
           ("K's own +ms left out", press_after_hop(_tl1) == 320),
           ("the nth key counted from the first", press_after_hop(_tl2, 2) == 85),
           ("a landing on the same channel (H3) read as the hop", press_after_hop("H3+0 K+100 U+1500") == 100)])
    # #203: an over that waited for the dwell edge writes W (ms waited) and then K at the edge; the press is the W. From
    # the fix's rule: a press 60 ms before the edge, 7940 ms after H1, waited 60 (+2) and keyed at the edge.
    _tl3 = "H1+0 e0c+4 e0d+139 W60+7797 K+62 U+1500"
    check("press_after_hop (#203): a W right before K is the press (K is the edge it waited for); a W elsewhere is not",
          press_after_hop(_tl3) == 7940 and press_after_hop("H1+0 W60+500 H3+10 K+90 U+1500") == 600,
          [("K taken after a wait (the press read at the edge)", press_after_hop(_tl3) == 8002),
           ("a W not right before K taken as the press", press_after_hop("H1+0 W60+500 H3+10 K+90 U+1500") == 500)])
    # #203 (s_f203a): the key lands the dwell the clock reached before the service did, H4 written after that landing and
    # before K; after a wait it follows the W. The press is the first of them; an H4 is never the idle hop.
    _tl4 = "H1+0 e0c+4 e0d+139 H4+7860 K+9 U+1500"
    _tl5 = "H1+0 e0c+4 e0d+139 W60+7797 H4+62 K+8 U+1500"
    check("press_after_hop (#203): an H4 (the key's own landing) right before K, or between a W and K, reads as the press",
          press_after_hop(_tl4) == 8003 and press_after_hop(_tl5) == 7940,
          [("K taken after the key's landing", press_after_hop(_tl4) == 8012),
           ("the W lost behind the H4 (the press read at the landing)", press_after_hop(_tl5) == 8002)])
    check("tap_aim_error: landing - aim + the correction applied, wrapped into one dwell",
          tap_aim_error(506, 50, 0) == 456 and tap_aim_error(60, 50, 450) == 460 and tap_aim_error(7950, 50, 450) == 350,
          [("the correction subtracted, not added back", tap_aim_error(60, 50, 450) == -440),
           ("a press just before its hop read as ~8 s late", tap_aim_error(7950, 50, 450) == 8350)])
    check("tap_aim_correction: the median of the run's errors, 0 before any",
          tap_aim_correction([]) == 0 and tap_aim_correction([456]) == 456
          and tap_aim_correction([400, 900, 500]) == 500 and tap_aim_correction([460, 400]) == 430,
          [("the mean, pulled by one outlier", tap_aim_correction([400, 900, 500]) == 600),
           ("the last error alone", tap_aim_correction([460, 400]) == 400)])
    check("tap_sim_cmd: the press started by the radio's clock — a 1 ms lead-in + the gap to the start; untimed as before",
          tap_sim_cmd([1500]) == "ptt sim 1500" and tap_sim_cmd([1500], 1500) == "ptt sim 1 1499 1500"
          and tap_sim_cmd([300, 200, 300], 800) == "ptt sim 1 799 300 200 300" and tap_sim_cmd([1500], 1) == "ptt sim 1 1 1500",
          [("no lead-in: the press starts when the command lands", tap_sim_cmd([1500], 1500) == "ptt sim 1500"),
           ("the lead-in's own 1 ms not taken off the gap", tap_sim_cmd([1500], 1500) == "ptt sim 1 1500 1500"),
           ("a 0 gap joins the lead-in to the press (one press, starting now)", tap_sim_cmd([1500], 1) == "ptt sim 1 0 1500")])
    _bwl = "  PTT press -> RF: 308 ms  = bus-wait 6 + enter 0(SKIPPED: SCT already armed) + tx_key 301 ms"
    check("BUSWAIT reads the press's bus wait from `hw txlast`", (BUSWAIT.search(_bwl) or [0, 0])[1] == "6",
          [("the press -> RF total read as the wait", (BUSWAIT.search(_bwl) or [0, 0])[1] == "308")])
    nb = _rekey_rxctr("    nibguard: on trips=1 flagged=9 muted=9 nib_miss=12 run_max=6 tripped=0 since-boot trips=4 muted=40\n")
    check("the guard's since-boot trips / muted parse (not the per-arm ones)",
          nb.get("nib-trips") == 4 and nb.get("nib-muted") == 40,
          [("the per-arm muted taken", nb.get("nib-muted") == 9)])
    ho = HOMEOFF.search("  fw-expired=0 term-ended=2 home-off-sched=3 440075/440025\n  last call:")
    check("the sender's off-schedule keys parse (count, last cur/sched)",
          bool(ho) and ho.groups() == ("3", "440075", "440025"),
          [("a zero count taken as a pair", HOMEOFF.search("home-off-sched=0\n").groups() != ("0", None, None))])
    sn = GARBLE_SNAP.findall("vbert: on sf=1\nvbert garble-snap: t=5 sf=40 first_sync=9\r\nvbert garble-snap: t=9 sf=80 blind=1\nvbert pos: 0")
    check("garble snapshots parse, one per line",
          sn == ["t=5 sf=40 first_sync=9", "t=9 sf=80 blind=1"],
          [("the pos: line taken as a snapshot", len(GARBLE_SNAP.findall("vbert pos: 0 1")) != 0)])
    gm = GARBLE.search("vbert: on sf=10 ok=9 ... capt=0 garble=7 garble-max=5 rssi=60")
    check("the detector parses (garble 7, longest run 5)", bool(gm) and gm.groups() == ("7", "5"),
          [("a pre-Build-A show line taken as garble 0", GARBLE.search("vbert: on sf=10 capt=0 rssi=60") is not None)])
    check("rekey: rehunts is not read from slotlost-rehunts, in either order",
          _rekey_rxctr("slotlost-rehunts=2 rehunts=5") == {"rehunts": 5, "slotlost": 2}
          and _rekey_rxctr("rehunts=5\nslotlost-rehunts=2") == {"rehunts": 5, "slotlost": 2}, [])
    check("rekey: an unread counter is ABSENT, never 0", "parks" not in _rekey_rxctr("crypto-arms=1"), [])
    _f = _rekey_fmt(_rekey_delta({"crypto-arms": 10, "pi-bursts": 7}, {"crypto-arms": 12, "pi-bursts": 2}))   # an arm between the reads
    _o = " ".join("%s +%d" % (k, b - a) for k, a, b in (("crypto-arms", 10, 12), ("pi-bursts", 7, 2)))   # the pre-B5 differencing
    check("rekey: a per-call counter is the LAST call's level, never a (negative) delta",
          _f == "crypto-arms +2 pi-bursts=2 (last call)" and "+-" not in _f,   # +- = a negative delta (names carry hyphens)
          [("pi-bursts differenced like a since-boot counter", _o == "crypto-arms +2 pi-bursts=2 (last call)" and "+-" not in _o)])
    tl = "last TX: seq=12 slots=0 relayed=167 term-wait=190ms(taken) term-relays=5 complete=183ms(reported) release: pos=483 backlog=2 cvg=3"
    rm = TXREL.search(tl)
    check("`hw txlast` release point parses (pos 483, backlog 2)", bool(rm) and rm.groups() == ("483", "2"),
          [("the firmware's old line (no release field) must not parse", TXREL.search(tl.split(" release:")[0]) is not None)])
    tlh = tl.replace("backlog=2 cvg=3", "backlog=2 hold=151ms/3 cvg=3")
    hm = TXHOLD.search(tlh)
    check("`hw txlast` release hold parses (151 ms, 3 deliveries); release point still parses beside it",
          bool(hm) and hm.groups() == ("151", "3") and TXREL.search(tlh).groups() == ("483", "2"),
          [("a line with no hold field must not parse a hold", TXHOLD.search(tl) is not None)])
    # the first over after a flash: "no TX recorded since boot" is seq 0 (keyed when it moves to 1), never unreadable
    check("`hw txlast` seq: no TX since boot = 0, a seq reads, an unreadable reply = None",
          C.txlast_seq_of("no TX recorded since boot\n") == 0 and C.txlast_seq_of(tl) == 12
          and C.txlast_seq_of("") is None and C.txlast_seq_of("garbled 3") is None,
          [("never-keyed must not read as unreadable (the over-1 VOID)", C.txlast_seq_of("no TX recorded since boot") is None),
           ("unreadable must not read as 0 (an unkeyed over would then score as keyed)", C.txlast_seq_of("") == 0)])
    check("conceal= maps to the bench override, and anything but 0/1 is refused",
          conceal_cmd("1") == "hop burst conceal on" and conceal_cmd("0") == "hop burst conceal off" and conceal_cmd("2") is None
          and conceal_cmd("") is None,
          [("conceal=1 must not turn concealment OFF", conceal_cmd("1") == "hop burst conceal off"),
           ("a typo must not pass as a setting", conceal_cmd("on") is not None)])
    check("net2= parses <kHz>[,<cc>] DECIMAL and refuses anything else",
          net2_of("433000") == (433000, None) and net2_of("440000,2") == (440000, 2) and net2_of(",3") == (None, 3)
          and net2_of("") is None and net2_of("0x6b6c8") is None and net2_of("440000,16") is None and net2_of("99") is None
          and net2_of("440000,1,2") is None,
          [("a hex kHz must not pass as a channel (R-M5)", net2_of("0x6b6c8") is not None),
           ("colour code 16 must be refused", net2_of("440000,16") is not None)])
    # taps=: the schedule parser and the burst verdict
    check("taps=: schedules parse DECIMAL, '/' separates them, a 0 gap joins two presses",
          taps_of("100") == [[100]] and taps_of("150,150,150/3000,0,3000") == [[150, 150, 150], [3000, 0, 3000]]
          and taps_presses([150, 150, 150]) == 2 and taps_presses([3000, 0, 3000]) == 1 and taps_presses([100]) == 1,
          [("a 0 gap must not count as a second press", taps_presses([3000, 0, 3000]) == 2),
           ("a second schedule must not be dropped", len(taps_of("150,150,150/100") or []) == 1)])
    check("taps=: refused — an even count, 9 presses, a 30 ms press or gap, a press past the interlock, hex",
          all(taps_of(x) is None for x in ("100,100", ",".join(["100"] * 17), "30", "100,30,100",
                                            str((C.B.PA_INTERLOCK_S - 4) * 1000), "0x64", "", "100,60001,100")),
          [("a 30 ms gap (inside the debounce) must not pass", taps_of("100,30,100") is not None),
           ("9 presses must not pass (the firmware takes 8)", taps_of(",".join(["100"] * 17)) is not None),
           ("8 presses must pass", taps_of(",".join(["100"] * 15)) is None)])
    check("prerel_loss: below the release = lost speech; at/after it = none (the vocoder's post-release encode)",
          prerel_loss(990, 987) == 3 and prerel_loss(18, 18) == 0 and prerel_loss(18, 30) == 0,
          [("post-release positions must not count as lost speech", prerel_loss(18, 30) != 0),
           ("a pexp short of the release must count", prerel_loss(990, 987) == 0)])
    check("tl_onsets: an H between e0c/e10 and D is inside the onset; idle H and an aborted onset are told apart",
          tl_onsets("e0c+0 A2+0 e10+119 L01+124 L00+120 D+100 L11+199") == (1, 0, 0)
          and tl_onsets("e0c+7760 A2+0 H1+110 e10+9 e0d+120 e0c+100 D+124") == (1, 0, 1)
          and tl_onsets("H1+0 e0c+3 A2+0 e0d+139 e0c+7860 A2+0 e10+119 L01+124 L00+120 D+100") == (1, 0, 0)
          and tl_onsets("e0c+0 A2+0 H1+50 e0d+130") == (0, 0, 1)
          and tl_onsets("e10+0 L01+124 D+100 H2+5000 L02+60 E0d+120") == (1, 0, 0)
          and tl_onsets("e0c+4019 A2+0 H3+0 e10+119 L01+124 L00+120 D+100") == (1, 0, 0),
          [("a hop before the carrier must not count as inside the onset",
            tl_onsets("H1+0 e0c+3 A2+0 e0d+139 e0c+7860 e10+119 D+100")[1] != 0),
           ("a mid-call hop (after D) must not count as an onset hop", tl_onsets("e10+0 D+100 H2+5000")[1] != 0),
           ("the re-arm's same-channel landing (H3) must not count as a retune", tl_onsets("e0c+0 A2+0 H3+0 e10+119 D+100")[1] != 0),
           ("the lost-over shape (the hop tears the onset, the next one locks blind) must count as an aborted onset with a hop",
            tl_onsets("e0c+7760 A2+0 H1+110 e10+9 e0d+120 e0c+100 D+124")[2] != 1)])
    check("taps: verdicts name the first failing stage",
          _tap_verdict(2, [2, 2, 0, 0], 2, 2) == "OK" and _tap_verdict(2, [1, 1, 0, 0], 1, 1) == "LOST 1/2"
          and _tap_verdict(1, [2, 2, 0, 0], 2, 2) == "EXTRA 2/1" and _tap_verdict(2, [2, 1, 0, 1], 1, 1) == "IGNORED"
          and _tap_verdict(2, [2, 2, 0, 0], 1, 1) == "NOT AIRED" and _tap_verdict(2, [2, 2, 0, 0], 2, 1) == "RX HEARD 1/2"
          and tap_rx_calls(0, 15) == 1 and tap_rx_calls(1, 30) == 2 and tap_rx_calls(0, 0) == 0,
          [("a press the reader never saw must not read OK", _tap_verdict(2, [1, 1, 0, 0], 1, 1) == "OK"),
           ("an ignored press must not read as a receiver miss", _tap_verdict(2, [2, 1, 0, 1], 1, 0).startswith("RX")),
           ("one received over (boundaries 0, matched 15) must count as a call heard", tap_rx_calls(0, 15) != 1),
           ("a receiver that ended every aired call must not read as a miss", _tap_verdict(1, [1, 1, 0, 0], 1, 1) != "OK")])
    _le = ("  free-wheel: ... term-ended=17\n  last end (3 since boot): why=W ms after the last delivery: 0x08 parsed=- 0x0d parsed=180"
           " taken=182 ev=0d term=- park=190 tick-gap-max=14\n  last call: at-risk checked=4 damaged=0  live=0\n")
    check("_last_end: the timed call-end line, whole and alone; None on a firmware without it",
          _last_end(_le) == "last end (3 since boot): why=W ms after the last delivery: 0x08 parsed=- 0x0d parsed=180 taken=182 ev=0d"
                            " term=- park=190 tick-gap-max=14" and _last_end("burst FH: ON  every 1 ...\n  last call: x") is None,
          [("the match must stop at tick-gap-max (not run into the next line)", "last call" in (_last_end(_le) or "")),
           ("a firmware without the line must not invent one", _last_end("last call: at-risk") is not None)])
    # rxwalk= / rxpre=: a step of several writes is ONE step (a re-latch must not be split by a settle), bad fields refuse
    def _raises(fn, spec):
        try: fn(spec)
        except ValueError: return True
        return False
    _relatch = "30:4006+29:6b+2a:6c08+30:4026"
    _mut_split = lambda spec: [[w] for st in _walk_parse(spec) for w in st]                 # every write its own step
    def _mut_drop(spec):                                                                    # a field with no value is skipped
        return [[tuple(int(x, 16) for x in w.split(":")) for w in st.split("+") if ":" in w] for st in spec.split(",") if st]
    check("rxwalk/rxpre: `+` joins one step's writes; a bad field refuses",
          _walk_parse("1f:9af2") == [[(0x1F, 0x9AF2)]] and _walk_parse("") == []
          and _walk_parse(_relatch + ",1f:9af3") == [[(0x30, 0x4006), (0x29, 0x6B), (0x2A, 0x6C08), (0x30, 0x4026)], [(0x1F, 0x9AF3)]]
          and _raises(_walk_parse, "30:4006+2a") and _raises(_walk_parse, "30:4006+2a:zz") and _raises(_walk_parse, "130:1")
          and _raises(_walk_parse, "30:14026"),
          [("a re-latch split into separate steps (the receiver left disabled across a settle)",
            _mut_split(_relatch) == [[(0x30, 0x4006), (0x29, 0x6B), (0x2A, 0x6C08), (0x30, 0x4026)]]),
           ("a write with no value silently dropped (the enable dropped and never raised)", _raises(_mut_drop, "30:4006+2a"))])
    _st = _walk_parse("2a:6c00,2a:6c04,2a:6c08")
    check("rxpre: over k takes step k (cycling), one step per over",
          _pre_for(_st, 0) == [[(0x2A, 0x6C00)]] and _pre_for(_st, 2) == [[(0x2A, 0x6C08)]] and _pre_for(_st, 3) == [[(0x2A, 0x6C00)]]
          and _pre_for([], 5) == [],
          [("every step applied to every over (the last offset wins, every over measures the same one)", _st == [[(0x2A, 0x6C08)]]),
           ("every over takes the first step", _pre_for(_st, 0) == [[(0x2A, 0x6C08)]])])
    check("a retired `bias:` item is refused, never sent as a register write",
          _raises(_walk_parse, "bias:c") and _raises(_walk_parse, "2a:6c00+bias:0") and _walk_cmd((0x2A, 0x6C08)) == "rf wv 0x2a 0x6c08",
          [("a `bias:` item accepted (it would be sent to firmware that has no such command)", not _raises(_walk_parse, "bias:c"))])
    _hb = "  since boot: tx-hops=751 rx-hops=752 fw-hops=0 skipped=0 parks=2 tx-late=0 concealed=0 rehunts=1 relatch=249 slotlost-rehunts=0\n"
    check("the receiver's re-latch count is `hop burst`'s since-boot relatch=; a reply without it is None (not annotated)",
          _relatch_parse(_hb) == 249 and _relatch_parse("  since boot: rx-hops=5 relatch=0 x") == 0
          and _relatch_parse("  since boot: tx-hops=1 rx-hops=2 concealed=0 rehunts=1") is None        # firmware before the re-latch count
          and _relatch_parse("xrelatch=7 no-relatch=9") is None and _relatch_parse(None) is None,
          [("a missing line read as zero re-latches (a dead read would look like the non-firing case)", _relatch_parse("") == 0),
           ("another counter's tail read as the count (`x-relatch=9`)", _relatch_parse("  since boot: x-relatch=9") == 9)])
    _sw = ("sct", (0x00, 0x6B, 0x08, 0x00, 0x03))
    check("rxpre sct:<type>.<id>.<bytes> is one raw frame, two-digit hex, never a register write",
          _walk_parse("sct:00.6b.08.00.03") == [[_sw]] and _walk_cmd(_sw) == "sct 00 6b 08 00 03"
          and _walk_name(_sw) == "sct=00.6b.08.00.03" and len(_walk_cmd(("sct", (0,) * 14))) <= 60
          and _raises(_walk_parse, "sct:00") and _raises(_walk_parse, "sct:00.6b.100") and _raises(_walk_parse, "sct:00.6b.zz"),
          [("the bytes sent in decimal (107 for 0x6b)", ("sct " + " ".join(str(b) for b in _sw[1])) == _walk_cmd(_sw)),
           ("the frame sent as a register write", ("rf wv 0x%x 0x%x" % (0, 0x6B)) == _walk_cmd(_sw)),
           ("a one-byte frame accepted (a type with no field)", not _raises(_walk_parse, "sct:00"))])
    _pg = "=== rf page0\r\nAT1846S bank 0 (0x00-0x7F) (0x7F 0000):\r\n" + "".join(
        "  %02x:%s\r\n" % (i, "".join(" %04X" % (0x100 * i + j) for j in range(8))) for i in range(0, 0x80, 8))
    _pgw = _walk_read(("rd", "all"), _pg)
    check("rd:<reg> / rd:all are READS (rf r / rf page0), parsed whole, and a step of reads is not a re-latch",
          _walk_parse("rd:22+rd:ALL,13:b100") == [[("rd", 0x22), ("rd", "all")], [(0x13, 0xB100)]]
          and _walk_cmd(("rd", 0x22)) == "rf r 0x22" and _walk_cmd(("rd", "all")) == "rf page0"
          and _walk_name(("rd", 0x22)) == "rd=22" and _walk_name(("rd", "all")) == "rd=all"
          and _raises(_walk_parse, "rd:80") and _raises(_walk_parse, "rd:zz") and _raises(_walk_parse, "rd")
          and _walk_read(("rd", 0x22), "=== rf r 0x22\r\nreg 22 = B653\r\n") == "r22=b653"
          and _pgw is not None and _pgw.split()[0] == "pg0" and len(_pgw.split()) == 129
          and _pgw.split()[1] == "0000" and _pgw.split()[0x22 + 1] == "2002" and _pgw.split()[128] == "7807"
          and not _walk_is_relatch(_walk_parse("rd:all+rd:all+rd:22")[0]) and _walk_is_relatch(_walk_parse(_relatch)[0])
          and _walk_is_relatch(_walk_parse(_relatch + "+rd:all")[0]) and not _walk_is_relatch([(0x1F, 0x9AF2)]),
          [("a read sent as a write of zero", _walk_cmd(("rd", 0x22)).startswith("rf wv")),
           ("another register's reply taken as this one's", _walk_read(("rd", 0x22), "reg 23 = 1234") is not None),
           ("an empty reply read as a value", _walk_read(("rd", 0x22), "") is not None),
           ("a dump with a row missing scored as the whole bank", _walk_read(("rd", "all"), _pg.replace("  40:", "  4x:")) is not None),
           ("a step of three reads treated as a re-latch (3 s settle + a word read-back per read step)",
            _walk_is_relatch([("rd", "all")] * 3)),
           ("a register above 7F accepted", not _raises(_walk_parse, "rd:80"))])
    check("dir= takes rx2tx / tx2rx / both; the older c2d / d2c name the same directions",
          _dirs("rx2tx", "R", "T") == [("R", "T")] and _dirs("tx2rx", "R", "T") == [("T", "R")]
          and _dirs("both", "R", "T") == [("R", "T"), ("T", "R")] and _dirs("c2d", "R", "T") == _dirs("rx2tx", "R", "T")
          and _dirs("d2c", "R", "T") == _dirs("tx2rx", "R", "T") and _dirs("x2y", "R", "T") is None,
          [("an older script's dir=c2d refused", _dirs("c2d", "R", "T", aliases={}) is not None),
           ("c2d and d2c swapped", _dirs("c2d", "R", "T", aliases={"c2d": "tx2rx"}) == [("R", "T")])])
    # members= (dir=matrix): a net that is not every radio on the bench (joinota passes the radios holding the net's key)
    _ids = [("tx", "T"), ("rx", "R"), ("m2", "M"), ("m3", "N")]
    def _refused(*a):
        try: members_of(*a)
        except C.B.BenchError: return True
        return False
    _want = lambda r: r == ["T", "R", "M"]
    _drop = lambda spec, ids: [sid for tag, sid in ids if tag in spec.split(",")]    # the mutant: filters, never refuses
    check("members=: only the named radios, in the bench's order; an unknown name or fewer than two refused",
          _want(members_of("m2,tx,rx", _ids)) and members_of(None, _ids) is None and members_of("", _ids) is None
          and _refused("tx,m9", _ids) and _refused("tx", _ids),
          [("no filter (every bench radio)", _want([s for _, s in _ids])),
           ("the names' order instead of the bench's", _want(["M", "T", "R"])),
           ("an unknown name dropped silently, no refusal",
            _want(_drop("m2,tx,rx", _ids)) and _drop("tx,m9", _ids) is None)])
    _mx = [("T", "R"), ("T", "M"), ("R", "T"), ("R", "M"), ("M", "T"), ("M", "R")]
    check("dir=matrix = every ordered pair of the members (three radios: six directions); with no members, the pair",
          _dirs("matrix", "R", "T", members=["T", "R", "M"]) == _mx and _dirs("matrix", "R", "T") == [("T", "R"), ("R", "T")]
          and ALL_MEMBERS({"dir": "matrix"}) and not ALL_MEMBERS({"dir": "both"}) and not ALL_MEMBERS({}),
          [("one direction per pair (combinations, not ordered pairs)",
            [(a, b) for i, a in enumerate("TRM") for b in "TRM"[i + 1:]] == _mx),
           ("the pair's two directions only", _dirs("both", "R", "T") == _mx)])
    # keyedge=: the key lands so the sender's edge falls <after> ms after it — anchored on the SEND time, never the reply
    def _ek_ok(fn):
        t = fn(1000.0, 2500, 7300, 0.0, 1000.0)          # edge at 1002.5 (+ 8 s dwells); 7.3 s before one, >= 3 s ahead
        u = fn(1000.0, 2500, 1000, 3.0, 1000.0)          # rxfg's 3 s lead: the margin counts from the aim's sleep
        return abs(t - 1003.2) < 1e-6 and abs((1002.5 + 8.0) - t - 7.3) < 1e-6 and abs(u - 1009.5) < 1e-6
    _arrival = lambda ts, e, a, l, n: _edge_key_time(ts + 0.4, e, a, l, n)            # anchored on the reply's arrival
    _sign = lambda ts, e, a, l, n: _edge_key_time(ts, e, -a, l, n)                    # the edge placed BEFORE the key
    def _nomargin(ts, e, a, l, n):                                                     # no whole-dwell step forward
        return ts + e / 1000.0 - a / 1000.0
    check("keyedge: key at edge - after (send-anchored), stepped by dwells past the 3 s margin + lead",
          _ek_ok(_edge_key_time), [("reply-arrival anchor", _ek_ok(_arrival)), ("edge before the key", _ek_ok(_sign)),
                                   ("no margin step (a key in the past)", _ek_ok(_nomargin))])
    print("vbert selftest: %s" % ("PASS" if not bad else "%d FAILED" % bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(_selftest() if "--selftest" in sys.argv else 0)
