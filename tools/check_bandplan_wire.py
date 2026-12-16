#!/usr/bin/env python3
"""check_bandplan_wire — pin the band-plan wire constants and deserialiser against their test copy.

bandplanwirehost.c holds a COPY of bpw_deserialise() and of the two size constants,
because the firmware originals are entangled with the ctl transport and the SCT while the test is
about the FORMAT. A copy that can drift is a test that proves the wrong thing — and it fails SILENTLY,
because both halves keep passing while describing different formats. This gate is what makes the copy
safe to have: the numbers and the parse rules must be identical in both files.

It also pins the arithmetic the format depends on, which no compiler checks: the 7-byte chunk header
plus a maximum chunk must fit the 64-byte control payload, or the largest chunk is truncated on the
wire and a full plan never reassembles.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
WIRE = fwsrc.path("bandplan_wire.inc.c")
TEST = fwsrc.path("bandplanwirehost.c")
PLAN = fwsrc.path("bandplan.inc.c")

err = []
def need(c, m):
    if not c: err.append(m)
    return c

def defs(path, names):
    src, out = open(path).read(), {}
    for n in names:
        m = re.search(r"#define\s+%s\s+(.+)" % re.escape(n), src)
        if m: out[n] = m.group(1).split("/*")[0].strip()
    return out

def deser(path):
    """The deserialiser's decision lines, normalised — whitespace and comments removed."""
    src = open(path).read()
    m = re.search(r"static int bpw_deserialise\(.*?\n\{(.*?)\n\}", src, re.S)
    if not m: return None
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    return re.sub(r"\s+", "", body)

def _prod(term):
    """One term of a #define's sum: integers multiplied together (Stage 1's BPW_BLOB_MAX)."""
    p = 1
    for f in term.split("*"):
        p *= int(f.strip())
    return p

def main():
    for p in (WIRE, TEST, PLAN):
        if not os.path.exists(p):
            print("check_bandplan_wire: SKIP (missing %s)" % p); return 0

    NAMES = ["BPW_BLOB_MAX", "BPW_CHUNK_MAX"]
    a, b = defs(WIRE, NAMES), defs(TEST, NAMES)
    for n in NAMES:
        if need(n in a and n in b, "%s is not #defined in both bandplan_wire.inc.c and bandplanwirehost.c" % n):
            need(a[n] == b[n],
                 "%s DIFFERS: firmware %r vs test %r. The test would then be exercising a format the\n"
                 "        radio does not use — which passes, and proves nothing." % (n, a[n], b[n]))

    da, db = deser(WIRE), deser(TEST)
    if need(da and db, "bpw_deserialise() not found in both files"):
        need(da == db,
             "bpw_deserialise() has DRIFTED between bandplan_wire.inc.c and bandplanwirehost.c.\n"
             "        The test copy exists so the format can be proven on host; a copy that differs\n"
             "        from the firmware is worse than no test, because both keep passing.")

    # The arithmetic no compiler checks.
    mx = defs(PLAN, ["BP_MAX_RANGES"]).get("BP_MAX_RANGES", "")
    try:
        nr = int(mx.rstrip("uU"))
        # the blob max is an EXPRESSION ((4u + BP_MAX_RANGES * 10u): the channel net + the ranges) — summed term by term
        # (sums of products of integers only), so a future term in it is counted rather than silently dropped
        expr = re.sub(r"\b(\d+)[uU]\b", r"\1", a.get("BPW_BLOB_MAX", "0").replace("BP_MAX_RANGES", str(nr))).replace("(", "").replace(")", "")
        blob = sum(_prod(t) for t in expr.split("+")) if re.fullmatch(r"[\d\s+*]+", expr) else 0
    except Exception:
        blob = 0
    chunk = int(a.get("BPW_CHUNK_MAX", "0").rstrip("uU"))
    need(7 + chunk <= 64,
         "7-byte chunk header + BPW_CHUNK_MAX (%d) = %d exceeds the 64-byte control payload: the\n"
         "        largest chunk would be TRUNCATED on the wire and a full plan would never reassemble."
         % (chunk, 7 + chunk))
    need(blob <= 255 and chunk <= 255,
         "offset/total/len are ONE BYTE each in the chunk header, so the blob (%d) and chunk (%d)\n"
         "        maxima must both fit in a byte." % (blob, chunk))
    # + the plan's flags byte, sent only when a flag is set (bp_serialise): a full Between-Overs plan is the largest
    # blob, and a buffer one byte short drops its last range on the wire (refused whole, every time)
    need(blob == 4 + 1 + 10 * nr,
         "the blob maximum (%d) must be the 4-byte channel net + the 1-byte plan flags + BP_MAX_RANGES (%d)\n"
         "        whole 10-byte ranges = %d" % (blob, nr, 4 + 1 + 10 * nr))

    # THE COUPLING BETWEEN MASTERSHIP AND THE CONFIG VERSION. version is (term<<16)|seq compared
    # with a plain `>`, so a term bump that KEPT its seq would let the radio that just seized
    # mastership out-rank — and therefore REFUSE — a peer's genuinely newer plan at the new term.
    # The anti-rollback inverted by the very act meant to hand over authority, and silent: both
    # radios keep running. bp_force_master() must reset the seq, and this is what says so.
    store = fwsrc.path("bandplan_store.inc.c")
    if os.path.exists(store):
        src = re.sub(r"/\*.*?\*/", "", open(store).read(), flags=re.S)
        m = re.search(r"static int bp_force_master\(void\)\s*\{(.*?)\n\}", src, re.S)
        if need(m, "bandplan_store.inc.c: bp_force_master() not found — has it been renamed?"):
            need(re.search(r"g_bp_seq\s*=\s*0", m.group(1)),
                 "bp_force_master() does not reset g_bp_seq. A new term must start at seq 0, or\n"
                 "        (term, old_seq) out-ranks a peer's newer (term, small_seq) and the radio that\n"
                 "        just took mastership REFUSES the newer plan — anti-rollback inverted, silently.")

    # bpw_service runs in the CONSOLE thread's idle loop without dispatch()'s bus hold, so every keying call inside it
    # must be bracketed by bpw_key_begin()/bpw_key_end() — which must take g_bus and re-check the call/PA guard once
    # held. Unbracketed, an advert or plan push runs a full DMR entry + data key over the SCT mid-transaction (captured:
    # 808 unowned frames, HPI byte slip, SCT refused everything).
    wsrc = open(WIRE).read()
    # the bracket BODY lives once, in ctl_burst_tx.inc.c (ctlb_key_begin) — shared by bpw and the ARQ.
    txsrc = open(fwsrc.path("ctl_burst_tx.inc.c")).read()
    kb = re.search(r"static int\s+ctlb_key_begin\(void\)\s*\{(.*?)\n\}", txsrc, re.S)
    if need(kb, "ctl_burst_tx.inc.c: ctlb_key_begin() not found (keying must take g_bus)"):
        need(re.search(r"k_mutex_lock\s*\(\s*&g_bus\s*\)", kb.group(1)),
             "ctlb_key_begin() does not take g_bus — bpw/ARQ key from the console idle loop")
        need(re.search(r"g_tx_active", kb.group(1)) and re.search(r"radio_rx_call_active\s*\(", kb.group(1)),
             "ctlb_key_begin() must re-check g_tx_active / radio_rx_call_active() once the bus is held")
        # ...and an OPEN received call: radio_rx_call_active() is voice-delivery recency and reads 0 all through an
        # incoming DATA over, so without this every bracketed keyer keys over data (a joiner's REPLY job deferred=0 in
        # six pairings while the plan handover was lost)
        need(re.search(r"if\s*\(\s*radio_rx_trans_open\s*\(\s*\)\s*\)", kb.group(1)),
             "ctlb_key_begin() must stand off an OPEN received call (radio_rx_trans_open) — a data call delivers no voice")
    need(re.search(r"static int\s+bpw_key_begin\(void\)\s*\{\s*return\s+ctlb_key_begin\s*\(\s*\)\s*;\s*\}", wsrc),
         "bpw_key_begin() must delegate to ctlb_key_begin() — ONE bracket (P1)")
    aq = re.search(r"static void ctlb_arq_service\(void\)\s*\{(.*?)\n\}", txsrc, re.S)
    if need(aq, "ctl_burst_tx.inc.c: ctlb_arq_service() not found"):
        body = re.sub(r"/\*.*?\*/", " ", aq.group(1), flags=re.S)
        ev = sorted([(m.start(), "b") for m in re.finditer(r"\bctlb_key_begin\s*\(", body)] +
                    [(m.start(), "e") for m in re.finditer(r"\bctlb_key_end\s*\(", body)] +
                    [(m.start(), "k:" + m.group(1)) for m in re.finditer(r"\b(ctlb_tx_over|ctlb_tx_message|ctlb_arq_load_and_send)\s*\(", body)])
        open_ = False; nk = 0
        for _, t in ev:
            if t == "b": open_ = True
            elif t == "e": open_ = False
            else:
                nk += 1
                need(open_, "ctlb_arq_service(): %s() keys OUTSIDE ctlb_key_begin()/ctlb_key_end()" % t[2:])
        need(nk >= 2, "ctlb_arq_service(): expected >= 2 keying calls (Response + resend), found %d" % nk)
    sv = re.search(r"static void bpw_service\(uint32_t now_ms\)\s*\{(.*?)\n\}", wsrc, re.S)
    ns = re.search(r"static void bpw_net_send\(void\)\s*\{(.*?)\n\}", wsrc, re.S)
    def _code(t):   # strip comments first: the bodies' own notes name bpw_push() in prose (R-C5 — a substring is not a call)
        return re.sub(r"//[^\n]*", " ", re.sub(r"/\*.*?\*/", " ", t, flags=re.S))
    need(ns, "bandplan_wire.inc.c: bpw_net_send() (Send to Net, keyed in the bracket) not found")
    if need(sv, "bandplan_wire.inc.c: bpw_service() not found"):
        body = _code(sv.group(1)); nbb = _code(ns.group(1)) if ns else ""
        # every keying call in bpw_service AND in the Send to Net it calls sits inside that function's own bracket
        nkeys = 0
        for fn_, b_ in (("bpw_service", body), ("bpw_net_send", nbb)):
            ev = sorted([(m.start(), "b") for m in re.finditer(r"\bbpw_key_begin\s*\(", b_)] +
                        [(m.start(), "e") for m in re.finditer(r"\bbpw_key_end\s*\(", b_)] +
                        [(m.start(), "k:" + m.group(1)) for m in re.finditer(r"\b(bpw_send_grant|bpw_advert(?:_to|_of)?|bpw_push(?:_to|_of)?)\s*\(", b_)])
            open_ = False
            for _, t in ev:
                if t == "b": open_ = True
                elif t == "e": open_ = False
                else:
                    nkeys += 1
                    need(open_, "%s(): %s() is called OUTSIDE bpw_key_begin()/bpw_key_end() — it keys "
                                "the SCT without g_bus" % (fn_, t[2:]))
        need(nkeys >= 7, "bpw_service() + bpw_net_send(): expected >= 7 keying calls, found %d — gate needs re-anchoring" % nkeys)
        # Send to Net is reached only from bpw_service (the console thread's idle tick, which owns the bracket), and only
        # while it is due — at the plan's own place and, for a net master's first draft (#111), at the empty-plan return
        callers = [m.start() for m in re.finditer(r"\bbpw_net_send\s*\(", _code(wsrc))]
        need(len(callers) == 3 and len(re.findall(r"\bbpw_net_send\s*\(", body)) == 2,
             "bpw_net_send() must be defined once and called only from bpw_service (twice: the empty-plan return and the "
             "Send to Net block) — found %d mention(s) in the file, %d in bpw_service" %
             (len(callers), len(re.findall(r"\bbpw_net_send\s*\(", body))))
        need(re.search(r"if\s*\(\s*g_bpw_net_due\s*\)\s*\{\s*bpw_net_send\s*\(\s*\)\s*;\s*return\s*;\s*\}", body),
             "bpw_service(): the Send to Net block (if (g_bpw_net_due) { bpw_net_send(); return; }) not found")
        # #111: a net master's first plan for an empty channel is a draft; the empty-plan return must still send it
        need(re.search(r"if\s*\(\s*!bp_total\s*\(\s*\)\s*\)\s*\{[^}]*?if\s*\(\s*g_bpw_net_due\s*&&\s*plan_draft_held\s*\(\s*\)\s*\)\s*"
                       r"bpw_net_send\s*\(\s*\)\s*;[^}]*?return\s*;\s*\}", body, re.S),
             "bpw_service(): the empty-plan return swallows a held draft's Send to Net — the first plan of a channel would "
             "never reach the net (#111)")
        # SEND TO NET airs the ADVERT before the chunks: a peer drops chunks that no advert announced (pushed alone, the
        # slave logs `chunk rx=1 applied=0 adv rx=0`).
        if ns:
            a = re.search(r"\bbpw_advert(?:_of)?\s*\(", nbb); p_ = re.search(r"\bbpw_push(?:_of)?\s*\(", nbb)
            need(a and p_ and a.start() < p_.start(),
                 "bpw_net_send(): Send to Net must air bpw_advert() BEFORE bpw_push() — a peer drops chunks no advert announced")
            # #111: a master's DRAFT is installed only AFTER it has aired, and only when it did. Installed first, the
            # master hops onto the new set and airs off the slaves' channels: none hears it and the net splits.
            ke = [m.start() for m in re.finditer(r"\bbpw_key_end\s*\(", nbb)]
            ins = list(re.finditer(r"\bplan_draft_install\s*\(", nbb))
            iss = [m.start() for m in re.finditer(r"\bplan_draft_issue\s*\(", nbb)]
            kb = [m.start() for m in re.finditer(r"\bbpw_key_begin\s*\(", nbb)]
            need(ins and p_ and ke and all(m.start() > p_.start() and m.start() > ke[0] for m in ins),
                 "bpw_net_send(): Send to Net installs the draft (plan_draft_install) before it has aired — the master leaves "
                 "the slaves' hop set first and the net splits (#111)")
            need(ins and all(re.search(r"\bsent\b[^;{]*$", nbb[max(0, m.start() - 60):m.start()]) for m in ins),
                 "bpw_net_send(): plan_draft_install is not conditional on the airing having succeeded (`sent`) — a failed "
                 "send would still switch the master (#111)")
            need(iss and kb and iss[0] < kb[0],
                 "bpw_net_send(): plan_draft_issue (the version + the checks) must come before the key — the advert has to "
                 "announce the version the draft will be saved with (#111)")

    # a pairing JOINER adopts its peer's plan whatever its own version (otherwise a retried pairing fails forever on
    # "same version, different digest"). Pinned on the code, comments stripped.
    w = re.sub(r"/\*.*?\*/", "", open(WIRE).read(), flags=re.S)
    w = re.sub(r"#ifndef BPW_FAULT_\w+|#endif", "", w)
    # the flag is decided WITH the blob: `joining` is read per advert, and g_bpw_pair_adopt set only inside the branch
    # that (re)chooses the expected blob
    need(re.search(r"const uint8_t joining = pair_joining_from\s*\(", w)
         and re.search(r"if\s*\(\s*theirs\s*>\s*ours\s*\|\|\s*joining\s*\)\s*\{[^}]*?g_bpw_pair_adopt\s*=\s*joining\s*;", w, re.S),
         "the advert handler no longer marks a pairing peer's handover for adoption (g_bpw_pair_adopt) where it chooses the blob")
    need(re.search(r"if\s*\(\s*theirs\s*>\s*ours\s*\|\|\s*joining\s*\)", w),
         "the 'newer' branch no longer takes a pairing handover (theirs > ours || joining)")
    need(re.search(r"g_bpw_ours\s*=\s*g_bpw_pair_adopt\s*\?\s*0u\s*:\s*ours", w),
         "the anti-rollback baseline is the joiner's OLD version for a pairing handover — it will refuse it")
    need(re.search(r"if\s*\(\s*g_bpw_pair_adopt\s*\)\s*\{\s*g_ms\.is_master\s*=\s*0u", w),
         "an adopted pairing plan no longer makes the joiner FOLLOW the peer (is_master stays as it was)")

    # a pairing handover this joiner REFUSES is not ACKed — the initiator commits on the ACK. Pinned on the code.
    rf = re.search(r"static void bpw_pair_refuse\(void\)\s*\{(.*?)\n\}", w, re.S)
    if need(rf, "bpw_pair_refuse() is gone — a refused pairing plan is ACKed and the pair splits"):
        need(re.search(r"\bctlb_resp_refuse\s*\(\s*\)", rf.group(1)),
             "bpw_pair_refuse() no longer takes back the ACK (ctlb_resp_refuse) — the initiator commits on it")
        need(re.search(r"\bpair_plan_refused\s*\(\s*\)", rf.group(1)),
             "bpw_pair_refuse() no longer fails the joiner's wizard (pair_plan_refused)")
        need(re.search(r"g_bpw_pair_refused\s*=\s*1u", rf.group(1)), "the refusal is no longer remembered (sticky)")
    need(len(re.findall(r"g_bpw_have\s*=\s*0;\s*bpw_pair_refuse\s*\(\s*\)", w)) == 2,
         "both chunk refusals (anti-rollback/digest, deserialise) must call bpw_pair_refuse()")
    need(re.search(r"g_bpw_chunk_rx\+\+;\s*if\s*\(\s*g_bpw_pair_refused\s*\)\s*\{\s*ctlb_resp_refuse\s*\(\s*\)\s*;\s*return\s+1;", w),
         "a chunk arriving AFTER the refusal must be withheld too — the resent last chunk falls to the gap return "
         "(have was reset) and would be ACKed")
    need(re.search(r"g_bpw_have\s*=\s*0;\s*g_bpw_pair_refused\s*=\s*0;", w),
         "a new advert no longer clears the refusal — the next pairing's chunks would all be withheld")

    # the pairing's undo restores the plan + mastership it changed (RAM snapshot, not the stored record); bpwrxhost
    # proves the snapshot itself, this pins that the pairing actually takes and gives it back.
    pw = re.sub(r"/\*.*?\*/", "", open(fwsrc.path("pair_wire.inc.c")).read(), flags=re.S)
    ph = re.search(r"static void pair_hold\(const uint8_t sas\[4\]\)\s*\{(.*?)\n\}", pw, re.S)
    need(ph and re.search(r"\bbpw_pair_snapshot\s*\(\s*\)", ph.group(1)),
         "pair_hold() no longer snapshots the plan + mastership — a rejected pairing keeps what it changed")
    # the channels unit does not write the band plan at all — no bp_set_* call, no g_bp access: g_bp is shared and
    # versioned, so a channel preset must never replace a PAIRED radio's net plan (hopping is Freq Hop on the net plan).
    chs = re.sub(r"/\*.*?\*/", "", open(fwsrc.path("channels.inc.c")).read(), flags=re.S)
    need(not re.search(r"\bbp_set_\w*\s*\(|\bg_bp\b", chs),
         "channels.inc.c writes the band plan — a channel must never replace the net's shared plan in RAM "
         "under the same version (the link dies; a later save persists it). Hopping is Freq Hop on the plan.")
    # pwz_finish is THE finish: nothing else answers a pairing (the console's `pair confirm|reject` were retired with the
    # hybrid pairing, #129 — a hand answer skipped pwz_finish, so the handover kept running under a given-back key)
    calls = [m.start() for m in re.finditer(r"\bpair_decide\s*\(", pw)]
    pf = re.search(r"static void pwz_finish\([^)]*\)\s*\{.*?\n\}", pw, re.S)
    pdd = re.search(r"static int pair_decide\(int yes\)\s*\{", pw)
    decl = re.search(r"static int\s+pair_decide\(int yes\);", pw)
    stray = [c for c in calls if not (pf and pf.start() <= c < pf.end()) and not (pdd and c == pdd.start() + len("static int "))
             and not (decl and decl.start() <= c < decl.end())]
    need(pf and pdd and not stray,
         "pair_decide() is called outside pwz_finish (%d stray call(s)) — a pairing answered anywhere else skips the wizard's "
         "finish (the handover keeps running under a given-back key: a split pair)" % len(stray))
    pd = re.search(r"static int pair_decide\(int yes\)\s*\{(.*?)\n\}", pw, re.S)
    need(pd and re.search(r"\}\s*else\s*\{[^}]*\bbpw_pair_restore\s*\(\s*\)", pd.group(1), re.S),
         "pair_decide()'s undo no longer restores the plan + mastership (bandplan_load is a no-op on a blank page)")
    # the wizard's DONE screen reads the confirm's save verdict, or it says "Saved." over an E-0401
    need(pd and re.search(r"g_pwz\.save_failed\s*=\s*\(uint8_t\)\(\(kok && pok\)", pd.group(1)),
         "pair_decide() no longer publishes the save verdict (g_pwz.save_failed) — the wizard says Saved. regardless")
    ui = open(fwsrc.path("ui.inc.c")).read()
    dn = re.search(r"case PWZ_DONE:(.*?)case PWZ_FAIL", ui, re.S)
    need(dn and re.search(r"if \(v\.save_failed\)", dn.group(1)) and "NOT saved" in dn.group(1),
         "the wizard's PWZ_DONE screen no longer branches on v.save_failed")

    # no plan/term save in the wire DROPS its verdict: an adopted plan that arrives after the pairing's confirm (or a
    # mastership term) that did not persist comes back older after a reboot, silently
    wc = re.sub(r"/\*.*?\*/", "", w, flags=re.S)
    need(not re.search(r"\(void\)\s*bandplan_save\s*\(", wc),
         "bandplan_wire.inc.c discards a bandplan_save() verdict — a failed plan/term save is silent")
    need(re.search(r"\bsaved = bandplan_save\(\);", wc) and "pair_plan_arrived(saved);" in wc,
         "the adopted plan's save verdict does not reach the pairing wizard (pair_plan_arrived)")
    # #114: a pairing plan filed on another channel has its own save (bpw_filed_commit) — its verdict too reaches the wizard
    need(not re.search(r"\(void\)\s*bpw_filed_commit\s*\(", wc)
         and re.search(r"\bsaved = pair_pend_defer_plan\(&g_pend\) \? 1 : bpw_filed_commit\(\);", wc),
         "a pairing plan filed on another channel drops its save verdict (bpw_filed_commit) before pair_plan_arrived")
    # ONE mastership seizure: `plan force` and the menu's Take Master both run bp_force_master (term+1 AND seq 0);
    # nothing outside it calls ms_force on the live g_ms. And the menu's result is persisted (held mid-call).
    bs = re.sub(r"/\*.*?\*/", "", open(fwsrc.path("bandplan_store.inc.c")).read(), flags=re.S)
    fm = re.search(r"static int bp_force_master\(void\)\s*\{(.*?)\n\}", bs, re.S)
    rest = bs.replace(fm.group(0), "") if fm else bs
    need(fm and not re.search(r"\bms_force\s*\(\s*&g_ms\s*\)", rest),
         "something other than bp_force_master seizes mastership (ms_force(&g_ms)) — `plan force` kept the old seq, "
         "the inverted anti-rollback bp_force_master exists to stop")
    sap = re.sub(r"/\*.*?\*/", "", open(fwsrc.path("settings_apply.inc.c")).read(), flags=re.S)
    need(re.search(r"case ACT_PLAN_FORCE:\s*(?:#ifndef SETAP_FAULT_FORCE_WHILE_PAIRING[^\n]*\n\s*if \(pair_pending\(\) \|\| pwz_active\(\)\) return SETAP_BAD;\s*#endif\s*)?if \(!bp_force_master\(\)\) return SETAP_BAD;\s*g_bp_save_pending = 1u;", sap)
         and re.search(r"if \(g_bp_save_pending && !SETAP_RADIO_BUSY\(\)\) \{ g_bp_save_pending = 0u;\s*"
                       r"if \(!bandplan_save\(\)\) ui_notify\(UI_WARN,", sap),
         "the menu's Take Master is not persisted (or not held mid-call) — a reboot comes back a slave at the old term")
    if err:
        print("check_bandplan_wire: %d PROBLEM(S)" % len(err))
        for e in err: print("  - %s" % e)
        return 1
    print("check_bandplan_wire: OK (blob<=%dB, chunk<=%dB, header+chunk=%d<=64, deserialiser identical)"
          % (blob, chunk, 7 + chunk))
    return 0


def selftest():
    """Fault injection: the drift this gate exists to catch must actually be caught."""
    import gateproof
    return gateproof.prove(__file__, [
        # --- the undo gives back the plan + mastership ---
        ("pair_hold takes no snapshot", "pair_wire.inc.c",
         "    bpw_pair_snapshot();", ""),
        ("the undo does not restore", "pair_wire.inc.c",
         "        bpw_pair_restore();\n", "        bandplan_load();\n"),
        ("`plan force` seizes without the seq reset", "bandplan_store.inc.c",
         "        if(!bp_force_master()){ puts_(\"REFUSED (term saturated)\\n\"); return; }",
         "        if(ms_force(&g_ms) != MS_BECAME_MASTER){ puts_(\"REFUSED (term saturated)\\n\"); return; }"),
        ("the menu's Take Master is never saved", "settings_apply.inc.c",
         "        if (!bandplan_save()) ui_notify(UI_WARN, \"FH MASTER NOT SAVED\"); }", "        }"),
        ("a channel replaces the net plan", "channels.inc.c",
         "static void chan_step(int dir){ int s = chan_next(dir);", "static void chan_step(int dir){ bp_set_single(0u, 0u, 0u); int s = chan_next(dir);"),
        ("a hand answer outside the wizard's finish", "pair_wire.inc.c",
         "static int  pair_pending(void) { return g_pend.pending; }",
         "static int  pair_pending(void) { return g_pend.pending; }\nstatic void pair_cmd_confirm(void) { (void)pair_decide(1); }"),
        # --- the adopted plan's save verdict ---
        ("an adopted plan's save verdict dropped", "bandplan_wire.inc.c",
         "        saved = bandplan_save();", "        saved = 1; (void)bandplan_save();"),
        ("a filed plan's save verdict dropped (#114)", "bandplan_wire.inc.c",
         "        saved = pair_pend_defer_plan(&g_pend) ? 1 : bpw_filed_commit();",
         "        saved = 1; (void)bpw_filed_commit();"),
        # --- the wizard's DONE screen tells the truth about the save ---
        ("the save verdict is not published", "pair_wire.inc.c",
         "        g_pwz.save_failed = (uint8_t)((kok && pok) ? 0u : 1u);", ""),
        ("DONE always says Saved.", "ui.inc.c",
         "        if (v.save_failed) {", "        if (0) {"),
        # --- a refused pairing handover is not ACKed ---
        ("the refused plan's ACK still goes out", "bandplan_wire.inc.c",
         "    g_bpw_pair_refused = 1u;\n#ifndef BPW_FAULT_REFUSAL_ACKED           /* R-C3: the refused plan's ACK still goes out -> check_bandplan_wire FAILS */\n    ctlb_resp_refuse();",
         "    g_bpw_pair_refused = 1u;\n#ifndef BPW_FAULT_REFUSAL_ACKED           /* R-C3: the refused plan's ACK still goes out -> check_bandplan_wire FAILS */\n"),
        ("a resent chunk after the refusal is ACKed (not sticky)", "bandplan_wire.inc.c",
         "    if (g_bpw_pair_refused) { ctlb_resp_refuse(); return 1; }", ""),
        ("the digest/anti-rollback refusal forgets the pairing", "bandplan_wire.inc.c",
         "g_bpw_rejected++; g_bpw_have = 0; bpw_pair_refuse(); return 1;", "g_bpw_rejected++; g_bpw_have = 0; return 1;"),
        ("a new advert leaves the old refusal standing", "bandplan_wire.inc.c",
         "g_bpw_have = 0; g_bpw_pair_refused = 0;", "g_bpw_have = 0;"),
        ("the blob maximum forgets the flags byte", "bandplan_wire.inc.c",
         "#define BPW_BLOB_MAX  (4u + 1u + BP_MAX_RANGES * 10u)", "#define BPW_BLOB_MAX  (4u + BP_MAX_RANGES * 10u)"),
        ("the test's copy stops refusing an unknown flag", "bandplanwirehost.c",
         "        if (!fl || (fl & (uint8_t)~BP_F_KNOWN)) return 0;\n", "        if (!fl) return 0;\n"),
        ("a size constant drifted between firmware and test", "bandplanwirehost.c",
         "#define BPW_CHUNK_MAX 48u", "#define BPW_CHUNK_MAX 40u"),
        ("the test's deserialiser drifted from the firmware's", "bandplanwirehost.c",
         "if (n % 10u || n / 10u > BP_MAX_RANGES) return 0;",
         "if (n % 10u) return 0;"),
        ("a chunk that no longer fits the control payload", "bandplan_wire.inc.c",
         "#define BPW_CHUNK_MAX 48u", "#define BPW_CHUNK_MAX 60u"),
        # POSITIVE CONTROL: this gate compares SEMANTICS, not text. Rewording a comment in the test
        # copy must still pass, or it is just noticing edits.
        # ⓘ The control I wanted — changing BOTH copies together — is not expressible: gateproof
        # mutates one file per case. That is the honest limitation, and the deserialiser comparison
        # strips comments and whitespace precisely so a legitimate paired edit stays green.
        ("a term bump that keeps its seq (anti-rollback inverted)", "bandplan_store.inc.c",
         "    g_bp_seq = 0u;\n    /* The member registry travels with mastership", "    /* The member registry travels with mastership"),
        # --- bpw_service keys under g_bus ---
        ("the periodic advert keys without taking the bus", "bandplan_wire.inc.c",
         "    if (!bpw_key_begin()) return;\n    if (bpw_advert())", "    if (bpw_advert())"),
        ("the key bracket forgets the lock", "ctl_burst_tx.inc.c",
         "    k_mutex_lock(&g_bus);\n    if (g_tx_active || radio_rx_call_active())",
         "    if (g_tx_active || radio_rx_call_active())"),
        ("the key bracket drops the post-lock call/PA re-check", "ctl_burst_tx.inc.c",
         "    if (g_tx_active || radio_rx_call_active()) { k_mutex_unlock(&g_bus); return 0; }\n#ifndef CTLB_FAULT_KEYS_OVER_DATA",
         "#ifndef CTLB_FAULT_KEYS_OVER_DATA"),   # anchored after the re-check (the open-call hold)
        ("the key bracket keys over a received DATA call", "ctl_burst_tx.inc.c",
         "    if (radio_rx_trans_open()) {", "    if (0) {"),   # anchored after the re-check (the mode deferral); the
                                                                # body snapshots the latch + marks the over
        # --- Send to Net (the Hop Plan page): keyed in the bracket, advert first ---
        ("Send to Net sends the chunks without the advert", "bandplan_wire.inc.c",
         "    const int sent = bpw_advert_of(0u, sp, sv) && bpw_push_of(0u, sp, sv);",
         "    const int sent = bpw_push_of(0u, sp, sv);"),
        ("Send to Net installs the draft before it airs (#111)", "bandplan_wire.inc.c",
         "    if (!bpw_key_begin()) return;                 /* not now: still due */\n    g_bpw_net_due = 0u;\n    const bandplan_t *sp",
         "    if (draft && plan_draft_install(dt, ds, dm) != PLAN_SAVE_OK) return;\n    if (!bpw_key_begin()) return;                 /* not now: still due */\n    g_bpw_net_due = 0u;\n    const bandplan_t *sp"),
        ("Send to Net installs the draft even when the airing failed (#111)", "bandplan_wire.inc.c",
         "    if (sent && draft && plan_draft_install(dt, ds, dm) != PLAN_SAVE_OK)",
         "    if (draft && plan_draft_install(dt, ds, dm) != PLAN_SAVE_OK)"),
        ("the empty-plan return swallows a held draft's Send to Net (#111)", "bandplan_wire.inc.c",
         "        if (g_bpw_net_due && plan_draft_held()) bpw_net_send();\n",
         ""),
        ("Send to Net called from outside bpw_service (no bracket owner)", "bandplan_wire.inc.c",
         "static int bpw_net_request(void)\n{\n    if (!ctlm_seed_present()) return 0;\n    g_bpw_net_due = 1u;",
         "static int bpw_net_request(void)\n{\n    if (!ctlm_seed_present()) return 0;\n    g_bpw_net_due = 1u; bpw_net_send();"),
        ("Send to Net asks the draft's version after the key (#111)", "bandplan_wire.inc.c",
         "        const int iv = plan_draft_issue(&dt, &ds, &dm);",
         "        const int iv = PLAN_SAVE_OK;"),
        ("Send to Net keys outside the bracket", "bandplan_wire.inc.c",
         "    if (!bpw_key_begin()) return;                 /* not now: still due */\n    g_bpw_net_due = 0u;",
         "    g_bpw_net_due = 0u;"),
        ("bpw grows its own bracket again (two implementations)", "bandplan_wire.inc.c",
         "static int  bpw_key_begin(void) { return ctlb_key_begin(); }",
         "static int  bpw_key_begin(void) { k_mutex_lock(&g_bus); return 1; }"),
        ("the ARQ resend keys without the bracket", "ctl_burst_tx.inc.c",
         "        else if (ctlb_key_begin()) {\n            g_ctlb_arq.left--;",
         "        else {\n            g_ctlb_arq.left--;"),
        ("the queued next message keys without the bracket", "ctl_burst_tx.inc.c",
         "    if (!gave_up && !g_ctlb_arq_held && !g_ctlb_arq.active && g_ctlb_arq_qn && ctlb_key_begin()) {",
         "    if (!gave_up && !g_ctlb_arq_held && !g_ctlb_arq.active && g_ctlb_arq_qn) {"),
        # --- the joiner adopts its pairing peer's plan regardless of version ---
        ("the joiner's old version gates the pairing handover again", "bandplan_wire.inc.c",
         "if (theirs > ours || joining) {", "if (theirs > ours) {"),
        ("the anti-rollback compares against the joiner's old version", "bandplan_wire.inc.c",
         "g_bpw_ours = g_bpw_pair_adopt ? 0u : ours;", "g_bpw_ours = ours;"),
        ("the handover is not marked for adoption", "bandplan_wire.inc.c",
         "        g_bpw_pair_adopt = joining;\n", "        g_bpw_pair_adopt = 0u;\n"),
        ("the adopting joiner stays master of its old net", "bandplan_wire.inc.c",
         "if (g_bpw_pair_adopt) { g_ms.is_master = 0u;", "if (g_bpw_pair_adopt) { g_ms.is_master = g_ms.is_master;"),
        ("a comment reworded in the test copy (must still PASS)", "bandplanwirehost.c",
         "/* The two rules the wire depends on", "/* The two format rules the wire depends on", False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())
