/* nvstore.h — the NAND settings store: a power-loss-safe append log of small objects in the region nvregion.h gives this
 * chip. Pure C, no I/O, no libc. nvstorehost.c proves it against a chip model (nandsim.h) that can lose power at any
 * operation; the firmware binds nv_io to the NAND writer chokepoint (flash.inc.c).
 *
 * The protocol, at the granularity the chip dictates:
 *   - One program per page, ever. A unit of storage is a whole 2 KB page, programmed once: the entry, then 0xFF. The chip's
 *     internal ECC allows each 512-B sector to be programmed once (datasheet §6.4); stock re-programs the sector holding
 *     its bank markers, and every such page reads "uncorrectable". This store never does.
 *   - A bank = one 128 KB block of the region; page 0 holds the bank header, pages 1..63 the entries. The active bank is the
 *     one with a valid header and the newest generation (serial compare). Recency is position: the last valid entry of an
 *     object wins. A page that is torn (bad CRC, an ECC-flagged load, or not erased but unreadable) is used space, skipped,
 *     and never programmed again; the next entry goes after it.
 *   - Compaction: another bank of the region is erased, the newest entry of every object is copied into it (each one read
 *     back), and its header (gen + 1) is programmed last. Until that header lands the old bank is still the newest valid
 *     one, so a power cut at any point leaves every committed object readable. A bank that cannot be erased or programmed
 *     is skipped for the rest of the boot; a bank the binding calls bad (factory mark / stock's BBT) is never erased at all
 *     (the datasheet's "no erase operation is allowed to detected bad blocks").
 *   - The store addresses bank indices 0..nbanks-1 only. It cannot name a physical block: the binding adds the region's
 *     first block, and the writer chokepoint refuses anything outside the region regardless.
 *
 * An entry (NV_ENT_BYTES at column 0 of its page, little-endian):
 *   [0..3]   tag  = NV_ENT_MARK<<16 | id<<8 | ver      id < NV_NOBJ; ver = the object's own format version
 *   [4..7]   len  = payload bytes, <= NV_MAX           0 = a deletion (the object reads as absent)
 *   [8..271] the payload, then 0xFF to NV_MAX
 *   [272..275] CRC-32 of bytes 0..271
 * NV_MAX is 264: the largest object is a 260-B channel group, and the scratch buffer below is RAM the MSP floor needs. The
 * CRC covers 8 + NV_MAX bytes, so a build with another NV_MAX reads every entry as invalid (absent), never as a wrong value.
 * The bank header (page 0): magic, ~magic, gen, ~gen, CRC-32 of those 16 bytes.
 *
 * The includer provides nv_crc32(const uint8_t *p, uint32_t n): CRC-32/ISO-HDLC (the firmware's dfu_crc32). One CRC in the
 * image, not a second copy here; nvstorehost.c defines it and proves it gives 0xCBF43926 for "123456789". */
#ifndef NVSTORE_H
#define NVSTORE_H
#include <stdint.h>
#include "nvregion.h"

#define NV_PAGE        2048u
#define NV_PPB         64u                       /* pages per block                                  */
/* object ids 0..38 (37 = with the net identity, 38 = with the member registry, 39 = with the roster's heard hours, #116).
 * #ifndef only so nidhost can build an earlier release's store (36): an object id that store does not know is read past
 * and dropped at its next compaction, and nidhost proves the seed survives that — so going back to an earlier firmware
 * loses only the heard hours. The firmware never sets it. */
#ifndef NV_NOBJ
#define NV_NOBJ        39u
#endif
#define NV_MAX         264u                      /* largest payload: the 260-B channel group (RAM-bound)             */
#define NV_ENT_BYTES   (8u + NV_MAX + 4u)        /* 276                                              */
/* A compaction copies every live object into a fresh bank (page 0 = its header) and the put that triggered
 * it needs one page more: the whole object set must fit with room to write. An id past 255 would not fit the tag's byte either. */
_Static_assert(NV_NOBJ + 2u <= NV_PPB && NV_NOBJ <= 256u, "nvstore: every object, a header and the put in flight fit one bank");
#define NV_HDR_BYTES   20u
#define NV_BANK_MAGIC  0x3142564Eu               /* "NVB1" little-endian                             */
#define NV_ENT_MARK    0x564Eu                   /* "NV"                                             */

typedef struct {
    /* read n bytes at column `off` of page `page` of bank `b`; returns the page-load status: 0 = clean (or corrected),
     * nonzero = uncorrectable ECC or a load that never finished — the bytes are not trustworthy */
    int (*read)(void *ctx, uint32_t b, uint32_t page, uint32_t off, uint8_t *dst, uint32_t n);
    int (*erased)(void *ctx, uint32_t b, uint32_t page);                           /* 1 = all 0xFF, clean load      */
    int (*program)(void *ctx, uint32_t b, uint32_t page, const uint8_t *src, uint32_t n);   /* one program; 1 = ok  */
    int (*erase)(void *ctx, uint32_t b);                                           /* 1 = the chip reported success */
    int (*isbad)(void *ctx, uint32_t b);                                           /* 1 = never erase, never use    */
    uint32_t nbanks;                                                               /* 1..NV_BANKS_MAX               */
    void *ctx;
} nv_io;

typedef struct {
    int8_t   active;              /* the bank in use; -1 = none (an empty store: the first put creates one)       */
    uint32_t gen;                 /* its generation                                                               */
    uint8_t  next;                /* first free entry page in it; NV_PPB = full (the next put compacts)           */
    uint8_t  pg[NV_NOBJ];         /* page of each object's newest valid entry; 0 = absent                         */
    uint8_t  dead;                /* bit b: bank b failed an erase / program this boot, or is bad — skipped       */
    uint32_t torn, invalid, compactions;   /* scan / life counters for `nv` (since boot)                          */
    uint8_t  buf[NV_ENT_BYTES];   /* the one scratch buffer (an entry, or a header)                               */
} nv_state;

static inline void nv_put32(uint8_t *p, uint32_t v){ p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static inline uint32_t nv_get32(const uint8_t *p){ return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static inline int nv_gen_newer(uint32_t a, uint32_t b){ return (int32_t)(a - b) > 0; }

/* bank b's header: 1 + *gen when valid */
static inline int nv_hdr_ok(const nv_io *io, nv_state *st, uint32_t b, uint32_t *gen){
    uint8_t *h = st->buf;
    if(io->read(io->ctx, b, 0, 0, h, NV_HDR_BYTES)) return 0;
    const uint32_t m = nv_get32(h), nm = nv_get32(h + 4), g = nv_get32(h + 8), ng = nv_get32(h + 12);
    if(m != NV_BANK_MAGIC || nm != ~NV_BANK_MAGIC || g != ~ng) return 0;
    if(nv_crc32(h, 16u) != nv_get32(h + 16)) return 0;
    *gen = g;
    return 1;
}
/* load the entry on page p of bank b into st->buf: its object id, or -1 (absent, torn, foreign, ECC-flagged) */
static inline int nv_ent_load(const nv_io *io, nv_state *st, uint32_t b, uint32_t p){
    uint8_t *e = st->buf;
    if(io->read(io->ctx, b, p, 0, e, NV_ENT_BYTES)) return -1;
    const uint32_t tag = nv_get32(e), len = nv_get32(e + 4);
    if((tag >> 16) != NV_ENT_MARK) return -1;
    const uint32_t id = (tag >> 8) & 0xFFu;
    if(id >= NV_NOBJ || len > NV_MAX) return -1;
    if(nv_crc32(e, 8u + NV_MAX) != nv_get32(e + 8u + NV_MAX)) return -1;
    return (int)id;
}

/* Read the region: pick the active bank, map each object to its newest valid entry, find the append point. */
static inline void nv_scan(const nv_io *io, nv_state *st){
    st->active = -1; st->gen = 0; st->next = (uint8_t)NV_PPB; st->dead = 0;
    for(uint32_t i = 0; i < NV_NOBJ; i++) st->pg[i] = 0;
    for(uint32_t b = 0; b < io->nbanks && b < NV_BANKS_MAX; b++){
        uint32_t g;
        if(io->isbad(io->ctx, b)){ st->dead |= (uint8_t)(1u << b); continue; }
        if(!nv_hdr_ok(io, st, b, &g)) continue;
        if(st->active < 0 || nv_gen_newer(g, st->gen)){ st->active = (int8_t)b; st->gen = g; }
    }
    if(st->active < 0) return;
    const uint32_t a = (uint32_t)st->active;
    for(uint32_t p = 1; p < NV_PPB; p++){
        int id = nv_ent_load(io, st, a, p);
        if(id >= 0){ st->pg[id] = (uint8_t)p; continue; }
        if(io->erased(io->ctx, a, p)){ st->next = (uint8_t)p; return; }   /* appends are in order: the rest is free */
        if(nv_get32(st->buf) == 0xFFFFFFFFu) st->torn++; else st->invalid++;
    }
}

/* Read an object: its length (0..NV_MAX) and *ver, or -1 when absent, deleted, or no longer readable. At most max bytes. */
static inline int nv_get(const nv_io *io, nv_state *st, uint32_t id, uint8_t *ver, uint8_t *dst, uint32_t max){
    if(id >= NV_NOBJ || st->active < 0 || !st->pg[id]) return -1;
    if(nv_ent_load(io, st, (uint32_t)st->active, st->pg[id]) != (int)id) return -1;
    const uint32_t len = nv_get32(st->buf + 4);
    if(len == 0u || len > max) return -1;
    if(ver) *ver = (uint8_t)nv_get32(st->buf);
    for(uint32_t i = 0; i < len; i++) dst[i] = st->buf[8u + i];
    return (int)len;
}

/* Stored, but its page cannot be read now. nv_get answers -1 for this and for "absent", and a caller that rewrites a record it
 * could not read destroys what the record held (radio_cfg: the root seed). 1 = the store indexes the object and its page fails
 * the load now (an uncorrectable read, a bad CRC). Absent, deleted, or stored under another version: 0, not a read error. The
 * one test of it (flash.inc.c nvs_unreadable binds it; nvhost_seam.h for the host harnesses). */
static inline int nv_unreadable(const nv_io *io, nv_state *st, uint32_t id){
    if(id >= NV_NOBJ || st->active < 0 || !st->pg[id]) return 0;
    return nv_ent_load(io, st, (uint32_t)st->active, st->pg[id]) != (int)id;
}

/* The binding's read rule (firmware flash.inc.c nvs_get, and the host tests' binding): 1 = the object is stored with exactly
 * this version and length; any other version or length is not the caller's format, and reads as absent. */
static inline int nv_get_exact(const nv_io *io, nv_state *st, uint32_t id, uint32_t ver, uint8_t *dst, uint32_t n){
    uint8_t v = 0;
    return nv_get(io, st, id, &v, dst, n) == (int)n && v == (uint8_t)ver;
}

static inline void nv_ent_build(uint8_t *e, uint32_t id, uint32_t ver, const uint8_t *src, uint32_t len){
    nv_put32(e, ((uint32_t)NV_ENT_MARK << 16) | (id << 8) | (ver & 0xFFu));
    nv_put32(e + 4, len);
    for(uint32_t i = 0; i < NV_MAX; i++) e[8u + i] = i < len ? src[i] : 0xFFu;
    nv_put32(e + 8u + NV_MAX, nv_crc32(e, 8u + NV_MAX));
}

/* Move the live set into another bank and make it active: erase, copy (each read back), header last. */
static inline int nv_compact(const nv_io *io, nv_state *st){
    const uint32_t n = io->nbanks < NV_BANKS_MAX ? io->nbanks : NV_BANKS_MAX;
    const uint32_t start = st->active >= 0 ? (uint32_t)st->active + 1u : 0u;
    for(uint32_t k = 0; k < n; k++){
        const uint32_t d = (start + k) % n;
        if((int)d == st->active || (st->dead & (1u << d))) continue;
        if(io->isbad(io->ctx, d)){ st->dead |= (uint8_t)(1u << d); continue; }
        if(!io->erase(io->ctx, d)){ st->dead |= (uint8_t)(1u << d); continue; }
        uint8_t npg[NV_NOBJ]; uint32_t at = 1; int ok = 1;
        for(uint32_t i = 0; i < NV_NOBJ; i++) npg[i] = 0;
        for(uint32_t id = 0; ok && st->active >= 0 && id < NV_NOBJ; id++){
            if(!st->pg[id]) continue;
            if(nv_ent_load(io, st, (uint32_t)st->active, st->pg[id]) != (int)id) continue;   /* unreadable now: lost */
            if(nv_get32(st->buf + 4) == 0u) continue;                                         /* a deletion: drop it */
            if(!io->program(io->ctx, d, at, st->buf, NV_ENT_BYTES) || nv_ent_load(io, st, d, at) != (int)id){ ok = 0; break; }
            npg[id] = (uint8_t)at; at++;
        }
        if(!ok){ st->dead |= (uint8_t)(1u << d); continue; }
        const uint32_t g = st->active >= 0 ? st->gen + 1u : 1u;
        uint8_t *h = st->buf;
        nv_put32(h, NV_BANK_MAGIC); nv_put32(h + 4, ~NV_BANK_MAGIC); nv_put32(h + 8, g); nv_put32(h + 12, ~g);
        nv_put32(h + 16, nv_crc32(h, 16u));
        uint32_t gb;
        if(!io->program(io->ctx, d, 0, h, NV_HDR_BYTES) || !nv_hdr_ok(io, st, d, &gb) || gb != g){   /* the commit point */
            st->dead |= (uint8_t)(1u << d); continue;
        }
        st->active = (int8_t)d; st->gen = g; st->next = (uint8_t)at; st->compactions++;
        for(uint32_t i = 0; i < NV_NOBJ; i++) st->pg[i] = npg[i];
        return 1;
    }
    return 0;
}

/* Write an object (len 0 = delete it). 1 = committed and read back, or already stored exactly so. */
static inline int nv_put(const nv_io *io, nv_state *st, uint32_t id, uint32_t ver, const uint8_t *src, uint32_t len){
    if(id >= NV_NOBJ || len > NV_MAX || (len && !src)) return 0;
    if(st->active >= 0 && st->pg[id] && nv_ent_load(io, st, (uint32_t)st->active, st->pg[id]) == (int)id){
        int same = nv_get32(st->buf + 4) == len && (nv_get32(st->buf) & 0xFFu) == (ver & 0xFFu);
        for(uint32_t i = 0; same && i < len; i++) same = st->buf[8u + i] == src[i];
        if(same) return 1;                                   /* no write: a save of unchanged settings costs no wear */
    } else if(!len && (st->active < 0 || !st->pg[id])) return 1;            /* deleting what is not there */
    if(st->active < 0 || st->next >= NV_PPB){
        if(!nv_compact(io, st)) return 0;
        if(st->next >= NV_PPB) return 0;                     /* cannot happen: the live set is <= NV_NOBJ of 63 (asserted below) */
    }
    nv_ent_build(st->buf, id, ver, src, len);
    const uint32_t p = st->next;
    st->next = (uint8_t)(p + 1u);                            /* used even if the program fails: never reprogram a page */
    if(!io->program(io->ctx, (uint32_t)st->active, p, st->buf, NV_ENT_BYTES)){ st->next = (uint8_t)NV_PPB; return 0; }
    if(nv_ent_load(io, st, (uint32_t)st->active, p) != (int)id){ st->next = (uint8_t)NV_PPB; return 0; }
    st->pg[id] = (uint8_t)p;
    return 1;
}
/* Forget every object: a new, empty bank becomes active (the old ones stay until reused; the seed in them is sealed). */
static inline int nv_clear(const nv_io *io, nv_state *st){
    for(uint32_t i = 0; i < NV_NOBJ; i++) st->pg[i] = 0;
    return nv_compact(io, st);
}
#endif
