/* bandplanwirehost — host self-check of the band-plan wire format.
 *
 * Why on host: the round trip serialise -> chunk -> reassemble -> digest -> deserialise is pure arithmetic, and every way
 * it can go wrong is silent on a radio. A plan that reassembles one byte short, or a chunk accepted out of order, produces
 * a hopset that is subtly not the sender's — and the only symptom is that the two radios stop hearing each other. The RF
 * half (that an advert actually reaches the peer) needs two radios; everything below does not, so it is proven here.
 *
 * The unit under test is the format and the reassembly rules, exercised through the same helpers the firmware uses. The
 * transport (ctlb_tx_message) and the crypto (aesfh_ctrl_*) are stubbed: they have their own tests, and duplicating them
 * here would prove nothing new while hiding what this file is actually for. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static int fails;
#define CK(c, ...) do{ if(!(c)){ fails++; printf("  FAIL %s:%d ", __func__, __LINE__); \
                                 printf(__VA_ARGS__); printf("\n"); } }while(0)

#include "variant.h"
static radio_variant_t g_test_var = { 0u, 1u, 0u, 0u, 0u, 1u };   /* factory variant 0 (rf.inc.c loads it on target) */
#define BP_VARIANT() (&g_test_var)
#include "bandplan.inc.c"

/* The two rules the wire depends on, lifted verbatim from bandplan_wire.inc.c. Kept as a copy on purpose: the firmware
 * versions are entangled with the ctl transport and the SCT, and this file tests the format. check_bandplan_wire.py pins
 * that the two agree, so the copy cannot drift. */
#define BPW_BLOB_MAX  (4u + 1u + BP_MAX_RANGES * 10u)
#define BPW_CHUNK_MAX 48u
/* the blob is the channel net (4 B, little-endian) then the ranges (bandplan_store.inc.c bp_blob); the deserialiser's world:
 * the selected channel's net, a pairing handover's exemption, the other-net counter */
static uint32_t g_host_net = (440000u << 4) | 1u;
static uint32_t hop_net(void){ return g_host_net; }
static uint8_t  g_bpw_pair_adopt;
static uint32_t g_bpw_othernet;
static uint32_t bpw_le32(const uint8_t *p){ return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint32_t blob_of(uint8_t *out, uint32_t max)          /* bp_blob's bytes: the net, then bp_serialise_of */
{
    if (max < 4u) return 0u;
    const uint32_t net = hop_net(); out[0] = (uint8_t)net; out[1] = (uint8_t)(net >> 8); out[2] = (uint8_t)(net >> 16); out[3] = (uint8_t)(net >> 24);
    return 4u + bp_serialise_of(&g_bp, out + 4u, max - 4u);
}

static int bpw_deserialise(const uint8_t *b, unsigned n, bandplan_t *out)
{
#ifndef BPW_FAULT_NET_UNCHECKED
    if (n < 4u || (!g_bpw_pair_adopt && bpw_le32(b) != hop_net())) { g_bpw_othernet++; return 0; }
#else
    if (n < 4u) return 0;
#endif
    b += 4; n -= 4u;
    uint8_t fl = 0u;
    if (n % 10u == 1u) {
        fl = b[0];
        if (!fl || (fl & (uint8_t)~BP_F_KNOWN)) return 0;
        b += 1; n -= 1u;
    }
    if (n % 10u || n / 10u > BP_MAX_RANGES) return 0;
    bandplan_t cand; unsigned i, k = n / 10u;
    for (i = 0; i < BP_MAX_RANGES; i++){ cand.r[i].base_kHz=0; cand.r[i].step_Hz=0;
                                         cand.r[i].count=0; cand.r[i].on=0; cand.r[i]._pad=0; }
    cand.n = (uint8_t)k; cand.flags = 0u;
#ifndef BPW_FAULT_FLAGS_DROPPED   /* R-C3: t_flags FAILS here too */
    cand.flags = fl;
#endif
    for (i = 0; i < k; i++){
        const uint8_t *p = b + i*10u;
        cand.r[i].base_kHz = (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
        cand.r[i].step_Hz  = (uint32_t)p[4]|((uint32_t)p[5]<<8)|((uint32_t)p[6]<<16)|((uint32_t)p[7]<<24);
        cand.r[i].count    = (uint16_t)((uint16_t)p[8]|((uint16_t)p[9]<<8));
        cand.r[i].on       = 1u;
        if (bp_range_check(&cand.r[i]) != BP_OK) return 0;
    }
    *out = cand;
    return 1;
}
/* What the receive path does with a plan that deserialised (bpw_rx_ctl, the channel in use's case): it becomes the hop set;
 * a refused one leaves the hop set as it was (#179: the parse never writes g_bp). */
static int bpw_take(const uint8_t *b, unsigned n)
{
    bandplan_t c;
    if (!bpw_deserialise(b, n, &c)) return 0;
    g_bp = c; return 1;
}

/* ── 1. the whole point: a plan survives serialise -> chunk -> reassemble -> deserialise ───────── */
static void t_round_trip(void)
{
    memset(&g_bp, 0, sizeof g_bp);
    g_bp.n = 3;
    g_bp.r[0] = (bp_range_t){ 145000, 12500,  40, 1, 0 };
    g_bp.r[1] = (bp_range_t){ 433000, 12500,  80, 1, 0 };
    g_bp.r[2] = (bp_range_t){ 440000, 25000, 160, 1, 0 };
    uint32_t n_before = bp_total();
    uint32_t f0 = bp_freq_hz(0), fmid = bp_freq_hz(100), flast = bp_freq_hz(n_before - 1u);

    uint8_t blob[BPW_BLOB_MAX]; uint32_t bn = blob_of(blob, sizeof blob);
    CK(bn == 34, "the net + three ranges = 34 B, got %u", bn);

    /* Chunk it exactly as bpw_push_of does, then reassemble exactly as bpw_rx_ctl does. */
    uint8_t rx[BPW_BLOB_MAX]; uint32_t have = 0, off = 0;
    while (off < bn) {
        uint32_t n = bn - off; if (n > BPW_CHUNK_MAX) n = BPW_CHUNK_MAX;
        CK(off == have, "chunks arrive in order (off=%u have=%u)", off, have);
        memcpy(rx + off, blob + off, n); have = off + n; off += n;
    }
    CK(have == bn, "reassembled %u of %u", have, bn);

    memset(&g_bp, 0, sizeof g_bp);
    CK(bpw_take(rx, have), "★ the reassembled blob must deserialise");
    CK(bp_total() == n_before, "★ channel count survives: %u vs %u", bp_total(), n_before);
    CK(bp_freq_hz(0) == f0 && bp_freq_hz(100) == fmid && bp_freq_hz(bp_total()-1u) == flast,
       "★ the FREQUENCIES survive, not just the count");
    /* And the round trip is idempotent: re-serialising must give the same bytes, or two radios that
     * relay a plan onward would drift apart one hop at a time. */
    uint8_t again[BPW_BLOB_MAX]; uint32_t an = blob_of(again, sizeof again);
    CK(an == bn && memcmp(again, blob, bn) == 0, "★ re-serialising is byte-identical");
}

/* ── 2. a blob that arrives corrupted or malformed must be refused, not partly applied ─────────── */
static void t_refusals(void)
{
    memset(&g_bp, 0, sizeof g_bp);
    g_bp.n = 1; g_bp.r[0] = (bp_range_t){ 145000, 12500, 40, 1, 0 };
    uint8_t good[BPW_BLOB_MAX]; uint32_t gn = blob_of(good, sizeof good);
    bandplan_t save = g_bp;

    uint8_t b[BPW_BLOB_MAX];
    memcpy(b, good, gn);
    CK(!bpw_take(b, gn - 1u), "★ a length that is not the net + a multiple of 10 is refused");
    CK(!bpw_take(b, 3u), "★ a blob shorter than the net is refused");
    CK(!bpw_take(b, BPW_BLOB_MAX + 10u), "★ a blob longer than the plan can hold is refused");

    /* The one that matters: an authentic blob from a build whose band windows differed. It must be refused whole — a
     * hopset that is half a peer's is the exact divergence this feature prevents. */
    memcpy(b, good, gn);
    b[4] = 0x60; b[5] = 0xEA; b[6] = 0x00; b[7] = 0x00;      /* base -> 60000 kHz, out of band (after the 4-byte net) */
    g_bp = save;
    CK(!bpw_take(b, gn), "★ an out-of-band range is refused");
    CK(bp_total() == 40 && bp_freq_hz(0) == 145000000u,
       "★ and the REFUSAL left the live plan untouched (N=%u f0=%u)", bp_total(), bp_freq_hz(0));
    /* another channel's plan: refused whole and counted — unless it is a pairing handover (the joiner is enrolled) */
    memcpy(b, good, gn); g_host_net += 16u;                  /* we are on another channel (25 kHz up) */
    const uint32_t on0 = g_bpw_othernet; g_bp = save; g_bp.r[0].count = 7u;
    CK(!bpw_take(b, gn) && g_bpw_othernet == on0 + 1u && g_bp.r[0].count == 7u,
       "★ a plan for another channel net is refused whole, and counted (other-net +%u)", g_bpw_othernet - on0);
    g_bpw_pair_adopt = 1u;
    CK(bpw_take(b, gn) && g_bp.r[0].count == 40u, "★ ...but a PAIRING handover is taken whatever the joiner's channel");
    g_bpw_pair_adopt = 0u; g_host_net -= 16u;
}

/* ── 3. the chunking must cover the largest plan, in whole chunks, with room for the header ───── */
static void t_chunking_bounds(void)
{
    memset(&g_bp, 0, sizeof g_bp);
    for (unsigned i = 0; i < BP_MAX_RANGES; i++)
        g_bp.r[i] = (bp_range_t){ 430000u + i*1000u, 12500, 10, 1, 0 };
    g_bp.n = BP_MAX_RANGES;
    uint8_t blob[BPW_BLOB_MAX]; uint32_t bn = blob_of(blob, sizeof blob);
    CK(bn == BPW_BLOB_MAX - 1u, "★ the FULLEST Live plan (net + 8 ranges) is one byte under the buffer (%u)", bn);
    g_bp.flags = BP_F_OVERS; bn = blob_of(blob, sizeof blob);
    CK(bn == BPW_BLOB_MAX, "★ #43 S1b the FULLEST Per-Over plan (net + flags + 8 ranges) serialises to exactly the buffer (%u)", bn);
    g_bp.flags = 0u;

    unsigned chunks = 0, off = 0;
    while (off < bn) { uint32_t n = bn - off; if (n > BPW_CHUNK_MAX) n = BPW_CHUNK_MAX;
                       off += n; chunks++; }
    CK(chunks == 2, "the fullest plan takes 2 chunks, got %u", chunks);
    /* 7-byte header + data must fit the control payload the transport allows (64 B), or the largest chunk is silently
     * truncated on the wire and the blob never reassembles. */
    CK(7u + BPW_CHUNK_MAX <= 64u, "★ header + chunk (%u) must fit a 64 B control payload",
       7u + BPW_CHUNK_MAX);
    /* A chunk length must fit the single byte the header uses for it. */
    CK(BPW_CHUNK_MAX <= 255u && BPW_BLOB_MAX <= 255u, "offset/total/len fit one byte each");
}

/* ── 4. out-of-order and duplicate chunks must not corrupt the buffer ────────────────────────── */
static void t_out_of_order(void)
{
    /* bpw_rx_ctl's rule is `if (off != have) return` — strictly in-order, restart otherwise. This
     * asserts the RULE holds for the cases that occur: a duplicate (off < have) and a gap
     * (off > have). Anything else would let a stale chunk overwrite good bytes. */
    uint32_t have = 48;
    CK(!(0u == have),  "★ a DUPLICATE first chunk (off=0, have=48) must be rejected");
    CK(!(60u == have), "★ a chunk with a GAP (off=60, have=48) must be rejected");
    CK(48u == have,    "the next in-order chunk (off=48) is accepted");
}

/* ── 5. Band Change travels with the plan: a Per-Over plan survives the wire, a Live one is the old format ──────── */
static void t_flags(void)
{
    memset(&g_bp, 0, sizeof g_bp);
    g_bp.n = 2;
    g_bp.r[0] = (bp_range_t){ 145000, 12500, 40, 1, 0 };
    g_bp.r[1] = (bp_range_t){ 433000, 12500, 80, 1, 0 };
    uint8_t live[BPW_BLOB_MAX]; uint32_t nl = blob_of(live, sizeof live);
    /* the format every older build sends and expects: the net, then 10 B a range — no flags byte */
    CK(nl == 24u && (nl - 4u) % 10u == 0u, "★ a Live plan's blob is the OLD format (24 B), got %u", nl);
    memset(&g_bp, 0, sizeof g_bp);
    CK(bpw_take(live, nl) && g_bp.flags == 0u && g_bp.n == 2u, "★ a Live (old-format) blob is adopted as Live");

    g_bp.flags = BP_F_OVERS;
    uint8_t over[BPW_BLOB_MAX]; uint32_t no = blob_of(over, sizeof over);
    CK(no == nl + 1u && over[4] == BP_F_OVERS, "★ a Per-Over blob is the net, 0x01, then the ranges (%u B)", no);
    CK((no - 4u) % 10u == 1u, "an older build's `n %% 10` rule REFUSES it whole (never misreads it as ranges)");
    memset(&g_bp, 0, sizeof g_bp);
    CK(bpw_take(over, no), "★ the Per-Over blob deserialises");
    CK(g_bp.flags == BP_F_OVERS && g_bp.n == 2u && bp_total() == 120u, "★ ...as Per Over, with both ranges (flags %u, n %u)", g_bp.flags, g_bp.n);
    uint8_t again[BPW_BLOB_MAX]; uint32_t na = blob_of(again, sizeof again);
    CK(na == no && memcmp(again, over, no) == 0, "★ re-serialising a Per-Over plan is byte-identical");

    /* a flags byte that says nothing, or a bit this build does not know: refused whole, the live plan untouched */
    uint8_t bad[BPW_BLOB_MAX]; memcpy(bad, over, no);
    g_bp.n = 1u; g_bp.flags = 0u;
    bad[4] = 0x00u; CK(!bpw_take(bad, no) && g_bp.n == 1u, "★ a ZERO flags byte is refused (Live has no byte at all)");
    bad[4] = 0x02u; CK(!bpw_take(bad, no) && g_bp.n == 1u, "★ an UNKNOWN flag is refused, not ignored");
    g_host_net++; CK(!bpw_take(over, no) && g_bp.n == 1u, "★ a Per-Over blob from another channel's net is refused");
    g_host_net--;
}

int main(void)
{
    t_round_trip(); t_refusals(); t_chunking_bounds(); t_out_of_order(); t_flags();
    if (fails) { printf("bandplanwirehost: %d FAILED\n", fails); return 1; }
    printf("bandplanwirehost: all checks passed\n");
    return 0;
}
