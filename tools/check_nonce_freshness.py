#!/usr/bin/env python3
"""check_nonce_freshness — a TX key-down must never draw a PREDICTABLE voice-session nonce.

The rule belongs at the CHOKEPOINT, not the call site, because a rule enforced at call sites is re-broken by the next
call site: a new key-down path that hardcodes a nonce (say `voice_keyup(0xA1B2C3D4)`) puts encrypted TX back on one
AES-CTR keystream for every over, on every radio, with nothing visibly wrong. The firmware side of the chokepoint is
`voice_keyup_fresh()`. This gate is the other half — it fails the build when a NEW caller appears.

A literal scan alone is not enough: a new site is free to pick any constant, or to pass the value through an
`engine_ctx` field rather than as a call argument. So the primary rule here is an INVENTORY RATCHET — every function
that reaches voice_keyup() is declared below with a reason, and an undeclared one fails.

WHAT IT CHECKS
  1. `voice_keyup_fresh()` exists, draws from `gen_tx_nonce()`, and records a fault when the CSPRNG health tests fail —
     a weak nonce must never be produced silently;
  2. every TX key-down chokepoint calls `voice_keyup_fresh()` and does NOT call bare `voice_keyup(`;
  3. no `voice_keyup(<numeric literal>)` anywhere except declared sites (an in-RAM KAT, where a reproducible session is
     the entire point);
  4. the call-site INVENTORY is frozen: any function reaching voice_keyup()/voice_keyup_fresh() that is not declared
     below fails the build, so a new TX path cannot inherit this bug by omission.
  5. dmr_over — the ONE DMR voice key-down — calls v3lease_ready() and RETURNS on a nonzero result BEFORE
     DMR_DRIVER.tx_key, and v3lease_ready() requires an ASSIGNED role and a reserved lease. With v3 the default, an
     unassigned role (both radios at 0) or an unpersisted lease is a two-time pad; the refusal is the only thing between
     them and the air.
  6. KEY MATERIAL. dmr_over refuses an encrypted over with NO root seed (`if(c->enc && !ctlm_seed_present()) ...
     return;` before the key — an all-zero seed is a public key); no monitor source derives a root from X25519 (the
     `pair pub` / `pair x` commands are retired, and with them the fresh-key and low-order refusals they needed — a call
     to aesfh_pair / aesfh_pubkey / x25519 coming back must bring those back, and this rule with them); the SAS printed
     by pair_loaded is a HASH of the root, never its bytes.
  7. THE CRYPTO-INIT BLOB IS AIRED as the call's first voice burst. A clear call's blob is stock's zeros; an encrypted
     one is three zero sub-frames through dmr_ambe_crypt49 — the over's own v3 g_vtx, sub-frames 0-2, the relay then
     starting at 3. That is one keystream use only if g_vtx was started for THIS over first, so: the bracket has ONE
     caller (dmr_s_cryptoinit), that step sits ONLY in the dmr_tx_arm table, and the table's ONE runner is
     dmr_drv_tx_key, after its voice_keyup_fresh(c->enc). Anything else airs sub-frames of a stale g_vtx (the previous
     over's IV — a two-time pad) or a keystream no receiver holds.
  8. NO v1 FRAME CIPHER IN THE FIRMWARE. The v1 session (`g_vses`, aesfh_session_init / aesfh_frame_crypt / _tag /
     _check) is retired from the voice path; no monitor source may call a v1 primitive or declare an aesfh_session again
     (crypto-core keeps them for its host KATs and offline analysis only).
  9. THE VOICE KEY'S SENDER. Every superframe key names its sender's DMR ID (aesfh_session_init_v2), so the two ends
     must name the same one: (a) voice_keyup keys the over for dmr_lc_src(), and (b) that reads the SRC (bytes
     6..8) of the LC dmr_get_lc builds; (c) dmr_over refuses an encrypted over whose sender is not the frozen DMR ID
     (nid_tx_why) before the key; (d) the receiver keys with the talker the LC names: call_rx_lc gives it to
     dmr_rx_talker BEFORE the call machine's readiness check, and dmr_rx_talker is the only setter of g_vrx's sender;
     (e) the DMR ID has ONE setter, rid_set_dmr_id (with the freeze, nid_id_change_ok): the menu's SET_RADIO_ID and
     `dmrid` (rid_save_dmr) go through it, and nothing but it and the boot load (rid_load) assigns g_dmr_id; (f) the
     voice session compiled into the image (crypto-core voice_session.c) keys with aesfh_session_init_v2 only.

Prove it: `python3 check_nonce_freshness.py --selftest` reintroduces each fault and requires a failure.
Order-only prerequisite of the build, like the other gates.
"""
import functools
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
# The TX key-down chokepoints. These KEY THE PA, so the nonce they draw is a live session secret and
# must be unpredictable. Adding a third transmit path means adding it here — deliberately.
TX_KEYDOWN = {
    "dmr_drv_tx_key": "mode_dmr.inc.c",   # the clean DMR driver's key-down (every bench recipe)
    # dtx_run (dmr_tx.inc.c, `dmrtx`) is retired — every DMR over is dmr_over()
}

# Every OTHER function permitted to reach voice_keyup(), with the reason it is not a TX key-down.
# A function missing from here fails the gate — that is the ratchet.
DECLARED_CALLERS = {
    ("voice.inc.c", "voice_keyup_fresh"):
        "the chokepoint itself — draws gen_tx_nonce() and forwards it",
    # dmr_rx_crypto_arm and dmr_rx_pi_seed must NOT be callers: voice_keyup() restarts the shared TX state g_vtx
    # (IV_0 = 0 placeholder), and the RX service would reach it outside g_bus right after every over — a key that took
    # the bus in between would be re-keyed mid-over to IV_0 = 0 (a two-time pad). RX decrypts from g_vrx and needs
    # nothing voice_keyup() sets. The ratchet below refuses both.
    ("voice_cmds.inc.c", "cmd_voice"):
        "`voice keyup` (operator-supplied or gen_tx_nonce() by default) and `voice enc on` "
        "(gen_tx_nonce()); the `voice test` KAT that passed a literal was retired with v1. ("
        "these leave g_vtx on the IV_0 = 0 placeholder because they draw no v3 IV; harmless only because "
        "nothing transmits g_vtx except after dmr_drv_tx_key, which rule 2 holds to voice_keyup_fresh().)",
}

# Sites where a LITERAL nonce is correct, with the reason. Keyed by (file, function).
# EMPTY: the v3 KATs live in crypto-core, and an entry here needs a new reason.
LITERAL_OK = {
}

CALL = re.compile(r"\bvoice_keyup\s*\(\s*([^;)]*)")
FRESH = re.compile(r"\bvoice_keyup_fresh\s*\(")
# an optional LEADING __attribute__((...)) — the repo's own form (io.inc.c parse_num; dmr_rx_tick is noinline).
# Without it a call inside such a function is attributed to the PREVIOUS function.
FUNC = re.compile(r"^(?:__attribute__\s*\(\([^)]*\)\)\s*)?static\s+[\w \*]+?\b(\w+)\s*\(")
LITERAL_ARG = re.compile(r"^\s*(0[xX][0-9a-fA-F]+|\d+)\s*[uU]?\s*$")
DECL = re.compile(r"^\s*static\s+[\w \*]+\bvoice_keyup(_fresh)?\s*\(")


@functools.lru_cache(maxsize=None)
def _strip_rx(text):
    """The regex comment strip (/*...*/ and //...) the per-file rules use — ONE cached copy (the selftest's ~100
    mutants would otherwise re-strip the same unchanged files 13x each and time out at audit_gates' 180 s). Output
    identical to the inline re.sub it replaces."""
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)


@functools.lru_cache(maxsize=None)   # pure in its text: the selftest re-checks ~45 mutants of the same files
def strip_comments(text):
    """Blank out block and line comments, preserving line structure and offsets."""
    out, i, n = [], 0, len(text)
    while i < n:
        if text[i] in "\"'":
            # a STRING or char literal is copied verbatim, so a `/*` inside one ("0-9/*/#", cmd_sys help text) does not
            # open a "comment" that blanks real code up to the next `*/`. Ends at the matching unescaped quote, or at
            # the line's end (an unterminated literal cannot swallow the file).
            q, j = text[i], i + 1
            while j < n and text[j] != q and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = min(n, j + 1) if j < n and text[j] == q else j
            out.append(text[i:j]); i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join(c if c == "\n" else " " for c in text[i:j]))
            i = j
        elif text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


@functools.lru_cache(maxsize=None)   # pure in its text: the selftest re-checks every mutant against the same files
def _dmr_id_writers(text):
    """Rule 9e: every assignment to g_dmr_id in this unit, as (line index, enclosing function); file-scope definitions
    (a `static` line) are not writes."""
    lines = strip_comments(text).split("\n")
    return tuple((li, enclosing(lines, li)) for li, ln in enumerate(lines)
                 if re.search(r"\bg_dmr_id\s*=(?!=)", ln) and not re.match(r"\s*static\b", ln))


def enclosing(lines, idx):
    """Name of the function containing line index `idx` (nearest preceding column-0 definition)."""
    for k in range(idx, -1, -1):
        m = FUNC.match(lines[k])
        if m:
            return m.group(1)
    return "<file scope>"


def check(sources):
    """sources: {filename: text}. Returns a list of failure strings."""
    bad = []

    # --- 1. the chokepoint itself ---
    voice = strip_comments(sources.get("voice.inc.c", ""))
    m = re.search(r"static\s+void\s+voice_keyup_fresh\s*\(\s*int\s+enc\s*\)\s*\{(.*?)\n\}", voice, re.S)
    if not m:
        bad.append("voice_keyup_fresh() is GONE from voice.inc.c — the TX key-down chokepoint must exist")
    else:
        body = m.group(1)
        if "gen_tx_nonce" not in body:
            bad.append("voice_keyup_fresh() does not call gen_tx_nonce() — it is not drawing fresh entropy")
        if "E_ENTROPY_WEAK" not in body:
            bad.append("voice_keyup_fresh() does not record E_ENTROPY_WEAK — a failed CSPRNG health test "
                       "would produce a weak session key SILENTLY (EVERY FAILURE CAPTURED)")
        # the v3 IV_0 is drawn HERE and only here: v3_next_iv0() persists the over counter's lease, so a draw from any
        # other function either consumes TX indices from the RX bootstrap (dmr_rx_crypto_arm reaches voice_keyup) or
        # bypasses the chokepoint entirely.
        if not re.search(r"\bv3_next_iv0\s*\(", body):
            bad.append("voice_keyup_fresh() does not draw the v3 IV_0 (v3_next_iv0) — a v3 over would key "
                       "from a placeholder IV_0 instead of the persisted over counter")
        # the draw is the ENCRYPTED over's only: under `if(enc){`, with the plain branch clearing the pending flag (a
        # stale draw left pending would be consumed by the next RX bootstrap's g_vtx)
        elif not re.search(r"if\s*\(\s*enc\s*\)\s*\{[^{}]*\bv3_next_iv0\s*\([^{}]*\}\s*else\s+g_v3_tx_iv0_ok\s*=\s*0\s*;", body):
            bad.append("voice_keyup_fresh() draws the v3 IV_0 for a PLAIN over too (or its plain branch leaves a draw "
                       "pending) — a lease index spent on an IV nothing uses")
        # ONE draw: re.search above is satisfied by the guarded call even when a second, unguarded v3_next_iv0() sits
        # beside it (a plain over drawing again, or one over drawing twice)
        if len(re.findall(r"\bv3_next_iv0\s*\(", body)) != 1:
            bad.append("voice_keyup_fresh() calls v3_next_iv0() %d times — exactly one, guarded draw per key-down"
                       % len(re.findall(r"\bv3_next_iv0\s*\(", body)))
    if not re.search(r"\bvoice_keyup_fresh\s*\(\s*c->enc\s*\)", mdmr_tx := strip_comments(sources.get("mode_dmr.inc.c", ""))):
        bad.append("dmr_drv_tx_key does not pass the over's own encryption (c->enc) to voice_keyup_fresh — the IV draw "
                   "cannot follow the over")
    for fname in sorted(sources):
        if "v3_next_iv0" not in sources[fname]:   # speed: the per-line scan only where the token can be (exact)
            continue
        lines = strip_comments(sources[fname]).splitlines()
        for i, ln in enumerate(lines):
            if re.search(r"\bv3_next_iv0\s*\(", ln) and not DECL.match(ln) \
               and not re.match(r"\s*static\s+uint32_t\s+v3_next_iv0\s*\(", ln):
                fn = enclosing(lines, i)
                if fn != "voice_keyup_fresh":
                    bad.append("%s: %s() draws v3_next_iv0() — only the TX chokepoint voice_keyup_fresh() "
                               "may (the RX bootstrap must not consume or persist TX over indices)"
                               % (fname, fn))

    # --- 5. the pre-key refusal ---
    mdmr = strip_comments(sources.get("mode_dmr.inc.c", ""))
    m = re.search(r"static\s+void\s+dmr_over\s*\([^)]*\)\s*\{(.*?)\n\}", mdmr, re.S)
    if not m:
        bad.append("dmr_over() not found in mode_dmr.inc.c — the pre-key v3 IV refusal has nowhere to live")
    else:
        body = m.group(1)
        k = body.find("DMR_DRIVER.tx_key")
        r = re.search(r"if\s*\(\s*why\s*\)\s*\{[^{}]*\breturn\s*;", body)
        g = body.find("v3lease_ready()")
        if g < 0 or k < 0 or g > k or not r or r.start() > k:
            bad.append("dmr_over() does not refuse (call v3lease_ready() and return on failure) BEFORE "
                       "DMR_DRIVER.tx_key — an encrypted v3 over could key with an unassigned role or an "
                       "unpersisted lease: a two-time pad")
        sp = re.search(r"if\s*\(\s*c->enc\s*&&\s*!ctlm_seed_present\(\)\s*\)\s*\{[^{}]*\breturn\s*;", body)
        if not sp or sp.start() > k:
            bad.append("dmr_over() keys an encrypted over with NO root seed — an all-zero seed is a public "
                       "key (refuse `if(c->enc && !ctlm_seed_present()) {... return;}` before DMR_DRIVER.tx_key)")
    cc = strip_comments(sources.get("crypto_cmds.inc.c", ""))
    for f, t in sorted(sources.items()):
        m = re.search(r"\b(aesfh_pair|aesfh_pubkey|x25519|x25519_base)\s*\(", strip_comments(t))
        if m:
            bad.append("%s calls %s — the manual X25519 pairing is retired; brought back, it needs its fresh-key refusal "
                       "(an all-zero scalar clamps to a fixed point: a root anyone can compute) and its low-order "
                       "refusal, and a rule here that checks both" % (f, m.group(1)))
    pl = re.search(r"static\s+void\s+pair_loaded\s*\([^)]*\)\s*\{(.*?)\n\}", cc, re.S)
    if not pl or re.search(r"puthex\s*\(\s*root\s*\[", pl.group(1)) or "sha256(" not in pl.group(1):
        bad.append("pair_loaded() prints root bytes as the SAS — the SAS must be a hash of the root")
    store = strip_comments(sources.get("v3lease_store.inc.c", ""))
    m = re.search(r"static\s+int\s+v3lease_ready\s*\(\s*void\s*\)\s*\{(.*?)\n\}", store, re.S)
    if not m or "v3lease_assigned()" not in m.group(1) or "aesfh_overctr_reserve" not in m.group(1):
        bad.append("v3lease_ready() must require v3lease_assigned() AND aesfh_overctr_reserve() — "
                   "otherwise the pre-key check passes an unassigned role or an unpersisted lease")
    # it reserves as many indices as ONE over can take: v3_next_iv0's parity rule takes up to two, so the reserve is
    # reserve_n(V3LEASE_PER_OVER = 2) and v3_next_iv0 calls v3lease_take() at most V3LEASE_PER_OVER times.
    elif not re.search(r"aesfh_overctr_reserve_n\(&g_v3ctr, &g_v3l_io, V3LEASE_PER_OVER\)", m.group(1)) \
            or not re.search(r"#define V3LEASE_PER_OVER 2u\b", store):
        bad.append("v3lease_ready() does not reserve V3LEASE_PER_OVER (2) indices — the parity skip's second take "
                   "can then commit (and fail) inside the key, keying an index above the persisted mark")
    vv = strip_comments(sources.get("voice.inc.c", ""))
    nx = re.search(r"static uint32_t v3_next_iv0\(void\)\{(.*?)\n\}", vv, re.S)
    if not nx or len(re.findall(r"\bv3lease_take\(\)", nx.group(1))) != 2:
        bad.append("v3_next_iv0() must take exactly the first index and at most ONE parity skip (2 v3lease_take() "
                   "sites) — the pre-key reserve covers V3LEASE_PER_OVER = 2")

    # the receiver's key slot is resolved AT THE LOCK, by the follower's own function: every arm hands the voice session
    # the hook right after aesfh_voice_rx_start (which clears it), and the follower calls the same function.
    md = strip_comments(sources.get("mode_dmr.inc.c", ""))
    ca = re.search(r"static void dmr_rx_crypto_arm\(void\)\s*\{(.*?)\n\}", md, re.S)
    fo = re.search(r"static void dmr_rx_v3_slot_follow\(void\)\s*\{(.*?)\n\}", md, re.S)
    if not ca or not re.search(r"aesfh_voice_rx_start\(&g_vrx, ckey\(\), g_rx_local_slot\);\s*\n\s*g_vrx\.slot_at_lock = dmr_rx_v3_slot_want;", ca.group(1)):
        bad.append("dmr_rx_crypto_arm() does not hand the voice session the lock-time slot hook right after "
                   "aesfh_voice_rx_start — the K-LE4 held head is decrypted under the ARM's slot, not the sender's")
    if not fo or "dmr_rx_v3_slot_want(0, g_vrx.v3_iv, &sl)" not in fo.group(1):
        bad.append("dmr_rx_v3_slot_follow() no longer uses dmr_rx_v3_slot_want — two implementations of 'which slot did "
                   "the sender key in' (the lock and the follower) can disagree")

    # --- 2/3/4. walk every call site ---
    seen_tx = set()
    for fname in sorted(sources):
        lines = strip_comments(sources[fname]).splitlines()
        for i, ln in enumerate(lines):
            fresh_here = bool(FRESH.search(ln))
            if DECL.match(ln):
                continue      # the fwd-declaration / definition of voice_keyup itself, not a call
            for m in CALL.finditer(ln):
                if fresh_here and m.start() == ln.find("voice_keyup_fresh"):
                    continue  # the _fresh spelling, not a bare call
                fn = enclosing(lines, i)
                arg = m.group(1).strip()

                # 3. literal arguments
                if LITERAL_ARG.match(arg) and (fname, fn) not in LITERAL_OK:
                    bad.append("%s:%d %s() passes a LITERAL nonce (%s) — a fixed nonce is a reused "
                               "AES-CTR keystream. Use voice_keyup_fresh(), or declare it in LITERAL_OK."
                               % (fname, i + 1, fn, arg))

                # 2. a TX key-down must not call bare voice_keyup()
                if fn in TX_KEYDOWN:
                    bad.append("%s:%d %s() is a TX KEY-DOWN and calls voice_keyup() directly — it must "
                               "call voice_keyup_fresh() so the session nonce is unpredictable."
                               % (fname, i + 1, fn))

                # 4. the inventory ratchet
                if (fname, fn) not in DECLARED_CALLERS and fn not in TX_KEYDOWN:
                    bad.append("%s:%d UNDECLARED caller %s() reaches voice_keyup(). If it keys the PA it "
                               "MUST use voice_keyup_fresh(); if not, declare it in DECLARED_CALLERS "
                               "with a reason. (A new call site is exactly how this fix was once "
                               "undone.)" % (fname, i + 1, fn))
            if fresh_here:
                fn = enclosing(lines, i)
                if fn in TX_KEYDOWN:
                    seen_tx.add(fn)

    # 2 (cont). every declared TX key-down must actually draw a fresh nonce
    for fn, where in sorted(TX_KEYDOWN.items()):
        if fn not in seen_tx:
            bad.append("TX key-down %s() (%s) does not call voice_keyup_fresh() — it either stopped "
                       "seeding a session or found another way to do it." % (fn, where))
    # the SPAKE2 secret scalar does not outlive its pairing: wiped when the exchange stops, and the stack copy wiped as
    # soon as spake2_start has taken it
    pw = strip_comments(sources.get("pair_wire.inc.c", ""))
    m = re.search(r"static void pair_stop_all\(void\)\s*\{(.*?)\n\}", pw, re.S)
    if not m or "aesfh_wipe(&g_pake, sizeof g_pake);" not in m.group(1):
        bad.append("pair_wire.inc.c: pair_stop_all() no longer wipes g_pake — the SPAKE2 secret scalar outlives the "
                   "pairing in RAM")
    if not re.search(r"spake2_start\(&g_pake,[^;]*\);\s*aesfh_wipe\(x, sizeof x\);", pw):
        bad.append("pair_wire.inc.c: pair_arm() leaves the SPAKE2 scalar x on the stack after spake2_start")
    # the SPAKE2 password and the entropy draw's intermediates do not outlive their use
    if not m or "aesfh_wipe(g_pair_code, sizeof g_pair_code);" not in m.group(1):
        bad.append("pair_wire.inc.c: pair_stop_all() leaves g_pair_code (the SPAKE2 password) in RAM after the pairing")
    cc2 = strip_comments(sources.get("crypto_cmds.inc.c", ""))
    gm = re.search(r"static uint32_t gen_tx_nonce\(void\)\s*\{(.*?)\n\}", cc2, re.S)
    if not gm or "aesfh_wipe(&c, sizeof c);" not in gm.group(1) or "aesfh_wipe(h, sizeof h);" not in gm.group(1):
        bad.append("crypto_cmds.inc.c: gen_tx_nonce() leaves its sha256 ctx or the pre-split hash h on the stack — h "
                   "determines the next pool")
    # every ADC sample sequence is one g_adc owner's: a battery/volume poll that switches the channel or turns CONT off
    # under an entropy draw feeds it stale or battery samples. Each adc_sample() call (outside its own definition) must
    # sit between a k_mutex_lock(&g_adc) and a k_mutex_unlock(&g_adc) of the same function.
    for fn, text in sorted(sources.items()):
        lines = strip_comments(text).split("\n")
        for i, ln in enumerate(lines):
            if "adc_sample()" not in ln or re.search(r"static\s+uint16_t\s+adc_sample\s*\(", ln):
                continue
            k = i
            while k >= 0 and not FUNC.match(lines[k]):
                k -= 1
            j = i
            while j < len(lines) and not (lines[j].startswith("}") and j > i):
                j += 1
            before, after = "\n".join(lines[max(k, 0):i + 1]), "\n".join(lines[i:j + 1])
            if before.rfind("k_mutex_lock(&g_adc)") < 0 or before.rfind("k_mutex_lock(&g_adc)") < before.rfind("k_mutex_unlock(&g_adc)") \
               or "k_mutex_unlock(&g_adc)" not in after:
                bad.append("%s:%d adc_sample() outside a g_adc hold — a service-thread poll can switch the ADC channel "
                           "under this sequence" % (fn, i + 1))
    # 5. the entropy pool is never the output: g_ent_pool is written ONLY by ent_split(), as the hash of its own domain
    # tag — never memcpy'd from a draw (the pool would be the SPAKE2 scalar until the next draw)
    for fn, text in sorted(sources.items()):
        code = strip_comments(text)
        for m in re.finditer(r"\b(?:memcpy|memmove)\s*\(\s*g_ent_pool\b|\bg_ent_pool\s*\[[^\]]*\]\s*=(?!=)", code):
            bad.append("%s: g_ent_pool is written directly (%s...) — only ent_split() may set it, from its own domain "
                       "" % (fn, code[m.start():m.start() + 24]))
    cc = strip_comments(sources.get("crypto_cmds.inc.c", ""))
    es = re.search(r"static void ent_split\(uint8_t h\[32\], uint8_t out\[32\]\)\s*\{(.*?)\n\}", cc, re.S)
    if not es or not re.search(r"sha256_update\(&c, \(const uint8_t\*\)P,[^;]*\);\s*sha256_update\(&c, h, 32\);\s*sha256_final\(&c, g_ent_pool\)", es.group(1)) \
            or not re.search(r"sha256_update\(&c, \(const uint8_t\*\)O,[^;]*\);\s*sha256_update\(&c, h, 32\);\s*sha256_final\(&c, out\)", es.group(1)):
        bad.append("crypto_cmds.inc.c: ent_split() no longer derives the pool and the draw under SEPARATE domains — the "
                   "pool can equal the secret it produced")
    # a MANUAL seed un-assigns the v3 IV role (and `hop seed stored` puts back the stored one): kept across a hand-set
    # seed, two radios that each kept role 0 from different pairings would share an IV_0 half that the pre-key check
    # (rule 5) passes.
    rh = _strip_rx(sources.get("rtc_hop.inc.c", ""))
    hs = rh[rh.find('streq(s,"seed") && argc>2 && streq(argv[2],"stored")'):]
    hs = hs[: hs.find('streq(s,"add")')] if 'streq(s,"add")' in hs else ""
    if not re.search(r"radio_cfg_seed_stored_cmd\(\);\s*radio_cfg_role_reconcile\(\);", hs) \
            or not re.search(r"if\(v3lease_role_raw\(\) & 2u\)\{\s*if\(v3lease_put_role\(\(uint8_t\)\(v3lease_role_raw\(\) & 1u\)\)\)", hs):
        bad.append("rtc_hop.inc.c: `hop seed <hex>` keeps the assigned v3 role (or `hop seed stored` does not restore the stored "
                   "one) — two radios can share a seed AND an IV_0 half")
    # no hand-set or restored seed while a pairing is undecided: pair_decide(1) stores g_hseed as the confirmed key, so
    # a `hop seed` between `pair fin` and `pair confirm` would save the WRONG key as confirmed
    hk = rh[rh.find("static void cmd_hop"):] if "static void cmd_hop" in rh else rh
    i_ref = hk.find('if (streq(s,"seed") && argc>2 && (pair_pending() || pwz_active())){')
    i_st = hk.find('if (streq(s,"seed") && argc>2 && streq(argv[2],"stored")){')
    if i_ref < 0 or i_st < 0 or i_ref > i_st or "return;" not in hk[i_ref:i_st]:
        bad.append("rtc_hop.inc.c: `hop seed` is not refused (before both the `stored` and the hex branch) while a pairing is "
                   "undecided — `pair confirm` then saves the hand-set key as the confirmed one")
    # `hop seed <hex>` takes exactly 32 bytes or refuses BEFORE any side effect
    hsb = rh[rh.find('} else if (streq(s,"seed") && argc>2){'):]
    hsb = hsb[:hsb.find('streq(s,"add")')] if 'streq(s,"add")' in hsb else ""
    i_ref, i_mem = hsb.find("if(bad || n != 32){"), hsb.find("memset(g_hseed,0,32);")
    i_ks = hsb.find("ctl_seq_key_replaced();")
    if i_ref < 0 or i_mem < 0 or i_ks < 0 or not (i_ref < i_mem < i_ks) or "return; }" not in hsb[i_ref:i_mem]:
        bad.append("rtc_hop.inc.c: `hop seed <hex>` installs a partial / zero-padded root on a bad token (or acts before refusing) — "
                   "a weakened key the peer does not share goes into use")
    # the console line (`hop seed <64 hex>`, `pair pw <code>`) is wiped after every command
    mc = _strip_rx(sources.get("main.c", ""))
    rp = mc[mc.find("static void repl(void)"):]
    rp = rp[:rp.find("\n}\n")] if "static void repl(void)" in mc else ""
    if not re.search(r"dispatch\(argc,argv\);(?:(?!line\[n\]=0).)*?aesfh_wipe\(line, sizeof line\);", rp, re.S):
        bad.append("main.c: repl() leaves the last command line (a root seed / pairing code typed at the console) in its stack "
                   "buffer after dispatch")
    # the manual key/role writers (pair pw/fin, dmr2 role) refuse while a pairing is undecided
    cc = _strip_rx(sources.get("crypto_cmds.inc.c", ""))
    md9 = _strip_rx(sources.get("mode_dmr.inc.c", ""))
    if not re.search(r'if \(\(streq\(m,"pw"\) \|\| streq\(m,"fin"\)\) && \(pair_pending\(\) \|\| pwz_active\(\)\)\) \{\s*'
                     r'(?:#ifndef PAIR_FAULT_MANUAL_MIDPAIR[^\n]*\n\s*)puts_\([^;]*;\s*return;', cc) \
            or not re.search(r"if\(argc >= 3 && \(pair_pending\(\) \|\| pwz_active\(\)\)\)\{\s*(?:#ifndef ROLE_FAULT_MIDPAIR[^\n]*\n\s*)puts_\([^;]*;\s*return;", md9):
        bad.append("crypto_cmds/mode_dmr: `pair pw|fin` or `dmr2 role <v>` runs while a pairing is undecided — confirm then "
                   "stores the hand-set key/role as the pairing's (a split pair)")
    # the mirror: an over-the-air pairing (auto / join) refuses while a MANUAL one is undecided
    pwk = _strip_rx(sources.get("pair_wire.inc.c", ""))
    # IN EACH HANDLER (not two copies anywhere), and an armed manual exchange counts too
    guard = r"if \(pwz_active\(\) \|\| pair_pending\(\) \|\| \(g_pake_role >= 0 && !g_pair_have_code\)\) \{[^}]*\breturn; \}"   # K16-3
    # (`pair auto` and `pair invite` are one start, pair_start_offer: both must go through it)
    hb = [re.search(r"static void %s\([^)]*\)\s*\{(.*?)\n\}" % fnm, pwk, re.S) for fnm in ("pair_start_offer", "pair_cmd_join")]
    if not all(h and re.search(guard, h.group(1)) for h in hb) \
            or not re.search(r"static void pair_cmd_auto\(void\)\s*\{ pair_start_offer\(0\); \}", pwk) \
            or not re.search(r"static void pair_cmd_invite\(void\)\s*\{ pair_start_offer\(1\); \}", pwk):
        bad.append("pair_wire.inc.c: `pair auto` / `pair join` starts while a manual pairing is undecided — a failed wizard undoes it "
                   "silently, a successful one confirms it on the operator's behalf")
    # the plan push latches its index and re-judges it per chunk
    bwk = _strip_rx(sources.get("bandplan_wire.inc.c", ""))
    bpt = re.search(r"static int bpw_push_to\(uint32_t to\)\s*\{(.*?)\n\}", bwk, re.S)
    # LOOP-SCOPED: the re-check and the seal must both be in the chunk loop, the check FIRST — function-wide matches
    #   would pass a seal moved out of the loop or a check moved below it
    def _loop(t, head):
        m = re.search(head, t or "")
        if not m: return ""
        i = t.index("{", m.start()); d = 0
        for k in range(i, len(t)):
            d += (t[k] == "{") - (t[k] == "}")
            if d == 0: return t[i:k + 1]
        return ""
    bpl = _loop(bpt.group(1) if bpt else "", r"while \(off < bn\)")
    chk = re.search(r"if \(idx != g_my_idx \|\| !ctlm_enc_ready_idx\(idx\)\) return 0;", bpl)
    sel = bpl.find("AESFH_CT_CFG_CHUNK, idx,")
    if not bpt or "const uint16_t idx = g_my_idx;" not in bpt.group(1) or not chk or sel < 0 or chk.start() > sel \
            or "AESFH_CT_CFG_CHUNK, g_my_idx" in bpt.group(1):
        bad.append("bandplan_wire.inc.c: bpw_push_to() seals its chunks with a live g_my_idx checked once — an index changed mid-push "
                   "seals the rest off the role")
    # THE v3 IV_0 ITSELF: role half in bit 31, the persisted lease as the over counter, and the drawn value is what the
    #   key consumes. Without this, dropping the role bit (both radios draw the same IV_0s under one seed — a two-time
    #   pad), reading the RAM counter instead of the lease (repeats after a reboot), or discarding the result (keys on
    #   the previous IV_0) would pass every gate.
    vk = strip_comments(sources.get("voice.inc.c", ""))
    ivb = re.search(r"static uint32_t v3_next_iv0\(void\)\{(.*?)\n\}", vk, re.S)
    if not ivb or not re.search(r"uint32_t over = v3lease_take\(\);", ivb.group(1)) \
            or not re.search(r"return \(\(uint32_t\)\(v3lease_role\(\) & 1u\) << 31\) \| \(\(over & 0x7FFFFu\) << 12\);", ivb.group(1)) \
            or not re.search(r"if\(enc\)\{ g_v3_tx_iv0 = v3_next_iv0\(\); g_v3_tx_iv0_ok = 1;", vk):
        bad.append("voice.inc.c: v3_next_iv0() must be role<<31 | (v3lease_take() & 0x7FFFF)<<12 and the key must consume its "
                   "result — a dropped role bit is keystream reuse between the two radios")
    # ...and where it is USED and what it is built from: the session start takes the drawn IV_0 and then consumes the
    #   latch (moved above, or replaced by 0u, every over keys IV_0 = 0 — a two-time pad); the role reads the stored
    #   role bit; the take advances the persisted counter.
    vls = strip_comments(sources.get("v3lease_store.inc.c", ""))
    tkb = re.search(r"static uint32_t v3lease_take\(void\)\{(.*?)\n\}", vls, re.S)
    # ...IN THE LIVE FUNCTIONS, in order: a whole-file search would pass a correct copy in an unused function or under
    #   #if 0 while the live start keyed 0u, and the key-down must restart the session AFTER the draw (voice_keyup(n)
    #   moved above the draw keys IV_0 = 0 / the previous over's draw — a two-time pad). Read on the text the COMPILER
    #   builds (check_tx_pllpoll.live_code: every dead #if arm, comments, fault macros resolved) — `#if 0` alone would
    #   let a correct copy under `#ifdef MON_HOST_BUILD` / `#if (0)` stand above a live copy keying 0u; and each body
    #   must be the ONE definition
    import check_tx_pllpoll as _pp
    vkl = _pp.live_code(sources.get("voice.inc.c", ""))
    vls = _pp.live_code(sources.get("v3lease_store.inc.c", ""))
    tkb = re.search(r"static uint32_t v3lease_take\(void\)\{(.*?)\n\}", vls, re.S)
    ndef = {f: len(re.findall(r"static \w+ " + f + r"\([^)]*\)\s*\{", vkl + vls)) for f in
            ("v3_next_iv0", "voice_keyup", "voice_keyup_fresh", "v3lease_take", "v3lease_role")}
    if any(n != 1 for n in ndef.values()):
        bad.append("voice.inc.c / v3lease_store.inc.c: the IV_0 functions must each be defined ONCE in the built text (%s) — a "
                   "second copy is the one a gate reads while the other ships" % ndef)
    def _brace_body(t, sig):
        m = re.search(sig, t)
        if not m: return None
        i = t.index("{", m.start()); d = 0
        for k in range(i, len(t)):
            d += (t[k] == "{") - (t[k] == "}")
            if d == 0: return t[i + 1:k]
        return None
    ivl = _brace_body(vkl, r"static uint32_t v3_next_iv0\(void\)\s*\{")   # brace-matched: a one-line body is ITS body
    if ivl is None or not re.search(r"return \(\(uint32_t\)\(v3lease_role\(\) & 1u\) << 31\) \| \(\(over & 0x7FFFFu\) << 12\);", ivl):
        bad.append("voice.inc.c: the LIVE v3_next_iv0() drops the role bit or the lease")
    kub = re.search(r"static void voice_keyup\(uint32_t nonce\)\{(.*?)\n\}", vkl, re.S)
    kfb = re.search(r"static void voice_keyup_fresh\(int enc\)\s*\{(.*?)\n\}", vkl, re.S)
    kf_ok = False
    if kfb:
        dr = re.search(r"if\(enc\)\{ g_v3_tx_iv0 = v3_next_iv0\(\); g_v3_tx_iv0_ok = 1;", kfb.group(1))
        ku = [m.start() for m in re.finditer(r"\bvoice_keyup\(n\);", kfb.group(1))]
        kf_ok = bool(dr) and len(ku) == 1 and ku[0] > dr.end()
        if kf_ok:
            # nothing between the draw and the key re-writes the IV_0 / its latch, and the key is a top-level statement
            #   of the function (not under an `if`) — `if(!g_entropy_ok) g_v3_tx_iv0_ok = 0;` would key IV_0 = 0
            gap = re.sub(r"^[^;]*;\s*\}\s*else g_v3_tx_iv0_ok = 0;", "", kfb.group(1)[dr.end():ku[0]], count=1)   # the plain arm
            pre = kfb.group(1)[:ku[0]]
            depth = pre.count("{") - pre.count("}")
            line = pre[pre.rfind("\n") + 1:]
            # ...nor the body of a braceless guard on the PREVIOUS line (`if(g_never)\n    voice_keyup(n);`) —
            #   check_tx_pllpoll.top()'s rule
            prev = [l for l in pre[:pre.rfind("\n") + 1].splitlines() if l.strip()]
            pguard = bool(prev) and re.search(r"(?:\)|\belse)\s*$", prev[-1]) is not None and not re.search(r"[{;]\s*$", prev[-1])
            # the SHARED rule (a ternary / && / guard anywhere ahead of the call in its statement) and no return / goto
            #   at the function's own level between the draw and the key (`if(!g_entropy_ok) return;` would skip it)
            import check_tx_pllpoll as _pp
            _body = kfb.group(1)
            _span = _body[dr.end():ku[0]]
            _dd, _dead = 0, False
            for _m in re.finditer(r"[{}]|\b(?:return|goto)\b", _span):
                if _m.group(0) == "{": _dd += 1
                elif _m.group(0) == "}": _dd -= 1
                else: _dead = True   # a return/goto at ANY depth before the key can skip it on some path
            # `(g_v3_tx_iv0) = 0`, `&(g_v3_tx_iv0)` — every nesting level, and spaced so `use(x)` stays two tokens
            while re.search(r"\(\s*(g_v3_tx_iv0(?:_ok)?)\s*\)", gap):
                gap = re.sub(r"\(\s*(g_v3_tx_iv0(?:_ok)?)\s*\)", r" \1 ", gap)
            kf_ok = not re.search(r"\bg_v3_tx_iv0(?:_ok)?\s*(?:(?:[-+|^&*/]|<<|>>)?=(?!=)|\+\+|--)|(?:\+\+|--)\s*g_v3_tx_iv0|(?<![&\w)\]\s])\s*&\s*g_v3_tx_iv0|\(\s*[\w\s]*\*[\w\s]*\)\s*&\s*g_v3_tx_iv0", gap) and depth == 0 and not re.search(r"\b(?:if|else|while|for)\b", line) \
                and not pguard and not _pp.guarded_at(_body, ku[0]) and not _dead
    if not kub or not kf_ok \
            or not re.search(r"aesfh_voice_tx_start_v3\(&g_vtx, ckey\(\), g_voice_key_slot, g_v3_tx_iv0_ok \? g_v3_tx_iv0 : 0u, dmr_lc_src\(\)\);\s*g_v3_tx_iv0_ok = 0;", kub.group(1)) \
            or not re.search(r"static uint8_t v3lease_role\(void\)\{ return \(uint8_t\)\(g_v3ctr\.role & 1u\); \}", vls) \
            or not tkb or not re.search(r"if\(!aesfh_overctr_take\(&g_v3ctr, &g_v3l_io, &o\)\)\{", tkb.group(1)) \
            or not re.search(r"return o;", tkb.group(1)):
        bad.append("voice.inc.c / v3lease_store.inc.c: the key's session start must take the drawn IV_0 and then consume it; "
                   "v3lease_role() must read the stored role bit and v3lease_take() the persisted counter")
    # the v3 role is assigned right after the paired root goes in use, BEFORE the plan push's flash save (a preempting
    #   advert would be sealed under the new key with the old — possibly the peer's — index)
    #   (in pair_complete's own body — and a join's root, put in use from its CONFIRM, takes the joiner's role at once)
    pcb = re.search(r"static int pair_complete\([^)]*\)\s*\{(.*?)\n\}", pwk, re.S)
    pcm = re.search(r"pair_loaded\(root\);(.*?)bpw_pair_master_push\(", pcb.group(1), re.S) if pcb else None
    pjc = re.search(r"static int pair_confirm_check\([^)]*\)\s*\{(.*?)\n\}", pwk, re.S)
    if not pcm or "v3lease_set_role((uint8_t)(initiator ? 0u : 1u));" not in pcm.group(1) \
            or not pjc or not re.search(r"pair_loaded\(root\);\s*v3lease_set_role\(1u\);", pjc.group(1)):
        bad.append("pair_wire.inc.c: pair_complete() assigns the v3 role after the plan push — the new key is in use with the old "
                   "index across a flash save")
    # the refusal's way out exists: `pair cancel` disarms an armed manual exchange (wipes the scalar)
    pc = re.search(r"static void pair_cmd_cancel\(void\)\s*\{(.*?)\n\}", pwk, re.S)
    if not pc or not re.search(r"if \(g_pake_role >= 0 && !g_pair_have_code\) \{\s*g_pake_role = -1; aesfh_wipe\(&g_pake, sizeof g_pake\);\s*"
                                 r"puts_\(\"manual pairing disarmed", pc.group(1)):   # the DISARM branch (it wipes
                                                                                      # twice)
        bad.append("pair_wire.inc.c: `pair cancel` cannot disarm an armed manual pairing — the C11-4 refusal has no way out and Pair "
                   "Radios shows PAIRING UNDECIDED until a reboot")
    # encrypted control refuses an index that is not this radio's net index (a granted one, or the role): `call me <idx>`
    cm4 = _strip_rx(sources.get("ctl_msg.inc.c", ""))
    # the gate takes the index SEALED: call messages check the FSM's index (call_build: `from`, call_emit:
    #   g_call.my_idx), the rest the live g_my_idx through ctlm_enc_why()
    ew = re.search(r"static int ctlm_enc_why_idx\(uint16_t idx\)\s*\{(.*?)\n\}", cm4, re.S)
    cwk = _strip_rx(sources.get("call_wire.inc.c", ""))
    if not ew or not re.search(r"if \(idx != nid_my_idx\(v3lease_role\(\)\)\) return CTLM_ENC_IDX;", ew.group(1)) \
            or "static int ctlm_enc_why(void) { return ctlm_enc_why_idx(g_my_idx); }" not in cm4 \
            or not re.search(r"if \(!ctlm_enc_ready_idx\(from\)\) \{ g_call_tx_fail\+\+; return 0u; \}", cwk) \
            or not re.search(r"if \(!ctlm_enc_ready_idx\(g_call\.my_idx\)\) \{ g_call_tx_fail\+\+; return 0; \}", cwk):
        bad.append("ctl_msg.inc.c: encrypted control is sealed with an index that is not this radio's (`call me 0` on the "
                   "joiner) — two radios mint the same (type, idx, counter)")
    # and when that un-assign's flash write FAILS, the role is still taken out of use for the boot
    if not re.search(r"v3lease_put_role\(\(uint8_t\)\(v3lease_role_raw\(\) & 1u\)\)\)[^\n]*\n\s*else \{ v3lease_unassign_ram\(\);", hs) \
            or not re.search(r"static void v3lease_unassign_ram\(void\)\{ g_v3ctr\.role = \(uint8_t\)\(g_v3ctr\.role & ~AESFH_ROLE_SET\); \}",
                             sources.get("v3lease_store.inc.c", "")):
        bad.append("rtc_hop.inc.c: a FAILED role un-assign on a hand-set seed leaves the role assigned in RAM — encrypted TX "
                   "passes the pre-key check on a shared IV_0 half")
    # EVERY failed role write un-assigns the role in RAM, at the two primitives (so boot reconcile, pairing assign/undo,
    # `pair fin`, `dmr2 role` and `hop seed` are all covered): a failed write would otherwise leave the OLD role
    # assigned beside a key it was never assigned with — possibly the peer's role, a shared IV_0 half the pre-key check
    # passes.
    vs = _strip_rx(sources.get("v3lease_store.inc.c", ""))
    for fn, call in (("v3lease_set_role", "aesfh_overctr_set_role"), ("v3lease_put_role", "aesfh_overctr_put_role")):
        m = re.search(r"static int " + fn + r"\(uint8_t \w+\)\{(.*?)\n\}", vs, re.S)
        body = m.group(1) if m else ""
        tail = body[body.find("return 1; }") + len("return 1; }"):] if call in body and "return 1; }" in body else ""
        if not re.search(r"v3lease_unassign_ram\(\);\s*return 0;\s*$", tail):
            bad.append("v3lease_store.inc.c: %s() keeps the previous role assigned in RAM when the write fails — "
                       "encrypted TX passes the pre-key check on a role it was never assigned" % fn)
    # a backup-domain reset (BDRST) keeps the control counter's BKP floor: read before, set after.
    for fn, txt in sources.items():
        t = _strip_rx(txt)
        for m in re.finditer(r"RCU_BDCTL\s*\|=\s*(?:\(\s*1[uUlL]*\s*<<\s*16[uUlL]*\s*\)|0[xX]0*10000[uUlL]*\b|\w*BDRST\w*)", t):
            before, after = t[max(0, m.start() - 600):m.start()], t[m.end():m.end() + 400]
            if "ctl_seq_floor_read()" not in before or not re.search(r"ctl_seq_floor_set\(\w+\)", after):
                bad.append("%s: a backup-domain reset (BDRST) without keeping the control-counter floor — the next counter "
                           "falls back to the clock and can re-use one already aired" % fn)
    # an exhausted control counter repeats (it holds at 0xFFFFFFFF): encrypted sends refuse it, and ONLY a fresh pairing
    # root starts it again (a reset anywhere else re-mints counters an old key already aired).
    cm = _strip_rx(sources.get("ctl_msg.inc.c", ""))
    ew = re.search(r"static int ctlm_enc_why_idx\(uint16_t idx\)\s*\{(.*?)\n\}", cm, re.S)   # the one gate body
    er = re.search(r"static int ctlm_enc_ready_idx\(uint16_t idx\)\s*\{(.*?)\n\}", cm, re.S)
    if not ew or "if (ctl_seq_exhausted())  return CTLM_ENC_CTR_OUT;" not in ew.group(1) \
            or not er or "return w == CTLM_ENC_OK;" not in er.group(1):
        bad.append("ctl_msg.inc.c: ctlm_enc_ready() sends encrypted control on an exhausted counter — every message re-uses "
                   "one CTR block")
    # WHERE it restarts: only an EXHAUSTED counter, only as a new root goes into use (pair_hold, before the swap), with
    # the BKP floor held until the new key's save verified, and an undo giving the old one back.
    def _nc(t):
        t = _strip_rx(t)
        return re.sub(r"#ifdef CTLSEQ_FAULT_\w+.*?#endif", "", t, flags=re.S)   # the R-C3 mutant's own block is not live code
    # any spelling of zero (0, 0u, 0x0, 0UL, a cast), and in any file — a reset written `= 0x0u` would slip through
    zero = [f for f, s0 in sources.items()
            if re.search(r"\bg_ctl_seq\s*=\s*(?:\(\s*\w+\s*\)\s*)*(?:0[xX]0+|0)[uUlL]*\s*;", _nc(s0))]
    cs = _nc(sources.get("ctl_seq.inc.c", ""))
    kp = re.search(r"static void ctl_seq_key_pending\(void\)[^{]*\{(.*?)\n\}", cs, re.S)
    nx = re.search(r"static uint32_t ctl_next_seq\(void\)\s*\{(.*?)\n\}", cs, re.S)
    pw = _nc(sources.get("pair_wire.inc.c", ""))
    ph = re.search(r"static void pair_hold\(const uint8_t sas\[4\]\)\s*\{(.*?)\n\}", pw, re.S)
    pd = re.search(r"static int pair_decide\(int yes\)\s*\{(.*?)\n\}", pw, re.S)
    callers = [f for f, s0 in sources.items() if f != "ctl_seq.inc.c" and re.search(r"\bctl_seq_key_pending\s*\(", _nc(s0))]
    # per SITE, and every WRITE examined: `zero == ["ctl_seq.inc.c"]` would pass a second `g_ctl_seq = 0u;` anywhere in
    #   that file, and never look at a non-zero rewind (`= 1u`, `-=`, `--`, a chained `= x = 0u`). The counter has
    #   exactly these writers: the floor load (raises only), the clock-based next, ONE zero (the exhausted restart) and
    #   the undo back to the saved previous value.
    allowed = (r"f", r"aesfh_ctrl_counter_next\(g_ctl_seq, (?:rtc_read\(\)|t)\)", r"0u", r"g_ctl_seq_prev")
    zero_sites = 0
    for f2, s0 in sources.items():
        t0 = _nc(s0)
        for m in re.finditer(r"\bg_ctl_seq\b\s*((?:<<|>>|[|&^+\-*/%])?=(?!=)|\+\+|--)\s*([^;]*);|(?:\+\+|--)\s*g_ctl_seq\b", t0):
            ls = t0.rfind("\n", 0, m.start()) + 1
            if re.match(r"\s*static\s+uint32_t\s+g_ctl_seq\s*=\s*0\s*;", t0[ls:t0.find("\n", m.start())]):
                continue                                                  # the declaration
            op, rhs = m.group(1), (m.group(2) or "").strip()
            if op == "=" and any(re.fullmatch(a_, rhs) for a_ in allowed):
                if rhs == "0u":
                    zero_sites += 1
                    if f2 != "ctl_seq.inc.c" or not kp or not (cs.find(kp.group(1)) <= m.start() < cs.find(kp.group(1)) + len(kp.group(1))):
                        bad.append("%s: the control counter is zeroed outside ctl_seq_key_pending's EXHAUSTED branch — a "
                                   "reset of a live counter walks back through blocks already aired" % f2)
                continue
            bad.append("%s: `g_ctl_seq %s %s` — the control counter may only be raised (floor / next), restarted when "
                       "exhausted, or put back to g_ctl_seq_prev; any other write can rewind it onto aired blocks"
                       % (f2, op or "", rhs[:40]))
    # `dmr2 role` stores the role beside the STORED seed only when that seed is the live one
    md_ = _nc(sources.get("mode_dmr.inc.c", ""))
    if not re.search(r"else if\(!pair_pending\(\) && radio_cfg_stored_seed_differs\(\)\)\s*puts_\([^;]*;\s*"
                     r"else if\(!pair_pending\(\) && !radio_cfg_store_key\(0, v3lease_role_raw\(\)\)\)", md_):
        bad.append("mode_dmr.inc.c: `dmr2 role` stores the new role beside a stored seed that is NOT the live one — the next boot "
                   "restores that key with the hand-set seed's role, the same as its peer's")
    rcf = _nc(sources.get("radio_cfg.inc.c", ""))
    # the stored record is OPENED into a local copy (it is sealed on the NAND) and wiped after the compare
    if not re.search(r"static int radio_cfg_stored_seed_differs\(void\)\{\s*rc_cfg_t f;\s*if\(!rc_cfg_stored\(&f\)\) return 0;"
                     r".*?f\.seed\[i\] \^ g_hseed\[i\].*?const int differs = f\.have_seed && d != 0;\s*"
                     r"aesfh_wipe\(&f, sizeof f\);\s*return differs;", rcf, re.S):
        bad.append("radio_cfg.inc.c: radio_cfg_stored_seed_differs() no longer compares the stored seed with g_hseed")
    if zero_sites != 1:
        bad.append("the control counter has %d zeroing site(s); exactly ONE (ctl_seq_key_pending's exhausted branch) is "
                   "allowed" % zero_sites)
    if zero != ["ctl_seq.inc.c"] or not kp or not re.search(r"if \(ctl_seq_exhausted\(\)\) \{[^}]*g_ctl_seq = 0u;", kp.group(1)):
        bad.append("the control counter is zeroed somewhere other than ctl_seq_key_pending's EXHAUSTED branch (%s) — a reset "
                   "of a live counter walks back through blocks already aired" % (", ".join(zero) or "nowhere"))
    if callers != ["pair_wire.inc.c"] or not ph or "ctl_seq_key_pending();" not in ph.group(1):
        bad.append("ctl_seq_key_pending() is not called by pair_hold (and only there): the restart must precede every "
                   "new-root message (callers: %s)" % (", ".join(callers) or "none"))
    if not nx or not re.search(r"if \(!g_ctl_seq_hold\) ctl_seq_floor_write\(g_ctl_seq\);", nx.group(1)):
        bad.append("ctl_next_seq lowers the BKP floor while a restart is pending — a power loss boots the OLD key on the new "
                   "low floor and re-uses its blocks")
    # (a joiner of a net stores through nid_join_commit, whose last step is the same radio_cfg_store_key)
    if not pd or not re.search(r"int kok = (?:\(g_pwz\.role == 1 && g_pair_join\) \? nid_join_commit\([^;]*?\)\s*:\s*)?"
                               r"radio_cfg_store_key\([^;]*\);\s*ctl_seq_key_decided\(1, kok\);", pd.group(1)) \
            or "ctl_seq_key_decided(0, 0);" not in pd.group(1):
        bad.append("pair_decide does not settle the counter AFTER the key save (confirm) and give it back (undo)")
    # the hold ends with the key it was for: every g_hseed writer except pairing's own (pair_loaded, pair_decide's undo)
    # calls ctl_seq_key_replaced() after the write in the same function, and a verified radio_cfg_save of the key IN USE
    # calls ctl_seq_key_saved().
    KEYW = re.compile(r"\bg_hseed\[[^\]]*\]\s*=(?!=)|\b(?:memset|memcpy)\s*\(\s*g_hseed\b")
    PAIRING = {("crypto_cmds.inc.c", "pair_loaded"), ("pair_wire.inc.c", "pair_decide")}
    nkw = 0
    for f, s0 in sorted(sources.items()):
        code = _nc(s0)
        if not KEYW.search(code): continue
        hdrs = [(h.start(), h.group(1)) for h in re.finditer(r"^static [\w \t*]*?\b(\w+)\(([^;{()]|\([^()]*\))*\)\s*\{", code, re.M)]
        for m in KEYW.finditer(code):
            above = [n for (p0, n) in hdrs if p0 < m.start()]
            name = above[-1] if above else "?"             # the function this write is in (its last header above)
            fe = code.find("\n}", m.end())
            fe = len(code) if fe < 0 else fe
            if (f, name) in PAIRING: continue
            nkw += 1
            if not re.search(r"\bctl_seq_key_replaced\s*\(\s*\)\s*;", code[m.end():fe]):
                bad.append("%s:%d %s() writes g_hseed with no ctl_seq_key_replaced() after it — a key put in use on a counter "
                           "restarted for a pending pairing re-uses its blocks" % (f, s0.count("\n", 0, s0.find(code[m.start():m.start()+40].split("\n")[0])) + 1, name))
    if nkw < 3:
        bad.append("only %d non-pairing g_hseed writer(s) found (want >= 3: seed stored, cfg load, hop seed) — the K5-1 rule "
                   "matches nothing" % nkw)
    rs = re.search(r"static int radio_cfg_save\(void\)\s*\{(.*?)\n\}", _nc(sources.get("radio_cfg.inc.c", "")), re.S)
    if not rs or not re.search(r"if\(ok\)\{[^}]*c\.seed\[i\] \^ g_hseed\[i\][^}]*if\(!d\) ctl_seq_key_saved\(\);", rs.group(1)):
        bad.append("radio_cfg_save does not land the held floor on a verified save of the key in use — a confirm whose save "
                   "failed holds the floor forever, and the next boot refuses everything")
    # every ENCRYPTED control builder sits behind ctlm_enc_ready() in its own function: a builder outside it mints
    # (NAME, idx, counter) with no clock/role/counter check.
    ENC_BUILD = re.compile(r"\b(aesfh_name_advert|aesfh_call_request|aesfh_call_answer|aesfh_call_end)\s*\(|"
                           r"\baesfh_ctrl_build\s*\((?:[^;]*?),\s*1\s*\)\s*;", re.S)
    for f, s0 in sorted(sources.items()):
        code = _strip_rx(s0)
        for m in ENC_BUILD.finditer(code):
            head = code[code.rfind("\n}", 0, m.start()) + 1: m.start()]     # back to the previous function's close
            if not re.search(r"\bctlm_enc_ready(?:\(\)|_idx\s*\((?!uint16_t))", head):   # the sealed-index form counts
                bad.append("%s:%d builds an ENCRYPTED control message with no ctlm_enc_ready() before it in its function — "
                           "no clock / role / counter check" % (f, code.count("\n", 0, m.start()) + 1))
    for draw in ("gen_tx_nonce", "gen_scalar32"):
        dm = re.search(r"static\s+\w+\s+%s\s*\([^)]*\)\s*\{(.*?)\n\}" % draw, cc, re.S)
        if not dm or not re.search(r"\bent_split\s*\(", dm.group(1)):
            bad.append("crypto_cmds.inc.c: %s() does not go through ent_split()" % draw)

    # --- 7. the crypto-init blob is aired as burst A: zeros in the clear, the over's own v3 cipher when encrypted ---
    vo = strip_comments(sources.get("voice.inc.c", ""))
    md = strip_comments(sources.get("mode_dmr.inc.c", ""))
    bm = re.search(r"static\s+void\s+dmr_crypto_init_blob\s*\(\s*uint8_t\s+out27\s*\[\s*27\s*\]\s*\)\s*\{(.*?)\n\}", vo, re.S)
    if not bm or not re.search(r"\bdmr_ambe_crypt49\s*\(", bm.group(1)) or re.search(r"\baesfh_frame_crypt\s*\(", bm.group(1)):
        bad.append("dmr_crypto_init_blob() is not the over's v3 cipher (dmr_ambe_crypt49) — the SCT airs this blob as the "
                   "call's first burst: another keystream is junk no receiver can decrypt, or a second keystream")
    km = re.search(r"static\s+int\s+dmr_crypto_init_bracket\s*\(\s*int\s+encrypt\s*,\s*uint16_t\s+wait_ms\s*\)\s*\{(.*?)\n\}", vo, re.S)   # wait_ms
    if not km or not re.search(r"\buint8_t\s+blob\s*\[\s*27\s*\]\s*=\s*\{\s*0\s*\}\s*;", km.group(1)) \
       or not re.search(r"\bif\s*\(\s*encrypt\s*\)\s*dmr_crypto_init_blob\s*\(", km.group(1)):
        bad.append("dmr_crypto_init_bracket(): a CLEAR call's blob must be stock's zeros (`uint8_t blob[27] = {0};`) and "
                   "only an encrypted call's built (`if(encrypt) dmr_crypto_init_blob(blob)`) — the clear blob is aired as voice")
    allsrc = {f: strip_comments(t) for f, t in sources.items()}
    # speed: each count scans only the files holding its literal token (the regex needs it, so this is exact)
    n_br = sum(len(re.findall(r"\bdmr_crypto_init_bracket\s*\(", t)) for t in allsrc.values() if "dmr_crypto_init_bracket" in t)
    if n_br != 2 or not re.search(r"static\s+void\s+dmr_s_cryptoinit\s*\(\s*void\s*\)\s*\{[^}]*?\bdmr_crypto_init_bracket\s*\(", md):
        bad.append("dmr_crypto_init_bracket() has a caller other than dmr_s_cryptoinit (%d sites incl. the definition, want 2) — "
                   "a bracket outside the TX arm takes v3 sub-frames from a g_vtx this over did not start" % n_br)
    # EVERY reference, not only the S_CALL/bracket forms: a direct `dmr_s_cryptoinit();` (the step outside the TX arm,
    #   on a stale g_vtx) must fail, and so must a blob built in BOTH arms of `if(encrypt)` (a clear call airing
    #   keystream)
    n_ci = sum(len(re.findall(r"\bdmr_s_cryptoinit\b", t)) for t in allsrc.values() if "dmr_s_cryptoinit" in t)
    n_bl = sum(len(re.findall(r"\bdmr_crypto_init_blob\s*\(", t)) for t in allsrc.values() if "dmr_crypto_init_blob" in t)
    if n_ci != 2 or n_bl != 2:
        bad.append("dmr_s_cryptoinit is referenced %d times (want 2: its definition + the one S_CALL in dmr_tx_arm) and "
                   "dmr_crypto_init_blob %d times (want 2: its definition + the one `if(encrypt)` build) — a direct call or a "
                   "second blob build airs the crypto-init bracket outside the TX arm, or keystream on a clear call" % (n_ci, n_bl))
    tab = re.search(r"ARM_TABLE\(\s*dmr_tx_arm\s*,(.*?)\n\s*\);", md, re.S)
    n_step = sum(len(re.findall(r"\bS_CALL\s*\(\s*dmr_s_cryptoinit\s*\)", t)) for t in allsrc.values() if "dmr_s_cryptoinit" in t)
    if not tab or n_step != 1 or not re.search(r"\bS_CALL\s*\(\s*dmr_s_cryptoinit\s*\)", tab.group(1)):
        bad.append("the crypto-init step (S_CALL(dmr_s_cryptoinit)) is not exactly once, in dmr_tx_arm (%d found)" % n_step)
    n_run = sum(len(re.findall(r"\brun_table\s*\(\s*dmr_tx_arm\s*\)", t)) for t in allsrc.values() if "dmr_tx_arm" in t)
    km2 = re.search(r"static\s+void\s+dmr_drv_tx_key\s*\([^)]*\)\s*\{(.*?)\n\}", md, re.S)
    body = km2.group(1) if km2 else ""
    fr, rn = body.find("voice_keyup_fresh(c->enc)"), body.find("run_table(dmr_tx_arm)")
    if n_run != 1 or fr < 0 or rn < 0 or rn < fr:
        bad.append("run_table(dmr_tx_arm) must run ONCE, in dmr_drv_tx_key, AFTER voice_keyup_fresh(c->enc) (runs=%d, "
                   "fresh@%d, arm@%d) — else the blob airs v3 sub-frames 0-2 of the PREVIOUS over's g_vtx" % (n_run, fr, rn))

    # --- 8. no v1 frame cipher anywhere in the firmware (token match, comments stripped) ---
    # the TYPE in any position (`aesfh_session *p;`, a parameter, a cast, `aesfh_session a, b;`), not only
    # `aesfh_session name;`/`=`/`[`. `\b` stops at `_`, so aesfh_session_init is not matched here (the call alternation is).
    V1 = re.compile(r"\b(aesfh_session_init|aesfh_frame_crypt|aesfh_frame_tag|aesfh_frame_check)\s*\(|\baesfh_session\b")
    for f, t in sorted(allsrc.items()):
        if "aesfh_" not in t or "/" in f:
            continue
        for m in V1.finditer(t):
            bad.append("%s:%d uses the RETIRED v1 frame cipher (%s) — voice is v3 (g_vtx/g_vrx) only; v1 ciphertext is "
                       "junk to every receiver (a clear over's lead burst was once exactly this)" % (f, t.count("\n", 0, m.start()) + 1, m.group(0).strip()))

    # --- 9. the voice key's sender: the TX's LC SRC, the RX's LC talker, one DMR ID setter, v2 only in the image ---
    def body_of(fname, sig):
        t = strip_comments(sources.get(fname, ""))
        m9 = re.search(sig + r"\s*\{(.*?)\n\}", t, re.S)
        return m9.group(1) if m9 else None
    vk = body_of("voice.inc.c", r"static void voice_keyup\(uint32_t nonce\)")
    if vk is None or not re.search(r"aesfh_voice_tx_start_v3\(&g_vtx, ckey\(\), g_voice_key_slot, [^;]*, dmr_lc_src\(\)\);", vk):
        bad.append("voice.inc.c: voice_keyup must key the over for dmr_lc_src() (the SRC of the LC it airs) — another ID "
                   "and every receiver derives the key for a different sender than the transmitter did")
    ls = body_of("radio_id.inc.c", r"static uint32_t dmr_lc_src\(void\)")
    if ls is None or "dmr_get_lc(lc);" not in ls or not re.search(
            r"#ifndef RID_FAULT_TX_SRC_IS_DST[^\n]*\n\s*return \(\(uint32_t\)lc\[6\] << 16\) \| \(\(uint32_t\)lc\[7\] << 8\) \| \(uint32_t\)lc\[8\];", ls):
        bad.append("radio_id.inc.c: dmr_lc_src must return the SRC (bytes 6..8) of the LC dmr_get_lc builds — the one ID "
                   "the voice key is derived for")
    do = body_of("mode_dmr.inc.c", r"static void dmr_over\(engine_ctx \*c, const over_policy \*p\)")
    if do is None:
        bad.append("mode_dmr.inc.c: dmr_over not found (rule 9c)")
    else:
        i_src, i_why, i_key = do.find("const uint32_t src = dmr_lc_src();"), do.find("why = nid_tx_why(src);"), do.find("DMR_DRIVER.tx_key(c);")
        if not (0 <= i_src < i_why < i_key) or not re.search(r"why = nid_tx_why\(src\);\s*if\(why\)\{.*?return;\s*\}", do[i_why:i_key], re.S):
            bad.append("mode_dmr.inc.c: dmr_over must refuse (and return) on nid_tx_why(dmr_lc_src()) BEFORE DMR_DRIVER.tx_key — "
                       "an encrypted over keyed for a DMR ID that is not the frozen one goes out silently")
    rl = body_of("call_wire.inc.c", r"static void call_rx_lc\(const uint8_t \*b, int n\)")
    i_p, i_t, i_r = (rl.find("call_lc_talker(b, n)"), rl.find("dmr_rx_talker(t)"), rl.find("if (!g_call_ready) return;")) if rl else (-1, -1, -1)
    if not (0 <= i_p < i_t < i_r):
        bad.append("call_wire.inc.c: call_rx_lc must give the LC's talker (call_lc_talker) to dmr_rx_talker BEFORE the call "
                   "machine's readiness check — a receiver that ignores it can never key, one that waits misses calls")
    rt = body_of("mode_dmr.inc.c", r"static void dmr_rx_talker\(uint32_t src\)")
    n_set = sum(len(re.findall(r"\baesfh_voice_rx_set_sender\s*\(", strip_comments(t))) for k, t in sources.items()
                if "/" not in k and "aesfh_voice_rx_set_sender" in t)
    if rt is None or "aesfh_voice_rx_set_sender(&g_vrx, src)" not in rt or n_set != 1:
        bad.append("mode_dmr.inc.c: dmr_rx_talker must be the ONE setter of the receiver's talker (aesfh_voice_rx_set_sender(&g_vrx, "
                   "src)), found %d call(s) — a second one can key the receiver for a talker no LC named" % n_set)
    sd = body_of("radio_id.inc.c", r"static int rid_set_dmr_id\(uint32_t id\)")
    if sd is None or not re.search(r"if\(!nid_id_change_ok\(id\)\) return 0;", sd) or sd.find("nid_id_change_ok") > sd.find("g_dmr_id = id;"):
        bad.append("radio_id.inc.c: rid_set_dmr_id (the one DMR ID setter) must refuse through nid_id_change_ok BEFORE it assigns — "
                   "the freeze is bypassed")
    sv = body_of("radio_id.inc.c", r"static int rid_save_dmr\(uint32_t id, uint32_t tg, int grp\)")
    sa = strip_comments(sources.get("settings_apply.inc.c", ""))
    if sv is None or "rid_set_dmr_id(id)" not in sv or "case SET_RADIO_ID: { const int r = rid_set_dmr_id(c->val);" not in sa:
        bad.append("the menu's Radio ID (settings_apply SET_RADIO_ID) and `dmrid` (rid_save_dmr) must both set the ID through "
                   "rid_set_dmr_id (R-U1) — a path that writes it itself skips the freeze")
    for k, t in sorted(sources.items()):
        if "/" in k or not (k.endswith(".inc.c") or k == "main.c") or "g_dmr_id" not in t:
            continue
        for li, fn in _dmr_id_writers(t):
            if fn not in ("rid_set_dmr_id", "rid_load"):
                bad.append("%s:%d (%s) assigns g_dmr_id — only the one setter (rid_set_dmr_id) and the boot load "
                           "(rid_load) may; another writer skips the freeze" % (k, li + 1, fn))
    vs = strip_comments(sources.get(VS_KEY, ""))
    if re.search(r"\baesfh_session_init\s*\(", vs) or len(re.findall(r"\baesfh_session_init_v2\s*\(", vs)) < 3:
        bad.append("crypto-core/voice_session.c (in the image) must key every superframe with aesfh_session_init_v2 (TX start, TX "
                   "re-key, RX re-key) and never the v1 aesfh_session_init — v1 keys would leave two members on one IV "
                   "sharing keystream")
    return bad


VS_KEY = "crypto-core/voice_session.c"   # compiled into the image; checked by rule 9 only (rules 1-8 read firmware units)


def load():
    src = {}
    with open(os.path.join(HERE, "..", "crypto-core", "voice_session.c"), encoding="utf-8", errors="replace") as fh:
        src[VS_KEY] = fh.read()
    for f in fwsrc.names():
        # main.c: the console line buffer. The monitor's own HEADERS too (main.c #includes them, so they are firmware):
        # a static inline in one is code like any other.
        if f.endswith(".inc.c") or f == "main.c" or (f.endswith(".h") and not f.endswith("host.h")):
            with open(fwsrc.path(f), encoding="utf-8", errors="replace") as fh:
                src[f] = fh.read()
    return src


def selftest():
    """Prove the gate by REINTRODUCING each fault. A check that never failed is an assumption."""
    base = load()
    if check(base):
        print("selftest: the CURRENT tree already fails — fix that first:")
        for b in check(base):
            print("   " + b)
        return 1

    cases = []
    # (a) the original bug: a TX key-down goes back to a constant
    a = dict(base)
    a["mode_dmr.inc.c"] = a["mode_dmr.inc.c"].replace(
        "voice_keyup_fresh(c->enc);", "voice_keyup(0xA1B2C3D4u);", 1)
    cases.append(("TX key-down reverts to a literal nonce", a))
    # (b) the regression shape: a BRAND NEW transmit path appears with its own constant
    b = dict(base)
    b["mode_dmr.inc.c"] += ("\nstatic void dmr_drv_tx_key_v2(const engine_ctx *c){\n"
                            "    voice_keyup(0xDEADBEEFu);\n}\n")
    cases.append(("a new undeclared call site appears", b))
    # (c) the chokepoint stops drawing entropy
    c = dict(base)
    c["voice.inc.c"] = c["voice.inc.c"].replace("uint32_t n = gen_tx_nonce();",
                                                "uint32_t n = 0xA1B2C3D4u;", 1)
    cases.append(("chokepoint stops calling gen_tx_nonce()", c))
    # (d) the entropy health failure stops being recorded
    d = dict(base)
    d["voice.inc.c"] = d["voice.inc.c"].replace("E_ENTROPY_WEAK", "E_SCT_NAK", 1)
    cases.append(("chokepoint stops recording a weak-entropy fault", d))
    # (e) the v3 IV_0 draw moves back into voice_keyup (reached by the RX bootstrap too)
    e = dict(base)
    e["voice.inc.c"] = e["voice.inc.c"].replace(
        "g_v3_tx_iv0_ok ? g_v3_tx_iv0 : 0u", "v3_next_iv0()", 1)
    cases.append(("v3 IV_0 drawn outside the TX chokepoint", e))
    # (f) the chokepoint stops drawing the v3 IV_0 at all
    f = dict(base)
    f["voice.inc.c"] = f["voice.inc.c"].replace(
        "g_v3_tx_iv0 = v3_next_iv0();", "g_v3_tx_iv0 = 0u;", 1)
    cases.append(("chokepoint stops drawing the v3 IV_0", f))

    # (g) the pre-key refusal is removed from dmr_over
    g = dict(base)
    g["mode_dmr.inc.c"] = g["mode_dmr.inc.c"].replace("int why = v3lease_ready();", "int why = 0;", 1)
    cases.append(("dmr_over keys without the v3 IV pre-check", g))
    # (h) the refusal no longer returns (it only counts and warns)
    h = dict(base)
    h["mode_dmr.inc.c"] = h["mode_dmr.inc.c"].replace(
        '"dmr over REFUSED: v3 IV lease did not persist (E-0602)\\n");\n            return;',
        '"dmr over REFUSED: v3 IV lease did not persist (E-0602)\\n");', 1)
    cases.append(("dmr_over warns but still keys", h))
    # (i) the pre-check stops requiring an assigned role
    i_ = dict(base)
    i_["v3lease_store.inc.c"] = i_["v3lease_store.inc.c"].replace(
        "if(!v3lease_assigned()) return 1;", "", 1)
    cases.append(("v3lease_ready accepts an unassigned role", i_))
    # (o..p) the crypto-init step's every reference counted
    for nm, fn, old, new in (
        ("a direct dmr_s_cryptoinit() in the RX crypto arm", "mode_dmr.inc.c",
         "    g_rx_crypto_arms++;", "    g_rx_crypto_arms++; dmr_s_cryptoinit();"),
        ("a clear call builds the blob too", "voice.inc.c",
         "dmr_crypto_init_blob(blob)", "dmr_crypto_init_blob(blob); else dmr_crypto_init_blob(blob)")):
        x = dict(base)
        assert old in x[fn], "SELFTEST BROKEN: %r not in %s" % (old, fn)
        x[fn] = x[fn].replace(old, new, 1)
        cases.append((nm, x))
    # (m..n) the lock-time slot hook
    for nm, fn, old, new in (
        ("the arm no longer sets the lock-time slot hook", "mode_dmr.inc.c",
         "    g_vrx.slot_at_lock = dmr_rx_v3_slot_want;", "    /* hook dropped */"),
        ("the follower keeps its own copy of the slot rule", "mode_dmr.inc.c",
         "    if(dmr_rx_v3_slot_want(0, g_vrx.v3_iv, &sl))", "    if((sl = g_vrx.v3_slot) != 0u)")):
        x = dict(base)
        assert old in x[fn], "SELFTEST BROKEN: %r not in %s" % (old, fn)
        x[fn] = x[fn].replace(old, new, 1)
        cases.append((nm, x))
    # (j..l) the reserve covers the parity rule's second take
    for nm, fn, old, new in (
        ("the pre-key reserve covers one index", "v3lease_store.inc.c", "#define V3LEASE_PER_OVER 2u", "#define V3LEASE_PER_OVER 1u"),
        ("the pre-key check uses the one-index reserve", "v3lease_store.inc.c",
         "aesfh_overctr_reserve_n(&g_v3ctr, &g_v3l_io, V3LEASE_PER_OVER)", "aesfh_overctr_reserve(&g_v3ctr, &g_v3l_io)"),
        ("a third take in v3_next_iv0", "voice.inc.c",
         "    if(!v3slot_over_ok(over, (uint32_t)g_voice_key_slot)) over = v3lease_take();",
         "    if(!v3slot_over_ok(over, (uint32_t)g_voice_key_slot)) over = v3lease_take();\n    if(!over) over = v3lease_take();")):
        x = dict(base)
        assert old in x[fn], "SELFTEST BROKEN: %r not in %s" % (old, fn)
        x[fn] = x[fn].replace(old, new, 1)
        cases.append((nm, x))

    def mut(name, f, old, new):
        m = dict(base)
        assert old in m[f], "SELFTEST BROKEN: %r not in %s" % (old, f)
        m[f] = m[f].replace(old, new, 1); cases.append((name, m))
    mut("the SPAKE2 context survives the pairing", "pair_wire.inc.c",
        "    aesfh_wipe(&g_pake, sizeof g_pake);", "")
    mut("the nonce draw samples without the ADC lock", "crypto_cmds.inc.c",
        "    k_mutex_lock(&g_adc);", "")   # the first lock in crypto_cmds.inc.c is the nonce draw's
    mut("the console keymon read without the ADC lock", "panel.inc.c",
        "    k_mutex_lock(&g_adc);", "")
    mut("the pool is set to the draw again", "crypto_cmds.inc.c",
        "    ent_split(h, out);", "    memcpy(g_ent_pool, h, 32); ent_split(h, out);")
    mut("ent_split stops writing the pool from its own domain", "crypto_cmds.inc.c",
        "sha256_final(&c, g_ent_pool);", "sha256_final(&c, h);")
    mut("the scalar left on the stack", "pair_wire.inc.c",
        "    aesfh_wipe(x, sizeof x);", "")
    mut("the RX crypto arm restarts the TX state again", "mode_dmr.inc.c",
        "    g_rx_crypto_arms++;", "    g_rx_crypto_arms++; voice_keyup(DMR_RX_BOOTSTRAP_NONCE);")
    mut("the PI re-seed restarts the TX state again", "mode_dmr.inc.c",
        "            aesfh_voice_rx_pi_anchor(&g_vrx, pin);", "            voice_keyup(pin); aesfh_voice_rx_pi_anchor(&g_vrx, pin);")
    mut("the pairing code survives the pairing", "pair_wire.inc.c",
        "    aesfh_wipe(g_pair_code, sizeof g_pair_code);", "    ")
    mut("gen_tx_nonce leaves h", "crypto_cmds.inc.c",
        "aesfh_wipe(o, sizeof o); aesfh_wipe(h, sizeof h);", "aesfh_wipe(o, sizeof o);")
    mut("gen_tx_nonce leaves its ctx", "crypto_cmds.inc.c",
        "aesfh_wipe(buf, sizeof buf); aesfh_wipe(&c, sizeof c);", "aesfh_wipe(buf, sizeof buf);")
    # rule 7 — the aired crypto-init blob
    mut("the encrypted blob is g_vses keystream again", "voice.inc.c",
        "    dmr_ambe_crypt49(&g_voice_fidx, zero, out27, 27);",
        "    for(uint32_t i=0;i<3;i++) aesfh_frame_crypt(&g_vses, i, zero + i*9, out27 + i*9, 9);")
    # rule 8 — the v1 session cannot come back by any of its doors
    mut("the v1 session is declared again", "voice.inc.c",
        "static uint32_t g_tx_nonce = 0;", "static aesfh_session g_vses;\nstatic uint32_t g_tx_nonce = 0;")
    mut("voice_keyup seeds a v1 session again", "voice.inc.c",
        "    g_tx_nonce = nonce; g_voice_fidx = 0; g_voice_keyed = 1;",
        "    aesfh_session_init(&s1, g_hseed, g_voice_key_slot, nonce);\n    g_tx_nonce = nonce; g_voice_fidx = 0; g_voice_keyed = 1;")
    mut("a console command frame-crypts with v1 again", "voice_cmds.inc.c",
        "    } else if (streq(s,\"mac\")){", "    } else if (streq(s,\"mac\")){ aesfh_frame_tag(&s1, 0, b, 9, t);")
    # the three ways rule 8 could be blind
    mut("a v1 door hidden behind a `/*` inside a string", "voice_cmds.inc.c",
        "    } else if (streq(s,\"mac\")){", "    } else if (streq(s,\"mac\")){ puts_(\"a/*b\"); aesfh_frame_tag(&s1, 0, b, 9, t);")
    mut("a v1 session by POINTER", "voice.inc.c",
        "static uint32_t g_tx_nonce = 0;", "static aesfh_session *g_vsp;\nstatic uint32_t g_tx_nonce = 0;")
    mut("a v1 door in a HEADER", "ambe_layout.h",
        "#endif", "static inline void zz_v1(aesfh_session *s){ (void)s; }\n#endif")
    mut("the clear blob is built too (session keystream on a clear call)", "voice.inc.c",
        "    if(encrypt) dmr_crypto_init_blob(blob);", "    dmr_crypto_init_blob(blob);")
    mut("the bracket also runs in the RX arm (outside this over's g_vtx)", "mode_dmr.inc.c",
        "static void dmr_s_cryptoinit(void){",
        "static void dmr_rx_bracket(void){ (void)dmr_crypto_init_bracket(1, 0); }\n"
        "static void dmr_s_cryptoinit(void){")
    mut("the TX arm runs before this over's voice_keyup_fresh", "mode_dmr.inc.c",
        "    voice_keyup_fresh(c->enc);", "    run_table(dmr_tx_arm); voice_keyup_fresh(c->enc);")
    mut("encrypted over keys with no root seed", "mode_dmr.inc.c",
        "if(c->enc && !ctlm_seed_present()){", "if(0){")
    mut("the X25519 pairing comes back", "crypto_cmds.inc.c",
        "static void cmd_pair(int argc, char *argv[]){",
        "static void zz_pair_x(uint8_t r[32], const uint8_t k[32], const uint8_t p[32]){ (void)aesfh_pair(r, k, p); }\n"
        "static void cmd_pair(int argc, char *argv[]){")
    mut("an X25519 public key is drawn again", "pair_wire.inc.c",
        "static void pair_start_offer(int join)\n{", "static void pair_start_offer(int join)\n{ { uint8_t q[32], k[32] = {1}; x25519_base(q, k); }")
    mut("encrypted control on an exhausted counter", "ctl_msg.inc.c",
        "    if (ctl_seq_exhausted())  return CTLM_ENC_CTR_OUT;", "")
    mut("a pairing never restarts an exhausted counter", "pair_wire.inc.c",
        "    ctl_seq_key_pending();", "")
    mut("hop seed accepted mid-pairing", "rtc_hop.inc.c",
        "    if (streq(s,\"seed\") && argc>2 && (pair_pending() || pwz_active())){", "    if (0){")
    mut("the wizard case dropped", "rtc_hop.inc.c",
        "(pair_pending() || pwz_active())){", "(pair_pending())){")
    mut("a BDRST spelled as hex, no floor kept", "rtc_hop.inc.c",
        "        radio_cfg_role_reconcile();", "        radio_cfg_role_reconcile(); RCU_BDCTL |= 0x00010000u;")
    mut("a BDRST spelled 1UL << 16, no floor kept", "rtc_hop.inc.c",
        "        radio_cfg_role_reconcile();", "        radio_cfg_role_reconcile(); RCU_BDCTL |= (1UL << 16);")
    mut("a partial seed accepted", "rtc_hop.inc.c",
        "        if(bad || n != 32){ aesfh_wipe(nk, sizeof nk);", "        if(0){ aesfh_wipe(nk, sizeof nk);")
    mut("the console line keeps the key", "main.c",
        "        aesfh_wipe(line, sizeof line);", "")
    mut("pair auto over an undecided manual pairing", "pair_wire.inc.c",
        "    if (pwz_active() || pair_pending() || (g_pake_role", "    if (pwz_active() || (g_pake_role")
    mut("pair auto over an armed manual exchange", "pair_wire.inc.c",
        " || pair_pending() || (g_pake_role >= 0 && !g_pair_have_code)) {", " || pair_pending()) {")
    mut("the push stops re-judging its index", "bandplan_wire.inc.c",
        "        if (idx != g_my_idx || !ctlm_enc_ready_idx(idx)) return 0;\n", "")
    mut("the push seals the live index", "bandplan_wire.inc.c", "AESFH_CT_CFG_CHUNK, idx,", "AESFH_CT_CFG_CHUNK, g_my_idx,")
    mut("the per-chunk re-check removed", "bandplan_wire.inc.c",
        "        if (idx != g_my_idx || !ctlm_enc_ready_idx(idx)) return 0;\n#endif\n",
        "#endif\n")
    mut("the per-chunk re-check only after the seal", "bandplan_wire.inc.c",
        "        if (idx != g_my_idx || !ctlm_enc_ready_idx(idx)) return 0;\n#endif\n",
        "#endif\n", )
    cases[-1][1]["bandplan_wire.inc.c"] = cases[-1][1]["bandplan_wire.inc.c"].replace(
        "        g_bpw_chunk_tx++; off += n;", "        g_bpw_chunk_tx++; off += n;\n        if (idx != g_my_idx || !ctlm_enc_ready_idx(idx)) return 0;", 1)
    mut("the re-check hoisted out of the chunk loop", "bandplan_wire.inc.c",
        "        if (idx != g_my_idx || !ctlm_enc_ready_idx(idx)) return 0;\n#endif\n", "#endif\n")
    cases[-1][1]["bandplan_wire.inc.c"] = cases[-1][1]["bandplan_wire.inc.c"].replace(
        "    while (off < bn) {\n", "    if (idx != g_my_idx || !ctlm_enc_ready_idx(idx)) return 0;\n    while (off < bn) {\n", 1)
    mut("a write between the draw and the key zeroes the IV_0 latch", "voice.inc.c",
        "    if(!g_entropy_ok)                  /* EVERY FAILURE", "    if(!g_entropy_ok) g_v3_tx_iv0_ok = 0;\n    if(!g_entropy_ok)                  /* EVERY FAILURE")
    # a compound write / an address taken between the draw and the key (not only a bare `=`)
    mut("an xor-assign between the draw and the key zeroes the IV_0", "voice.inc.c",
        "    if(!g_entropy_ok)                  /* EVERY FAILURE", "    g_v3_tx_iv0 ^= g_v3_tx_iv0;\n    if(!g_entropy_ok)                  /* EVERY FAILURE")
    mut("a decrement between the draw and the key drops the latch", "voice.inc.c",
        "    if(!g_entropy_ok)                  /* EVERY FAILURE", "    g_v3_tx_iv0_ok--;\n    if(!g_entropy_ok)                  /* EVERY FAILURE")
    mut("a doubly parenthesised write between the draw and the key", "voice.inc.c",
        "    if(!g_entropy_ok)                  /* EVERY FAILURE", "    ((g_v3_tx_iv0)) = 0;\n    if(!g_entropy_ok)                  /* EVERY FAILURE")
    mut("a parenthesised-address memset between the draw and the key", "voice.inc.c",
        "    if(!g_entropy_ok)                  /* EVERY FAILURE", "    memset(&(g_v3_tx_iv0), 0, 4);\n    if(!g_entropy_ok)                  /* EVERY FAILURE")
    mut("a cast-address memset between the draw and the key zeroes the IV_0", "voice.inc.c",
        "    if(!g_entropy_ok)                  /* EVERY FAILURE", "    memset((void *)&g_v3_tx_iv0, 0, 4);\n    if(!g_entropy_ok)                  /* EVERY FAILURE")
    mut("a memset between the draw and the key zeroes the IV_0", "voice.inc.c",
        "    if(!g_entropy_ok)                  /* EVERY FAILURE", "    memset(&g_v3_tx_iv0, 0, 4);\n    if(!g_entropy_ok)                  /* EVERY FAILURE")
    mut("the key under an if", "voice.inc.c",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    voice_keyup(n);\n",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    if(0) voice_keyup(n);\n")
    mut("an early return ahead of the key", "voice.inc.c",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    voice_keyup(n);\n",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    if(!g_entropy_ok) return;\n    voice_keyup(n);\n")
    mut("a goto over the key", "voice.inc.c",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    voice_keyup(n);\n",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    if(g_never) goto out;\n    voice_keyup(n);\nout: ;\n")
    mut("the key behind a ternary", "voice.inc.c",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    voice_keyup(n);\n",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    g_never ? (void)0 :\n    voice_keyup(n);\n")
    mut("the key the body of a braceless guard on the line above", "voice.inc.c",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    voice_keyup(n);\n",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    if(g_never)\n    voice_keyup(n);\n")
    mut("the key the body of a dangling else on the line above", "voice.inc.c",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    voice_keyup(n);\n",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    if(g_entropy_ok) (void)0;\n    else\n        voice_keyup(n);\n")
    mut("a correct IV_0 copy under #ifdef MON_HOST_BUILD, a live one without the role", "voice.inc.c",
        "static uint32_t v3_next_iv0(void){",
        "#ifdef MON_HOST_BUILD\nstatic uint32_t v3_next_iv0(void){ uint32_t over = v3lease_take(); return ((uint32_t)(v3lease_role() & 1u) << 31) | ((over & 0x7FFFFu) << 12); }\n#else\nstatic uint32_t v3_next_iv0(void){ uint32_t over = v3lease_take(); return ((over & 0x7FFFFu) << 12); }\n#endif\nstatic uint32_t v3_next_iv0_unused(void){")
    mut("the session restarted before the IV_0 draw", "voice.inc.c",
        "    if(enc){ g_v3_tx_iv0 = v3_next_iv0();", "    voice_keyup(n);\n    if(enc){ g_v3_tx_iv0 = v3_next_iv0();")
    mut("the key-down never restarts the session", "voice.inc.c",
        "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n    voice_keyup(n);\n", "                   (uint8_t)(g_rct_max     > 255u ? 255u : g_rct_max), 0);\n")
    mut("the live start keys 0u beside a correct dead copy", "voice.inc.c",
        "    aesfh_voice_tx_start_v3(&g_vtx, ckey(), g_voice_key_slot, g_v3_tx_iv0_ok ? g_v3_tx_iv0 : 0u, dmr_lc_src());\n    g_v3_tx_iv0_ok = 0;",
        "    aesfh_voice_tx_start_v3(&g_vtx, ckey(), g_voice_key_slot, 0u, dmr_lc_src());\n    g_v3_tx_iv0_ok = 0;\n#if 0\n    aesfh_voice_tx_start_v3(&g_vtx, ckey(), g_voice_key_slot, g_v3_tx_iv0_ok ? g_v3_tx_iv0 : 0u, dmr_lc_src());\n    g_v3_tx_iv0_ok = 0;\n#endif")
    mut("the session start keys IV_0 = 0", "voice.inc.c",
        "g_v3_tx_iv0_ok ? g_v3_tx_iv0 : 0u, dmr_lc_src());", "0u, dmr_lc_src());")
    mut("the IV_0 latch consumed before the start", "voice.inc.c",
        "    aesfh_voice_tx_start_v3(&g_vtx, ckey(), g_voice_key_slot, g_v3_tx_iv0_ok ? g_v3_tx_iv0 : 0u, dmr_lc_src());\n    g_v3_tx_iv0_ok = 0;",
        "    g_v3_tx_iv0_ok = 0;\n    aesfh_voice_tx_start_v3(&g_vtx, ckey(), g_voice_key_slot, g_v3_tx_iv0_ok ? g_v3_tx_iv0 : 0u, dmr_lc_src());")
    mut("the role is a constant", "v3lease_store.inc.c",
        "return (uint8_t)(g_v3ctr.role & 1u); }", "return (uint8_t)(0u); }")
    mut("the take reads RAM, not the persisted counter", "v3lease_store.inc.c",
        "    if(!aesfh_overctr_take(&g_v3ctr, &g_v3l_io, &o)){", "    o = g_v3ctr.over; if(0){")
    mut("the IV_0 drops the role half", "voice.inc.c",
        "return ((uint32_t)(v3lease_role() & 1u) << 31) | ((over & 0x7FFFFu) << 12);", "return ((over & 0x7FFFFu) << 12);")
    mut("the IV_0 counts from RAM, not the lease", "voice.inc.c",
        "uint32_t over = v3lease_take();", "uint32_t over = g_v3ctr.over;")
    mut("the key discards the drawn IV_0", "voice.inc.c",
        "if(enc){ g_v3_tx_iv0 = v3_next_iv0(); g_v3_tx_iv0_ok = 1;", "if(enc){ (void)v3_next_iv0(); g_v3_tx_iv0_ok = 1;")
    mut("the role assigned after the plan push", "pair_wire.inc.c",
        "    v3lease_set_role((uint8_t)(initiator ? 0u : 1u));\n", "")
    mut("pair cancel cannot disarm a manual exchange", "pair_wire.inc.c",
        "            g_pake_role = -1; aesfh_wipe(&g_pake, sizeof g_pake);\n            puts_(\"manual pairing disarmed", "            puts_(\"manual pairing disarmed")
    mut("an override index seals encrypted control", "ctl_msg.inc.c",
        "    if (idx != nid_my_idx(v3lease_role())) return CTLM_ENC_IDX;", "")
    mut("call_build checks the live index, not the sealed one", "call_wire.inc.c",
        "    if (!ctlm_enc_ready_idx(from)) { g_call_tx_fail++; return 0u; }", "    if (!ctlm_enc_ready()) { g_call_tx_fail++; return 0u; }")
    mut("call_emit checks the live index", "call_wire.inc.c",
        "    if (!ctlm_enc_ready_idx(g_call.my_idx)) { g_call_tx_fail++; return 0; }", "    if (!ctlm_enc_ready()) { g_call_tx_fail++; return 0; }")
    mut("pair fin mid-pairing", "crypto_cmds.inc.c",
        "if ((streq(m,\"pw\") || streq(m,\"fin\")) && (pair_pending() || pwz_active())) {",
        "if ((streq(m,\"pw\")) && (pair_pending() || pwz_active())) {")
    mut("dmr2 role mid-pairing", "mode_dmr.inc.c",
        "        if(argc >= 3 && (pair_pending() || pwz_active())){", "        if(0){")
    mut("a manual seed resets the counter", "rtc_hop.inc.c",
        "        radio_cfg_role_reconcile();", "        radio_cfg_role_reconcile(); g_ctl_seq = 0u;")
    mut("a live counter is restarted (not only an exhausted one)", "ctl_seq.inc.c",
        "    if (ctl_seq_exhausted()) { g_ctl_seq_prev = g_ctl_seq; g_ctl_seq = 0u;", "    { g_ctl_seq_prev = g_ctl_seq; g_ctl_seq = 0u;")
    mut("the counter zeroed as (uint32_t)0x0u elsewhere", "rtc_hop.inc.c",
        "        radio_cfg_role_reconcile();", "        radio_cfg_role_reconcile(); g_ctl_seq = (uint32_t)0x0u;")
    mut("dmr2 role stores beside a different stored seed", "mode_dmr.inc.c",
        "                else if(!pair_pending() && radio_cfg_stored_seed_differs())", "                else if(0)")
    mut("the comparison always says 'same'", "radio_cfg.inc.c",
        "    const int differs = f.have_seed && d != 0;", "    const int differs = 0; (void)d;")
    mut("a second zero in ctl_seq.inc.c", "ctl_seq.inc.c",
        "static int ctl_seq_exhausted(void){", "static void zz_gx7a(void){ g_ctl_seq = 0u; }\nstatic int ctl_seq_exhausted(void){")
    mut("a non-zero rewind", "ctl_seq.inc.c",
        "static int ctl_seq_exhausted(void){", "static void zz_gx7b(void){ g_ctl_seq -= 4u; }\nstatic int ctl_seq_exhausted(void){")
    mut("a chained reset", "ctl_seq.inc.c",
        "static int ctl_seq_exhausted(void){", "static void zz_gx7c(void){ g_ctl_seq = g_ctl_seq_prev = 0u; }\nstatic int ctl_seq_exhausted(void){")
    mut("the floor drops before the key is saved", "ctl_seq.inc.c",
        "    if (!g_ctl_seq_hold) ctl_seq_floor_write(g_ctl_seq);", "    ctl_seq_floor_write(g_ctl_seq);")
    mut("the counter settles before the key save", "pair_wire.inc.c",
        "                                                   : radio_cfg_store_key(g_hseed, v3lease_role_raw());\n        ctl_seq_key_decided(1, kok);",
        "                                                   : radio_cfg_store_key(g_hseed, v3lease_role_raw());\n        ctl_seq_key_decided(1, 1);")
    mut("a join's root in use without the joiner's role", "pair_wire.inc.c",
        "        pair_loaded(root);                                     /* the net's root in use; the pend keeps the previous key */\n        v3lease_set_role(1u);",
        "        pair_loaded(root);                                     /* the net's root in use; the pend keeps the previous key */")
    mut("`pair invite` around the one start", "pair_wire.inc.c",
        "static void pair_cmd_invite(void) { pair_start_offer(1); }", "static void pair_cmd_invite(void) { pair_cmd_join(0u); }")
    mut("an undo keeps the restarted counter", "pair_wire.inc.c",
        "        ctl_seq_key_decided(0, 0);", "        /* (undo) */")
    mut("hop seed <hex> keeps a restarted counter", "rtc_hop.inc.c",
        "        ctl_seq_key_replaced();", "")
    mut("hop seed stored keeps a restarted counter", "radio_cfg.inc.c",
        "g_hseed[i] = f.seed[i]; ctl_seq_key_replaced(); }", "g_hseed[i] = f.seed[i]; }")   # the opened local copy
    mut("the boot load keeps a restarted counter", "radio_cfg.inc.c",
        "g_hseed[i] = f->seed[i]; ctl_seq_key_replaced(); }", "g_hseed[i] = f->seed[i]; }")
    mut("a new unguarded g_hseed writer", "control.inc.c",
        "static void cmd_cfg(int argc, char *argv[])",   # the console command this proof is anchored on
        "static void host_k5(void){ memset(g_hseed, 0, 32); }\nstatic void cmd_cfg(int argc, char *argv[])")
    mut("a verified save never lands the held floor", "radio_cfg.inc.c",
        "if(!d) ctl_seq_key_saved();", "(void)d;")
    mut("a manual seed keeps the assigned role", "rtc_hop.inc.c",
        "        if(v3lease_role_raw() & 2u){", "        if(0){")
    mut("a failed un-assign keeps the role in RAM", "rtc_hop.inc.c",
        "            else { v3lease_unassign_ram();", "            else {")
    mut("a failed set_role keeps the old role", "v3lease_store.inc.c",
        "    fault_note(E_IV_LEASE, 0xFF, role, 0);\n    v3lease_unassign_ram();", "    fault_note(E_IV_LEASE, 0xFF, role, 0);")
    mut("the un-assign hidden behind a // comment", "v3lease_store.inc.c",
        "    fault_note(E_IV_LEASE, 0xFF, role, 0);\n    v3lease_unassign_ram();", "    fault_note(E_IV_LEASE, 0xFF, role, 0);\n    // v3lease_unassign_ram();")
    mut("a failed put_role keeps the old role", "v3lease_store.inc.c",
        "    fault_note(E_IV_LEASE, 0xFF, raw, 0);\n    v3lease_unassign_ram();", "    fault_note(E_IV_LEASE, 0xFF, raw, 0);")
    mut("rtc init cold drops the counter floor", "rtc_hop.inc.c",
        "        if (cold) ctl_seq_floor_set(cold_floor);", "        (void)cold_floor;")
    mut("hop seed stored leaves the role un-assigned", "rtc_hop.inc.c",
        "        radio_cfg_role_reconcile();", "")
    # the proof is anchored on the one NAME_ADVERT builder, the phone book's.
    mut("the name advert is built outside the encrypted-send gate", "phonebook.inc.c",
        "    if (!ctlm_enc_ready()) return 0u;          /* encrypted: no clock", "    /* encrypted: no clock")
    mut("a call message built outside the gate", "call_wire.inc.c", "ctlm_enc_ready_idx(from)", "1")
    mut("a plain over draws the v3 IV again", "voice.inc.c",
        "    if(enc){ g_v3_tx_iv0 = v3_next_iv0();", "    { g_v3_tx_iv0 = v3_next_iv0();")
    mut("a second, unguarded draw beside the guarded one", "voice.inc.c",
        "    if(enc){ g_v3_tx_iv0 = v3_next_iv0();", "    (void)v3_next_iv0();\n    if(enc){ g_v3_tx_iv0 = v3_next_iv0();")
    mut("the key-down passes a constant", "mode_dmr.inc.c",
        "voice_keyup_fresh(c->enc);", "voice_keyup_fresh(1);")
    mut("the plain branch leaves a draw pending", "voice.inc.c",
        "    else g_v3_tx_iv0_ok = 0;\n", "\n")
    # rule 9 — the voice key's sender
    mut("9a the TX keys with the live ID, not its LC's SRC", "voice.inc.c",
        "g_v3_tx_iv0_ok ? g_v3_tx_iv0 : 0u, dmr_lc_src());\n    g_v3_tx_iv0_ok = 0;", "g_v3_tx_iv0_ok ? g_v3_tx_iv0 : 0u, rid_dmr_id());\n    g_v3_tx_iv0_ok = 0;")
    mut("9b the key's sender read from the LC's destination", "radio_id.inc.c",
        "    return ((uint32_t)lc[6] << 16) | ((uint32_t)lc[7] << 8) | (uint32_t)lc[8];\n#else",
        "    return ((uint32_t)lc[3] << 16) | ((uint32_t)lc[4] << 8) | (uint32_t)lc[5];\n#else")
    mut("9c the frozen-ID pre-key check dropped", "mode_dmr.inc.c", "        why = nid_tx_why(src);", "        why = 0;")
    mut("9c the frozen-ID refusal does not return", "mode_dmr.inc.c",
        "putdec(nid_frozen_id()); puts_(\"`, or `cfg wipe` and pair again\\n\"); }\n            return;",
        "putdec(nid_frozen_id()); puts_(\"`, or `cfg wipe` and pair again\\n\"); }")
    mut("9d the receiver ignores the LC's talker", "call_wire.inc.c", "dmr_rx_talker(t); }", "(void)t; }")
    mut("9d the talker named only once the call machine is ready", "call_wire.inc.c",
        "    if (!g_call_ready) return;\n    r = call_lc_from_burst(b, n, &l);", "    r = call_lc_from_burst(b, n, &l);")
    mut("9d a second setter of the receiver's talker", "mode_dmr.inc.c",
        "    g_vrx.hold_head = 1;", "    g_vrx.hold_head = 1; (void)aesfh_voice_rx_set_sender(&g_vrx, rid_dmr_id());")
    mut("9e the freeze bypassed in the one setter", "radio_id.inc.c", "    if(!nid_id_change_ok(id)) return 0;\n", "")
    mut("9e the menu writes the Radio ID itself", "settings_apply.inc.c",
        "case SET_RADIO_ID: { const int r = rid_set_dmr_id(c->val);", "case SET_RADIO_ID: { g_dmr_id = c->val; const int r = 1;")
    mut("9e `dmrid` writes the ID itself", "radio_id.inc.c",
        "    if(rid_set_dmr_id(id) <= 0) return -1;", "    g_dmr_id = id & 0x00FFFFFFu;")
    mut("9f the voice session keys v1 again", VS_KEY,
        "if (aesfh_session_init_v2(&tx->ses, tx->seed, tx->slot, tx->v3_iv, tx->sender) != 0) tx->exhausted = 1;",
        "aesfh_session_init(&tx->ses, tx->seed, tx->slot, tx->v3_iv);")
    mut("SAS prints the root bytes", "crypto_cmds.inc.c",
        "for(int i=0;i<4;i++) puthex(h[i],2);", "for(int i=0;i<4;i++) puthex(root[i],2);")

    rc = 0
    for name, mutated in cases:
        if check(mutated):
            print("  caught: %s" % name)
        else:
            print("  MISSED: %s  <-- the gate does not detect this" % name)
            rc = 1
    print("selftest: %s" % ("PASS — every injected fault was caught" if rc == 0 else "FAIL"))
    return rc


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad = check(load())
    if bad:
        print("check_nonce_freshness FAILED:")
        for b in bad:
            print("   " + b)
        return 1
    print("nonce freshness: %d TX key-down chokepoint(s) draw a fresh CSPRNG nonce; "
          "%d declared non-TX caller(s); no undeclared call sites"
          % (len(TX_KEYDOWN), len(DECLARED_CALLERS)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
