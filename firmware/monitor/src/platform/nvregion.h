/* nvregion.h — the one table of the NAND parts this firmware knows, and where its settings store may live on each.
 *
 * Why one table: two facts per chip, kept together so nothing else can disagree: its size (the backup reads every block,
 * fl_nand_blocks) and the only blocks the firmware's NAND writer may ever program or erase (the store). The writer
 * chokepoint (flash.inc.c) asks nv_block_allowed() before every program and erase; the pure store (nvstore.h) addresses
 * banks 0..n-1 and the binding adds `first`. A part that is not in this table is refused everywhere: no backup, no store.
 *
 * Where, and why there: stock leaves no NAND area unused. The region chosen is the top 4 blocks of stock's voice-recorder
 * audio ring. They lie outside the recorder's index, header and its accessory-mode log (both recorder modes examined on
 * both stock apps), and were found erased on two radios' NAND images (56 of 56 ring blocks each). Stock writes them only
 * after 6.5 MB of recording, or in its recorder format.
 *   D878UV       TC58CVG0S3 1 Gbit (JEDEC 98/C2): blocks 1020..1023 = 0x07F80000..0x07FFFFFF
 *   UVII Plus    TC58CVG1S3 2 Gbit (JEDEC 98/EB): blocks 1788..1791 = 0x0DF80000..0x0DFFFFFF
 * Growing the region must be re-checked first: below 1020 / 1786 the ring also holds the recorder's mode-1 log. Never
 * the cal / identity blocks 376..383, block 0 (stock's BBT), or the bad-block substitute pool 384..511.
 * nandwritecheck proves this table is the only one, and that no entry reaches those blocks.
 *
 * Pure: no I/O, no libc. nvstorehost.c and the firmware both include it. */
#ifndef NVREGION_H
#define NVREGION_H
#include <stdint.h>

typedef struct {
    uint8_t  mfr, dev;      /* JEDEC 0x9F reply bytes 1 and 2 (byte 0 is the SPI-NAND dummy)        */
    uint16_t blocks;        /* 128 KB blocks on the part                                             */
    uint16_t first;         /* first block of the settings store                                      */
    uint8_t  n;             /* blocks in it (each is one bank of nvstore.h)                          */
} nv_region_t;

static const nv_region_t NV_REGIONS[] = {
    { 0x98u, 0xC2u, 1024u, 1020u, 4u },   /* TC58CVG0S3 1 Gbit — AT-D878UV        */
    { 0x98u, 0xEBu, 2048u, 1788u, 4u },   /* TC58CVG1S3 2 Gbit — AT-D878UVII Plus */
};
#define NV_REGION_N (sizeof NV_REGIONS / sizeof NV_REGIONS[0])
#define NV_BANKS_MAX 4u                      /* nvstore.h's state is sized for this many banks */

/* the part with this JEDEC id, or 0 = an unknown part (refuse) */
static inline const nv_region_t *nv_region_of(uint8_t mfr, uint8_t dev){
    for(uint32_t i = 0; i < NV_REGION_N; i++)
        if(NV_REGIONS[i].mfr == mfr && NV_REGIONS[i].dev == dev) return &NV_REGIONS[i];
    return 0;
}
/* 1 = `block` is inside this part's settings store and the part is known; everything else is refused */
static inline int nv_block_allowed(const nv_region_t *r, uint32_t block){
    return r && r->n && r->n <= NV_BANKS_MAX && block >= r->first && block < (uint32_t)r->first + r->n
             && (uint32_t)r->first + r->n <= r->blocks;
}
#endif
