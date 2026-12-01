/* Host analyzer: classify why the head-of-call MI acquisition is slow. An offline tool for the v1 MI
 * word (aesfh_mi_encode), not part of the firmware image; several sections model the retired v1 receiver.
 * Input: the received byte-8 nibble stream (a receiver's nibble dump, one hex digit each), the call nonce
 * (PI MI), and the slot. Compares against the expected aesfh_mi_encode(sfc,...) stream to decide whether the
 * head-of-call windows fail from CORRUPTION (wrong nibble values, aligned) or SHIFT (delivery
 * gaps/fillers moving the window). Build: gcc nib_analyze.c mi.c golay24.c -o nib_analyze */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mi.h"

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: %s <nibhex|gen> <nonce_hex> [slot_dec] [gen_nframes]\n", argv[0]); return 1; }
    if (!strcmp(argv[1], "gen")) {   /* emit the expected clean nibble stream for self-test */
        uint32_t nc = (uint32_t)strtoul(argv[2], 0, 16);
        uint64_t sl = (argc > 3) ? strtoull(argv[3], 0, 10) : 0;
        int nf = (argc > 4) ? atoi(argv[4]) : 8;
        for (int s = 0; s < nf; s++) { uint8_t nib[18]; aesfh_mi_encode((uint16_t)s, nc, sl, nib);
            for (int q = 0; q < 18; q++) printf("%x", nib[q]); }
        printf("\n"); return 0;
    }
    const char *nh = argv[1];
    uint32_t nonce = (uint32_t)strtoul(argv[2], 0, 16);
    uint64_t slot  = (argc > 3) ? strtoull(argv[3], 0, 10) : 0;
    int n = (int)strlen(nh);
    uint8_t *R = malloc(n);
    for (int i = 0; i < n; i++) { char c = nh[i]; R[i] = (c <= '9') ? (c - '0') : ((c | 32) - 'a' + 10); }
    printf("received %d nibbles  nonce=%08x  slot=%llu\n", n, nonce, (unsigned long long)slot);

    int NS = n / 18 + 6;
    uint8_t *E = malloc(NS * 18);
    for (int s = 0; s < NS; s++) aesfh_mi_encode((uint16_t)s, nonce, slot, E + s * 18);

    /* A: sliding-window Golay decode of the RECEIVED stream — where do clean windows appear?
     * It also RECOVERS THE NONCE FROM THE AIR and tests it against the supplied one. This is the
     * check the v1 receiver's have_session fast path made (`got == want`), so the `nonce?` column
     * says whether that receiver WOULD have re-locked on that window. It separates a
     * third cause from the two this tool was built for: if the air's nonce differs from the PI-seeded
     * one, every window disagrees forever and the call is unrecoverable BY CONSTRUCTION — the blind
     * continuation path is unreachable once have_session is set, so a wrong seed is a dead call, not a
     * slow one. Reported as WRONG-SEED rather than SHIFT or CORRUPTION. */
    printf("\n== A: sliding-window decode (position i -> sfc/err) ==\n");
    int first_clean = -1, shown = 0, nonce_ok = 0, nonce_bad = 0;
    /* A SINGLE SIGHTING IS NOT EVIDENCE (the same lesson as the v2 beacon continuity check): a
     * MISALIGNED window decodes ~1/16 of the time, confidently, with a garbage payload — read the
     * nonce halves from one such window (i=1, err=4) and a self-generated clean stream reads as a
     * WRONG SEED. So vote: only windows that spent few corrections count, and each half is the
     * value most of them agree on. */
    #define NV 64
    uint32_t vv_lo[NV], vv_hi[NV], vv_sl[NV]; int vc_lo[NV] = {0}, vc_hi[NV] = {0};
    int nv_lo = 0, nv_hi = 0;
    for (int i = 0; i + 18 <= n; i++) {
        aesfh_mi_word w;
        if (aesfh_mi_decode(R + i, &w) == 0) {
            if (first_clean < 0) first_clean = i;
            uint32_t want = w.is_hi ? ((nonce >> 20) & 0xfffu) : (nonce & 0xfffffu);
            uint32_t got  = w.is_hi ? ((w.pay >> 8) & 0xfffu) : (w.pay & 0xfffffu);
            if (got == want) nonce_ok++; else nonce_bad++;
            if (w.errors <= 2) {                       /* vote (see above); noisy decodes don't count */
                if (w.is_hi) {
                    int f = -1; for (int v = 0; v < nv_hi; v++) if (vv_hi[v] == got) f = v;
                    if (f < 0 && nv_hi < NV) { f = nv_hi++; vv_hi[f] = got; vc_hi[f] = 0;
                                               vv_sl[f] = w.pay & 0xffu; }
                    if (f >= 0) vc_hi[f]++;
                } else {
                    int f = -1; for (int v = 0; v < nv_lo; v++) if (vv_lo[v] == got) f = v;
                    if (f < 0 && nv_lo < NV) { f = nv_lo++; vv_lo[f] = got; vc_lo[f] = 0; }
                    if (f >= 0) vc_lo[f]++;
                }
            }
            if (shown < 24) { printf("  i=%3d  sfc=%u is_hi=%u err=%d  pay=%05x nonce?%s  (i/18=%d, i%%18=%d)\n",
                                     i, w.sfc, w.is_hi, w.errors, w.pay,
                                     got == want ? "OK " : "NO ", i / 18, i % 18); shown++; }
        }
    }
    printf("  --> first clean decode at i=%d  (a 1:1 clean stream would decode at i=0,18,36,...)\n", first_clean);
    printf("  --> windows agreeing with the supplied nonce: %d  disagreeing: %d\n", nonce_ok, nonce_bad);
    int bl = -1, bh = -1;
    for (int v = 0; v < nv_lo; v++) if (bl < 0 || vc_lo[v] > vc_lo[bl]) bl = v;
    for (int v = 0; v < nv_hi; v++) if (bh < 0 || vc_hi[v] > vc_hi[bh]) bh = v;
    if (bl >= 0 && bh >= 0) {
        uint32_t air = (vv_hi[bh] << 20) | vv_lo[bl];
        printf("  --> NONCE RECOVERED FROM THE AIR: %08x  slot_lo=%u  (votes lo %d, hi %d)   "
               "supplied: %08x  -> %s\n", air, vv_sl[bh], vc_lo[bl], vc_hi[bh], nonce,
               air == nonce ? "AGREE" : "*** WRONG SEED: the air is not carrying the supplied nonce ***");
    } else {
        printf("  --> could not recover both nonce halves (lo votes %d, hi votes %d): too few clean "
               "windows to say what the air carried%s\n", nv_lo, nv_hi,
               (nonce_bad && !nonce_ok) ? ", and NO window agreed with the supplied nonce" : "");
    }

    /* B: direct 1:1 comparison R[i] vs E[i] (assumes delivery is 1:1 from sfc=0) */
    printf("\n== B: per-superframe nibble mismatch, R[i] vs expected E[i] (1:1 from sfc=0) ==\n");
    for (int s = 0; s * 18 + 18 <= n && s < 14; s++) {
        int mism = 0; for (int k = 0; k < 18; k++) if (R[s*18+k] != E[s*18+k]) mism++;
        printf("  sf %2d (i=%3d): %2d/18 mismatch vs sfc=%d\n", s, s*18, mism, s);
    }

    /* C: edit-distance alignment of R against the expected stream E.
     *    match=0, substitute=1 (corruption), insert-R=1 (a received nibble with no expected = filler/dup),
     *    delete-E=1 (an expected nibble not received = dropped frame). Backtrace, tally ops in the HEAD
     *    (first 6 superframes = 108 nibbles of E) vs the BODY. Insertions/deletions => SHIFT; subs => CORRUPT. */
    int m = n, k = (NS - 1) * 18; if (k > m + 200) k = m + 200;
    static int dp[520][720];
    for (int i = 0; i <= m; i++) dp[i][0] = i;
    for (int j = 0; j <= k; j++) dp[0][j] = j;
    for (int i = 1; i <= m; i++)
        for (int j = 1; j <= k; j++) {
            int sub = dp[i-1][j-1] + (R[i-1] != E[j-1]);
            int ins = dp[i-1][j] + 1;   /* skip R (received filler) */
            int del = dp[i][j-1] + 1;   /* skip E (dropped) */
            int best = sub < ins ? sub : ins; if (del < best) best = del;
            dp[i][j] = best;
        }
    /* backtrace */
    int i = m, j = k, headMatch=0, headSub=0, headIns=0, headDel=0, bodyMatch=0, bodySub=0, bodyIns=0, bodyDel=0;
    while (i > 0 || j > 0) {
        int head = (j <= 108);
        if (i > 0 && j > 0 && dp[i][j] == dp[i-1][j-1] + (R[i-1] != E[j-1])) {
            if (R[i-1] == E[j-1]) { if(head)headMatch++; else bodyMatch++; }
            else                  { if(head)headSub++;   else bodySub++;   }
            i--; j--;
        } else if (i > 0 && dp[i][j] == dp[i-1][j] + 1) { if(head)headIns++; else bodyIns++; i--; }
        else { if(head)headDel++; else bodyDel++; j--; }
    }
    printf("\n== C: edit-alignment R vs expected ==\n");
    printf("  HEAD (expected sfc 0..5, 108 nib): match=%d  substitute=%d  insert(filler)=%d  delete(dropped)=%d\n",
           headMatch, headSub, headIns, headDel);
    printf("  BODY (rest):                         match=%d  substitute=%d  insert(filler)=%d  delete(dropped)=%d\n",
           bodyMatch, bodySub, bodyIns, bodyDel);
    printf("\n  VERDICT: head insert+delete=%d (SHIFT/gaps)   head substitute=%d (CORRUPTION)\n",
           headIns + headDel, headSub);

    /* D: per-RECEIVED-window (by time into the call) breakdown. The head-cadence instrument shows the
     * delivery has ~no net inserts, so at the correct alignment each received nibble is a REAL nibble that
     * either matches E (clean) or mismatches (byte-8 BER). A high SUB% in the early windows dropping to ~0
     * later = the demod-settling BER signature. A high INSERT% instead = delivery fillers. */
    printf("\n== D: per-received-window match/sub/insert (window=18 nib ~ 0.36 s) ==\n");
    printf("  win  t~ms    match sub ins   SUB%%(=byte-8 BER)\n");
    #define RW 80
    int rw_m[RW]={0}, rw_s[RW]={0}, rw_i[RW]={0};
    { int a = m, b = k;
      while (a > 0 || b > 0) {
        if (a > 0 && b > 0 && dp[a][b] == dp[a-1][b-1] + (R[a-1] != E[b-1])) {
            int w = (a-1)/18; if (w < RW) { if (R[a-1] == E[b-1]) rw_m[w]++; else rw_s[w]++; }
            a--; b--;
        } else if (a > 0 && dp[a][b] == dp[a-1][b] + 1) { int w = (a-1)/18; if (w < RW) rw_i[w]++; a--; }
        else b--;
      }
    }
    for (int w = 0; w*18 < m && w < RW; w++) {
        int tot = rw_m[w] + rw_s[w] + rw_i[w];
        printf("  %2d  %5d     %3d  %2d  %2d      %3d%%\n",
               w, w*18*20, rw_m[w], rw_s[w], rw_i[w], tot ? (100*rw_s[w]/tot) : 0);
    }

    /* E: IS THE STREAM A 1:1 COPY OF THE TX's MI SEQUENCE AT ALL?
     * Sections A-D all presuppose that it is (they look for the phase, the fillers, or the BER at a
     * given phase). A never-aligned call needs the prior question answered: does ANY 1:1 alignment of
     * this stream against the transmitted MI sequence match better than chance? The receiver's own
     * counters cannot say — the emit gate and confirm() only ever test the phase they believe in.
     * A nibble is 4 bits, so a stream bearing no relation to ours matches ~1/16 = 6%; a real stream
     * seen through channel noise matches (1 - byte-8 BER), measured elsewhere at ~80%. The two are
     * far apart, so one scan over the absolute start index a0 settles it — and the winning a0 IS the
     * phase the trust anchor should have committed: a0/18 = sfc, a0%18 = sub of the first delivered
     * sub-frame, which is exactly (rxtrustsfc, rxtrustoff). */
    printf("\n== E: best 1:1 alignment of the WHOLE stream (a0 = absolute sub-frame index of R[0]) ==\n");
    int bestA = -1, bestM = -1, secondM = -1;
    for (int a0 = 0; a0 < NS * 18 - n && a0 < 720; a0++) {
        int mt = 0;
        for (int t = 0; t < n; t++) if (R[t] == E[a0 + t]) mt++;
        if (mt > bestM) { secondM = bestM; bestM = mt; bestA = a0; }
        else if (mt > secondM) secondM = mt;
    }
    if (bestA >= 0) {
        printf("  best a0=%d -> first delivered sub-frame is (sfc=%d, sub=%d): %d/%d nibbles match (%.1f%%)\n",
               bestA, bestA / 18, bestA % 18, bestM, n, 100.0 * bestM / n);
        printf("  runner-up alignment: %d/%d (%.1f%%)   chance level 1/16 = 6.3%%\n",
               secondM, n, 100.0 * secondM / n);
        printf("  VERDICT: %s\n", (100.0 * bestM / n >= 40.0)
               ? "the stream IS our MI sequence, 1:1 — a phase exists and the receiver failed to find it"
               : "NO whole-stream 1:1 alignment — but see F: a stream that SLIPS fails this test too");
    }

    /* F: PER-WINDOW ALIGNMENT — because §E is the wrong test for a stream that SLIPS.
     * §E fits ONE offset to the whole call, so a stream that starts aligned and then shifts by a record
     * fails it exactly like a stream that never carried the MI at all. That is not a distinction the
     * receiver's counters can make either, and it is the difference between "the channel is dead" (not
     * ours) and "our record stream lost 1:1" (ours). Independently, raw_mi_probe on one bad call's head
     * records found the MI at byte 8 at 50 % vs a 25 % floor, i.e. the head IS aligned — so the global
     * test measures the wrong thing for such a call.
     * Fit each 18-nibble window on its own and print the offset it wants. A locked stream holds one
     * offset; a slip shows as a STEP, and the step SIZE names the mechanism (±3 = one CHAN_D record
     * dropped or duplicated, ±18 = a whole superframe, anything else = something new). */
    printf("\n== F: per-window best alignment (offset held = locked; a STEP = a slip, size names it) ==\n");
    printf("  win  t~ms   best_off  match/18   step   note\n");
    int prev_off = -9999, steps = 0, locked_w = 0, nw = 0;
    for (int w = 0; (w + 1) * 18 <= n; w++) {
        const uint8_t *W = R + w * 18;
        int bo = -1, bmm = -1;
        for (int a0 = 0; a0 + 18 <= (NS - 1) * 18; a0++) {
            int mm = 0;
            for (int t = 0; t < 18; t++) if (W[t] == E[a0 + t]) mm++;
            if (mm > bmm) { bmm = mm; bo = a0; }
        }
        int off = bo - w * 18;                 /* the offset this window wants, de-trended */
        int step = (prev_off == -9999) ? 0 : (off - prev_off);
        nw++;
        if (bmm >= 12) locked_w++;             /* 12/18 with 4-bit symbols is far above chance */
        if (step) steps++;
        printf("  %3d %5d   %8d   %3d/18   %+5d   %s%s\n", w, w * 18 * 20, off, bmm, step,
               bmm >= 12 ? "aligned" : (bmm >= 8 ? "weak   " : "noise  "),
               (step && prev_off != -9999)
                   ? ((step % 3 == 0 && step % 18 != 0) ? "  <- STEP: multiple of 3 = record drop/dup"
                                                       : "  <- STEP")
                   : "");
        prev_off = off;
    }
    printf("\n  %d/%d windows aligned (>=12/18); %d offset step(s)\n", locked_w, nw, steps);
    printf("  VERDICT: %s\n", (locked_w * 2 >= nw)
           ? (steps ? "our MI IS in this stream but the 1:1 correspondence SLIPS — count the steps above"
                    : "aligned and stable throughout")
           : "few windows align even individually — the loss is not just a slip");

    /* G: SIMULATE THE (v1) EMIT GATE. With zero head-of-call loss (`muted == post` on every call), 100 %
     * of the remaining muting happens inside this gate:
     *     match                          -> emit, miss_run = 0
     *     mismatch, ++miss_run <= N      -> emit as a comfort frame
     *     else                           -> MUTE
     * (miss_run resets ONLY on a match, so it climbs through a long run.) The received
     * nibbles are exactly what the gate sees, so replaying them at the true alignment reproduces the
     * firmware's decision frame by frame, and sweeping N predicts what a comfort_run change would recover
     * WITHOUT a bench run. Also prints the run-length histogram, which says WHY: a wall of length-1..3 runs
     * means N=3 is already near the ceiling; mass at 4..18 means it is leaving voice muted.
     * Warning — WHAT THIS CANNOT SAY: whether emitting those frames is SAFE. A mismatch on a CORRECT phase is
     * channel BER and the voice is right; on a WRONG phase it is garbage. This replay assumes the best
     * alignment IS the phase, which §F must confirm first (aligned windows >= half). */
    printf("\n== G: emit-gate replay at a0=%d (predicts a comfort_run change, no bench needed) ==\n", bestA);
    if (bestA >= 0 && 100.0 * bestM / n >= 40.0) {
        int runs[64] = {0}, cur = 0, mism = 0;
        for (int t = 0; t < n; t++) {
            if (R[t] == E[bestA + t]) { if (cur) { runs[cur < 63 ? cur : 63]++; cur = 0; } }
            else { cur++; mism++; }
        }
        if (cur) runs[cur < 63 ? cur : 63]++;
        printf("  mismatched nibbles: %d/%d (%.0f%% = the byte-8 error rate)\n", mism, n, 100.0*mism/n);
        printf("  mismatch run lengths:");
        for (int L = 1; L <= 24; L++) if (runs[L]) printf(" %dx%d", runs[L], L);
        int tail = 0; for (int L = 25; L < 64; L++) tail += runs[L];
        if (tail) printf("  (+%d run(s) >24)", tail);
        printf("\n\n  comfort_run   emitted   muted   muted%%\n");
        for (int N = 0; N <= 20; N++) {
            if (N > 4 && N < 9 && N != 6) continue;          /* keep the table short but cover the knee */
            int emit = 0, mute = 0, miss = 0;
            for (int t = 0; t < n; t++) {
                if (R[t] == E[bestA + t]) { emit++; miss = 0; }
                else if (N && ++miss <= N) emit++;
                else mute++;
            }
            printf("  %s%-11d %7d %7d %6.0f%%%s\n", N == 3 ? "*" : " ", N, emit, mute,
                   100.0 * mute / n, N == 3 ? "   <- SHIPPED" : "");
        }
        printf("\n  (* = the shipped value. The gap between its `muted` and the N=20 row is the voice a\n"
               "   higher comfort_run would recover; if that gap is small, the gate is NOT the lever and\n"
               "   the byte-8 error rate itself is.)\n");
    } else {
        printf("  skipped: no trustworthy alignment, so a replay would score against the wrong stream\n");
    }

    /* H: IS A LONG MISMATCH RUN A PHASE SLIP OR CHANNEL CORRUPTION? This is THE question
     * the comfort_run sweep in G cannot answer, and it decides whether raising comfort_run recovers voice or
     * emits garbage:
     *   - phase RIGHT, nibbles corrupted -> crypt49 used the correct index, so THE VOICE IS CORRECT and
     *     emitting is right (that is the whole comfort-substitution argument).
     *   - phase WRONG (slipped) -> crypt49 used the wrong index, the audio is garbage, and MUTING is right.
     * The two are distinguishable offline: take the run's own nibbles and look for the offset at which they
     * DO match the expected stream. Matching at a shifted offset means the phase slipped by that much;
     * matching nowhere means the nibbles were corrupted while the phase held.
     * WHY IT MATTERS: at a 29 % independent error rate a run of 14 has probability ~1e-8, so the long runs
     * are NOT the same process as the 53 isolated singles — they are structural, and G's table would happily
     * "recover" them into audible garbage. */
    printf("\n== H: are the long mismatch runs SLIPS or CORRUPTION? ==\n");
    if (bestA >= 0 && 100.0 * bestM / n >= 40.0) {
        int cur = 0, start = 0, nlong = 0, nslip = 0, ncorrupt = 0;
        printf("  run  at_nib  len  best_shift  match_at_shift   verdict\n");
        for (int t = 0; t <= n; t++) {
            int mismatch = (t < n) && (R[t] != E[bestA + t]);
            if (mismatch) { if (!cur) start = t; cur++; continue; }
            if (cur >= 4) {                                   /* only runs the gate actually mutes */
                int bs = 0, bm = -1;
                for (int sh = -36; sh <= 36; sh++) {
                    if (bestA + start + sh < 0) continue;
                    int m2 = 0;
                    for (int k = 0; k < cur; k++)
                        if (bestA + start + sh + k < (NS - 1) * 18 &&
                            R[start + k] == E[bestA + start + sh + k]) m2++;
                    if (m2 > bm) { bm = m2; bs = sh; }
                }
                /* a slip must explain MOST of the run at a NON-zero shift; otherwise it is corruption */
                int slip = (bs != 0) && (bm * 4 >= cur * 3);
                if (slip) nslip++; else ncorrupt++;
                nlong++;
                printf("  %3d  %6d  %3d  %+10d  %8d/%-3d      %s\n", nlong, start, cur, bs, bm, cur,
                       slip ? "SLIP (muting is RIGHT — voice would be garbage)"
                            : "corruption (phase held — voice is CORRECT, muting loses it)");
            }
            cur = 0;
        }
        if (!nlong) printf("  (no run >=4 — the gate muted nothing at this comfort_run)\n");
        else {
            printf("\n  %d long run(s): %d SLIP, %d corruption\n", nlong, nslip, ncorrupt);
            if (ncorrupt > nslip)
                printf("  VERDICT: mostly NOT-A-SLIP — the phase held. ⚠ THAT DOES NOT MEAN THE VOICE IS\n"
                       "           GOOD: the comfort argument (\"byte 8 is untouched by crypt49, so a\n"
                       "           mismatch is harmless\") assumes the byte-8 error is ISOLATED to byte 8.\n"
                       "           A demod burst error corrupts the WHOLE 27-byte record, so a mismatched\n"
                       "           nibble is then a SYMPTOM that this frame's voice bytes are bad too — and\n"
                       "           muting is correct. Read the `at_nib` column: runs bunched at the START\n"
                       "           and END of the call are demod transient and end-of-call filler, not the\n"
                       "           isolated BER comfort was designed for.\n");
            else if (nslip > ncorrupt)
                printf("  VERDICT: mostly SLIPS => a higher comfort_run would emit GARBAGE. Do not raise it;\n"
                       "           fix why the phase slips (each slip is one of §F's offset steps).\n");
            else
                printf("  VERDICT: mixed — a blunt comfort_run cannot separate them. The gate needs the\n"
                       "           superframe Golay confirm as its authority, not a consecutive-miss count.\n");
        }
    } else {
        printf("  skipped: no trustworthy alignment\n");
    }
    return 0;
}
