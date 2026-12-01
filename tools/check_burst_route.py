"""check_burst_route — every CHAN_D-parking reader counts the SCT ready-for-next (0x43); the control stash is fed ONLY from lc77_note (0x77), never from inbound 0x43.

sct.inc.c has three readers that pull frames off the SCT bus, plus chan_d_recv in voice.inc.c, and each one DISCARDS
what it does not explicitly route — so a new reader, or a new field, added at one site and not the others loses frames.

An inbound 0x43 is the SCT's ready-for-next to the TRANSMITTER (the stock reply parser sets a ready bit, and its event
dispatch then sends the next queued burst), NOT a received control burst: every RECEIVED non-voice burst arrives as
field 0x77 / TYPE 0x30 into lc77_note(). So:

  RULE 1  every reader that parks CHAN_D (`cdstash_push(f, len)`) also counts the ready-for-next
          (`sct_note_rdy43(<type>)`) in the same reader — the bench reads that count to see the pacing.
  RULE 1c the count is TYPE-gated as stock's: sct_note_rdy43 counts `type == 0x20u` as the ready-for-next and every
          other TYPE apart (stock sets its ready bit for TYPE 0x20 only), and both readers pass the frame's OWN type —
          a literal there is type-blind again.
  RULE 1d the CHAN_D walker reads a frame's head (field id, payload[0]) by LEN16 — `hpi_body_head_n(blen)` and
          payload[0] only under `headn >= 2u`: reading both for a LEN16=1 `20 43` takes its pad, and the pad read after
          it is the next frame's 0x84.
  RULE 2  `cbstash_push(` is called from exactly ONE place: ctlb_rx_route77 in ctl_burst_rx.inc.c. An inbound reader
          that parks 0x43 into the control stash has created a wrong-field feed.
  RULE 3  lc77_note() calls ctlb_rx_route77() — the one feed is actually connected.
  RULE 4  every function that lifts frames with sct_rd_frame() also calls sct_route_frame() — the ONE inbound route —
          or marks the read `ROUTE-EXEMPT: <why>` on the same line (the SCT flash loader, where no radio mode is live).
          A reader with no route bins every NAK, self-report, NEW_EVENT and CHAN_D it lifts (the keyed terminator
          pump's wait, for one); a route-by-copy can mis-bind an `else` and send CHAN_D to the ctl-other census too.
  RULE 5  hw_leave_dmr_tx pumps its 0x43/0x02 terminator ONLY inside a keyed test (`if(g_tx_active || g_rf_dir ==
          RFDIR_TX)`). It is also the idle teardown (bench make_safe -> `dmr2 stop`); an unconditional terminator into a
          receiving SCT draws `T05 17 01`, which stock's parser (and this firmware's, since RULE 4 routes it) reads as
          "reset + reload me".
  RULE 5b the leave's VOCODER_SEL=0x10 settle is its REPLY wait, once: `hw_set(F_VOCODER, 0x10); hw_converge_locked();`
          (the converge waits for the field's reply) with NO fixed rf_msdelay after it before the next write. Stock
          sends 0x10 and polls for its reply; a fixed sleep after the reply wait adds its length (91 ms) to every
          un-key.
  RULE 8  `sct tape listen` — this file's pure-listener reader — clears the key/rx trigger and the wrap before it
          records: an armed trigger restarts the tape mid-listen, and the boot fault watch's wrap makes a fill-once
          report describe the LAST bytes.
  RULE 9  every HPI frame read (sct_rd_frame / sct_drain_frames) runs with chip select asserted: the last write to
          HPI_CS before the call, in the same function, is GD_BRR. A read with CS high returns the pull-ups (`ff`), so
          the FM event service would never lift the SCT's 0x0c/0x10 after the warm DMR->FM switch.
  RULE 10 hpi_read_byte is the 878's read: CS low, nRD low, delay, data dir in, IDR read, nRD high, CS high — one CS
          pulse per byte, IRQs masked across it. Holding CS across a frame (the 868 shape) over-reads a half-written
          frame. With the primitive asserting CS itself RULE 9 cannot fail at runtime; it stays as the callers' shape
          check.
  RULE 11 the reply-lag check: sct_send_raw records each sent field in the recent-sends ring, BOTH echo waits
          (sct_wait_drain_f, sct_wait_field_echo) report to sct_lag_note, and the THIRD lag wait in a row raises E-0203
          ctx C0 ONCE (`== 3u`) AND requests stock's full reload (g_sct_rpt_reload) — a lag must not outlive its detection.
  RULE 12 the read settle: both frame readers (sct_rd_frame, chan_d_recv_raw) wait HPI_RD_SETTLE_US after PD5 asserts
          before the first byte — a read within microseconds of PD5 over-reads a frame the SCT is still writing.
  RULE 13 `sct tape <word>` arms the bare tape ONLY for no word, `on` or `wrap`: any other word falling through to that
          arm would disarm the boot fault watch and discard a FROZEN capture (a retired word typed from habit).
  RULE 14 every SCT load names the OPERATIONAL personality: sct_boot / sct_boot_stream take 0 or
          hw_sct_personality(...), and only sct.inc.c (the loader + the explicit `sct boot|ensure <mode>`) passes a
          variable. A load that names a literal personality (1 = V2.01.06PE) and leaves it makes the radio raise E-0201
          ~5/s until a reboot.
It is deliberately dumb — it counts and compares — because the failure it guards is someone adding a reader and
remembering only CHAN_D, or "fixing" a control-burst loss by parking 0x43 again.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

MON = fwsrc.MON
SRC = fwsrc.path("sct.inc.c")
VOICE = fwsrc.path("voice.inc.c")
RXU = fwsrc.path("ctl_burst_rx.inc.c")

def strip_comments(s):
    out, i, n = [], 0, len(s)
    while i < n:
        if s.startswith("/*", i):
            j = s.find("*/", i + 2); j = n if j < 0 else j + 2
            out.append("".join(c if c == "\n" else " " for c in s[i:j])); i = j
        elif s.startswith("//", i):
            j = s.find("\n", i); j = n if j < 0 else j
            out.append(" " * (j - i)); i = j
        else:
            out.append(s[i]); i += 1
    return "".join(out)

def main():
    if not os.path.exists(SRC):
        print("check_burst_route SKIP: sct.inc.c not present"); return 0
    src = strip_comments(open(SRC).read())
    line = lambda p: src.count("\n", 0, p) + 1
    cd = [m.start() for m in re.finditer(r"\bcdstash_push\s*\(\s*f\s*,", src)]
    r43 = [m.start() for m in re.finditer(r"\bsct_note_rdy43\s*\(\s*\w+\s*\)", src)]
    if not cd:
        print("check_burst_route FAILED: no cdstash_push call sites found — did sct.inc.c change shape?")
        return 1
    # RULE 1: one rdy43 count per CHAN_D park, in the same reader (adjacent), sct.inc.c
    r43_sites = list(r43)
    for a in cd:
        near = [b for b in r43_sites if abs(line(a) - line(b)) <= 4]
        if not near:
            print("check_burst_route FAILED: the reader parking CHAN_D at sct.inc.c:%d does not count the "
                  "SCT's ready-for-next (sct_note_rdy43) — every inbound reader must." % line(a))
            return 1
        r43_sites.remove(near[0])
    # RULE 1, the fourth reader: the frame WALKER in voice.inc.c — found by BEHAVIOUR (it censuses
    # every field it walks past with cd_note(fid, ...)), not by name: chan_d_recv is a wrapper and
    # the walker is chan_d_recv_raw today; tomorrow it may be split again.
    if os.path.exists(VOICE):
        v = strip_comments(open(VOICE).read())
        starts = [m.start() for m in re.finditer(r"^static\s[^\n;]*?\w+\s*\([^;]*?\)\s*\{", v, re.M)]
        walkers = 0
        for i, st in enumerate(starts):
            body = v[st: starts[i + 1] if i + 1 < len(starts) else len(v)]
            if re.search(r"\bcd_note\s*\(\s*fid\b", body):
                walkers += 1
                if not re.search(r"\bsct_note_rdy43\s*\(\s*\w+\s*\)", body):
                    name = re.match(r"static\s[^\n;]*?(\w+)\s*\(", body).group(1)
                    print("check_burst_route FAILED: %s (voice.inc.c) walks inbound frames (cd_note) and does "
                          "not count the ready-for-next (sct_note_rdy43) — it is an inbound reader too." % name)
                    return 1
        if walkers == 0:
            print("check_burst_route FAILED: no frame walker (cd_note(fid, ...)) found in voice.inc.c — "
                  "did the reader change shape?")
            return 1
    # RULE 1c: the ready-for-next is TYPE 0x20 only, and each reader passes the frame's own type
    nd = re.search(r"static inline void sct_note_rdy43\(uint8_t type\)\{(.*?)\n\}", src, re.S)
    if not nd or not re.search(r"if\(type == 0x20u\) g_sct_rdy43\+\+; else g_sct_in43_other\+\+;", nd.group(1)):
        print("check_burst_route FAILED: sct_note_rdy43 does not count ONLY TYPE 0x20 as the ready-for-next (other TYPEs "
              "apart) — stock's rule; a 05 43 05 refusal reads as the SCT taking the terminator")
        return 1
    rf = re.search(r"static void sct_route_frame\(uint8_t type, const uint8_t \*f, int len\)\{(.*?)\n\}", src, re.S)
    if not rf or not re.search(r"f\[0\] == 0x43u\)\{ sct_note_rdy43\(type\); return; \}", rf.group(1)):
        print("check_burst_route FAILED: sct_route_frame does not hand the frame's own TYPE to sct_note_rdy43")
        return 1
    if os.path.exists(VOICE):
        v = strip_comments(open(VOICE).read())
        if not re.search(r"if\(fid == 0x43u\) sct_note_rdy43\(ftype\);", v):
            print("check_burst_route FAILED: chan_d_recv does not hand the frame's own TYPE (ftype) to sct_note_rdy43")
            return 1
        # RULE 1d: the walker's head is LEN16-bounded
        if not re.search(r"const uint16_t headn = g_dmr_rx_stockrd \? hpi_body_head_n\(blen\) : 2u;", v) \
           or not re.search(r"if\(headn >= 2u\)\{ len=hpi_read_byte\(\); budget--; bgot=2; \}", v) \
           or not re.search(r"uint8_t fid=hpi_read_byte\(\); budget--; bgot=1;", v) \
           or not re.search(r"if\(g_dmr_rx_stockrd && !blen\) continue;", v):
            print("check_burst_route FAILED: chan_d_recv reads a frame's head without LEN16 — a LEN16=1 frame (20 43) gives "
                  "up its pad as payload[0] and the next frame's 0x84 as its pad")
            return 1
        hb = re.search(r"static inline uint16_t hpi_body_head_n\(uint16_t blen\)\{(.*?)\n\}", src, re.S)
        if not hb or "return blen < 2u ? blen : 2u;" not in hb.group(1):
            print("check_burst_route FAILED: hpi_body_head_n is not min(LEN16, 2)"); return 1
    # RULE 2: nobody parks inbound 0x43 as a control burst; the stash has ONE feed
    for path in (SRC, VOICE):
        if not os.path.exists(path): continue
        t = strip_comments(open(path).read())
        for mm in re.finditer(r"\bcbstash_push\s*\(", t):
            print("check_burst_route FAILED: %s:%d calls cbstash_push — an inbound reader must not park "
                  "0x43 as a control burst (it is the TX ready-for-next). The one feed is "
                  "ctlb_rx_route77 in ctl_burst_rx.inc.c." % (os.path.basename(path), t.count("\n", 0, mm.start()) + 1))
            return 1
    if os.path.exists(RXU):
        r = strip_comments(open(RXU).read())
        calls = [m.start() for m in re.finditer(r"\bcbstash_push\s*\(\s*b\s*,", r)]
        if len(calls) != 1:
            print("check_burst_route FAILED: ctl_burst_rx.inc.c must feed the stash from exactly one place "
                  "(ctlb_rx_route77); found %d" % len(calls))
            return 1
    # RULE 3: the feed is connected — lc77_note calls the router
    m = re.search(r"\bstatic\s+void\s+lc77_note\s*\(", src)
    if not m:
        print("check_burst_route FAILED: lc77_note not found in sct.inc.c"); return 1
    body = src[m.start(): src.find("\nstatic ", m.end())]
    if not re.search(r"\bctlb_rx_route77\s*\(\s*b\s*,\s*n\s*\)", body):
        print("check_burst_route FAILED: lc77_note does not call ctlb_rx_route77(b, n) — the control "
              "stash has no feed; every received data burst would be dropped.")
        return 1
    # RULE 4: every sct_rd_frame reader routes (function granularity), or is exempt on the call line
    readers = 0
    for fn in ("sct.inc.c", "voice.inc.c", "rf.inc.c", "engine.inc.c", "mode_dmr.inc.c"):
        path = fwsrc.path(fn)
        if not os.path.exists(path): continue
        raw = open(path).read()
        t = strip_comments(raw)
        rawlines = raw.split("\n")
        starts = [m.start() for m in re.finditer(r"^static\s[^\n;]*?\w+\s*\([^;]*?\)\s*\{", t, re.M)]
        for mm in re.finditer(r"\bsct_rd_frame\s*\(", t):
            ln = t.count("\n", 0, mm.start()) + 1
            if re.match(r"static\s+int\s+sct_rd_frame\b", t[t.rfind("\n", 0, mm.start()) + 1:mm.end()].strip()):
                continue                                   # the definition / declaration itself
            prior = [st for st in starts if st <= mm.start()]
            if not prior: continue
            st = prior[-1]; nxt = [x for x in starts if x > st]
            body = t[st: nxt[0] if nxt else len(t)]
            readers += 1
            if "sct_route_frame(" in body: continue
            if "ROUTE-EXEMPT:" in rawlines[ln - 1]: continue
            name = re.match(r"static\s[^\n;]*?(\w+)\s*\(", body).group(1)
            print("check_burst_route FAILED: %s:%d %s lifts frames with sct_rd_frame() and never calls "
                  "sct_route_frame() — every frame it is not waiting for is BINNED. "
                  "Route it, or mark the read `ROUTE-EXEMPT: <why>` on that line." % (fn, ln, name))
            return 1
    # RULE 5: the leave's terminator is keyed-only
    eng = fwsrc.path("engine.inc.c")
    if os.path.exists(eng):
        e = strip_comments(open(eng).read())
        mm = re.search(r"static void hw_leave_dmr_tx\(uint32_t khz, uint8_t cc\)\{", e)
        if not mm:
            print("check_burst_route FAILED: hw_leave_dmr_tx not found in engine.inc.c"); return 1
        body = e[mm.end(): e.find("\nstatic ", mm.end())]
        pump = body.find("hw_pump_one()")
        guard = re.search(r"if\(\s*g_tx_active\s*\|\|\s*g_rf_dir\s*==\s*RFDIR_TX\s*\)\s*\{", body)
        # ONE terminator per un-key: a key whose un-key already aired it skips the leave's
        once = re.search(r"if\(g_unkey_term_aired\) g_leave_term_skipped\+\+;\s*else if\(\s*g_tx_active", body)
        if pump >= 0 and (not once or "g_unkey_term_aired = 0u;" not in body[pump:]):
            print("check_burst_route FAILED: hw_leave_dmr_tx airs a SECOND terminator after the un-key's own (or never "
                  "clears g_unkey_term_aired) — stock's un-key airs one"); return 1
        ud = strip_comments(open(fwsrc.path("mode_dmr.inc.c")).read())
        if not re.search(r"sct_wait_drain\(\"dterm\", SCT_ACK_MS, 16, 0\); g_unkey_term_aired = 1u; \}", ud):
            print("check_burst_route FAILED: dmr_drv_tx_unkey does not mark its terminator aired — the leave pumps a "
                  "second one"); return 1
        if pump < 0 or not guard or guard.start() > pump or body.find("}", guard.end()) < pump:
            print("check_burst_route FAILED: hw_leave_dmr_tx pumps its terminator outside the keyed test — an idle "
                  "`dmr2 stop` airs a burst into a receiving SCT, which answers 17-01 = reload")
            return 1
        # RULE 5b: the vocoder settle is the converge's reply wait, once — no fixed sleep after it
        voc = body.find("hw_set(F_VOCODER, 0x10); hw_converge_locked();")
        nxt = body.find(";", body.find("hw_converge_locked();", voc) + len("hw_converge_locked();")) if voc >= 0 else -1
        after = body[voc + len("hw_set(F_VOCODER, 0x10); hw_converge_locked();"): nxt + 1] if voc >= 0 else ""
        if voc < 0 or body.count("F_VOCODER") != 1 or re.search(r"\b(rf_msdelay|dwt_delay_us|k_sleep)\s*\(", after):
            print("check_burst_route FAILED: hw_leave_dmr_tx's VOCODER_SEL=0x10 is not `hw_set(F_VOCODER, 0x10); "
                  "hw_converge_locked();` followed directly by the next write — the settle is the reply wait the converge "
                  "already does, once (stock sct_vocoder_sel_relay_10); a fixed sleep after it re-adds 91 ms to every "
                  "un-key")
            return 1
    # RULE 6: the DMR un-key's terminator goes only to an SCT the key actually TX-armed (a refused key leaves it RX)
    md = fwsrc.path("mode_dmr.inc.c")
    if os.path.exists(md):
        d = strip_comments(open(md).read())
        mm = re.search(r"static void dmr_drv_tx_unkey\(const engine_ctx \*c\)\{", d)
        body = d[mm.end(): d.find("\nstatic ", mm.end())] if mm else ""
        term = body.find("hw_burst_build(HW_OP_TERM")
        guard = re.search(r"if\(\s*g_dmr_tx_armed\s*\)\s*\{", body)
        if not mm or term < 0 or not guard or guard.start() > term:
            print("check_burst_route FAILED: dmr_drv_tx_unkey airs its terminator without the TX-armed test — a REFUSED key "
                  "pumps a terminator into a receiving SCT, which answers 17 01 = reset + reload")
            return 1
        for kf in (r"static void dmr_drv_tx_key\(const engine_ctx \*c\)\{", r"static void dmr_data_key\(const engine_ctx \*c\)\{"):
            km = re.search(kf, d)
            kb = d[km.end(): d.find("\nstatic ", km.end())] if km else ""
            if not re.search(r"run_table\(dmr_(tx|data)_arm\);\s*\n\s*g_dmr_tx_armed = [12]u;", kb):
                print("check_burst_route FAILED: %s does not mark g_dmr_tx_armed right after its TX arm — the un-key would "
                      "withhold the terminator a keyed over owes" % kf.split("(")[0].split()[-1].replace("\\", ""))
                return 1
        # RULE 6b: the VOICE arm marks 1 and the DATA arm 2, and a voice un-key waits for the SCT to TAKE the terminator
        # (dmr_tx_drain_to_terminator, as stock does) with the pre-send ready-for-next snapshot — not a fixed 4-record
        # pump, which drops WORK_MODE ~44 ms after the terminator and cuts the queued frames + terminator.
        tk = re.search(r"static void dmr_drv_tx_key\(const engine_ctx \*c\)\{", d)
        tkb = d[tk.end(): d.find("\nstatic ", tk.end())] if tk else ""
        dk = re.search(r"static void dmr_data_key\(const engine_ctx \*c\)\{", d)
        dkb = d[dk.end(): d.find("\nstatic ", dk.end())] if dk else ""
        snap = body.find("uint32_t rdy0 = g_sct_rdy43;")
        send = body.find("sct_send(0x05, f, (uint32_t)n)")
        # RULE 6e: a VOICE over still on the air sends its terminator with NO blocking wait — the relay loop below (hop
        # ticks included) is the wait. `sct_wait_drain("dterm")` returns at the SCT's next slot (measured 58 ms), and
        # the retune the last relay edge made due would wait behind it: one burst airs on the previous burst's channel
        # (21 of 24 echoes measured that way), and the receiver has to free-wheel a slot to meet the terminator. A data
        # over, and a voice over whose PA has dropped, keep the wait: _on_air must be exactly the rule the two waits
        # below use.
        on_air = re.search(r"const uint8_t _on_air = \(uint8_t\)\(g_dmr_tx_armed == 1u && g_tx_active\);", body)
        nb = re.search(r"sct_send\(0x05, f, \(uint32_t\)n\); if\(!_on_air\) sct_wait_drain\(\"dterm\", SCT_ACK_MS, 16, 0\);", body)
        if not on_air or not nb or on_air.start() > nb.start() or body.count('sct_wait_drain("dterm"') != 1:
            print("check_burst_route FAILED: dmr_drv_tx_unkey blocks on the terminator's answer while a voice over is still on "
                  "the air (or skips that wait for a data over / a dropped PA) — nothing is relayed and nothing hops for the "
                  "~58 ms to the SCT's next slot: the retune already due lands a slot late and the burst before the "
                  "terminator airs on the previous channel")
            return 1
        # ...while the PA is still keyed (a cap/TOT/interlock-ended sustain has nothing left to air)
        wait = re.search(r"if\(g_dmr_tx_armed == 1u && g_tx_active\) g_unk_hang_relays = \(uint32_t\)dmr_tx_drain_to_terminator\(rdy0\);", body)
        fn = re.search(r"static int dmr_tx_drain_to_terminator\(uint32_t rdy0\)\{(.*?)\n\}", d, re.S)
        # the relay loop itself is the ONE un-key wait both stages use (dmr_tx_unkey_wait)
        lp = re.search(r"static int dmr_tx_unkey_wait\(const uint32_t \*ctr, uint32_t base, uint32_t t0, uint32_t bound_ms\)\{(.*?)\n\}", d, re.S)
        if not re.search(r"run_table\(dmr_tx_arm\);\s*\n\s*g_dmr_tx_armed = 1u;", tkb) \
           or not re.search(r"run_table\(dmr_data_arm\);\s*\n\s*g_dmr_tx_armed = 2u;", dkb) \
           or snap < 0 or send < 0 or snap > send or not wait or not fn or not lp \
           or "dmr_tx_unkey_wait(&g_sct_rdy43, rdy0, DWT_CYCCNT, DMR_UNKEY_TERM_WAIT_MS)" not in fn.group(1) \
           or not re.search(r"while\(\*\(const volatile uint32_t \*\)ctr == base && \(DWT_CYCCNT - t0\) / CYCLES_PER_MS < bound_ms\)\{", lp.group(1)) \
           or not re.search(r"#define DMR_UNKEY_TERM_WAIT_MS 410u\b", d) or not re.search(r"tx_relay_service\(", lp.group(1)) \
           or not re.search(r"\bfh_hop_tick\(g_dmr_rly\);", lp.group(1)):
            print("check_burst_route FAILED: the voice un-key no longer waits for the SCT to take its terminator while relaying "
                  "(snapshot g_sct_rdy43 BEFORE the send; dmr_tx_drain_to_terminator for g_dmr_tx_armed == 1, bounded by "
                  "stock's 10 + 100 x 4 = DMR_UNKEY_TERM_WAIT_MS 410u) — #358: the queued frames and the terminator are cut "
                  "again, or the PA-hot wait has no bound but the interlock")
            return 1
        # RULE 6c: ...and then stays keyed until the SCT reports the message COMPLETE (17 0a self-report, stock's TX
        # exit), snapshotted BEFORE the terminator send, bounded by DMR_UNKEY_DONE_WAIT_MS 2000u, voice + PA keyed only.
        snap2 = body.find("uint32_t done0 = g_sct_txdone;")
        fn2 = re.search(r"static int dmr_tx_wait_complete\(uint32_t done0, uint32_t t0\)\{(.*?)\n\}", d, re.S)
        if snap2 < 0 or snap2 > send or not fn2 \
           or "if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hang_relays += (uint32_t)dmr_tx_wait_complete(done0, _u0);" not in body \
           or "dmr_tx_unkey_wait(&g_sct_txdone, done0, t0, DMR_UNKEY_DONE_WAIT_MS)" not in fn2.group(1) \
           or not re.search(r"#define DMR_UNKEY_DONE_WAIT_MS 2000u\b", d) \
           or body.find("dmr_tx_wait_complete(done0, _u0)") < body.find("dmr_tx_drain_to_terminator(rdy0)"):
            print("check_burst_route FAILED: the voice un-key no longer stays keyed until the SCT reports the message complete "
                  "(snapshot g_sct_txdone BEFORE the send; dmr_tx_wait_complete AFTER the terminator wait, voice + PA keyed, bounded "
                  "by DMR_UNKEY_DONE_WAIT_MS 2000u) — #443: the last 240 ms of every over is cut again")
            return 1
        # RULE 6d: BEFORE the terminator, the release hold — a voice over whose PA is still keyed keeps relaying
        # DMR_UNKEY_RELEASE_HOLD_MS 150u — a measured deviation from stock's 75 ms: at 75 the terminator overtook the
        # pipeline in 3/6 overs, 180 ms of pre-release speech lost — through the ONE loop on a counter nothing moves.
        # The release point (g_unk_rel_pos) is taken BEFORE the hold, the hold BEFORE the terminator is built and sent,
        # and the ready-for-next / complete snapshots after it (just before the send).
        hold = body.find("if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hold_relays = (uint32_t)dmr_tx_release_hold(_u0);")
        relp = body.find("g_unk_rel_pos = g_vb_txp;")
        build = body.find("int n = hw_burst_build(HW_OP_TERM, f);")
        fn3 = re.search(r"static int dmr_tx_release_hold\(uint32_t t0\)\{(.*?)\n\}", d, re.S)
        if hold < 0 or relp < 0 or build < 0 or not fn3 or not (relp < hold < build) or not (hold < snap and hold < snap2) \
           or not re.search(r"static const uint32_t k_still = 0u;", fn3.group(1)) \
           or "return dmr_tx_unkey_wait(&k_still, 0u, t0, DMR_UNKEY_RELEASE_HOLD_MS);" not in fn3.group(1) \
           or not re.search(r"#define DMR_UNKEY_RELEASE_HOLD_MS 150u\b", d) \
           or len(re.findall(r"\bk_still\b", d)) != 2:
            print("check_burst_route FAILED: the voice un-key no longer holds the measured 150 ms after the release BEFORE the terminator "
                  "(dmr_tx_release_hold(_u0) for a voice over with the PA keyed, after the release-point snapshot and before the "
                  "terminator build + the rdy0/done0 snapshots; DMR_UNKEY_RELEASE_HOLD_MS 150u (stock 75 lost 180 ms of pre-release speech in 3/6 overs) on the one loop with a counter "
                  "nothing moves) — #443: the speech delivered before the release is overtaken by the terminator again")
            return 1
        # a data over starts with an empty relay FIFO; the un-key tape freezes on a VOICE un-key only
        if "tx_relay_reset();" not in dkb or not re.search(r"const uint8_t _voice_unkey = \(uint8_t\)\(g_dmr_tx_armed == 1u\);", body) \
           or not re.search(r"if\(_voice_unkey\) tape_note_unkey\(\);", body) or len(re.findall(r"\btape_note_unkey\(\);", d)) != 1:
            print("check_burst_route FAILED: a data over keeps the previous voice over's relay FIFO (tx_relay_reset in dmr_data_key, "
                  "T3), or the un-key tape trigger fires on a data over's un-key")
            return 1
    # RULE 7: chan_d_recv sends inbound 0x43 to the ready-for-next count ONLY, as sct_route_frame does
    if os.path.exists(VOICE):
        v = strip_comments(open(VOICE).read())
        if not re.search(r"if\(fid != g_dmr_relay_fid && !is_lc && fid != 0x43u\)\{", v):
            print("check_burst_route FAILED: chan_d_recv hands inbound 0x43 to sct_inbound_ctrl as well as the ready-for-next "
                  "count — every keyed burst lands in ctl-other")
            return 1
    # RULE 8: the listen records in its own mode
    sc = strip_comments(open(SRC).read())
    li = sc.find('streq(argv[2],"listen")')
    lb = sc[li: sc.find("return;", li)] if li >= 0 else ""
    on = lb.find("g_tape_on=1;")
    if li < 0 or on < 0 or not re.search(r"g_tape_trig=0; g_tape_wrap=0;", lb[:on]):
        print("check_burst_route FAILED: `sct tape listen` records with a key/rx trigger or the fault watch's wrap still "
              "armed — the trigger restarts it mid-listen, the wrap keeps the last bytes")
        return 1
    if readers < 8:
        print("check_burst_route FAILED: only %d sct_rd_frame reader(s) found — did the readers change shape?" % readers)
        return 1
    # RULE 9: every HPI frame read runs with chip select ASSERTED. sct_rd_frame / sct_drain_frames never touch PD2
    # themselves; the caller does (GD_BRR = HPI_CS ... GD_BSRR = HPI_CS; hpi_data_in()). With CS high the SCT never
    # drives the bus, every read returns the pull-ups (`ff`), and the FM event service never lifts its 0x0c/0x10 — FM
    # after a DMR call end stays muted. The LAST write to HPI_CS before the call, in the same function, must be the
    # assert (GD_BRR); sct_drain_frames' own body is exempt (its callers are checked), as is a read marked
    # `CS-BY-CALLER: <why>` on its line.
    cs_readers = 0
    for fn in ("sct.inc.c", "voice.inc.c", "rf.inc.c", "engine.inc.c", "mode_dmr.inc.c", "mode_fm.inc.c"):
        path = fwsrc.path(fn)
        if not os.path.exists(path): continue
        raw = open(path).read()
        t = strip_comments(raw)
        rawlines = raw.split("\n")
        starts = [m.start() for m in re.finditer(r"^static\s[^\n;]*?\w+\s*\([^;]*?\)\s*\{", t, re.M)]
        for mm in re.finditer(r"\b(sct_rd_frame|sct_drain_frames)\s*\(", t):
            ln = t.count("\n", 0, mm.start()) + 1
            head = t[t.rfind("\n", 0, mm.start()) + 1:mm.end()].strip()
            if re.match(r"static\s+int\s+(sct_rd_frame|sct_drain_frames)\b", head):
                continue                                   # a definition / declaration
            prior = [st for st in starts if st <= mm.start()]
            if not prior: continue
            st = prior[-1]
            name = re.match(r"static\s[^\n;]*?(\w+)\s*\(", t[st:]).group(1)
            if name == "sct_drain_frames": continue        # CS held by each of its callers, checked there
            cs_readers += 1
            if "CS-BY-CALLER:" in rawlines[ln - 1]: continue
            last = None
            for w in re.finditer(r"GD_(BRR|BSRR)\s*=\s*([^;]*);", t[st:mm.start()]):
                if re.search(r"\bHPI_CS\b", w.group(2)): last = w.group(1)
            if last != "BRR":
                print("check_burst_route FAILED: %s:%d %s reads SCT frames with chip select %s — with PD2 high the SCT does not "
                      "drive the bus and every read returns the pull-ups (the FM event service never lifted a "
                      "0x0c/0x10). Assert it first: GD_BRR = HPI_CS; ... GD_BSRR = HPI_CS; hpi_data_in();"
                      % (fn, ln, name, "never asserted" if last is None else "released"))
                return 1
    if cs_readers < 11:
        print("check_burst_route FAILED: only %d HPI frame reader(s) found for the chip-select rule — did they change shape?"
              % cs_readers)
        return 1
    # RULE 10: the read primitive is the 878's, in that order.
    m = re.search(r"static uint8_t hpi_read_byte\(void\)\s*\{(.*?)\n\}", src, re.S)
    want = [r"mon_irq_save\(\)", r"GD_BRR\s*=\s*HPI_CS\s*;", r"GD_BRR\s*=\s*HPI_NRD\s*;", r"hpi_delay\(\)",
            r"hpi_data_in\(\)", r"GD_IDR", r"GD_BSRR\s*=\s*HPI_NRD\s*;", r"GD_BSRR\s*=\s*HPI_CS\s*;", r"mon_irq_restore\("]
    pos, body = 0, (m.group(1) if m else "")
    for w in want:
        k = re.search(w, body[pos:])
        if not k:
            print("check_burst_route FAILED: RULE 10 — hpi_read_byte is not the 878's read (stock's: CS low, nRD low, delay, "
                  "dir in, read, nRD high, CS high, under mon_irq_save): `%s` missing or out of order. One CS pulse per byte is "
                  "what the 878 does; holding CS across a frame over-read a half-written frame (#200 E-0202 B0)." % w.replace("\\", ""))
            return 1
        pos += k.end()
    # RULE 11: the reply-lag check is wired end to end.
    r11 = []
    if not re.search(r"g_sct_sent_fid\[g_sct_sent_w\+\+\s*&\s*7u\]\s*=\s*fields\[0\]", src):
        r11.append("sct_send_raw no longer records each sent field in the recent-sends ring")
    for w in ("sct_wait_drain_f", "sct_wait_field_echo"):
        mw = re.search(r"static int %s\(.*?\n\}" % w, src, re.S)
        if not mw or "sct_lag_note(" not in mw.group(0):
            r11.append("%s does not report to sct_lag_note" % w)
    ml = re.search(r"static void sct_lag_note\(.*?\n\}", src, re.S)
    if not ml or not re.search(r"\+\+g_lag_run\s*==\s*3u\s*\)\s*\{\s*fault_note\(\s*E_SCT_READ\s*,\s*0xC0u[^}]*g_sct_rpt_reload\s*=\s*1u", ml.group(0)):
        r11.append("sct_lag_note does not raise E-0203 C0 once AND request the reload, at the third lag wait in a row")
    if r11:
        print("check_burst_route FAILED: RULE 11 (reply-lag onset) — " + "; ".join(r11))
        return 1
    # RULE 12: the read settle in both frame readers.
    rf = re.search(r"static int sct_rd_frame\(.*?\n\}", src, re.S)
    if not rf or not re.search(r"hpi_owner_check\(0xfeu\);\s*if\(!\(GD_IDR & HPI_RDY\)\)\s*dwt_delay_us\(HPI_RD_SETTLE_US\);", rf.group(0)):
        print("check_burst_route FAILED: RULE 12 — sct_rd_frame no longer waits HPI_RD_SETTLE_US after PD5 before reading")
        return 1
    vs = strip_comments(open(VOICE).read())
    rc = re.search(r"static int chan_d_recv_raw\(.*?\n\}", vs, re.S)
    if not rc or not re.search(r"return -1;\s*\}\s*\}\s*dwt_delay_us\(HPI_RD_SETTLE_US\);\s*GD_BRR = HPI_CS;", rc.group(0)):
        print("check_burst_route FAILED: RULE 12 — chan_d_recv_raw no longer waits HPI_RD_SETTLE_US after PD5 before reading")
        return 1
    # RULE 14: every SCT load names the operational personality (0 / hw_sct_personality); a variable only in sct.inc.c.
    import glob
    for f in sorted(fwsrc.glob("*.inc.c") + [fwsrc.path("main.c")]):
        t = strip_comments(open(f, encoding="utf-8", errors="replace").read())
        for m in re.finditer(r"\bsct_boot(?:_stream)?\s*\(((?:[^()]|\([^()]*\))*)\)", t):
            arg = m.group(1).strip()
            if t[max(0, m.start() - 11):m.start()] == "static int ":
                continue                                        # the definition
            if arg == "0" or arg.startswith("hw_sct_personality("):
                continue
            if os.path.basename(f) == "sct.inc.c" and arg in ("mode", "(int)mode"):
                continue                                        # the loader itself + `sct boot|ensure <mode>`
            print("check_burst_route FAILED: RULE 14 — %s:%d loads the SCT as `%s`, not the operational personality "
                  "(0 / hw_sct_personality): a selftest that did that left both radios on V2.01.06PE raising E-0201"
                  % (os.path.basename(f), t.count("\n", 0, m.start()) + 1, m.group(0)))
            return 1
    # RULE 13: the bare tape arm refuses any other word, and returns before touching the tape.
    if not re.search(r'if \(argc>2 && !streq\(argv\[2\],"on"\) && !streq\(argv\[2\],"wrap"\)\)\{\s*puts_\("usage: sct tape[^"]*"\); return; \}'
                     r'\s*g_tape_wrap = \(argc>2 && streq\(argv\[2\],"wrap"\)\) \? 1 : 0;', src):
        print("check_burst_route FAILED: RULE 13 — `sct tape <word>` no longer refuses an unknown word before the bare arm "
              "(which disarms the boot fault watch and discards a frozen capture)")
        return 1
    print("check_burst_route: PASS — %d+1 inbound reader(s) count the ready-for-next; the control stash "
          "has ONE feed (lc77_note -> ctlb_rx_route77), no reader parks 0x43; %d sct_rd_frame reader(s) "
          "route or are exempt; %d HPI frame reader(s) read with chip select asserted" % (len(cd), readers, cs_readers))
    return 0



def _hpi_rd_fn():
    """hpi_read_byte()'s text as it stands in sct.inc.c: the RULE 10 mutations are built from its code lines."""
    m = re.search(r"static uint8_t hpi_read_byte\(void\)\s*\{.*?\n\}", open(SRC, encoding="utf-8").read(), re.S)
    if not m:
        raise SystemExit("check_burst_route SELFTEST BROKEN: hpi_read_byte() not found in sct.inc.c")
    return m.group(0)


def _hpi_rd_mut(fn, drop=None, swap=None):
    """Drop the line whose CODE matches `drop`, or swap the two lines whose code matches `swap` (comments ride along)."""
    lines = fn.split("\n")
    code = [strip_comments(l) for l in lines]
    find = lambda rx: [k for k, c in enumerate(code) if re.search(rx, c)]
    if drop:
        k = find(drop)
        assert len(k) == 1, "SELFTEST BROKEN: %r matches %d lines of hpi_read_byte" % (drop, len(k))
        del lines[k[0]]
    else:
        a, b = find(swap[0]), find(swap[1])
        assert len(a) == 1 and len(b) == 1, "SELFTEST BROKEN: %r matches %d / %r %d lines" % (swap[0], len(a), swap[1], len(b))
        lines[a[0]], lines[b[0]] = lines[b[0]], lines[a[0]]
    return "\n".join(lines)


def selftest():
    """Fault injection via the shared gateproof harness — both the historical defect and its inverse."""
    import gateproof
    rd = _hpi_rd_fn()
    return gateproof.prove(__file__, [
        # A NEW reader that parks CHAN_D and forgets the ready-for-next count.
        ("a new reader that parks CHAN_D but not the ready-for-next", "sct.inc.c", None,
         "\nstatic void zz_selftest_reader(const uint8_t *f, int len){\n"
         "    if(len>=2 && f[0]==0x01) cdstash_push(f, len);\n}\n"),
        # the INVERSE: someone re-creates the wrong-field feed.
        ("a reader that parks inbound 0x43 as a control burst", "sct.inc.c", None,
         "\nstatic void zz_selftest_bad(const uint8_t *f, int len){\n"
         "    if(len>=2 && f[0]==0x43) cbstash_push(f, len);\n}\n"),
        # the feed disconnected: lc77_note no longer routes to the stash.
        ("lc77_note no longer feeds the router", "sct.inc.c",
         "        ctlb_rx_route77(b, n);\n", "        /* ctlb_rx_route77(b, n); */\n"),
        # the fourth reader forgets the count.
        ("chan_d_recv no longer counts the ready-for-next", "voice.inc.c",
         "        if(fid == 0x43u) sct_note_rdy43(ftype);", "        "),
        # RULE 1c: type-blind again, three ways.
        ("sct_note_rdy43 counts every TYPE as ready-for-next", "sct.inc.c",
         "    if(type == 0x20u) g_sct_rdy43++; else g_sct_in43_other++;", "    (void)type; g_sct_rdy43++;"),
        ("sct_route_frame passes a literal TYPE", "sct.inc.c",
         "f[0] == 0x43u){ sct_note_rdy43(type); return; }", "f[0] == 0x43u){ sct_note_rdy43(0x20u); return; }"),
        ("chan_d_recv passes a literal TYPE", "voice.inc.c",
         "if(fid == 0x43u) sct_note_rdy43(ftype);", "if(fid == 0x43u) sct_note_rdy43(0x20u);"),
        # RULE 1d: the head over-read back, three ways.
        ("payload[0] read for every frame again", "voice.inc.c",
         "        if(headn >= 2u){ len=hpi_read_byte(); budget--; bgot=2; }", "        { len=hpi_read_byte(); budget--; bgot=2; }"),
        ("the head ignores LEN16", "voice.inc.c",
         "g_dmr_rx_stockrd ? hpi_body_head_n(blen) : 2u;", "g_dmr_rx_stockrd ? 2u : 2u;"),
        ("hpi_body_head_n always two", "sct.inc.c",
         "    return blen < 2u ? blen : 2u;", "    return 2u;"),
        ("a header-only frame reads a body", "voice.inc.c",
         "        if(g_dmr_rx_stockrd && !blen) continue;", "        "),
        # RULE 4: the slot-tick wait loses its route -> back to binning on the keyed pump.
        ("dmr_wait_slot_tick no longer routes what it lifts", "voice.inc.c",
         "              sct_route_frame(type, f, len);", ""),
        # RULE 4: a brand-new reader with no route.
        ("a new sct_rd_frame reader that bins", "sct.inc.c", None,
         "\nstatic void zz_selftest_bin(void){\n    uint8_t type, f[40]; int len=0;\n"
         "    while(sct_rd_frame(&type, f, 40, &len)){ }\n}\n"),
        # RULE 4: an exemption in a COMMENT on another line is not an exemption.
        ("...exempt marker on a different line does not count", "sct.inc.c", None,
         "\nstatic void zz_selftest_bin2(void){\n    uint8_t type, f[40]; int len=0;   /* ROUTE-EXEMPT: no */\n"
         "    while(sct_rd_frame(&type, f, 40, &len)){ }\n}\n"),
        # RULE 4 control: exempt on the call line passes.
        ("...the same reader marked ROUTE-EXEMPT on the call line", "sct.inc.c", None,
         "\nstatic void zz_selftest_ex(void){\n    uint8_t type, f[40]; int len=0;\n    GD_BRR = HPI_CS;   /* RULE 9: CS held */\n"
         "    while(sct_rd_frame(&type, f, 40, &len)){ }   /* ROUTE-EXEMPT: selftest */\n}\n", False),
        # RULE 9: the FM event service reads with chip select high again.
        ("the FM event read with CS high", "mode_fm.inc.c",
         "            GD_BRR = HPI_CS;\n            (void)sct_drain_frames(16);", "            (void)sct_drain_frames(16);"),
        # RULE 9: a brand-new reader that never asserts CS.
        ("a new frame reader with no chip select", "sct.inc.c", None,
         "\nstatic void zz_selftest_nocs(void){\n    uint8_t type, f[40]; int len=0;\n"
         "    while(sct_rd_frame(&type, f, 40, &len)){ sct_route_frame(type, f, len); }\n}\n"),
        # RULE 9 inverse: CS asserted, then RELEASED before the read — the last write to HPI_CS decides.
        ("chip select released before the read", "sct.inc.c", None,
         "\nstatic void zz_selftest_csoff(void){\n    uint8_t type, f[40]; int len=0;\n    GD_BRR = HPI_CS;\n    GD_BSRR = HPI_CS;\n"
         "    while(sct_rd_frame(&type, f, 40, &len)){ sct_route_frame(type, f, len); }\n}\n"),
        # RULE 9 control: asserted first passes.
        ("...the same reader with chip select asserted", "sct.inc.c", None,
         "\nstatic void zz_selftest_csok(void){\n    uint8_t type, f[40]; int len=0;\n    GD_BRR = HPI_CS;\n"
         "    while(sct_rd_frame(&type, f, 40, &len)){ sct_route_frame(type, f, len); }\n    GD_BSRR = HPI_CS; hpi_data_in();\n}\n", False),
        # RULE 5: the idle leave airs a terminator again.
        ("hw_leave_dmr_tx pumps the terminator unconditionally", "engine.inc.c",
         "    else if(g_tx_active || g_rf_dir == RFDIR_TX){\n        k_mutex_lock(&g_bus);",
         "    else if(1){\n        k_mutex_lock(&g_bus);"),
        # RULE 5b: the double vocoder settle comes back (the reply wait AND a fixed sleep).
        ("the leave sleeps 91 ms after the VOCODER_SEL reply again", "engine.inc.c",
         "    hw_set(F_VOCODER, 0x10); hw_converge_locked();",
         "    hw_set(F_VOCODER, 0x10); hw_converge_locked();\n    rf_msdelay(91);"),
        ("the leave stages VOCODER_SEL without waiting for its reply", "engine.inc.c",
         "    hw_set(F_VOCODER, 0x10); hw_converge_locked();", "    hw_set(F_VOCODER, 0x10);"),
        # RULE 5: two terminators per un-key again.
        ("the leave ignores the un-key's terminator", "engine.inc.c",
         "    if(g_unkey_term_aired) g_leave_term_skipped++;\n    else if(", "    if("),
        ("the un-key does not mark its terminator", "mode_dmr.inc.c",
         'sct_wait_drain("dterm", SCT_ACK_MS, 16, 0); g_unkey_term_aired = 1u; }', 'sct_wait_drain("dterm", SCT_ACK_MS, 16, 0); }'),
        ("the leave never consumes the mark", "engine.inc.c", "    } else g_leave_idle_noterm++;\n    g_unkey_term_aired = 0u;",
         "    } else g_leave_idle_noterm++;"),
        # RULE 6: the refused-key terminator, and the arm marks.
        ("dmr_drv_tx_unkey airs the terminator unconditionally", "mode_dmr.inc.c",
         "    if(g_dmr_tx_armed){\n        uint8_t f[16]; int n = hw_burst_build(HW_OP_TERM, f);",
         "    if(1){\n        uint8_t f[16]; int n = hw_burst_build(HW_OP_TERM, f);"),
        ("dmr_data_key forgets to mark the arm", "mode_dmr.inc.c",
         "    run_table(dmr_data_arm);\n    g_dmr_tx_armed = 2u;", "    run_table(dmr_data_arm);\n"),
        # RULE 6e: the terminator send blocks the relay again, or stops waiting where it must.
        ("the voice un-key blocks on the terminator's answer again", "mode_dmr.inc.c",
         'if(!_on_air) sct_wait_drain("dterm", SCT_ACK_MS, 16, 0);', 'sct_wait_drain("dterm", SCT_ACK_MS, 16, 0);'),
        ("a data over's terminator skips its wait too", "mode_dmr.inc.c",
         "const uint8_t _on_air = (uint8_t)(g_dmr_tx_armed == 1u && g_tx_active);",
         "const uint8_t _on_air = (uint8_t)(g_dmr_tx_armed && g_tx_active);"),
        ("a voice over whose PA already dropped skips the wait", "mode_dmr.inc.c",
         "const uint8_t _on_air = (uint8_t)(g_dmr_tx_armed == 1u && g_tx_active);",
         "const uint8_t _on_air = (uint8_t)(g_dmr_tx_armed == 1u);"),
        ("a second, unconditional wait after the send", "mode_dmr.inc.c",
         'if(!_on_air) sct_wait_drain("dterm", SCT_ACK_MS, 16, 0);',
         'if(!_on_air) sct_wait_drain("dterm", SCT_ACK_MS, 16, 0); sct_wait_drain("dterm", SCT_ACK_MS, 16, 0);'),
        # RULE 6b: the voice un-key's terminator wait.
        ("the voice un-key goes back to the fixed 4-record pump", "mode_dmr.inc.c",
         "if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hang_relays = (uint32_t)dmr_tx_drain_to_terminator(rdy0);",
         "if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hang_relays = (uint32_t)dmr_tx_pump(4);"),
        ("the terminator wait stops following the hop schedule", "mode_dmr.inc.c",
         "        if(tx_relay_service(fr, g)) got++;\n        fh_hop_tick(g_dmr_rly);", "        if(tx_relay_service(fr, g)) got++;\n        (void)0;"),
        ("the wait runs with the PA already dropped", "mode_dmr.inc.c",
         "if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hang_relays", "if(g_dmr_tx_armed == 1u) g_unk_hang_relays"),
        ("the data over keeps the voice relay FIFO", "mode_dmr.inc.c",
         "    g_dmr_dlv = g_dmr_rly = 0;\n    tx_relay_reset();", "    g_dmr_dlv = g_dmr_rly = 0;\n    (void)0;"),
        ("the un-key tape freezes on any un-key", "mode_dmr.inc.c",
         "      if(_voice_unkey) tape_note_unkey();", "      tape_note_unkey();"),
        # the SAME snapshot text, moved after the send: only the ORDER check (snap > send) can catch this one
        ("the ready-for-next snapshot taken AFTER the terminator send", "mode_dmr.inc.c",
         ["        uint32_t rdy0 = g_sct_rdy43;", "g_unkey_term_aired = 1u; }"],
         ["", "g_unkey_term_aired = 1u; }\n        uint32_t rdy0 = g_sct_rdy43;"]),
        # the PA-hot wait loses its bound (the interlock would be all that ends it)
        ("the terminator wait has no time bound", "mode_dmr.inc.c",
         "    while(*(const volatile uint32_t *)ctr == base && (DWT_CYCCNT - t0) / CYCLES_PER_MS < bound_ms){",
         "    while(*(const volatile uint32_t *)ctr == base && !io_abort_requested()){"),
        ("the terminator stage no longer waits on ready-for-next", "mode_dmr.inc.c",
         "dmr_tx_unkey_wait(&g_sct_rdy43, rdy0, DWT_CYCCNT, DMR_UNKEY_TERM_WAIT_MS)",
         "dmr_tx_unkey_wait(&g_sct_txdone, rdy0, DWT_CYCCNT, DMR_UNKEY_TERM_WAIT_MS)"),
        # RULE 6c: the "message complete" wait.
        ("the voice un-key leaves at 'taken' again (no complete wait)", "mode_dmr.inc.c",
         "if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hang_relays += (uint32_t)dmr_tx_wait_complete(done0, _u0);",
         "(void)done0;"),
        ("the complete wait waits on the wrong counter", "mode_dmr.inc.c",
         "dmr_tx_unkey_wait(&g_sct_txdone, done0, t0, DMR_UNKEY_DONE_WAIT_MS)",
         "dmr_tx_unkey_wait(&g_sct_rdy43, done0, t0, DMR_UNKEY_DONE_WAIT_MS)"),
        ("the complete bound grows past stock's 2000", "mode_dmr.inc.c",
         "#define DMR_UNKEY_DONE_WAIT_MS 2000u", "#define DMR_UNKEY_DONE_WAIT_MS 20000u"),
        # the SAME snapshot text moved after the send: only the ORDER check (snap2 > send) can catch it
        ("the complete snapshot taken AFTER the terminator send", "mode_dmr.inc.c",
         ["        uint32_t done0 = g_sct_txdone;", "g_unkey_term_aired = 1u; }"],
         ["", "g_unkey_term_aired = 1u; }\n        uint32_t done0 = g_sct_txdone;"]),
        # RULE 6d: the release hold = the measured 150 ms (not stock's 75).
        ("1b the release hold is gone (terminator at the release again)", "mode_dmr.inc.c",
         "if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hold_relays = (uint32_t)dmr_tx_release_hold(_u0);",
         "(void)0;"),
        ("1b the hold runs for a data over too", "mode_dmr.inc.c",
         "if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hold_relays = (uint32_t)dmr_tx_release_hold(_u0);",
         "if(g_dmr_tx_armed) g_unk_hold_relays = (uint32_t)dmr_tx_release_hold(_u0);"),
        ("1b the hold shrinks to 15 ms", "mode_dmr.inc.c",
         "#define DMR_UNKEY_RELEASE_HOLD_MS 150u", "#define DMR_UNKEY_RELEASE_HOLD_MS 15u"),
        ("the hold drops to stock's 75 (lost 180 ms of speech in 3/6 overs)", "mode_dmr.inc.c",
         "#define DMR_UNKEY_RELEASE_HOLD_MS 150u", "#define DMR_UNKEY_RELEASE_HOLD_MS 75u"),
        ("1b the hold waits on a counter that moves (ends early)", "mode_dmr.inc.c",
         "    return dmr_tx_unkey_wait(&k_still, 0u, t0, DMR_UNKEY_RELEASE_HOLD_MS);",
         "    return dmr_tx_unkey_wait(&g_sct_rdy43, g_sct_rdy43, t0, DMR_UNKEY_RELEASE_HOLD_MS);"),
        # the SAME text MOVED (an edit list = one mutation), not deleted: only the ORDER checks catch these two
        ("1b the hold runs AFTER the terminator send (moved)", "mode_dmr.inc.c",
         ["    if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hold_relays = (uint32_t)dmr_tx_release_hold(_u0);\n    else g_unk_hold_relays = 0u;\n",
          "g_unkey_term_aired = 1u; }"],
         ["",
          "g_unkey_term_aired = 1u; }\n        if(g_dmr_tx_armed == 1u && g_tx_active) g_unk_hold_relays = (uint32_t)dmr_tx_release_hold(_u0);\n        else g_unk_hold_relays = 0u;"]),
        ("1b the release point is taken AFTER the hold (moved)", "mode_dmr.inc.c",
         ["    g_unk_rel_pos = g_vb_txp; g_unk_rel_backlog = g_txr_n;",
          "    const uint32_t _uh = DWT_CYCCNT;"],
         ["",
          "    g_unk_rel_pos = g_vb_txp; g_unk_rel_backlog = g_txr_n;\n    const uint32_t _uh = DWT_CYCCNT;"]),
        ("the bound grows past stock's 10 + 100 x 4", "mode_dmr.inc.c",
         "#define DMR_UNKEY_TERM_WAIT_MS 410u", "#define DMR_UNKEY_TERM_WAIT_MS 4100u"),
        ("the wait stops relaying (the queued frames are dropped again)", "mode_dmr.inc.c",
         "        if(tx_relay_service(fr, g)) got++;\n        fh_hop_tick(g_dmr_rly);",
         "        (void)fr; (void)g;\n        fh_hop_tick(g_dmr_rly);"),
        ("the data arm marks itself as voice", "mode_dmr.inc.c",
         "    g_dmr_tx_armed = 2u;", "    g_dmr_tx_armed = 1u;"),
        # RULE 7: 0x43 into both consumers again.
        ("chan_d_recv sends 0x43 to ctl-other again", "voice.inc.c",
         "if(fid != g_dmr_relay_fid && !is_lc && fid != 0x43u){", "if(fid != g_dmr_relay_fid && !is_lc){"),
        # RULE 8: the listen inherits the trigger / wrap again.
        ("tape listen keeps an armed trigger and the wrap", "sct.inc.c",
         "            g_tape_trig=0; g_tape_wrap=0;\n", ""),
        # RULE 10: the read goes back to the CS-held shape (CS asserted by the caller only) ...
        ("hpi_read_byte no longer pulses CS (the CS-held 868 shape)", "sct.inc.c",
         rd, _hpi_rd_mut(rd, drop=r"GD_BRR\s*=\s*HPI_CS;")),
        # ... raises CS before nRD (out of order) ...
        ("hpi_read_byte raises CS before nRD", "sct.inc.c",
         rd, _hpi_rd_mut(rd, swap=(r"GD_BSRR\s*=\s*HPI_NRD;", r"GD_BSRR\s*=\s*HPI_CS;"))),
        # ... or sets the data direction before nRD low.
        ("hpi_read_byte sets the data direction before nRD low", "sct.inc.c",
         rd, _hpi_rd_mut(rd, swap=(r"GD_BRR\s*=\s*HPI_NRD;", r"hpi_data_in\(\);"))),
        # RULE 11: the previous field is no longer recorded ...
        ("sct_send_raw stops recording sent fields in the recent ring", "sct.inc.c",
         "    if (n && fields) g_sct_sent_fid[g_sct_sent_w++ & 7u] = fields[0];", ""),
        # ... one wait stops reporting ...
        ("sct_wait_field_echo stops reporting lag waits", "sct.inc.c",
         "    sct_lag_note(g_rx_echo_hit, g_lag_saw);\n", ""),
        # ... or the fault fires on every lag wait (a 5/s flood until the reload).
        ("the lag fault fires on every lag wait, not once per run", "sct.inc.c",
         "    if(++g_lag_run == 3u){ fault_note(E_SCT_READ, 0xC0u, g_sct_out_fid, 0u); g_sct_rpt_reload = 1u; }",
         "    if(++g_lag_run >= 3u){ fault_note(E_SCT_READ, 0xC0u, g_sct_out_fid, 0u); g_sct_rpt_reload = 1u; }"),
        ("a detected lag no longer requests the reload", "sct.inc.c",
         "    if(++g_lag_run == 3u){ fault_note(E_SCT_READ, 0xC0u, g_sct_out_fid, 0u); g_sct_rpt_reload = 1u; }",
         "    if(++g_lag_run == 3u){ fault_note(E_SCT_READ, 0xC0u, g_sct_out_fid, 0u); }"),
        # RULE 12: either reader reads without the settle.
        ("sct_rd_frame reads without the settle", "sct.inc.c",
         "    if(!(GD_IDR & HPI_RDY)) dwt_delay_us(HPI_RD_SETTLE_US);", ""),
        ("chan_d_recv_raw reads without the settle", "voice.inc.c",
         "    dwt_delay_us(HPI_RD_SETTLE_US);", ""),
        # RULE 13: an unknown `sct tape` word reaches the bare arm again — removed, or refused without returning.
        ("an unknown sct tape word falls through to the bare arm", "sct.inc.c",
         "        if (argc>2 && !streq(argv[2],\"on\") && !streq(argv[2],\"wrap\")){\n", "        if (0){\n"),
        ("the unknown-word refusal no longer returns", "sct.inc.c",
         " (tape unchanged)\\n\"); return; }\n", " (tape unchanged)\\n\"); }\n"),
        # RULE 14: a load names a literal personality (proven on the mode entry)
        ("a mode entry loads a literal personality 3", "engine.inc.c",
         "    r = sct_boot(hw_sct_personality(mode));", "    r = sct_boot(3);"),
        # POSITIVE CONTROL: a reader that parks CHAN_D AND counts must pass.
        ("...the same reader parking CHAN_D and counting rdy43", "sct.inc.c", None,
         "\nstatic void zz_selftest_ok(const uint8_t *f, int len){\n"
         "    if(len>=2 && f[0]==0x01) cdstash_push(f, len);\n"
         "    if(len>=1 && f[0]==0x43) sct_note_rdy43(0x20u);\n}\n", False),
        # SECOND CONTROL: comments are stripped, so a call site in prose is not a reader.
        ("...a call site that exists only in a comment", "sct.inc.c", None,
         "\n/* e.g. if(len>=2 && f[0]==0x01) cdstash_push(f, len); */\n", False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())
