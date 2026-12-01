/* vbert.inc.c — streaming voice-channel BERT: is the data a sender puts in the voice stream the data that comes out of
 * the receiver, frame after frame, for minutes?
 *
 * Why: `kp` (paircap, `hw txpat 5`) is one percentage per over from a repeating 9-byte fixture checked on bytes 0-4: a
 * dropped or duplicated frame hides inside the repeat, the other 9 payload bits are never looked at, and nothing says
 * when or on which channel errors happened.
 *
 * What is measured: a 9-byte AMBE sub-frame carries 49 info bits (bytes 0-5 and byte 6 bit 7), exactly the bits
 * dmr_ambe_crypt49 / crypto-core crypt49 encrypt (byte 6 low 7 + bytes 7-8 are FEC, byte 8's low nibble the v3 IV
 * nibble). The sender (`hw txpat 6`) overwrites those 49 bits, pre-crypt, with vb_pat(p): a stateless function of the
 * sub-frame's position p in the over (0 at key-up). The receiver takes each recovered sub-frame (post-decrypt, or plain)
 * and finds p as the candidate position whose pattern is nearest in Hamming distance. Because the pattern is a function
 * of position and not of a running state, a lost or duplicated frame never desynchronises anything: it is counted.
 *
 * Acceptance: a random 49-bit word lands within k bits of one given pattern with the binomial(49, 1/2) tail: k=8
 * 9.8e-7, k=11 7.1e-5, k=12 2.3e-4, k=16 1.1e-2 (exact). So the expected position is accepted at ≤ VB_ACCEPT_EXP (11)
 * (one candidate; it lets a hit frame still count as a bit-error frame rather than vanish into `unmatched`), and any
 * other candidate only at ≤ VB_ACCEPT (8), over ≤ 21 candidates while tracking (≈ 2e-5) and ≤ 580 in the widest
 * search (≈ 6e-4 per noise frame). ⇒ ≈ 9e-5 per noise frame while tracking. vberthost measures it on 200,000 random
 * frames and fails above VB_FALSE_MAX (a threshold of 16 measures 9.8e-3 and fails).
 * Note: a frame with 12+ of its 49 bits wrong is counted `unmatched`, not as bit errors: BER is over accepted frames,
 * and `unmatched` is the other half of the story; always report both.
 *
 * Overs are told apart by position, not by the terminator (which can be missed): a gap > VB_GAP_MS between received
 * sub-frames only drops tracking; the next sub-frame that matches decides. A position near 0 (≤ VB_WIN_START) well
 * behind the expected one is a new over (the sender restarts at 0 every key-up); anything else is the same over
 * resuming after a fade, and the skipped positions are lost. Do not end the over on the gap itself: a fade longer than
 * VB_GAP_MS would then reset to 0 and never re-acquire (vberthost test 10).
 *
 * Muted frames (emit=0: the v3 decrypt path could not decrypt and zeroed the frame) and unmatched frames (received,
 * but too damaged to recognise) each occupy a position: a gap they account for is not "lost"; lost means a position
 * that never arrived in any form. Without that, lost would track unmatched one-for-one (the same frame counted twice).
 * The order of a gap is ambiguous (unmatched noise also excuses a gap), so `lost` is a floor.
 * The wide search (after a gap or a long run of unmatched) accepts only ≤ VB_ACCEPT_WIDE: ~1,100 candidates at 8 bits
 * would false-match noise ~1e-3 per frame (post-over junk would then score false losses); ≤ 6 bits = 3.4e-8 per
 * candidate ≈ 4e-5 per noise frame.
 *
 * Pure: no MMIO, no console. Times and channel are passed in, so vberthost.c drives it on the host. It runs inside the
 * RX service, so every search is bounded. The console verb (`dmr2 vbert`) and the hooks live in mode_dmr.inc.c. */

#define VB_INFO_BITS   49u
#define VB_ACCEPT      8u     /* any position other than the expected one: ≤ 8 of 49 bits wrong              */
#define VB_ACCEPT_EXP  11u    /* the expected position: ≤ 11 of 49 (one candidate, p = 7.1e-5 for noise)    */
#define VB_WIN_BACK    2u     /* tracking: look this far behind the expected position (dup / reorder)         */
#define VB_WIN_FWD     18u    /* ... and this far ahead (a lost superframe = 18 sub-frames)                    */
#define VB_ACCEPT_WIDE 6u      /* the wide (resume-after-loss) search: ≤ 6 of 49 (see the header)            */
#define VB_WIN_START   64u    /* not tracking: positions 0..64 (an over starting, or a late join) ...          */
#define VB_WIN_WIDE    1024u  /* ... and ±VB_WIN_WIDE/2 around where the SENDER must be by now (see VB_SF_MS)    */
#define VB_SF_MS       20u    /* one sub-frame per 20 ms (3 per 60 ms voice burst pair): the sender's position advances
                               * with time, not with what was received. Unmatched frames do not advance pexp, so the
                               * wide search must centre on where the sender is by now: centred on pexp, a receiver that
                               * matched 60 frames and then missed ~6 s would search 0..64 for the rest of the over and
                               * score a healthy stream ~100 % unmatched.                                               */
#define VB_UNTRACK     6u     /* this many unmatched sub-frames in a row and tracking is dropped               */
#define VB_GAP_MS      800u   /* a gap this long between received sub-frames drops tracking (an over may have ended) */
#define VB_FALSE_MAX   2e-4   /* vberthost: false accepts per random frame WHILE TRACKING must stay below     */

typedef struct {
    uint8_t  on, tracking, started;
    uint32_t pexp;            /* the position the next in-order sub-frame should have                           */
    uint32_t last_p;          /* the last accepted position                                                     */
    uint32_t unm_run;         /* consecutive unmatched sub-frames                                               */
    uint32_t muted_run;       /* muted + unmatched sub-frames since the last accepted one (they occupy positions) */
    uint32_t over_t0, first_lock_ms, last_ms, gap_t0, gap_muted;
    uint32_t last_ok_ms;      /* receive time of the last accepted sub-frame: with last_p, where the sender is now      */
    uint8_t  in_gap;
    uint8_t  locked_this_over;
    /* cumulative (since `dmr2 vbert reset`): the host reports deltas (R-M1) */
    uint32_t sf, ok, muted, unmatched, lost, dup, reord, bitframes, biterr, overs;
    /* Note: 16-bit, saturating: RAM is the constraint (32-bit counters plus a per-channel ring exceed the MSP-headroom
     * link assert by 280 B). One over is ≤ ~15,000 sub-frames, and the recipe resets per over. Per-channel attribution
     * is done by the host instead, from the receive frequency `show` prints at every poll. */
    uint16_t pos[VB_INFO_BITS];   /* errors per info-bit position: byte*8 + (7-bit), byte 6 = position 48      */
    uint16_t burst[8];            /* runs of consecutive bit-error frames: 1,2,3,4,5-8,9-16,17-32,>32           */
    uint32_t brun;
    /* the undecrypted-audio detector (vb_garble_note): sub-frames the receive path emitted to the vocoder that the BERT could
     * not match, while the speaker path was open; and the longest unbroken run of them. Cleared by vb_reset. */
    uint32_t garble, garble_run, garble_max;
    /* where in the burst the damage falls (burst-FH clicks). A DMR voice burst carries 3 sub-frames and a burst-FH hop
     * damages the burst's first half (frame 1 + the first 36 bits of frame 2 sit before the sync); the concealment looks at
     * slot 0 only. [slot = position % 3][0 clean, 1 bit errors, 2 unmatched, 3 muted], 16-bit saturating (RAM, as pos[]);
     * the recipe resets per over. */
    uint16_t slot[3][4];
} vbert_t;

static vbert_t g_vbert;
static uint32_t g_vb_txp;     /* the sender's position counter (`hw txpat 6`), reset at every over's start in dmr_over */

static uint64_t vb_mix(uint32_t p)
{
    uint64_t z = (uint64_t)p + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/* the 49 info bits for position p, laid out as they sit in the sub-frame: o[0..5] whole bytes, o[6] bit 7 only */
static void vb_pat(uint32_t p, uint8_t o[7])
{
    uint64_t z = vb_mix(p);
    for (int i = 0; i < 6; i++) o[i] = (uint8_t)(z >> (8 * i));
    o[6] = (uint8_t)((z >> 48) & 0x80u);
}

/* overwrite only the 49 info bits of a 9-byte sub-frame (FEC bits and the MI nibble untouched) */
static void vb_put(uint8_t sf[9], uint32_t p)
{
    uint8_t o[7];
    vb_pat(p, o);
    for (int i = 0; i < 6; i++) sf[i] = o[i];
    sf[6] = (uint8_t)((sf[6] & 0x7Fu) | o[6]);
}

static uint32_t vb_pop8(uint8_t x) { return (uint32_t)__builtin_popcount(x); }   /* inside the RX service: no bit loop */

static uint32_t vb_dist(const uint8_t sf[9], uint32_t p)
{
    uint8_t o[7];
    vb_pat(p, o);
    uint32_t d = 0;
    for (int i = 0; i < 6; i++) d += vb_pop8((uint8_t)(sf[i] ^ o[i]));
    d += vb_pop8((uint8_t)((sf[6] ^ o[6]) & 0x80u));
    return d;
}

static void vb_reset(vbert_t *st)
{
    uint8_t on = st->on;
    for (unsigned i = 0; i < sizeof *st; i++) ((uint8_t *)st)[i] = 0;
    st->on = on;
}

/* The undecrypted-audio detector. Rapid / overlapping keying on burst FH can make the receiver play encrypted audio: the
 * speaker opens on stock's triggers (the SCT's 0x10 voice-active, a voice LC), not on the decrypt, so a frame decrypted with
 * the wrong session (the previous call's key / IV) reaches it as noise. A bench can tell: the sender stamps a known pattern
 * (`hw txpat 6`), so a frame the receive path emitted (handed to the vocoder as content, not muted) that the BERT could not
 * match, with the speaker open (`audible`, the caller's: HPL unmuted and PA7 enabled), was played wrong. A link error makes
 * isolated ones (12+ of 49 bits wrong is rare at ~5 % BER); a wrong session makes an unbroken run, hence the run's maximum.
 * Pure (the caller passes audible / unmatched), so vberthost drives it. */
static void vb_garble_note(vbert_t *st, int audible, int unmatched)
{
    if (audible && unmatched) { st->garble++; if (++st->garble_run > st->garble_max) st->garble_max = st->garble_run; }
    else st->garble_run = 0u;
}

/* the over ended (the receiver's call-end edge): the next sub-frame starts a new over at position 0 */
static void vb_over_end(vbert_t *st)
{
    if (st->started) st->overs++;
    st->started = 0;
    st->tracking = 0;
    st->pexp = 0u;
    st->unm_run = 0;
    st->muted_run = 0;
    st->locked_this_over = 0;
    st->in_gap = 0;
}

/* search [lo, hi] for the nearest pattern; returns the distance, *q the position */
static uint32_t vb_best(const uint8_t sf[9], uint32_t lo, uint32_t hi, uint32_t *q)
{
    uint32_t bd = 99u, bq = lo;
    for (uint32_t p = lo; p <= hi; p++) {
        uint32_t d = vb_dist(sf, p);
        if (d < bd) { bd = d; bq = p; }
    }
    *q = bq;
    return bd;
}

/* count one sub-frame against its slot in the burst. The sender stamps positions from 0 at the over's first burst, so
 * position % 3 is the slot. A muted / unmatched frame takes the position after the last accepted one plus those since (muted_run,
 * already counted for it); before the over's first accepted frame (ok == 0) its position is unknown and it is not counted. */
static void vb_slot(vbert_t *st, uint32_t p, unsigned k)
{
    uint16_t *c = &st->slot[p % 3u][k];
    if (*c != 0xFFFFu) (*c)++;
}
static void vb_score_bits(vbert_t *st, const uint8_t sf[9], uint32_t q, uint32_t d)
{
    if (!d) {
        if (st->brun) {
            uint32_t r = st->brun, b = r <= 4u ? r - 1u : r <= 8u ? 4u : r <= 16u ? 5u : r <= 32u ? 6u : 7u;
            if (st->burst[b] != 0xFFFFu) st->burst[b]++;
        }
        st->brun = 0;
        return;
    }
    uint8_t o[7];
    vb_pat(q, o);
    for (int i = 0; i < 7; i++) {
        uint8_t x = (uint8_t)(sf[i] ^ o[i]);
        if (i == 6) x &= 0x80u;
        for (int b = 7; b >= 0; b--)
            if ((x & (1u << b)) && st->pos[i * 8 + (7 - b)] != 0xFFFFu) st->pos[i * 8 + (7 - b)]++;
    }
    st->bitframes++;
    st->biterr += d;
    st->brun++;
}

/* one recovered sub-frame: emit=0 = muted by the decrypt path; ms = receive time; khz = the receive channel */
static void vb_rx_sf(vbert_t *st, const uint8_t sf[9], int emit, uint32_t ms, uint32_t khz)
{
    if (st->started && (uint32_t)(ms - st->last_ms) > VB_GAP_MS) { st->tracking = 0; st->in_gap = 1; st->gap_t0 = ms; st->gap_muted = 0; }
    st->last_ms = ms;
    (void)khz;   /* per-channel attribution is host-side (see vbert_t) — kept in the signature for the call sites */
    if (!st->started) { st->started = 1; st->over_t0 = ms; }
    st->sf++;
    if (!emit) {
        st->muted++; st->muted_run++;
        if (st->in_gap) st->gap_muted++;
        if (st->ok) vb_slot(st, st->pexp + st->muted_run - 1u, 3u);   /* slot: muted */
        return;
    }

    uint32_t q, d;
    int accepted = 0;
    if (st->tracking) {
        uint32_t lo = st->pexp > VB_WIN_BACK ? st->pexp - VB_WIN_BACK : 0u;
        d = vb_dist(sf, st->pexp);
        q = st->pexp;
        if (d <= VB_ACCEPT_EXP) accepted = 1;
        else {
            d = vb_best(sf, lo, st->pexp + VB_WIN_FWD, &q);
            if (d <= VB_ACCEPT) accepted = 1;
        }
    } else {
        d = vb_best(sf, 0u, VB_WIN_START, &q);
        int wide = 0;
        if (d > VB_ACCEPT) {
            /* resume after a loss: the sender kept going at one position per VB_SF_MS while nothing useful was heard.
             * No anchor yet (a late join: this receiver missed the over's head): the sender is at least as far in as
             * the time since the first frame heard, and was already some way in then, so search 0 .. elapsed +
             * VB_WIN_WIDE (a join up to ~20 s late). Without it a late joiner never matches. */
            uint32_t lo, hi, q2, d2;
            if (st->ok) { uint32_t pt = st->last_p + 1u + (uint32_t)(ms - st->last_ok_ms) / VB_SF_MS;
                          lo = pt > VB_WIN_WIDE / 2u ? pt - VB_WIN_WIDE / 2u : 0u; hi = pt + VB_WIN_WIDE / 2u; }
            else        { lo = VB_WIN_START; hi = (uint32_t)(ms - st->over_t0) / VB_SF_MS + VB_WIN_WIDE;
                          if (hi > 2u * VB_WIN_WIDE) hi = 2u * VB_WIN_WIDE; }   /* bounded: a never-acquiring over (wrong
                                                    * key) must not grow the per-frame search inside the RX service */
            d2 = vb_best(sf, lo, hi, &q2);
            if (d2 < d) { d = d2; q = q2; wide = 1; }
        }
        if (d <= (wide ? VB_ACCEPT_WIDE : VB_ACCEPT)) {
            accepted = 1;
            if (q + VB_WIN_BACK < st->pexp && q <= VB_WIN_START && st->ok) {   /* back near 0: a new over */
                uint32_t t0 = st->in_gap ? st->gap_t0 : ms, mr = st->in_gap ? st->gap_muted : 0u;
                vb_over_end(st);
                st->started = 1; st->over_t0 = t0; st->muted_run = mr;   /* its own muted head is not a loss */
            }
        }
    }
    if (!accepted) {
        st->unmatched++;
        st->muted_run++;                     /* it occupies a position (see the header) */
        if (st->ok) vb_slot(st, st->pexp + st->muted_run - 1u, 2u);   /* slot: unmatched */
        if (st->in_gap) st->gap_muted++;
        if (++st->unm_run >= VB_UNTRACK) st->tracking = 0;
        return;
    }

    /* place it */
    if (q >= st->pexp) {
        uint32_t gap = q - st->pexp;
        uint32_t lost = gap > st->muted_run ? gap - st->muted_run : 0u;
        st->lost += lost;
        st->pexp = q + 1u;
    } else if (q == st->last_p && st->ok) {
        st->dup++;
        st->unm_run = 0; st->muted_run = 0;
        return;
    } else {
        st->reord++;
        if (st->lost) st->lost--;            /* the gap it opened was a reorder, not a loss */
    }
    st->ok++;
    st->in_gap = 0;
    st->last_p = q;
    st->last_ok_ms = ms;
    st->tracking = 1;
    st->unm_run = 0; st->muted_run = 0;
    if (!st->locked_this_over) { st->locked_this_over = 1; st->first_lock_ms = ms - st->over_t0; }
    vb_slot(st, q, d ? 1u : 0u);   /* slot: bit errors / clean */
    vb_score_bits(st, sf, q, d);
}
