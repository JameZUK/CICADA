#!/usr/bin/env python3
"""check_gate_fields — a gate_slot on a field the shadow cannot model is INERT, and silently so.

The dirty-field gate suppresses a write of the value the SCT already holds. Eligibility is the `gate_slot` column of
g_fieldpol; the "is it redundant?" question is answered by hw_gate_redundant() from the engine shadow g_hws[].have.
Those are TWO tables that have to agree, in three separate ways, and when they disagree NOTHING SAYS SO — the field is
simply never suppressed and the time is spent as if the gate did not exist.

Example: 0x2D CODEC_SELECT costs 142 ms of a 264 ms DMR entry, on every press, and is ungateable no matter what
gate_slot says if hw_gate_redundant matches `kind == HW_SCT`, because CODEC_SELECT is declared HW_SCT_OBS (observe-only:
the engine never drives it, but the observer records it, so `have` is exactly as trustworthy). One `==` where the
codebase's own HW_IS_SCT() helper belongs.

WHAT IT ENFORCES, each leg being one way the two tables can silently disagree:
  1. every gated field (gate_slot < SCT_GATE_N) has a g_hwd descriptor with the same SCT field id —
     without one, hw_gate_redundant falls through its loop and returns "not modelled, never suppress";
  2. that descriptor's kind is SCT-ish (HW_SCT or HW_SCT_OBS) — HW_CODEC/HW_RFIC can never match;
  3. hw_gate_redundant() asks HW_IS_SCT(), not `== HW_SCT` — the exact defect above;
  4. every path that FORGETS the shadow (hw_gate_forget, hw_shadow_invalidate) clears `known` over
     the SAME scope the gate reads. Widening the gate to observe-only fields without widening these
     leaves CODEC_SELECT marked known across an SCT reset, so the next entry SUPPRESSES it against a
     chip that has just lost it — the codec is never selected and nothing says why. A gate and its
     invalidation must have identical scope; this leg is what makes that a build error rather than a
     silent asymmetry.

IT ALSO REPORTS, without failing, records whose LENGTH does not match the descriptor's: the gate
compares `n != want_len` and bails, so a table that sends WORK_MODE as 3 bytes against a 4-byte
descriptor is another silent non-suppression. That one is left advisory because it is pre-existing and
the correct length is a separate RE question (stock's WM record is 4 bytes) — but it is PRINTED, so it
cannot stay invisible.

Order-only prerequisite of the build. Prove it: `--selftest` reintroduces each fault.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
KIND_OK = ("HW_SCT", "HW_SCT_OBS")


def _fn_body(src, name):
    """Brace-matched function body. A bounded regex missed hw_shadow_invalidate() entirely (its body
    is long) and the gate then reported 'not found' on a correct tree — a check that fails on good
    code gets switched off, so match braces rather than guess a size."""
    m = re.search(r"static void\s+" + re.escape(name) + r"\s*\(void\)\s*\{", src)
    if not m:
        return None
    i = src.index("{", m.start())
    depth = 0
    while i < len(src):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[m.start():i]
        i += 1
    return None


def _read(root, fn):
    p = fwsrc.path(fn, root)
    return open(p, errors="replace").read() if os.path.exists(p) else ""


def _gated_fields(sct):
    """fields with gate_slot < SCT_GATE_N, from the g_fieldpol rows."""
    m = re.search(r"#define\s+SCT_GATE_N\s+(\d+)", sct)
    if not m:
        return None, None
    n = int(m.group(1))
    out = {}
    # Note: SCOPE THE SCAN TO g_fieldpol. An unscoped row regex also matches
    #   `static aesfh_lc_pi g_lcpi = { 0xFFu, 0, 0, 0, 0, 0, ... }`
    # and reports a phantom "field 0xFF has gate_slot 0" — a gate that fails on unrelated code is a
    # gate people switch off.
    body = sct[sct.index("g_fieldpol"):] if "g_fieldpol" in sct else ""
    end = body.find("};")
    body = body[:end] if end > 0 else ""
    # { 0x2Du,0x00u,0u, 0x00u, 0u, 3u,       SUB_NONE, 0u, {..}, "CODEC_SELECT" },
    for row in re.finditer(r"\{\s*(0x[0-9A-Fa-f]{2})u\s*,\s*[^,]+,\s*[^,]+,\s*[^,]+,\s*[^,]+,\s*"
                           r"(GATE_NONE|\d+)u?\s*,", body):
        slot = row.group(2)
        if slot == "GATE_NONE":
            continue
        if int(slot) < n:
            out[int(row.group(1), 16)] = int(slot)
    return n, out


def _descriptors(engine):
    """g_hwd rows: [F_X] = { KIND, TYPE, LEN, ID, "NAME" }  -> {id: (kind, len, name)}"""
    out = {}
    for m in re.finditer(r"\[\s*(F_\w+)\s*\]\s*=\s*\{\s*(HW_\w+)\s*,\s*(HW_T_\w+)\s*,\s*"
                         r"(\d+)\s*,\s*(0x[0-9A-Fa-f]+)\s*,\s*\"([^\"]*)\"", engine):
        out[int(m.group(5), 16)] = (m.group(2), int(m.group(4)), m.group(6))
    return out


def _fn_any(src, name):
    """Brace-matched body of `static <type> name(<any args>) {` — _fn_body only matches (void) functions."""
    m = re.search(r"static\s+\w+\s+" + re.escape(name) + r"\s*\([^)]*\)\s*\{", src)
    if not m:
        return None
    i = m.end() - 1; depth = 0
    for j in range(i, len(src)):
        depth += {"{": 1, "}": -1}.get(src[j], 0)
        if depth == 0:
            return src[m.start():j + 1]
    return None


def _sraw_lengths(root):
    """{field_id: set(record lengths)} from every S_RAW(type, field, ...) in the arm tables."""
    out = {}
    for fn in fwsrc.names(root):
        if not fn.endswith(".inc.c"):
            continue
        for m in re.finditer(r"S_RAW\s*\(\s*(0x[0-9A-Fa-f]+)\s*,\s*(0x[0-9A-Fa-f]+)\s*([^)]*)\)",
                             _read(root, fn)):
            fid = int(m.group(2), 16)
            rest = m.group(3).strip()
            nargs = len([a for a in rest.split(",") if a.strip()])
            out.setdefault(fid, set()).add(1 + nargs)
    return out


def check(root=MON, verbose=False):
    errs = []
    sct, engine = _read(root, "sct.inc.c"), _read(root, "engine.inc.c")
    if not (sct and engine):
        return []                       # sources absent (flat lab deploy) — nothing to judge

    n, gated = _gated_fields(sct)
    if n is None:
        return ["sct.inc.c: SCT_GATE_N not found — re-anchor this gate"]
    if not gated:
        errs.append("sct.inc.c: no field carries a gate_slot < SCT_GATE_N — the dirty-field gate is "
                    "entirely inert. Either restore the gate_slot column or delete the gate.")

    desc = _descriptors(engine)
    for fid, slot in sorted(gated.items()):
        if fid not in desc:
            errs.append("field 0x%02X has gate_slot %d but NO g_hwd descriptor — hw_gate_redundant "
                        "falls through its loop and never suppresses it, so the gate_slot is inert"
                        % (fid, slot))
            continue
        kind, dlen, name = desc[fid]
        if kind not in KIND_OK:
            errs.append("field 0x%02X (%s) has gate_slot %d but its descriptor kind is %s — the gate "
                        "only matches SCT fields, so this can never fire" % (fid, name, slot, kind))

    for fn_name in ("hw_gate_forget", "hw_shadow_invalidate"):
        body = _fn_body(engine, fn_name)
        if body is None:
            errs.append("engine.inc.c: %s() not found — re-anchor this gate" % fn_name)
        elif not re.search(r"HW_IS_SCT\s*\(\s*g_hwd\[i\]\.kind\s*\)[^;]*known\s*=\s*0", body):
            errs.append("engine.inc.c: %s() does not clear `known` over HW_IS_SCT scope. The gate can "
                        "suppress observe-only fields (0x2d), so a reset that cannot un-know one lets "
                        "the next entry skip it against a chip that just lost it" % fn_name)

    if re.search(r"g_hwd\[i\]\.kind\s*!=\s*HW_SCT\b", engine):
        errs.append("engine.inc.c: hw_gate_redundant() tests `kind != HW_SCT`, which EXCLUDES the "
                    "observe-only fields (HW_SCT_OBS). Their `have` is recorded by the same observer "
                    "and is just as trustworthy — use HW_IS_SCT(). This exact line made 0x2d "
                    "CODEC_SELECT, 142 ms of every DMR entry, impossible to gate")

    # a REFUSED intent re-armed by the converge is superseded by any later write of its field: the re-arm marks it 2,
    # and every observer settles through hw_obs_settle (which drops a 2 on any value). A raw `stage == v` settle in an
    # observer re-opens the hole: a refused PROCESS_MODE 0x82 re-driven over the key's 0x02.
    eng = re.sub(r"/\*.*?\*/|//[^\n]*", "", engine, flags=re.S)
    m = re.search(r"static inline void hw_obs_settle\(hw_fstate \*s, uint32_t v\)\{(.*?)\n\}", engine, re.S)
    st = m.group(1) if m else ""
    if not re.search(r"staged\s*==\s*2u", st):
        errs.append("engine.inc.c: hw_obs_settle() no longer drops a re-armed NAK intent (staged == 2u) on a different "
                    "value — a refused field is re-driven over a later writer's value")
    if not re.search(r"st->stage\s*=\s*sendv;\s*st->staged\s*=\s*2;", eng):
        errs.append("engine.inc.c: the converge's NAK re-arm no longer marks the intent as re-armed (staged = 2)")
    if re.search(r"staged\s*&&\s*g_hws\[i\]\.stage\s*==", eng):
        errs.append("engine.inc.c: an observer settles a pending intent with a raw `stage ==` test instead of "
                    "hw_obs_settle() — a re-armed NAK survives a later writer there")
    # FREQ's `have` is never observed: a new FREQ request must be compared against the radio's own channel
    tn = re.search(r"static uint32_t hw_target_now\(int f\)\{(.*?)\n\}", eng, re.S)
    if not tn or not re.search(r"if\(f == F_FREQ && !g_hws\[f\]\.staged\) return g_cur_khz;", tn.group(1)):
        errs.append("engine.inc.c: hw_target_now() compares FREQ against its never-observed `have` — a retune to the "
                    "stale seed value is skipped as 'already there'")
    # (a) a NAK un-knows the field: the observer records it pre-reply, so a retry of a gated field would otherwise be
    # suppressed as "already held" and reported accepted with nothing on the wire.
    fa = re.search(r"static int hw_field_apply\(int fi, uint32_t v\)\{(.*?)\n\}", eng, re.S)
    fb = fa.group(1) if fa else ""
    c = fb.find("if(fp->kind == HW_CODEC) break;"); k = fb.find("g_hws[fi].known = 0;", c if c >= 0 else 0)
    r = fb.find("if(retry >= HW_ACK_RETRY) break;")
    if c < 0 or r < 0 or not (c < k < r):
        errs.append("engine.inc.c: hw_field_apply() does not clear `known` on an SCT NAK before the retry — the trunk's "
                    "gate suppresses the resend of a gated field and the NAK reads as accepted")
    # (a') the TRUNK un-knows a NAKed field for every writer (the hw_field_apply clear covers one writer of many), and
    # WORK_MODE's post-logic does not re-know it
    sctx = re.sub(r"/\*.*?\*/|//[^\n]*", "", sct, flags=re.S)
    tr = re.search(r"static int sct_field_send_m_real\(.*?\n\}", sctx, re.S)
    wp = re.search(r"static void hw_workmode_post\(uint8_t val, int reply\)\{(.*?)\n\}", eng, re.S)
    if not tr or not re.search(r"else if\(wr & 2\)\{\s*g_sct_nak_n\+\+;\s*hw_shadow_unknow\(fld\);", tr.group(0)):
        errs.append("sct.inc.c: the field trunk does not un-know a NAKed field — a refused gated write stays `known` and "
                    "the next identical write from any writer is suppressed")
    # and the NAK CLASSIFIER un-knows it for the writers that never wait (sct_send's SUBST-only path: arm-table ST_RAW
    # steps, RXCFG, the raw 1a 82 sends) — the trunk branch above sees only SCTW_WAIT writers
    if not tr or not re.search(r"if\(wr==0\)\{[^}]*hw_shadow_unknow\(fld\);", tr.group(0)):
        errs.append("sct.inc.c: the field trunk keeps an UNANSWERED gated write `known` after its retries — the next identical "
                    "write is suppressed while the SCT never took the first")
    nk = re.search(r"case S17_ACK_NAK:(.*?)break;", sctx, re.S)
    if not nk or "hw_shadow_unknow(g_sct_out_fid);" not in nk.group(1):
        errs.append("sct.inc.c: the NAK classifier (S17_ACK_NAK) does not un-know the rejected field — a fire-and-forget write "
                    "the SCT refused stays `known`, and its identical re-send is suppressed")
    # un-know covers the multi-byte records and codec registers, and an unanswered arm-table raw step
    eg = re.sub(r"/\*.*?\*/|//[^\n]*", "", engine, flags=re.S)
    uk = re.search(r"static void hw_shadow_unknow_ex\(uint8_t field, uint8_t sure\)\{(.*?)\n\}", eg, re.S)
    rk = re.search(r"static void hw_raw_unknow\(uint8_t type, const uint8_t \*b, uint32_t n, uint8_t sure\)\{(.*?)\n\}", eg, re.S)
    at = re.sub(r"/\*.*?\*/|//[^\n]*", "", _read(root, "arm_table.inc.c"), flags=re.S)
    # the codec half by its STATEMENT, not the token HW_CODEC (a comment or a dead branch could hold it)
    if not uk or "g_hw_bytes[i].dirty = 1" not in uk.group(1) or not rk \
            or not re.search(r"if\(g_hwd\[i\]\.kind == HW_CODEC && g_hwd\[i\]\.a == b\[1\] && g_hwd\[i\]\.b == b\[2\]\) "
                             r"g_hws\[i\]\.known = 0;", rk.group(1)) \
            or not re.search(r"if\(waited && arm_expect_mode\(typ\) && !\(r & 1\)\) hw_raw_unknow\(typ, s->bytes, s->nbytes, 1u\);", at) \
            or not re.search(r"if\(!sure\) return;\s*for\(int i=0;i<HW_NBYTES;i\+\+\)", uk.group(1) if uk else "") \
            or "hw_shadow_unknow_ex(b[0], sure);" not in (rk.group(1) if rk else "") \
            or not re.search(r"static void hw_shadow_unknow\(uint8_t field\)\{ hw_shadow_unknow_ex\(field, 1u\); \}", eg):
        errs.append("engine/arm_table: a refused/unanswered multi-byte record, codec record or arm-table raw step stays `held` "
                    "— its re-send is suppressed")
    # a NAK lifted from a pre-drain may belong to an EARLIER frame than g_sct_out_fid: every field sent since the last
    # accepted reply is un-known, an accepted reply retires the oldest, and every send is recorded
    ok_arm = re.search(r"case S17_RPT_INFO:.*?default:\s*(if \(g_sct_out_rn\).*?)break;", sctx, re.S)
    if not nk or not re.search(r"for \(k = 0; k < g_sct_out_rn; k\+\+\) hw_raw_unknow\(g_sct_out_ring\[k\]\[0\], &g_sct_out_ring\[k\]\[1\], 3u, 0u\); g_sct_out_rn = 0;", nk.group(1)) \
            or not ok_arm or "g_sct_out_rn--" not in ok_arm.group(1) \
            or not re.search(r"uint8_t \*e = g_sct_out_ring\[g_sct_out_rn\+\+\];\s*e\[0\] = type; e\[1\] = fields\[0\];", sctx):
        errs.append("sct.inc.c: a NAK found in a later frame's pre-drain un-knows only the LAST frame sent — the refused field "
                    "stays `known`")
    # a new SCT lifetime owes no answer to the old one's sends: without the reset, the first NAK of the new lifetime
    # would un-know fields the old lifetime sent (and the ring's oldest slot would be retired by a reply to a different
    # frame)
    nl = re.search(r"static void sct_new_lifetime\(const char \*why\)\s*\{(.*?)\n\}", sctx, re.S)
    if not nl or not re.search(r"^\s*g_sct_out_rn = 0u?;", nl.group(1), re.M):
        errs.append("sct.inc.c: sct_new_lifetime() keeps the outstanding-send ring — the new lifetime's first NAK un-knows "
                    "fields the OLD lifetime sent")
    if not wp or not re.search(r"^\s*if\(reply & 2\) return;", wp.group(1), re.M) \
            or wp.group(1).find("if(reply & 2) return;") > wp.group(1).find("hw_shadow_sync(0x18, val);"):
        errs.append("engine.inc.c: hw_workmode_post() re-knows WORK_MODE after a NAK")
    # (b) a gated field whose record is longer than its typed payload has a TAIL the gate must compare from what the
    # observer saw, not rebuild as zeros (WORK_MODE {18, mode, b1, b2} on a U8 field).
    for m in re.finditer(r"\[\s*F_\w+\s*\]\s*=\s*\{\s*(HW_\w+)\s*,\s*(HW_T_\w+)\s*,\s*(\d+)\s*,\s*(0x[0-9A-Fa-f]+)", engine):
        fid, typ, ln = int(m.group(4), 16), m.group(2), int(m.group(3))
        payload = {"HW_T_U8": 1, "HW_T_U16": 2}.get(typ, 4)
        if fid not in gated or ln <= 1 + payload:
            continue
        gr = _fn_any(eng, "hw_gate_redundant") or ""; ob = _fn_any(eng, "hw_shadow_observe") or ""
        if fid != 0x18 or not re.search(r"if\(field == 0x18u\)\{ rec\[2\] = g_hw_wm_tail\[0\]; rec\[3\] = g_hw_wm_tail\[1\]; \}", gr) \
                or not re.search(r"if\(field == 0x18u\)\{ g_hw_wm_tail\[0\] = f\[2\]; g_hw_wm_tail\[1\] = f\[3\]; \}", ob):
            errs.append("engine.inc.c: gated field 0x%02X has a %d-byte record on a %s field, but the gate does not compare "
                        "the record's tail as the observer saw it — a write differing only in the tail is suppressed"
                        % (fid, ln, typ))
    if verbose:
        lens = _sraw_lengths(root)
        for fid, slot in sorted(gated.items()):
            if fid not in desc or fid not in lens:
                continue
            want = desc[fid][1] or 2
            bad = sorted(x for x in lens[fid] if x != want)
            if bad:
                print("  advisory: 0x%02X %-12s descriptor len %d, but a table sends %s -> the gate "
                      "bails on `n != want_len` for those records"
                      % (fid, desc[fid][2], want, ",".join(str(b) for b in bad)))
    return errs


def selftest():
    import shutil, tempfile
    legs = [
        ("gate excludes OBS fields", "engine.inc.c",
         "if(!HW_IS_SCT(g_hwd[i].kind) || g_hwd[i].b != field) continue;",
         "if(g_hwd[i].kind != HW_SCT || g_hwd[i].b != field) continue;"),
        ("gated field has no descriptor", "engine.inc.c",
         '[F_CODECSEL]    = { HW_SCT_OBS, HW_T_U8,  2, 0x2d, "CODEC_SELECT" },',
         '[F_CODECSEL]    = { HW_SCT_OBS, HW_T_U8,  2, 0xd2, "CODEC_SELECT" },'),
        ("forget scope narrower than gate", "engine.inc.c",
         "for(int i=0;i<HW_NFIELDS;i++) if(HW_IS_SCT(g_hwd[i].kind)) g_hws[i].known = 0;",
         "for(int i=0;i<HW_NFIELDS;i++) if(g_hwd[i].kind==HW_SCT) g_hws[i].known = 0;"),
        ("settle keeps a re-armed NAK", "engine.inc.c",
         "if(s->staged && (s->stage == v || s->staged == 2u)){",
         "if(s->staged && (s->stage == v)){"),
        ("NAK re-armed as a fresh intent", "engine.inc.c",
         "st->stage = sendv; st->staged = 2;", "st->stage = sendv; st->staged = 1;"),
        ("an observer back to a raw settle", "engine.inc.c",
         "        hw_obs_settle(&g_hws[i], g_hws[i].have);",
         "        if(g_hws[i].staged && g_hws[i].stage == g_hws[i].have) g_hws[i].staged = 0;"),
        ("FREQ compared against stale have", "engine.inc.c",
         "    if(f == F_FREQ && !g_hws[f].staged) return g_cur_khz;\n", ""),
        ("a NAK keeps the field known", "engine.inc.c",
         "        g_hws[fi].known = 0;\n        if(retry >= HW_ACK_RETRY) break;", "        if(retry >= HW_ACK_RETRY) break;"),
        ("R4S-2 the trunk keeps a NAKed field known", "sct.inc.c", "            hw_shadow_unknow(fld);\n", ""),
        ("R5S-2 a fire-and-forget NAKed field stays known", "sct.inc.c", "            hw_shadow_unknow(g_sct_out_fid);", ""),
        ("R6S-4 a late NAK un-knows only the last frame", "sct.inc.c",
         "            { unsigned k; for (k = 0; k < g_sct_out_rn; k++) hw_raw_unknow(g_sct_out_ring[k][0], &g_sct_out_ring[k][1], 3u, 0u); g_sct_out_rn = 0; }", ""),
        ("R7S-3 the unsure ring un-know re-sends accepted records", "engine.inc.c",
         "    if(!sure) return;\n", ""),
        ("R6S-3 a refused 0x39/0x3d/0x7a stays applied", "engine.inc.c",
         "    for(int i=0;i<HW_NBYTES;i++) if(g_hw_bytes[i].field == field && g_hw_bytes[i].populated) g_hw_bytes[i].dirty = 1;\n", ""),
        ("the codec un-know keeps the token, loses the clear", "engine.inc.c",
         "g_hwd[i].a == b[1] && g_hwd[i].b == b[2]) g_hws[i].known = 0;", "g_hwd[i].a == b[1] && g_hwd[i].b == b[2]) (void)0;"),
        ("R6S-3 an unanswered arm raw step stays held", "arm_table.inc.c",
         "                if(waited && arm_expect_mode(typ) && !(r & 1)) hw_raw_unknow(typ, s->bytes, s->nbytes, 1u);\n", ""),
        ("the lifetime reset hidden behind a // comment", "sct.inc.c",
         "    g_sct_out_rn = 0u;", "    // g_sct_out_rn = 0u;\n"),
        ("R8S-4 a new lifetime keeps the outstanding sends", "sct.inc.c",
         "    g_sct_out_rn = 0u;", ""),
        ("R6S-4 the sends are not recorded", "sct.inc.c", "e[0] = type; e[1] = fields[0];", "e[0] = 0u; e[1] = 0u;"),
        ("R5S-3 an unanswered field stays known", "sct.inc.c", "                   hw_shadow_unknow(fld); }", "                   }"),
        ("R4S-2 WORK_MODE re-known after a NAK", "engine.inc.c", "    if(reply & 2) return;\n    g_hw_last_wm = val;", "    g_hw_last_wm = val;"),
        ("the gate rebuilds WM's tail as 0", "engine.inc.c",
         "        if(field == 0x18u){ rec[2] = g_hw_wm_tail[0]; rec[3] = g_hw_wm_tail[1]; }", ""),
        ("the observer drops WM's tail", "engine.inc.c",
         "        if(field == 0x18u){ g_hw_wm_tail[0] = f[2]; g_hw_wm_tail[1] = f[3]; }", ""),
        ("gated field is not an SCT field", "engine.inc.c",
         '[F_CODECSEL]    = { HW_SCT_OBS, HW_T_U8,  2, 0x2d, "CODEC_SELECT" },',
         '[F_CODECSEL]    = { HW_CODEC,   HW_T_U8,  2, 0x2d, "CODEC_SELECT" },'),
    ]
    bad = 0
    for why, fn, find, repl in legs:
        d = tempfile.mkdtemp(prefix="gatefld")
        try:
            for f in fwsrc.names():
                if f.endswith((".inc.c", ".c", ".h")):
                    shutil.copy(fwsrc.path(f), d)
            p = os.path.join(d, fn)
            src = open(p, errors="replace").read()
            if find not in src:
                print("  %-32s -> SELFTEST BROKEN: anchor absent" % why); bad += 1; continue
            open(p, "w").write(src.replace(find, repl, 1))
            hit = check(d)
            print("  %-32s -> %s" % (why, "caught" if hit else "*** NOT CAUGHT ***"))
            if not hit:
                bad += 1
        finally:
            shutil.rmtree(d, ignore_errors=True)
    errs = check(verbose=True)
    print("  %-32s -> %s" % ("unmutated tree", "clean" if not errs else "*** FAILS ***"))
    for e in errs:
        print("      " + e)
    return 1 if bad or errs else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    errs = check(verbose=True)
    if errs:
        print("check_gate_fields: FAILED — a gate_slot that can never fire")
        for e in errs:
            print("    " + e)
        return 1
    n, gated = _gated_fields(_read(MON, "sct.inc.c"))
    print("dirty-field gate: %d eligible field(s) %s — all modelled by the engine shadow"
          % (len(gated), " ".join("0x%02X" % f for f in sorted(gated))))
    return 0


if __name__ == "__main__":
    sys.exit(main())
