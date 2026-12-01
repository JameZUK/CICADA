/* nandsim.h — host only: a model of the radios' Toshiba/Kioxia serial NAND (TC58CVG0S3 / TC58CVG1S3), the region of it
 * the settings store lives in, sized to nvregion.h. nvstorehost.c binds nvstore.h's nv_io to it.
 *
 * What it models, and where each rule comes from:
 *   - program clears bits only (new = old & src); the rest of the page beyond `n` is loaded 0xFF (Program Load clears the
 *     buffer, datasheet 4.4) and so changes nothing;
 *   - a second program of a page leaves it reading "uncorrectable" (status 0x20) — datasheet §6.4, and the stock
 *     firmware's own NAND shows it (every page it programs twice reads flagged; 1031 of 1031 programmed once read clean).
 *     It is also a design defect in the store (g_sim_dblprog), which the test fails on;
 *   - a factory-bad block reads 0x00 throughout with a flagged status and ignores program and erase (datasheet 6.6). An
 *     erase issued to one is a defect too (g_sim_bad_erased: "no erase operation is allowed to detected bad blocks");
 *   - a "weak" block fails a program or an erase with probability 1/weak, with the power on (wear-out);
 *   - a power cut at operation number g_sim_cut: a program lands a random subset of its zero bits and may leave the page
 *     flagged; an erase leaves random pages garbage; then every later operation fails until nandsim_power_on().
 * Every program and erase is counted per block; the binding (nvstorehost.c) maps bank -> physical block through
 * nvregion.h and counts any access outside the region in g_sim_outside. */
#ifndef NANDSIM_H
#define NANDSIM_H
#include <stdint.h>
#include <string.h>
#include "nvstore.h"

#define SIM_BLOCKS NV_BANKS_MAX
typedef struct {
    uint8_t  data[NV_PPB][NV_PAGE];
    uint8_t  nprog[NV_PPB];          /* programs since the last erase */
    uint8_t  flag[NV_PPB];           /* 1 = the page load reports uncorrectable */
    uint8_t  bad;                    /* factory-bad */
    uint32_t weak;                   /* 0 = sound; else ops fail 1 in `weak` */
    uint32_t erases, progs;
} sim_blk;

static sim_blk  g_sim[SIM_BLOCKS];
static long     g_sim_cut = -1;      /* operations left before the power fails; -1 = never */
static int      g_sim_dead = 0;
static long     g_sim_ops = 0;
static int      g_sim_dblprog = 0, g_sim_bad_erased = 0;
static uint32_t g_sim_rng = 1u;
static uint32_t sim_rnd(void){ g_sim_rng ^= g_sim_rng << 13; g_sim_rng ^= g_sim_rng >> 17; g_sim_rng ^= g_sim_rng << 5; return g_sim_rng; }

static void nandsim_power_on(void){ g_sim_dead = 0; g_sim_cut = -1; }
static void nandsim_blank(uint32_t b){
    memset(g_sim[b].data, 0xFF, sizeof g_sim[b].data); memset(g_sim[b].nprog, 0, NV_PPB); memset(g_sim[b].flag, 0, NV_PPB);
    g_sim[b].bad = 0; g_sim[b].weak = 0;
}
static void nandsim_mark_bad(uint32_t b){
    memset(g_sim[b].data, 0x00, sizeof g_sim[b].data); memset(g_sim[b].flag, 1, NV_PPB); g_sim[b].bad = 1;
}
/* 1 = this operation happens; 0 = the power fails on it */
static int sim_tick(void){
    if(g_sim_dead) return 0;
    g_sim_ops++;
    if(g_sim_cut >= 0 && g_sim_cut-- == 0){ g_sim_dead = 1; return 0; }
    return 1;
}
static int sim_read(uint32_t b, uint32_t p, uint32_t off, uint8_t *dst, uint32_t n){
    if(b >= SIM_BLOCKS || p >= NV_PPB || off + n > NV_PAGE){ memset(dst, 0, n); return 0x20; }
    memcpy(dst, &g_sim[b].data[p][off], n);
    return g_sim[b].flag[p] ? 0x20 : 0;
}
static int sim_erased(uint32_t b, uint32_t p){
    if(b >= SIM_BLOCKS || p >= NV_PPB || g_sim[b].flag[p]) return 0;
    for(uint32_t i = 0; i < NV_PAGE; i++) if(g_sim[b].data[p][i] != 0xFFu) return 0;
    return 1;
}
static int g_sim_corrupt_page = -1;  /* the next program of this page number "succeeds" with one bit wrong (a targeted test) */
static int sim_program(uint32_t b, uint32_t p, const uint8_t *src, uint32_t n){
    if(b >= SIM_BLOCKS || p >= NV_PPB || n > NV_PAGE) return 0;
    sim_blk *k = &g_sim[b];
    if(k->bad) return 0;                                         /* the chip ignores it: P_FAIL */
    if(g_sim_corrupt_page == (int)p && !g_sim_dead){
        g_sim_corrupt_page = -1;
        if(k->nprog[p]){ g_sim_dblprog = 1; k->flag[p] = 1; }
        for(uint32_t i = 0; i < n; i++) k->data[p][i] &= src[i];
        k->data[p][n / 2u] ^= 0x10u;
        k->nprog[p]++; k->progs++;
        return 1;
    }
    if(!sim_tick()){                                             /* torn: some of the zero bits landed */
        for(uint32_t i = 0; i < n; i++) k->data[p][i] &= (uint8_t)(src[i] | sim_rnd());
        k->nprog[p]++; k->flag[p] = (uint8_t)(sim_rnd() & 1u);
        return 0;
    }
    if(k->weak && sim_rnd() % k->weak == 0u){ k->nprog[p]++; k->flag[p] = 1; return 0; }   /* worn: P_FAIL */
    if(k->weak && sim_rnd() % (k->weak * 2u) == 0u){          /* worn, silent: the chip says ok, a bit did not land */
        if(k->nprog[p]){ g_sim_dblprog = 1; k->flag[p] = 1; }
        for(uint32_t i = 0; i < n; i++) k->data[p][i] &= src[i];
        k->data[p][sim_rnd() % (n ? n : 1u)] ^= (uint8_t)(1u << (sim_rnd() % 8u));   /* may set or clear: unreadable */
        k->nprog[p]++; k->progs++;
        return 1;
    }
    if(k->nprog[p]){ g_sim_dblprog = 1; k->flag[p] = 1; }
    for(uint32_t i = 0; i < n; i++) k->data[p][i] &= src[i];
    k->nprog[p]++; k->progs++;
    return 1;
}
static int sim_erase(uint32_t b){
    if(b >= SIM_BLOCKS) return 0;
    sim_blk *k = &g_sim[b];
    if(k->bad){ g_sim_bad_erased = 1; return 0; }
    if(!sim_tick()){                                             /* torn: random pages are garbage */
        for(uint32_t p = 0; p < NV_PPB; p++) if(sim_rnd() & 1u){
            for(uint32_t i = 0; i < NV_PAGE; i++) k->data[p][i] = (uint8_t)sim_rnd();
            k->flag[p] = (uint8_t)(sim_rnd() & 1u); k->nprog[p] = 1;
        }
        return 0;
    }
    if(k->weak && sim_rnd() % k->weak == 0u) return 0;           /* worn: E_FAIL, contents unchanged */
    memset(k->data, 0xFF, sizeof k->data); memset(k->nprog, 0, NV_PPB); memset(k->flag, 0, NV_PPB);
    k->erases++;
    return 1;
}
#endif
