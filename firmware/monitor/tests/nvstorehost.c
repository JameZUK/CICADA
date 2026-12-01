/* nvstorehost.c — host proof of nvstore.h + nvregion.h: the NAND settings store keeps every committed object across a
 * power cut at every chip operation, on a region that starts erased, foreign (blocks another firmware wrote), or with
 * bad / worn blocks — and it never touches a block outside the region, never programs a page twice, never erases a bad
 * block. Mutants in the Makefile (NVSTORE_MUTS, NVREGION_MUTS, NVSEAL_FAULT_*) must fail it. Built with ASan + UBSan: a
 * scan of hostile bytes must not crash. Run from firmware/monitor (the corpus path is relative to it).
 *
 * Checks
 *   T1  nv_crc32 is CRC-32/ISO-HDLC (= the firmware's dfu_crc32): "123456789" -> 0xCBF43926.
 *   T2  the region table: exactly the two approved regions, inside the chip, clear of block 0, the cal / identity
 *       blocks 376..383 and the substitute pool 384..511; an unknown JEDEC id is refused; nv_block_allowed's edges.
 *   T3  power cut at every operation of a workload (puts of 13 objects, deletions, reboots, >= 3 compactions), on four
 *       starting regions; after each cut + reboot: untouched objects read exactly their committed value, the interrupted one
 *       reads old or new, and 150 more puts (more compactions) all land and read back, again after a reboot.
 *   T4  worn blocks (programs/erases fail with the power on, some silently): the store moves on, loses nothing committed.
 *   T5  the corpus (testdata/nvcorpus.bin.zst, written by tools/gen_nvcorpus.py: 41 synthetic blocks in two images that
 *       model what the stock firmware leaves in the NAND — bad-block table, codeplug pairs in every marker state, recorder
 *       index/header, ten-0x55 blocks, the erased ring, bad blocks): no false bank, no false object; then the store
 *       claims the region and works, and never erases a bad block.
 *   T6  fuzz: bit flips in a populated region; every object a scan returns is a value that was really committed for it.
 *   T7  a page whose bytes are intact but whose load is flagged uncorrectable is not trusted (the older value is read).
 *   T8  a hostile entry — our mark, a valid CRC, len 600 — is refused.
 *   T9  a page that rots after the scan does not block compaction; every other object survives.
 *   T10 a program the chip calls successful but that landed wrong (header, then entry) is caught by the read-back.
 *   T11 the seal the root seed's record is stored in (nvseal.h).
 * T4 makes EVERY bank wear (1 op in 40..120 fails, half as many silently) and reboots every 40 puts, so a worn bank is
 * active again and an append fails in place — the path a retry must never take back to the same page.
 * Every test also asserts: g_sim_dblprog == 0, g_sim_bad_erased == 0, g_sim_outside == 0. */
#define _POSIX_C_SOURCE 200809L   /* popen: the corpus is read through `zstd -dc` */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t nv_crc32(const uint8_t *d, uint32_t n){   /* the firmware's dfu_crc32: table-free reflected CRC-32 */
    uint32_t c = 0xFFFFFFFFu;
    for(uint32_t i = 0; i < n; i++){ c ^= d[i]; for(int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1u))); }
    return ~c;
}
#ifndef NVSTORE_SRC
#define NVSTORE_SRC "nvstore.h"
#endif
#include NVSTORE_SRC
#include "nandsim.h"
#include "nvseal.h"                                       /* T11: the seal the firmware stores the root seed's record in */
#define NVOBJ_T 1u                                        /* T11's object id (the radio record's, nvobj.h NVO_RC) */

static int g_fail = 0;
#define CHECK(c, ...) do{ if(!(c)){ printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); g_fail = 1; if(getenv("NV_FAILFAST")) exit(1); } }while(0)

/* ── the binding: bank -> physical block through the ONE region table, as the firmware's ─────────────────────────── */
static const nv_region_t *g_rg;
static long g_sim_outside = 0;
static int bank_ok(uint32_t b){ if(!nv_block_allowed(g_rg, (uint32_t)g_rg->first + b) || b >= SIM_BLOCKS){ g_sim_outside++; return 0; } return 1; }
static int io_read(void *c, uint32_t b, uint32_t p, uint32_t off, uint8_t *dst, uint32_t n){ (void)c; if(!bank_ok(b)){ memset(dst, 0, n); return 0x20; } return sim_read(b, p, off, dst, n); }
static int io_erased(void *c, uint32_t b, uint32_t p){ (void)c; return bank_ok(b) && sim_erased(b, p); }
static int io_program(void *c, uint32_t b, uint32_t p, const uint8_t *s, uint32_t n){ (void)c; return bank_ok(b) && sim_program(b, p, s, n); }
static int io_erase(void *c, uint32_t b){ (void)c; return bank_ok(b) && sim_erase(b); }
/* the firmware's rule: a block whose every byte reads 0x00 is factory-bad (datasheet 6.6; the backup's bad_marked) */
static int io_isbad(void *c, uint32_t b){
    (void)c; if(!bank_ok(b)) return 1;
    for(uint32_t p = 0; p < NV_PPB; p++) for(uint32_t i = 0; i < NV_PAGE; i++) if(g_sim[b].data[p][i]) return 0;
    return 1;
}
static nv_io g_io = { io_read, io_erased, io_program, io_erase, io_isbad, 4u, 0 };
static nv_state g_st;

/* ── the reference model ──────────────────────────────────────────────────────────────────────────────────────────── */
#define NIDS 13u
typedef struct { int have; uint8_t ver; uint32_t len; uint8_t d[NV_MAX]; } ref_t;
static ref_t g_ref[NV_NOBJ];
#define HIST 4096
static uint32_t g_hist[NV_NOBJ][HIST]; static uint32_t g_nhist[NV_NOBJ];   /* crc of every value ever committed */
static uint32_t val_key(uint8_t ver, const uint8_t *d, uint32_t len){
    uint8_t t[NV_MAX + 1]; t[0] = ver; memcpy(t + 1, d, len); return nv_crc32(t, len + 1) ^ (len * 0x9E3779B9u);
}
static void hist_add(uint32_t id, const ref_t *r){ if(r->have && g_nhist[id] < HIST) g_hist[id][g_nhist[id]++] = val_key(r->ver, r->d, r->len); }
static void ref_reset(void){ memset(g_ref, 0, sizeof g_ref); memset(g_nhist, 0, sizeof g_nhist); }
static void val_rand(ref_t *r){
    r->have = 1; r->ver = (uint8_t)(1u + sim_rnd() % 4u);
    r->len = 1u + sim_rnd() % NV_MAX; if(sim_rnd() % 4u == 0u) r->len = 1u + sim_rnd() % 64u;
    for(uint32_t i = 0; i < r->len; i++) r->d[i] = (uint8_t)sim_rnd();
}
/* what the store holds for id now: 1 = equals r */
static int store_is(uint32_t id, const ref_t *r){
    uint8_t buf[NV_MAX], ver = 0;
    int n = nv_get(&g_io, &g_st, id, &ver, buf, NV_MAX);
    if(!r->have) return n < 0;
    return n == (int)r->len && ver == r->ver && memcmp(buf, r->d, r->len) == 0;
}
static int all_match(int skip, const char *what){
    int bad = 0;
    for(uint32_t id = 0; id < NV_NOBJ; id++){
        if((int)id == skip) continue;
        if(!store_is(id, &g_ref[id])){ bad++; if(bad < 4) printf("  [%s] object %u wrong (have=%d)\n", what, id, g_ref[id].have); }
    }
    return bad == 0;
}
static void reboot(void){ nandsim_power_on(); nv_scan(&g_io, &g_st); }

/* one put through the reference: commit on success; on failure the object must read old or new (then adopt it) */
static int ref_put(uint32_t id, const ref_t *nw){
    ref_t old = g_ref[id];
    int ok = nv_put(&g_io, &g_st, id, nw->ver, nw->have ? nw->d : 0, nw->have ? nw->len : 0u);
    if(g_sim_dead) return -1;                                         /* power cut: the caller reboots and judges */
    if(ok){ g_ref[id] = *nw; hist_add(id, nw); return 1; }
    if(store_is(id, nw)){ g_ref[id] = *nw; hist_add(id, nw); }
    else CHECK(store_is(id, &old), "a failed put (power on) left object %u neither old nor new", id);
    return 0;
}

/* scenario: the region's starting contents */
enum { SC_ERASED, SC_FOREIGN, SC_ONEBAD, SC_POPULATED, SC_N };
static void scenario(int sc, uint32_t seed){
    g_sim_rng = seed * 2654435761u + 1u;
    for(uint32_t b = 0; b < SIM_BLOCKS; b++) nandsim_blank(b);
    if(sc == SC_FOREIGN) for(uint32_t b = 1; b < 3; b++){ for(uint32_t p = 0; p < NV_PPB; p++) for(uint32_t i = 0; i < NV_PAGE; i++) g_sim[b].data[p][i] = (uint8_t)sim_rnd(); g_sim[b].flag[3] = 1; }
    if(sc == SC_ONEBAD) nandsim_mark_bad(2);
    nandsim_power_on(); ref_reset(); nv_scan(&g_io, &g_st);
    if(sc == SC_POPULATED){
        for(int i = 0; i < 90; i++){ ref_t v; val_rand(&v); ref_put(sim_rnd() % NIDS, &v); }
        reboot();
    }
}
/* the workload under test: 80 random puts / deletes / reboots (crosses >= 1 compaction from SC_POPULATED) */
static long workload(uint32_t seed, long cut, int *pend_id, ref_t *pend_old, ref_t *pend_new){
    g_sim_rng = seed | 1u;                                            /* the same operation sequence for every cut point */
    g_sim_cut = cut; g_sim_ops = 0;
    for(int i = 0; i < 80; i++){
        const uint32_t id = sim_rnd() % NIDS;
        ref_t v; if(sim_rnd() % 16u == 0u) memset(&v, 0, sizeof v); else val_rand(&v);
        if(sim_rnd() % 25u == 0u) nv_scan(&g_io, &g_st);             /* a reboot mid-workload (reads only: no tick) */
        *pend_id = (int)id; *pend_old = g_ref[id]; *pend_new = v;
        if(ref_put(id, &v) < 0) return g_sim_ops;
    }
    *pend_id = -1;
    return g_sim_ops;
}
static void t_cuts(void){
    long runs = 0, cut_hit = 0; uint32_t comp_min = 0xFFFFFFFFu;
    for(int sc = 0; sc < SC_N; sc++){
        for(uint32_t seed = 1; seed <= 3; seed++){
            int pid; ref_t po, pn;
            scenario(sc, seed);
            const uint32_t w0 = g_st.compactions;
            long total = workload(seed * 7919u, -1, &pid, &po, &pn);
            CHECK(total > 50, "sc %d: the workload performed only %ld chip operations", sc, total);
            /* the cut points must fall inside a compaction as well as plain appends: the workload itself compacts */
            CHECK(g_st.compactions - w0 >= 1u, "sc %d seed %u: the workload never compacted (cuts would miss compaction)", sc, seed);
            for(long cut = 0; cut <= total; cut++){
                scenario(sc, seed);
                workload(seed * 7919u, cut, &pid, &po, &pn);
                runs++;
                const int was_cut = g_sim_dead;
                reboot();
                if(was_cut){
                    cut_hit++;
                    if(!all_match(pid, "after cut")) { CHECK(0, "sc %d seed %u cut %ld: an untouched object changed", sc, seed, cut); return; }
                    if(pid >= 0){
                        const int is_old = store_is((uint32_t)pid, &po), is_new = store_is((uint32_t)pid, &pn);
                        CHECK(is_old || is_new, "sc %d seed %u cut %ld: object %d is neither old nor new", sc, seed, cut, pid);
                        if(is_new){ g_ref[pid] = pn; hist_add((uint32_t)pid, &pn); }
                    }
                }
                const uint32_t c0 = g_st.compactions;
                for(int i = 0; i < 150; i++){                 /* the store stays usable: more compactions, no failures */
                    const uint32_t id = sim_rnd() % NIDS; ref_t v; val_rand(&v);
                    int ok = ref_put(id, &v);
                    if(ok != 1){ CHECK(0, "sc %d seed %u cut %ld: put %d after the reboot failed", sc, seed, cut, i); return; }
                }
                if(g_st.compactions - c0 < comp_min) comp_min = g_st.compactions - c0;
                reboot();
                if(!all_match(-1, "final")){ CHECK(0, "sc %d seed %u cut %ld: the final state does not match", sc, seed, cut); return; }
                if(g_sim_dblprog || g_sim_bad_erased || g_sim_outside){ CHECK(0, "sc %d cut %ld: dblprog=%d bad_erased=%d outside=%ld", sc, cut, g_sim_dblprog, g_sim_bad_erased, g_sim_outside); return; }
            }
        }
    }
    CHECK(cut_hit > 1000, "only %ld cut points exercised", cut_hit);
    CHECK(comp_min >= 2u, "an after-cut workload compacted fewer than twice (min %u)", comp_min);
    printf("T3 power cuts: %ld runs, %ld cut points (each workload crosses a compaction), >= %u compactions after every reboot — every committed object kept\n", runs, cut_hit, comp_min);
}
/* T4 every bank wears (programs / erases fail with the power on, some silently), and the radio reboots every 40 puts —
 * a reboot forgets which banks failed, so a worn bank becomes ACTIVE again and an append fails IN PLACE (the path a retry
 * must never take back to the same page). */
static void t_worn(void){
    int fails = 0, puts = 0;
    for(uint32_t seed = 1; seed <= 20; seed++){
        scenario(SC_ERASED, seed);
        g_sim[0].weak = 40; g_sim[1].weak = 60; g_sim[2].weak = 80; g_sim[3].weak = 120;   /* 1 op in N fails, 1 in 2N silently */
        for(int i = 0; i < 600; i++){
            ref_t v; val_rand(&v); puts++; if(ref_put(sim_rnd() % NIDS, &v) != 1) fails++;
            if(i % 40 == 39){ reboot(); CHECK(all_match(-1, "worn reboot"), "worn seed %u put %d: lost a committed object", seed, i); }
        }
        reboot();
        CHECK(all_match(-1, "worn"), "worn seed %u: lost a committed object", seed);
    }
    CHECK(fails > 0 && fails < puts / 2, "worn: %d of %d puts failed (the wear model never bit, or nothing lands)", fails, puts);
    CHECK(!g_sim_dblprog && !g_sim_bad_erased && !g_sim_outside, "worn: dblprog=%d bad_erased=%d outside=%ld", g_sim_dblprog, g_sim_bad_erased, g_sim_outside);
    printf("T4 worn blocks: 20 seeds x 600 puts, every bank wearing, reboot every 40 — %d failed puts, nothing committed lost\n", fails);
}

/* ── T5 the foreign-block corpus ──────────────────────────────────────────────────────────────────────────────────── */
static uint8_t *g_corp; static uint32_t g_ncorp; static uint32_t g_corp_blk[64]; static char g_corp_id[64][5];
static int corpus_load(const char *path){
    char cmd[512]; snprintf(cmd, sizeof cmd, "zstd -dc '%s'", path);
    FILE *f = popen(cmd, "r"); if(!f) return 0;
    static uint8_t hdr[12]; if(fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "NVCORPUS", 8)){ pclose(f); return 0; }
    g_ncorp = nv_get32(hdr + 8); if(g_ncorp > 64){ pclose(f); return 0; }
    g_corp = malloc((size_t)g_ncorp * NV_PPB * NV_PAGE);
    for(uint32_t i = 0; i < g_ncorp; i++){
        uint8_t h[8]; if(fread(h, 1, 8, f) != 8){ pclose(f); return 0; }
        memcpy(g_corp_id[i], h, 4); g_corp_id[i][4] = 0; g_corp_blk[i] = nv_get32(h + 4);
        if(fread(g_corp + (size_t)i * NV_PPB * NV_PAGE, 1, (size_t)NV_PPB * NV_PAGE, f) != (size_t)NV_PPB * NV_PAGE){ pclose(f); return 0; }
    }
    return pclose(f) == 0;
}
static void t_corpus(void){
    CHECK(corpus_load("tests/testdata/nvcorpus.bin.zst"), "the corpus did not load (zstd, tests/testdata/nvcorpus.bin.zst)");
    if(!g_corp) return;
    uint32_t windows = 0, badseen = 0;
    for(uint32_t w = 0; w + SIM_BLOCKS <= g_ncorp; w++){
        for(uint32_t b = 0; b < SIM_BLOCKS; b++){
            nandsim_blank(b);
            memcpy(g_sim[b].data, g_corp + (size_t)(w + b) * NV_PPB * NV_PAGE, (size_t)NV_PPB * NV_PAGE);
            int zero = 1; for(uint32_t i = 0; zero && i < NV_PPB * NV_PAGE; i++) zero = g_sim[b].data[i / NV_PAGE][i % NV_PAGE] == 0;
            if(zero){ g_sim[b].bad = 1; memset(g_sim[b].flag, 1, NV_PPB); badseen++; }
        }
        nandsim_power_on(); ref_reset(); nv_scan(&g_io, &g_st);
        CHECK(g_st.active < 0, "corpus window %u (%s blk %u..): a stock block was taken for our bank", w, g_corp_id[w], g_corp_blk[w]);
        for(uint32_t id = 0; id < NV_NOBJ; id++){ uint8_t t[NV_MAX]; CHECK(nv_get(&g_io, &g_st, id, 0, t, NV_MAX) < 0, "corpus window %u: object %u read from stock bytes", w, id); }
        for(int i = 0; i < 120; i++){ ref_t v; val_rand(&v); CHECK(ref_put(sim_rnd() % NIDS, &v) == 1, "corpus window %u: the claim failed at put %d", w, i); }
        reboot();
        CHECK(all_match(-1, "corpus"), "corpus window %u: the claimed store lost an object", w);
        windows++;
    }
    CHECK(badseen > 0, "the corpus exercised no bad block");
    CHECK(!g_sim_dblprog && !g_sim_bad_erased && !g_sim_outside, "corpus: dblprog=%d bad_erased=%d outside=%ld", g_sim_dblprog, g_sim_bad_erased, g_sim_outside);
    printf("T5 corpus: %u blocks of both images, %u windows (%u bad-block placements) — no false bank or object; claimed and used\n", g_ncorp, windows, badseen);
}

/* ── T6 fuzz ──────────────────────────────────────────────────────────────────────────────────────────────────────── */
static sim_blk g_snap[SIM_BLOCKS];
static void t_fuzz(void){
    scenario(SC_ERASED, 99u);
    for(int i = 0; i < 300; i++){ ref_t v; val_rand(&v); ref_put(sim_rnd() % NIDS, &v); }
    memcpy(g_snap, g_sim, sizeof g_snap);
    uint32_t returned = 0, iters = 3000;
    for(uint32_t it = 0; it < iters; it++){
        memcpy(g_sim, g_snap, sizeof g_sim);
        const uint32_t flips = 1u + sim_rnd() % 8u;
        for(uint32_t f = 0; f < flips; f++){
            const uint32_t b = sim_rnd() % SIM_BLOCKS, p = (sim_rnd() % 4u == 0u) ? 0u : sim_rnd() % NV_PPB;
            const uint32_t off = (sim_rnd() % 2u) ? sim_rnd() % 24u : sim_rnd() % NV_ENT_BYTES;
            g_sim[b].data[p][off] ^= (uint8_t)(1u << (sim_rnd() % 8u));
        }
        nandsim_power_on(); nv_scan(&g_io, &g_st);
        for(uint32_t id = 0; id < NV_NOBJ; id++){
            uint8_t buf[NV_MAX], ver = 0; int n = nv_get(&g_io, &g_st, id, &ver, buf, NV_MAX);
            if(n < 0) continue;
            returned++;
            const uint32_t k = val_key(ver, buf, (uint32_t)n); int known = 0;
            for(uint32_t h = 0; h < g_nhist[id] && !known; h++) known = g_hist[id][h] == k;
            CHECK(known, "fuzz %u: object %u returned a value never committed", it, id);
            if(!known) return;
        }
    }
    CHECK(returned > iters, "fuzz: the corrupted stores returned almost nothing (%u)", returned);
    printf("T6 fuzz: %u corrupted regions, %u objects returned — every one a value that was committed\n", iters, returned);
}

/* T7 a page whose bytes are intact but whose load is flagged uncorrectable is NOT trusted: the older value surfaces */
static void t_flagged(void){
    scenario(SC_ERASED, 7u);
    ref_t v1, v2; val_rand(&v1); val_rand(&v2);
    CHECK(ref_put(0, &v1) == 1 && ref_put(0, &v2) == 1, "T7 setup");
    g_sim[(uint32_t)g_st.active].flag[g_st.pg[0]] = 1;
    reboot();
    CHECK(store_is(0, &v1), "T7: an ECC-flagged entry was trusted (status ignored)");
    printf("T7 a flagged entry is not trusted: the previous committed value is read\n");
}
/* T8 a hostile entry — our mark, a VALID CRC, but len 600 > NV_MAX — is refused; the previous value surfaces */
static void t_hostile(void){
    scenario(SC_ERASED, 8u);
    ref_t v1; val_rand(&v1);
    CHECK(ref_put(0, &v1) == 1, "T8 setup");
    uint8_t e[NV_ENT_BYTES];
    nv_put32(e, ((uint32_t)NV_ENT_MARK << 16) | (0u << 8) | 1u); nv_put32(e + 4, 600u);
    for(uint32_t i = 0; i < NV_MAX; i++) e[8u + i] = (uint8_t)sim_rnd();
    nv_put32(e + 8u + NV_MAX, nv_crc32(e, 8u + NV_MAX));
    CHECK(sim_program((uint32_t)g_st.active, g_st.next, e, NV_ENT_BYTES), "T8 craft");
    reboot();
    CHECK(store_is(0, &v1), "T8: an entry claiming 600 bytes was accepted");
    printf("T8 an over-length entry with a valid CRC is refused\n");
}
/* T9 an object page that rots AFTER the scan does not block compaction: the store moves on, every other object intact */
static void t_rot(void){
    scenario(SC_ERASED, 9u);
    for(uint32_t id = 0; id < NIDS; id++){ ref_t v; val_rand(&v); CHECK(ref_put(id, &v) == 1, "T9 setup %u", id); }
    reboot();
    const uint32_t a = (uint32_t)g_st.active, p = g_st.pg[3];
    for(uint32_t i = 8; i < 40; i++) g_sim[a].data[p][i] = (uint8_t)~g_sim[a].data[p][i];
    g_ref[3].have = 0;                                         /* it may now be lost; not judged below */
    const uint32_t c0 = g_st.compactions; int fails = 0;
    for(int i = 0; i < 140; i++){ ref_t v; val_rand(&v); uint32_t id = 4u + sim_rnd() % (NIDS - 4u); if(ref_put(id, &v) != 1) fails++; }
    CHECK(fails == 0 && g_st.compactions - c0 >= 2u, "T9: rot blocked the store (%d failed puts, %u compactions)", fails, g_st.compactions - c0);
    reboot();
    int bad = 0; for(uint32_t id = 0; id < NIDS; id++) if(id != 3u && !store_is(id, &g_ref[id])) bad++;
    CHECK(bad == 0, "T9: %d other objects lost", bad);
    printf("T9 a page that rots after the scan: compaction drops it and moves on, every other object intact\n");
}

/* T10 a program the chip reports as successful but that landed wrong — on the bank HEADER, then on an ENTRY — is caught by
 * the read-back: the bank is skipped (another one takes the compaction), the put fails and is retried; nothing committed lost */
static void t_silent(void){
    scenario(SC_ERASED, 10u);
    for(uint32_t id = 0; id < NIDS; id++){ ref_t v; val_rand(&v); CHECK(ref_put(id, &v) == 1, "T10 setup %u", id); }
    g_sim_corrupt_page = 0;                                    /* the next bank header written lands wrong */
    g_st.next = (uint8_t)NV_PPB;                               /* force the next put to compact */
    ref_t v; val_rand(&v);
    CHECK(ref_put(1, &v) == 1, "T10: the put after a corrupted header did not land");
    for(int i = 0; i < 5; i++){ ref_t w; val_rand(&w); CHECK(ref_put(2u + (uint32_t)i, &w) == 1, "T10 post %d", i); }
    reboot();
    CHECK(all_match(-1, "T10 header"), "T10: a bank whose header was never read back took the store (objects lost at reboot)");
    g_sim_corrupt_page = g_st.next;                            /* the next entry written lands wrong */
    ref_t e; val_rand(&e); const ref_t keep = g_ref[4];
    const int r = ref_put(4, &e);
    reboot();
    CHECK(r == 1 ? store_is(4, &e) : store_is(4, &keep), "T10: a put reported %s but object 4 reads otherwise", r == 1 ? "committed" : "failed");
    CHECK(all_match(4, "T10 entry"), "T10: an entry that landed wrong disturbed another object");
    printf("T10 silent mis-programs: a wrong header never becomes the bank, a wrong entry is never reported committed\n");
}

/* T11 the seal (nvseal.h): the form the firmware stores the root seed's record in. A round trip opens; every single
 * flipped bit of nonce / ciphertext / tag is refused with nothing written; a blob moved to another object id, version or length
 * is refused; another seal key or another MCU's UID does not open it; a fresh nonce gives a different ciphertext; the
 * ciphertext is not the plaintext; an oversize payload is refused. Mutants NVSEAL_FAULT_* (Makefile) must FAIL it. */
static void t_seal(void){
    uint8_t kek[32], uid[12], k[64], k2[64], n1[16], n2[16], pt[56], blob[56 + NVSEAL_OVER], b2[56 + NVSEAL_OVER], out[56];
    for(uint32_t i = 0; i < 32u; i++) kek[i] = (uint8_t)sim_rnd();
    for(uint32_t i = 0; i < 12u; i++) uid[i] = (uint8_t)sim_rnd();
    for(uint32_t i = 0; i < 16u; i++){ n1[i] = (uint8_t)sim_rnd(); n2[i] = (uint8_t)(n1[i] ^ (i == 3u ? 0x40u : 0u)); }
    for(uint32_t i = 0; i < 56u; i++) pt[i] = (uint8_t)(i * 7u + 1u);
    nvseal_keys(kek, uid, k);
    CHECK(nvseal_wrap(k, NVOBJ_T, 3u, n1, pt, 56u, blob), "T11: wrap refused a 56-B record");
    CHECK(nvseal_open(k, NVOBJ_T, 3u, blob, 56u, out) && !memcmp(out, pt, 56), "T11: the round trip did not open");
    CHECK(memcmp(blob + 16, pt, 56) != 0, "T11: the ciphertext IS the plaintext");
    int flips_opened = 0, flips_wrote = 0;
    for(uint32_t i = 0; i < 56u + NVSEAL_OVER; i++){
        memcpy(b2, blob, sizeof blob); b2[i] ^= (uint8_t)(1u << (i % 8u)); memset(out, 0xA5, sizeof out);
        if(nvseal_open(k, NVOBJ_T, 3u, b2, 56u, out)) flips_opened++;
        for(uint32_t j = 0; j < 56u; j++) if(out[j] != 0xA5u){ flips_wrote++; break; }
    }
    CHECK(flips_opened == 0, "T11: %d single-bit alterations opened", flips_opened);
    CHECK(flips_wrote == 0, "T11: %d refused opens wrote the destination anyway", flips_wrote);
    CHECK(!nvseal_open(k, NVOBJ_T + 1u, 3u, blob, 56u, out), "T11: the blob opened as ANOTHER object id");
    CHECK(!nvseal_open(k, NVOBJ_T, 4u, blob, 56u, out), "T11: the blob opened as another version");
    CHECK(!nvseal_open(k, NVOBJ_T, 3u, blob, 40u, out), "T11: the blob opened at another length");
    uint8_t uid2[12]; memcpy(uid2, uid, 12); uid2[11] ^= 1u; nvseal_keys(kek, uid2, k2);
    CHECK(!nvseal_open(k2, NVOBJ_T, 3u, blob, 56u, out), "T11: another MCU's UID opened it");
    uint8_t kek2[32]; memcpy(kek2, kek, 32); kek2[0] ^= 0x80u; nvseal_keys(kek2, uid, k2);
    CHECK(!nvseal_open(k2, NVOBJ_T, 3u, blob, 56u, out), "T11: another seal key opened it");
    CHECK(nvseal_wrap(k, NVOBJ_T, 3u, n2, pt, 56u, b2) && memcmp(b2 + 16, blob + 16, 56) != 0, "T11: a fresh nonce gave the same ciphertext");
    CHECK(!nvseal_wrap(k, NVOBJ_T, 3u, n1, pt, NVSEAL_MAX + 1u, blob), "T11: an oversize payload was sealed");
    printf("T11 seal: round trip, every bit flip refused (nothing written), id / version / length / key / UID bound, fresh nonce\n");
}

static void t_crc_region(void){
    CHECK(nv_crc32((const uint8_t *)"123456789", 9) == 0xCBF43926u, "nv_crc32 is not CRC-32/ISO-HDLC");
    const nv_region_t *a = nv_region_of(0x98, 0xC2), *b = nv_region_of(0x98, 0xEB);
    CHECK(a && a->blocks == 1024u && a->first == 1020u && a->n == 4u, "D878UV region is not the approved 1020..1023");
    CHECK(b && b->blocks == 2048u && b->first == 1788u && b->n == 4u, "UVII Plus region is not the approved 1788..1791");
    CHECK(!nv_region_of(0x98, 0xCB) && !nv_region_of(0xC8, 0xC2) && !nv_region_of(0, 0), "an unknown JEDEC id was accepted");
    for(uint32_t i = 0; i < NV_REGION_N; i++){
        const nv_region_t *r = &NV_REGIONS[i];
        CHECK(r->n >= 2u && r->n <= NV_BANKS_MAX && (uint32_t)r->first + r->n <= r->blocks, "region %u does not fit its chip", i);
        for(uint32_t k = r->first; k < (uint32_t)r->first + r->n; k++)
            CHECK(k != 0u && !(k >= 376u && k < 512u), "region %u reaches block %u (BBT / cal / identity / substitute pool)", i, k);
        CHECK(!nv_block_allowed(r, (uint32_t)r->first - 1u) && !nv_block_allowed(r, (uint32_t)r->first + r->n)
              && nv_block_allowed(r, r->first) && nv_block_allowed(r, (uint32_t)r->first + r->n - 1u), "region %u edges", i);
        CHECK(!nv_block_allowed(r, 379u) && !nv_block_allowed(r, 0u), "region %u allows the cal or block 0", i);
    }
    CHECK(!nv_block_allowed(0, 1020u), "a null region allowed a block");
    printf("T1/T2 crc + region table: approved regions only, clear of BBT / cal / identity / pool, unknown parts refused\n");
}

int main(void){
    g_rg = nv_region_of(0x98, 0xC2);
    t_crc_region();
    if(!g_rg){ printf("FAIL: no region\n"); return 1; }
    t_cuts();
    t_worn();
    t_corpus();
    t_fuzz();
    t_flagged();
    t_hostile();
    t_rot();
    t_silent();
    t_seal();
    g_rg = nv_region_of(0x98, 0xEB);                      /* the UVII's region through the same binding */
    if(g_rg){ scenario(SC_ERASED, 5u); for(int i = 0; i < 200; i++){ ref_t v; val_rand(&v); CHECK(ref_put(sim_rnd() % NIDS, &v) == 1, "UVII region put %d", i); } reboot(); CHECK(all_match(-1, "uvii"), "UVII region lost an object"); }
    CHECK(!g_sim_dblprog && !g_sim_bad_erased && !g_sim_outside, "end: dblprog=%d bad_erased=%d outside=%ld", g_sim_dblprog, g_sim_bad_erased, g_sim_outside);
    printf(g_fail ? "nvstorehost: FAILED\n" : "nvstorehost: OK\n");
    return g_fail;
}
