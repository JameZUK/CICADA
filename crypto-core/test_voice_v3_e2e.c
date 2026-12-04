/* test_voice_v3_e2e — the KAT for the v3 advancing-IV voice path (TX + RX end-to-end).
 *
 * The single-window 2-of-2 + free-wheel acquire in voice_session.c, validated by channel-error-pattern replay
 * onto v3-format synthetic data (captures of the retired formats do not apply). It proves, on the host, before
 * any firmware:
 *
 *   1. CORRECTNESS — a clean cold over locks within ~2 superframes and every emitted sub-frame decrypts
 *      to the original voice (49 info bits), and the same for a receiver that JOINS MID-CALL at an
 *      arbitrary offset (late entry needs only ANY two consecutive superframes).
 *   2. FREE-WHEEL — with a fraction of superframe MI windows made uncorrectable (a noise burst on the
 *      bearer, voice intact), a LOCKED receiver never desyncs: it advances the IV deterministically
 *      through the dead windows (v3_freewheels>0, v3_desyncs==0) and keeps decrypting correctly.
 *   3. LATE ENTRY under a realistic MI BER sweep — v3 needs any two consecutive advance-consistent windows
 *      (~p), not a specific even+odd PAIR (~p², as the retired v1 did); a hard bar at the operating BER.
 *   4. CONTROL (R-P3) — a WRONG-SEED receiver still LOCKS the IV (the MI is key-independent) but decrypts to
 *      garbage: 0 correct voice frames. Locking is not decrypting.
 *   5. NO FALSE LOCK — fed pure noise, v3 never locks (the 2-of-2 rejects the ~1/16 Golay false positive).
 *   6. PI ANCHOR — see test 6 below.
 *
 * R-C3 fault injection (separate make target): build with AESFH_V3_NO2OF2. Cold-acquire then locks on the
 * FIRST clean window instead of requiring the advance-consistency continuation, so test 5 false-locks on
 * pure noise -> the KAT FAILS, proving the 2-of-2 is load-bearing.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "voice_session.h"

static uint32_t rng = 0x9e3779b9u;
static uint32_t xr(void){ uint32_t x=rng; x^=x<<13; x^=x>>17; x^=x<<5; return rng=x; }
static void seed_rng(uint32_t s){ rng = s ? s : 1u; }

static const uint8_t SEED[32] = {
    0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff,0x01,
    0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,0x10,0x20 };
#define TALKER 0x2345ABu   /* the transmitter's DMR ID: the voice key's sender (synthetic) */
static const uint8_t WRONG_SEED[32] = {
    0xde,0xad,0xbe,0xef,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff,0x01,
    0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,0x10,0x20 };
#define SLOT  0x0ull    /* front-panel scenario: FH off, slot pinned 0 */
#define SFN   40        /* superframes per over */
#define SUBN  (SFN * AESFH_SUBFRAMES)

/* compare the 49 crypted info bits (bytes 0..5 + bit7 of byte6); byte8-lo is the MI channel, not voice. */
static int info49_eq(const uint8_t *a, const uint8_t *b)
{
    for (int j=0;j<6;j++) if (a[j]!=b[j]) return 0;
    return ((a[6]^b[6]) & 0x80) == 0;
}

/* Build one v3 over: plaintext[SUBN][9] (random voice) and the transmitted ciphertext ct[SUBN][9]
 * (crypted + MI-stamped). iv0 is the fresh per-PTT base IV. */
static void build_over(uint32_t iv0, uint8_t plain[][9], uint8_t ct[][9])
{
    aesfh_voice_tx tx;
    aesfh_voice_tx_start_v3(&tx, SEED, SLOT, iv0, TALKER);
    for (int i=0;i<SUBN;i++){
        uint8_t f[9];
        for (int j=0;j<9;j++) f[j]=(uint8_t)xr();
        memcpy(plain[i], f, 9);
        aesfh_voice_tx_subframe(&tx, f);   /* crypts bytes0..5+bit7byte6, stamps byte8-lo with the MI */
        memcpy(ct[i], f, 9);
    }
}

/* Make superframe `s`'s 18 MI nibbles uncorrectable garbage in the ciphertext (voice bytes untouched),
 * modelling a bearer noise burst. Verified undecodable so "window loss" is deterministic. */
static void wreck_window(uint8_t ct[][9], int s)
{
    for(;;){
        for (int k=0;k<AESFH_MI_NIBBLES;k++){
            int i = s*AESFH_MI_NIBBLES + k;
            ct[i][AESFH_MI_BYTE] = (uint8_t)((ct[i][AESFH_MI_BYTE] & ~0x0fu) | (xr() & 0x0fu));
        }
        uint8_t nib[AESFH_MI_NIBBLES];
        for (int k=0;k<AESFH_MI_NIBBLES;k++) nib[k]=(uint8_t)(ct[s*AESFH_MI_NIBBLES+k][AESFH_MI_BYTE]&0x0fu);
        uint32_t iv; int e;
        if (aesfh_iv_decode(nib,&iv,&e)!=0) return;   /* genuinely a dead window */
    }
}

/* Flip each MI-nibble bit of the whole stream with probability p_milli/1000 (the realistic bearer: the
 * measured byte-8 nibble BER is ~20%, ≈5% per bit). Unlike wreck_window this produces the full spectrum
 * — clean windows, DEAD windows, and Golay MIS-CORRECTS (a valid-looking word with a WRONG value). The
 * miscorrect is the real poison: it re-seats a blind single candidate onto a garbage value and resets its
 * ACQ_SPAN clock, so a real continuation is missed; v3's advance-consistency rejects it. */
static void corrupt_ber_mi(uint8_t ct[][9], int n_sub, unsigned p_milli)
{
    for (int i=0;i<n_sub;i++)
        for (int b=0;b<4;b++)
            if ((xr()%1000u) < p_milli)
                ct[i][AESFH_MI_BYTE] ^= (uint8_t)(1u<<b);
}

/* ---- test 1: clean cold + clean mid-call join ---------------------------------------------------- */
static int t_clean(void)
{
    uint8_t plain[SUBN][9], ct[SUBN][9];
    seed_rng(0xC0FFEE01u);
    build_over(0x13572468u, plain, ct);
    int fail=0;

    /* cold from sub 0 */
    {
        aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER);
        int wrong=0, ok=0;
        for (int i=0;i<SUBN;i++){ uint8_t f[9]; memcpy(f,ct[i],9);
            if (aesfh_voice_rx_subframe(&rx,f)==AESFH_RX_OK){ ok++; if(!info49_eq(f,plain[i])) wrong++; } }
        if (!rx.v3_locked || wrong || ok < SUBN - 3*AESFH_SUBFRAMES){
            printf("  FAIL cold: locked=%d ok=%d wrong=%d\n", rx.v3_locked, ok, wrong); fail=1;
        } else printf("  ok cold: locked, %d/%d decrypted, 0 wrong (head %d sf)\n", ok, SUBN, rx.dbg_first_sync/AESFH_SUBFRAMES);
    }
    /* mid-call joins at several offsets */
    {
        int joins=0, acq=0, wrongtot=0;
        for (int off=7; off<SUBN-6*AESFH_SUBFRAMES; off += 37){
            aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER);
            int ok=0, wrong=0;
            for (int i=off;i<SUBN;i++){ uint8_t f[9]; memcpy(f,ct[i],9);
                if (aesfh_voice_rx_subframe(&rx,f)==AESFH_RX_OK){ ok++; if(!info49_eq(f,plain[i])) wrong++; } }
            joins++; if (rx.v3_locked && ok>0) acq++; wrongtot+=wrong;
        }
        if (acq!=joins || wrongtot){ printf("  FAIL mid-join: acq=%d/%d wrong=%d\n", acq, joins, wrongtot); fail=1; }
        else printf("  ok mid-join: %d/%d joins acquired, 0 wrong voice frames\n", acq, joins);
    }
    return fail;
}

/* ---- test 2: free-wheel through uncorrectable windows -------------------------------------------- */
static int t_freewheel(void)
{
    uint8_t plain[SUBN][9], ct[SUBN][9];
    seed_rng(0xC0FFEE02u);
    build_over(0xA1B2C3D4u, plain, ct);
    /* leave superframes 0..2 clean so it locks, then wreck every 3rd window (a periodic burst). */
    for (int s=4;s<SFN;s+=3) wreck_window(ct, s);

    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER);
    int ok=0, wrong=0;
    for (int i=0;i<SUBN;i++){ uint8_t f[9]; memcpy(f,ct[i],9);
        if (aesfh_voice_rx_subframe(&rx,f)==AESFH_RX_OK){ ok++; if(!info49_eq(f,plain[i])) wrong++; } }

    int fail = (!rx.v3_locked || rx.v3_desyncs!=0 || rx.v3_freewheels==0 || wrong!=0 || ok < SUBN - 3*AESFH_SUBFRAMES);
    if (fail) printf("  FAIL freewheel: locked=%d desyncs=%u freewheels=%u ok=%d wrong=%d\n",
                     rx.v3_locked, rx.v3_desyncs, rx.v3_freewheels, ok, wrong);
    else printf("  ok freewheel: %u dead windows survived (desyncs=0), %d/%d decrypted, 0 wrong\n",
                rx.v3_freewheels, ok, SUBN);
    return fail;
}

/* run the v3 receiver from a mid-call join over a window-loss-patterned stream; return the superframe index
 * (relative to join) of the first correct decrypt, or -1 if none within `cap` superframes. */
static int time_to_decrypt(const uint8_t plain[][9], const uint8_t ct[][9], int off, int cap)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER);
    int last = off + cap*AESFH_SUBFRAMES; if (last>SUBN) last=SUBN;
    for (int i=off;i<last;i++){ uint8_t f[9]; memcpy(f,ct[i],9);
        if (aesfh_voice_rx_subframe(&rx,f)==AESFH_RX_OK && info49_eq(f,plain[i]))
            return (i-off)/AESFH_SUBFRAMES;
    }
    return -1;
}

/* ---- test 3: v3 late-entry acquisition under a realistic MI BER sweep ------------------------------
 * Models the real impairment (per-bit MI BER -> Golay miscorrects), not just dead windows. The decisive
 * "no false-positive poisoning" property is proven separately (t_noise + the R-C3 NO2OF2 fault-inject). */
static double v3_at_ber(unsigned p_milli, int trials, int cap)
{
    uint8_t p3[SUBN][9], c3[SUBN][9];
    seed_rng(0xC0FFEE03u); build_over(0x24681357u, p3, c3);
    seed_rng(0xBAD0F155u); corrupt_ber_mi(c3, SUBN, p_milli);
    int acq3=0;
    seed_rng(0x51DE0FFu);
    for (int t=0;t<trials;t++){
        int off = 1 + (int)(xr() % (SUBN - (cap+2)*AESFH_SUBFRAMES));
        if (time_to_decrypt(p3, c3, off, cap) >= 0) acq3++;
    }
    return 100.0*acq3/trials;
}

static int t_ab_vs_v1(void)
{
    const int TRIALS=80, CAP=12;
    /* p_bit/1000: 0 = clean ceiling; 55 ≈ the measured ~20% nibble BER (the operating point); 120 = a 2x
     * stress point (reported, not asserted). */
    const unsigned SWEEP[] = {0u, 55u, 120u};
    int fail=0;
    printf("  #133 late-entry under MI BER (join mid-call, acquire+decrypt within %d sf, n=%d):\n", CAP, TRIALS);
    for (unsigned s=0; s<sizeof(SWEEP)/sizeof(SWEEP[0]); s++){
        double r3 = v3_at_ber(SWEEP[s], TRIALS, CAP);
        printf("    p_bit=%4.1f%%:  v3=%5.1f%%\n", SWEEP[s]/10.0, r3);
        if (SWEEP[s] <= 55u && r3 < 95.0){   /* hard bar: v3 ABSOLUTE late-entry near-certain at operating BER */
            printf("      FAIL: v3 late-entry acquisition %.1f%% < 95%% at realistic BER\n", r3); fail=1;
        }
    }
    if (!fail) printf("  ok: v3 late-entry >=95%% up to the measured MI BER (the #133 scenario)\n");
    return fail;
}

/* ---- test 4: control — wrong seed locks the IV but decrypts to garbage ---------------------------- */
static int t_wrongseed(void)
{
    uint8_t plain[SUBN][9], ct[SUBN][9];
    seed_rng(0xC0FFEE04u);
    build_over(0x0BADF00Du, plain, ct);
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, WRONG_SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER);
    int ok=0, correct=0;
    for (int i=0;i<SUBN;i++){ uint8_t f[9]; memcpy(f,ct[i],9);
        if (aesfh_voice_rx_subframe(&rx,f)==AESFH_RX_OK){ ok++; if(info49_eq(f,plain[i])) correct++; } }
    /* the MI is key-independent, so it LOCKS, but the key is wrong so voice is garbage. */
    int fail = (rx.v3_locks==0) || (correct!=0);
    if (fail) printf("  FAIL control: v3_locks=%u correct=%d (expected locks>0, correct=0)\n", rx.v3_locks, correct);
    else printf("  ok control: wrong seed locked the IV (%u) but decrypted 0/%d voice frames — key gates decrypt\n", rx.v3_locks, ok);
    return fail;
}

/* ---- test 5: pure noise never locks (the 2-of-2 rejects Golay false positives) -------------------- */
static int t_noise(void)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER);
    seed_rng(0xC0FFEE05u);
    const int N = 20000;
    for (int i=0;i<N;i++){ uint8_t f[9]; for(int j=0;j<9;j++) f[j]=(uint8_t)xr(); aesfh_voice_rx_subframe(&rx,f); }
    if (rx.v3_locks!=0){ printf("  FAIL noise: v3 locked %u times on pure noise (2-of-2 not guarding)\n", rx.v3_locks); return 1; }
    printf("  ok noise: 0 locks across %d random sub-frames (2-of-2 advance-consistency holds)\n", N);
    return 0;
}

/* ---- test 6: PI ANCHOR — the PI carries IV_0, so the receiver knows superframe 0/1's MI nibbles
 * and finds the phase by matching them, instead of the ~2-superframe blind 2-of-2 head. The SCT may NOT
 * deliver the first voice burst (the first fed sub-frame is then sub 3), which breaks a "next sub-frame is
 * sub 0" anchor — so every case here also DROPS the first `skip` sub-frames:
 *  (a) right IV_0, skip 0/3/6 -> locks within PI_MATCH_N sub-frames at phase == skip, 0 wrong
 *  (b) WRONG IV_0             -> no unique match: gives up, blind acquire, 0 wrong
 *  (c) PI after sub-frames were fed -> ignored, 0 wrong
 *  (d) IV_0 = 0 (degenerate, repetitive nibbles) -> never a wrong lock
 *  (e) no PI -> the blind head the anchor removes ---------------------------------------------------- */
static void run_anchor(int skip, int anchor_at, uint32_t anchor_iv, const uint8_t plain[][9], const uint8_t ct[][9],
                       int *ok, int *wrong, aesfh_voice_rx *out)
{
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, SEED, SLOT); aesfh_voice_rx_set_sender(&rx, TALKER);
    *ok=*wrong=0;
    for (int i=skip;i<SUBN;i++){
        if (i-skip==anchor_at) aesfh_voice_rx_pi_anchor(&rx, anchor_iv);
        uint8_t f[9]; memcpy(f,ct[i],9);
        if (aesfh_voice_rx_subframe(&rx,f)==AESFH_RX_OK){ (*ok)++; if(!info49_eq(f,plain[i])) (*wrong)++; }
    }
    *out = rx;
}
static int t_pi_anchor(void)
{
    uint8_t plain[SUBN][9], ct[SUBN][9];
    const uint32_t IV0 = 0x00001000u;             /* role 0, over 1 — the shape of the measured failing overs */
    seed_rng(0xA11C0191u);
    build_over(IV0, plain, ct);
    int fail=0, ok, wrong; aesfh_voice_rx rx;

    for (int skip=0; skip<=6; skip+=3){
        run_anchor(skip, 0, IV0, plain, ct, &ok, &wrong, &rx);
        int head = (SUBN - skip) - ok;
        if (wrong || rx.pi_anchors != 1 || rx.v3_pi_phase != skip || head > (int)AESFH_V3_PI_MATCH_N){
            printf("  FAIL pi-anchor right (skip %d): ok=%d wrong=%d anchors=%u phase=%u head=%d\n",
                   skip, ok, wrong, rx.pi_anchors, rx.v3_pi_phase, head); fail=1;
        } else printf("  ok pi-anchor right, first %d sub-frames dropped: phase found = %u, head %d sub-frames, 0 wrong\n",
                      skip, rx.v3_pi_phase, head);
    }

    run_anchor(3, 0, IV0 ^ 0x00012000u, plain, ct, &ok, &wrong, &rx);
    if (wrong || rx.pi_anchors || !rx.v3_pi_gaveup || !rx.v3_locked){
        printf("  FAIL pi-anchor WRONG IV: wrong=%d anchors=%u gaveup=%u locked=%d\n", wrong, rx.pi_anchors, rx.v3_pi_gaveup, rx.v3_locked); fail=1;
    } else printf("  ok pi-anchor wrong IV: no unique phase, gave up, blind acquire at sub-frame %u, 0 wrong\n", rx.dbg_first_sync);

    run_anchor(3, 5, IV0, plain, ct, &ok, &wrong, &rx);
    if (rx.pi_anchors || wrong){
        printf("  FAIL pi-anchor LATE: anchors=%u wrong=%d\n", rx.pi_anchors, wrong); fail=1;
    } else printf("  ok pi-anchor late (after 5 sub-frames): ignored, blind acquire, 0 wrong\n");

    { uint8_t p0[SUBN][9], c0[SUBN][9]; seed_rng(0x0000D0D0u); build_over(0u, p0, c0);
      run_anchor(3, 0, 0u, p0, c0, &ok, &wrong, &rx);
      if (wrong){ printf("  FAIL pi-anchor IV_0=0: %d wrong frames\n", wrong); fail=1; }
      else printf("  ok pi-anchor IV_0=0 (degenerate): no wrong lock (anchors=%u gaveup=%u)\n", rx.pi_anchors, rx.v3_pi_gaveup); }

    run_anchor(3, -1, 0, plain, ct, &ok, &wrong, &rx);
    if (rx.dbg_first_sync <= AESFH_SUBFRAMES || wrong){
        printf("  FAIL no-PI baseline: first_sync=%u wrong=%d\n", rx.dbg_first_sync, wrong); fail=1;
    } else printf("  ok no-PI baseline: blind head %u sub-frames (what the anchor removes)\n", rx.dbg_first_sync);
    return fail;
}

int main(void)
{
    int fail=0;
    fail |= t_clean();
    fail |= t_freewheel();
    fail |= t_ab_vs_v1();
    fail |= t_wrongseed();
    fail |= t_noise();
    fail |= t_pi_anchor();
    printf(fail ? "test_voice_v3_e2e: FAIL\n"
                : "test_voice_v3_e2e: PASS — v3 advancing-IV voice path is sound (cold+mid-join+freewheel+A/B+control)\n");
    return fail;
}
