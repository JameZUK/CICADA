/* pair_policy.inc.c — when a radio may be paired over the air. Pure (pairhost proves it); pair_wire.inc.c calls it.
 *
 * ── Why the policy is the security
 * SPAKE2's guarantee is that an attacker gets at most one password guess per active interaction —
 * offline attack on the transcript is impossible. That is exactly why a 6-digit code is sound, and
 * exactly why an unlimited pairing window is not: 10^6 codes at a few hundred ms per attempt is a
 * tractable online search if the radio will keep answering. The attempt limit is what does the work;
 * the window merely bounds exposure.
 *
 * So: closed by default, user-opened, time-boxed, attempt-limited, and locked out on abuse.
 *
 * Note: the elements themselves are public and go in the clear. They cannot use the control-layer
 * (control.h) framing, because that authenticates under the root — which is the very thing pairing
 * exists to establish. Sending them plaintext is correct PAKE usage, not a shortcut. */
#define MON_UNIT_PAIRPOL 1

/* 300 s: a person reads the code out, walks to the other radio, opens the menu and types six digits — a scripted panel
 * test took 41 s, and a 60 s window left the joiner one last offer and no time to answer it. v4 (#129) then carries the
 * ML-KEM key and ciphertext as ~13 s bulk overs (measured 13.1 s, 2026-12-04), and a weak link needs up to three airings
 * of each (S2b: 3/3 within one airing on the strong leg, 2-3 units short after two at Very Low): ~50 s per beacon
 * iteration, four iterations, plus the typing — 180 s no longer held it. The window only bounds exposure;
 * PAIR_MAX_ATTEMPTS is what makes a 6-digit code safe. */
#define PAIR_WINDOW_MS    300000u    /* a user-opened window; not a standing service          */
#define PAIR_MAX_ATTEMPTS      5u    /* the control on online guessing                          */
#define PAIR_LOCKOUT_MS   300000u    /* after exhausting attempts                               */

/* AWAIT_CONFIRM: a completed exchange waits for the peer's proof and the plan, not for a human */
typedef enum { PAIR_IDLE = 0, PAIR_OPEN, PAIR_AWAIT_CONFIRM, PAIR_LOCKED } pair_phase;

typedef enum {
    PAIR_ACCEPT = 0,     /* engage: run SPAKE2 against this element */
    PAIR_REJ_CLOSED,     /* no window open — the default */
    PAIR_REJ_EXPIRED,    /* window timed out */
    PAIR_REJ_LOCKED,     /* too many failures */
    PAIR_REJ_SESSION,    /* not this radio's exchange (another pair nearby) */
    PAIR_REJ_BUSY        /* already completed, awaiting the finish */
} pair_action;

typedef struct {
    pair_phase phase;
    uint32_t   opened_ms;
    uint32_t   locked_until_ms;
    uint32_t   session;          /* binds an exchange so concurrent pairings cannot cross */
    uint8_t    attempts;
    uint32_t   n[6];             /* per-action counters */
    uint32_t   n_fail, n_commit;
} pair_state;

static void pair_pol_init(pair_state *s)
{
    s->phase = PAIR_IDLE; s->opened_ms = 0; s->locked_until_ms = 0;
    s->session = 0; s->attempts = 0; s->n_fail = 0; s->n_commit = 0;
    for (unsigned i = 0; i < 6u; i++) s->n[i] = 0;
}

/* The user opened the pairing window. `session` should be a fresh random value. Refused while locked
 * out — otherwise the lockout would be one button-press away from bypassed. */
static int pair_open_window(pair_state *s, uint32_t now_ms, uint32_t session)
{
    if (s->phase == PAIR_LOCKED && (int32_t)(now_ms - s->locked_until_ms) < 0) return 0;
    s->phase = PAIR_OPEN; s->opened_ms = now_ms; s->session = session; s->attempts = 0;
    return 1;
}

/* A peer element arrived. Decide whether to engage at all. */
static pair_action pair_offer(pair_state *s, uint32_t now_ms, uint32_t session)
{
    pair_action a;
    if (s->phase == PAIR_LOCKED) {
        if ((int32_t)(now_ms - s->locked_until_ms) < 0) { a = PAIR_REJ_LOCKED; goto out; }
        s->phase = PAIR_IDLE;                       /* lockout served */
    }
    if (s->phase == PAIR_IDLE)                      { a = PAIR_REJ_CLOSED;  goto out; }
    if (s->phase == PAIR_AWAIT_CONFIRM)             { a = PAIR_REJ_BUSY;    goto out; }
    if ((uint32_t)(now_ms - s->opened_ms) > PAIR_WINDOW_MS) {
        s->phase = PAIR_IDLE;                       a = PAIR_REJ_EXPIRED;   goto out; }
    if (session != s->session)                      { a = PAIR_REJ_SESSION; goto out; }
    a = PAIR_ACCEPT;
out:
    s->n[(unsigned)a]++;
    return a;
}

/* Report the SPAKE2 outcome. ok=0 means a wrong code (a key-confirmation tag that did not verify) or a malformed
 * element: that is one consumed guess, and exhausting the budget locks the radio out. ok=1 does not commit — the
 * exchange still has to finish (the peer's proof and the plan, pair_wire.inc.c pwz_*). */
static void pair_result(pair_state *s, uint32_t now_ms, int ok)
{
    if (ok) { s->phase = PAIR_AWAIT_CONFIRM; return; }
    s->n_fail++;
    if (++s->attempts >= PAIR_MAX_ATTEMPTS) {
        s->phase = PAIR_LOCKED;
        s->locked_until_ms = now_ms + PAIR_LOCKOUT_MS;
    }
}

/* The exchange finished (both proven + plan) or was abandoned. Only a finish commits the root. */
static int pair_confirm(pair_state *s, int matches)
{
    if (s->phase != PAIR_AWAIT_CONFIRM) return 0;
    s->phase = PAIR_IDLE;
    if (!matches) { s->n_fail++; return 0; }
    s->n_commit++;
    return 1;
}

/* ══════════════════════════════════════════════════════════════════════════════════════════════════
 * Confirm or undo — what a completed pairing may persist
 * ══════════════════════════════════════════════════════════════════════════════════════════════════
 * A completed exchange puts the new root in use at once (the plan handover, time sync and the v3 role all
 * run under it), but nothing it changed reaches flash until the pairing is confirmed (pair_decide). Reject — or
 * no answer before a power-off — gives back the key, the IV role and the hop plan the radio had before.
 *   - the snapshot is taken once: a second exchange before an answer keeps the original previous key,
 *     so a reject can never "restore" an unconfirmed key;
 *   - every save while pending writes the previous key and role (the radio boots as it was);
 *   - a plan save while pending is deferred (owed), done on confirm, dropped on reject.
 * Pure: no flash, no device — the glue that acts on a decision is pair_decide() in pair_wire.inc.c. */
typedef struct {
    uint8_t  pending;
    uint8_t  prev_seed[32];      /* the key in use before the first unconfirmed exchange      */
    uint8_t  prev_role;          /* its v3 lease role, raw (bit0 role, bit1 assigned)          */
    uint8_t  plan_owed;          /* a plan save was deferred while pending                     */
    uint8_t  sas[4];             /* what both users compare                                    */
    uint32_t n_confirm, n_undo;
} pair_pend;

static void pair_pend_begin(pair_pend *p, const uint8_t cur_seed[32], uint8_t cur_role, const uint8_t sas[4])
{
#ifndef PAIR_PEND_FAULT_RESNAP              /* R-C3: re-snapshot on a 2nd exchange -> pairhost FAILS */
    if (!p->pending)
#endif
    { for (unsigned i = 0; i < 32u; i++) p->prev_seed[i] = cur_seed[i]; p->prev_role = cur_role; }
    p->pending = 1;
    for (unsigned i = 0; i < 4u; i++) p->sas[i] = sas[i];
}
/* What a save may write: the previous key while an answer is owed, the live one otherwise. */
static const uint8_t *pair_pend_seed_to_persist(const pair_pend *p, const uint8_t *live)
{
#ifdef PAIR_PEND_FAULT_PERSIST_NEW          /* R-C3: persist the unconfirmed key -> pairhost FAILS */
    (void)p; return live;
#else
    return p->pending ? p->prev_seed : live;
#endif
}
static uint8_t pair_pend_role_to_persist(const pair_pend *p, uint8_t live) { return p->pending ? p->prev_role : live; }
/* A plan save while pending: returns 1 = deferred (do NOT write), 0 = write now. */
static int pair_pend_defer_plan(pair_pend *p) { if (!p->pending) return 0; p->plan_owed = 1; return 1; }
/* The answer. Returns 0 if nothing was pending; otherwise 1 (confirm) / 2 (reject). *owed says whether a
 * plan save was deferred (the caller saves on confirm, reloads the stored plan on reject). The previous
 * key stays in prev_seed for the caller to restore and wipe. */
static int pair_pend_answer(pair_pend *p, int confirm, int *owed)
{
    if (!p->pending) return 0;
    *owed = p->plan_owed;
    p->pending = 0; p->plan_owed = 0;
    if (confirm) { p->n_confirm++; return 1; }
    p->n_undo++; return 2;
}

/* ══════════════════════════════════════════════════════════════════════════════════════════════════
 * Wire — the plaintext PAIR_OFFER / PAIR_REPLY / PAIR_CONFIRM carrier
 * ══════════════════════════════════════════════════════════════════════════════════════════════════
 *
 * Note: unauthenticated by construction, and that is correct. These frames cannot use control.h's
 * framing: that authenticates under the root, which is the very thing pairing exists to establish.
 * SPAKE2 elements are public — security comes from the code, not from hiding the element.
 *
 * So why a checksum at all, if anyone can compute it? Not for security — for the attempt budget.
 * A wrong code and an RF-corrupted frame both make spake2_finish fail, and the policy above only
 * allows five attempts before a 5-minute lockout. Without an integrity check, a burst of interference
 * would burn the user's budget and lock the radio out of its own pairing. The checksum lets a
 * corrupt frame be discarded before it ever counts as a guess. It defends usability, not secrecy.
 *
 * Truncated SHA-256 rather than a new CRC: sha256 is already linked and KAT-tested here, so this adds
 * no second checksum implementation to maintain (and pairing is a once-per-enrolment operation, not a
 * hot path). dfu_crc32() exists but lives in .text.dfu_crit for RAM-resident flash work and is
 * included far later in the TU — wrong tool, wrong place. */

#define PAIR_MAGIC0   0x50u   /* 'P' */
#define PAIR_MAGIC1   0x41u   /* 'A' */
/* v2 = key confirmation. Every frame carries a 16-byte tag: the joiner's REPLY carries its proof that it derived the
 * key (pair_kc_tag 'B'), the CONFIRM carries the initiator's ('A'), the OFFER carries zeros (nothing is derived yet).
 * v3 = joining an existing net. Two more bytes (ext, after the tag) and a flags byte that can say JOIN: an OFFER with
 * PAIR_F_JOIN invites the joiner into the inviter's net, and the CONFIRM of a join carries the net's root and the
 * joiner's member index wrapped under the exchange's key (aesfh_join_wrap: 34 bytes of ciphertext in elem + ext, its
 * 16-byte SIV in tag). Both proofs bind both radios' DMR IDs (pair_wire.inc.c pair_kc_tag).
 * Radios of different versions do not pair. A v3 radio recognises a v2 frame (pair_frame_old: magic, version 2, the v2
 * length and checksum), refuses it and says so ("OLD VERSION"), so a mixed pairing fails with its reason instead of
 * reading as "no radio answered". The frame stays seven confirmed data blocks (pair_wire.inc.c asserts it), so v3 costs
 * no airtime.
 * v4 (#129) = the hybrid pairing. The frame's layout is v3's; what changes is what airs with it and what the key is made
 * of: the OFFER's over carries the initiator's ML-KEM-1024 encapsulation key and the REPLY's the joiner's ciphertext, as
 * bulk segments after the frame (ctl_burst.inc.c BULK), and the root is derived from the SPAKE2 key AND the ML-KEM
 * secret over the whole transcript (crypto-core pqpair.c). A v4 radio refuses v2 and v3 frames as OLD VERSION. */
#define PAIR_VER      4u        /* v4 (#129): the hybrid pairing — OFFER carries an ML-KEM-1024 key, REPLY its ciphertext */
#define PAIR_KIND_OFFER   0x01u
#define PAIR_KIND_REPLY   0x02u
#define PAIR_KIND_CONFIRM 0x03u   /* initiator -> joiner: its proof (or the join wrap); flags below */
/* The flags byte (the frame's "role" byte). OFFER and REPLY: PAIR_F_JOIN. CONFIRM: PAIR_CF_PLAN (a hop plan follows),
 * PAIR_CF_JOIN (elem + ext + tag are the join wrap), PAIR_CF_REFUSED (the initiator refused this joiner; ext[0] says
 * why, the tag is the initiator's proof over it). */
#define PAIR_F_JOIN      0x02u
#define PAIR_CF_PLAN     0x01u
#define PAIR_CF_JOIN     0x02u
#define PAIR_CF_REFUSED  0x04u
#define PAIR_ELEM_LEN 32u
#define PAIR_TAG_LEN  16u
#define PAIR_EXT_LEN  2u
#define PAIR_SUM_LEN  4u
#define PAIR_FRAME_LEN (2u + 1u + 1u + 4u + 1u + PAIR_ELEM_LEN + PAIR_TAG_LEN + PAIR_EXT_LEN + PAIR_SUM_LEN)   /* = 63 */
#define PAIR_V2_FRAME_LEN (PAIR_FRAME_LEN - PAIR_EXT_LEN)                                             /* = 61 */
_Static_assert(PAIR_ELEM_LEN + PAIR_EXT_LEN == 34u && PAIR_TAG_LEN == 16u,
               "the join wrap (34 bytes of ciphertext + a 16-byte SIV, crypto-core kex.h) fills elem + ext + tag");

static void pair_sum(uint8_t out[PAIR_SUM_LEN], const uint8_t *f, uint32_t n)
{
    uint8_t h[32]; sha256(f, n, h);
    for (unsigned i = 0; i < PAIR_SUM_LEN; i++) out[i] = h[i];
}

/* Build a frame into `out` (>= PAIR_FRAME_LEN). tag / ext 0 = zeros. Returns the length. */
static uint32_t pair_frame_build_x(uint8_t *out, uint8_t kind, uint32_t session, uint8_t role,
                                   const uint8_t elem[PAIR_ELEM_LEN], const uint8_t *tag, const uint8_t *ext)
{
    uint32_t i = 0;
    out[i++] = PAIR_MAGIC0; out[i++] = PAIR_MAGIC1; out[i++] = PAIR_VER; out[i++] = kind;
    out[i++] = (uint8_t)session; out[i++] = (uint8_t)(session >> 8);
    out[i++] = (uint8_t)(session >> 16); out[i++] = (uint8_t)(session >> 24);
    out[i++] = role;
    for (unsigned k = 0; k < PAIR_ELEM_LEN; k++) out[i++] = elem[k];
    for (unsigned k = 0; k < PAIR_TAG_LEN; k++)  out[i++] = tag ? tag[k] : 0u;   /* OFFER: zeros */
    for (unsigned k = 0; k < PAIR_EXT_LEN; k++)  out[i++] = ext ? ext[k] : 0u;
    pair_sum(out + i, out, i); i += PAIR_SUM_LEN;
    return i;
}
static uint32_t pair_frame_build(uint8_t *out, uint8_t kind, uint32_t session,
                                 uint8_t role, const uint8_t elem[PAIR_ELEM_LEN], const uint8_t *tag)
{ return pair_frame_build_x(out, kind, session, role, elem, tag, 0); }

/* Parse + integrity-check. Returns 1 only for a recognised frame that is intact; outputs (each may be NULL) are
 * written only then, so a caller cannot act on half-validated fields. */
static int pair_frame_parse(const uint8_t *in, uint32_t len, uint8_t *kind_out,
                            uint32_t *session_out, uint8_t *role_out, uint8_t elem_out[PAIR_ELEM_LEN],
                            uint8_t *tag_out, uint8_t *ext_out)
{
    if (len != PAIR_FRAME_LEN)                      return 0;
    if (in[0] != PAIR_MAGIC0 || in[1] != PAIR_MAGIC1) return 0;
    if (in[2] != PAIR_VER)                          return 0;
    if (in[3] != PAIR_KIND_OFFER && in[3] != PAIR_KIND_REPLY && in[3] != PAIR_KIND_CONFIRM) return 0;
    uint8_t want[PAIR_SUM_LEN];
    pair_sum(want, in, PAIR_FRAME_LEN - PAIR_SUM_LEN);
    for (unsigned i = 0; i < PAIR_SUM_LEN; i++)
        if (want[i] != in[PAIR_FRAME_LEN - PAIR_SUM_LEN + i]) return 0;
    if (kind_out)    *kind_out = in[3];
    if (session_out) *session_out = (uint32_t)in[4] | ((uint32_t)in[5] << 8)
                                  | ((uint32_t)in[6] << 16) | ((uint32_t)in[7] << 24);
    if (role_out)    *role_out = in[8];
    if (elem_out) for (unsigned k = 0; k < PAIR_ELEM_LEN; k++) elem_out[k] = in[9 + k];
    if (tag_out)  for (unsigned k = 0; k < PAIR_TAG_LEN; k++)  tag_out[k]  = in[9 + PAIR_ELEM_LEN + k];
    if (ext_out)  for (unsigned k = 0; k < PAIR_EXT_LEN; k++)  ext_out[k]  = in[9 + PAIR_ELEM_LEN + PAIR_TAG_LEN + k];
    return 1;
}

/* A v2 radio's frame: the magic, version 2, a known kind, and the v2 checksum over the v2 length. `len` is the delivered
 * length (whole blocks): only its first PAIR_V2_FRAME_LEN bytes are read. 1 = it is one (refuse it, and say why). */
static int pair_frame_old(const uint8_t *in, uint32_t len)
{
    uint8_t want[PAIR_SUM_LEN];
    /* v2 (61 B) and v3 (63 B, today's layout with the classical-only key) are both older than this radio */
    uint32_t n;
    if (len < PAIR_V2_FRAME_LEN || in[0] != PAIR_MAGIC0 || in[1] != PAIR_MAGIC1) return 0;
    if (in[2] == 2u) n = PAIR_V2_FRAME_LEN;
#ifndef PAIRP_FAULT_V3_NOT_OLD       /* R-C3: a v3 radio's frame not recognised as old -> pairwirehost t_oldver FAILS */
    else if (in[2] == 3u && len >= PAIR_FRAME_LEN) n = PAIR_FRAME_LEN;
#endif
    else return 0;
    if (in[3] != PAIR_KIND_OFFER && in[3] != PAIR_KIND_REPLY && in[3] != PAIR_KIND_CONFIRM) return 0;
    pair_sum(want, in, n - PAIR_SUM_LEN);
    for (unsigned i = 0; i < PAIR_SUM_LEN; i++)
        if (want[i] != in[n - PAIR_SUM_LEN + i]) return 0;
    return 1;
}

/* Pick a uniform 6-digit code from random bytes, by rejection sampling — `code % 1000000` on a raw
 * 32-bit draw is biased toward the low codes, and a code an attacker can predict better than 1-in-10^6
 * weakens the one control that makes a short code safe. Consumes 4 bytes per attempt; returns 0 if
 * `n` ran out, in which case the caller draws more entropy rather than falling back to a biased value. */
#define PAIR_CODE_MOD  1000000u
#define PAIR_CODE_LIM  4294000000u   /* floor(2^32 / 10^6) * 10^6 — above this, redraw */
static int pair_code_pick(const uint8_t *rnd, uint32_t n, uint32_t *code)
{
    for (uint32_t i = 0; i + 4u <= n; i += 4u) {
        uint32_t v = (uint32_t)rnd[i] | ((uint32_t)rnd[i+1] << 8)
                   | ((uint32_t)rnd[i+2] << 16) | ((uint32_t)rnd[i+3] << 24);
        if (v >= PAIR_CODE_LIM) continue;           /* the reject band: redraw, do NOT fold it in */
        if (code) *code = v % PAIR_CODE_MOD;
        return 1;
    }
    return 0;
}
