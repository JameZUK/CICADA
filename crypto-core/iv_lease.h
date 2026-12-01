/* iv_lease — a power-loss-safe, append-only persistent high-water mark for the v3 over counter.
 *
 * WHY. The v3 codec keys every superframe from K_sf = HKDF(seed, slot, IV_sf), with
 * IV_0 = role(bit31) | over(bits30:12) and +1 per superframe. `over` must therefore NEVER repeat under
 * one (seed, slot, role) — a repeat is a two-time pad. A counter in RAM alone restarts at over 0 on every
 * reboot and re-uses the previous boot's first keystream (with slot 0 on the front panel, that is every
 * boot). This module is the pure half: it decides what a flash log MEANS and where the next record goes;
 * the firmware wrapper (v3lease_store.inc.c) only reads/erases/programs.
 *
 * LEASES. The radio persists a high-water mark `hi` BEFORE it uses any over >= the previous mark
 * (hi_new = over + LEASE). After a reboot it resumes at the stored hi, so every over it might have used
 * is skipped — it can waste up to LEASE-1 indices per boot, never reuse one. The role is stored in the
 * same record (it is the other half of IV_0), and every record strictly increases hi, so the maximum
 * valid hi is always the newest record.
 *
 * LAYOUT (two pages, A/B, each `words` 32-bit words):
 *   word 0,1  : header  MAGIC, ~MAGIC                 (a page without it is not a log page)
 *   word 2+2i : record  v, ~v   v = role<<31 | set<<30 | hi   (both words or it does not count)
 * `set` = the role was ASSIGNED deliberately (pairing or `dmr2 role`), not the 0 an empty log defaults to.
 * Two radios that both default to role 0 draw the SAME IV_0 sequence — a two-time pad between them — so the
 * v3 TX refuses to key until the role is set. A record written before the bit existed reads as set=0.
 * A torn write leaves a record whose complement does not match -> ignored, and the next record is
 * appended AFTER it (never over it: flash words program once per erase). When the active page is
 * full the OTHER page is erased and restarted — the active page still holds the maximum while that
 * happens, so a power loss at any instant leaves a readable maximum.
 *
 * Pure C, no I/O, no libc: host-tested by test_iv_lease.c, cross-compiled into the monitor. The functions
 * never block by themselves; aesfh_lease_commit and the overctr calls take as long as the io callbacks
 * (a flash erase/program), so the TX reserves its indices BEFORE keying, never inside the key. */
#ifndef AESFH_IV_LEASE_H
#define AESFH_IV_LEASE_H
#include <stdint.h>

#define AESFH_LEASE_MAGIC     0x3156494Cu   /* "LIV1" little-endian */
#define AESFH_LEASE_HDR_WORDS 2u
#define AESFH_LEASE_REC_WORDS 2u
#define AESFH_LEASE_HI_MASK   0x001FFFFFu   /* hi needs 20 bits: it may equal AESFH_LEASE_OVER_LIMIT */
#define AESFH_LEASE_OVER_LIMIT 0x80000u     /* the 19-bit over field of v3 IV_0 (bits 30:12) */

typedef struct {
    uint32_t hi;          /* the newest persisted high-water mark (0 when found == 0)             */
    uint8_t  role;        /* the role stored with it (0 when found == 0)                          */
    uint8_t  found;       /* 1 = at least one valid record exists                                 */
    uint8_t  active;      /* page (0/1) holding the maximum; the page to append to                */
    uint8_t  active_ok;   /* 1 = `active` has a valid header                                      */
    uint32_t next;        /* first free record slot in `active` (== nslots when the page is full) */
} aesfh_lease_state;

/* Where the next record goes. erase_page is 0/1 = erase that page and write a header first (then the
 * record lands in slot 0 of it), or 0xFF = append to `page` at `slot` with no erase. */
typedef struct { uint8_t page; uint8_t erase_page; uint32_t slot; } aesfh_lease_plan;

/* `role` carries two bits: bit0 = the role (IV_0 bit31), bit1 = AESFH_ROLE_SET (assigned deliberately). */
#define AESFH_ROLE_SET 2u
static inline uint32_t aesfh_lease_rec(uint32_t hi, uint8_t role)
{
    return ((uint32_t)(role & 1u) << 31) | ((uint32_t)((role >> 1) & 1u) << 30) | (hi & AESFH_LEASE_HI_MASK);
}
static inline uint32_t aesfh_lease_nslots(uint32_t words)
{
    return (words - AESFH_LEASE_HDR_WORDS) / AESFH_LEASE_REC_WORDS;
}

/* Read both pages. `words` is the page size in 32-bit words (512 for a 2 KB page). */
void aesfh_lease_scan(const uint32_t *pa, const uint32_t *pb, uint32_t words, aesfh_lease_state *st);

/* Decide where the next record goes, given a scan. */
aesfh_lease_plan aesfh_lease_next(const aesfh_lease_state *st, uint32_t words);

/* The storage the log lives in. The firmware binds these to internal flash; the host test binds them
 * to a flash MODEL (program-once AND semantics, page erase to 0xFF) that can lose power mid-write. */
typedef struct {
    const uint32_t *(*page)(void *ctx, int pg);                                   /* read-only view */
    int (*erase)(void *ctx, int pg);                                              /* 1 = ok         */
    int (*program)(void *ctx, int pg, uint32_t word, const uint32_t *v, int n);  /* 1 = ok         */
    void    *ctx;
    uint32_t words;                                                               /* words per page */
} aesfh_lease_io;

/* Append one record (hi, role) and VERIFY it by re-scanning: returns 1 only when the log now reads
 * back exactly (hi, role). Callers must pass hi strictly greater than the current maximum. */
int aesfh_lease_commit(const aesfh_lease_io *io, uint32_t hi, uint8_t role);

/* ---- the v3 over counter built on it ------------------------------------------------------------ */
#define AESFH_OVERCTR_LEASE 16u        /* overs reserved per record: <= 15 skipped per reboot */
typedef struct { uint32_t over, hi; uint8_t role; } aesfh_overctr;

/* Boot: resume at the persisted mark (every over below it may have been used). */
void aesfh_overctr_boot(aesfh_overctr *c, const aesfh_lease_io *io);
/* Make sure the NEXT take needs no flash write: persist a new lease now if the current one is spent.
 * Returns 1 = the next take is guaranteed to succeed; 0 = the lease could not be persisted or the
 * 19-bit space is exhausted. The TX calls this BEFORE keying, so a lease failure refuses the over instead
 * of airing one whose IV uniqueness is not guaranteed. */
int  aesfh_overctr_reserve(aesfh_overctr *c, const aesfh_lease_io *io);
/* The same guarantee for the next `n` takes (n >= 1; reserve() is n = 1). The v3 TX's slot-parity rule can take TWO
 * indices for one over (the first is wasted when its LSB is not the key slot's), so the pre-key check must reserve two.
 * With one, the second take could need a flash commit inside the key, and a failed commit would key on an index ABOVE
 * the persisted mark, which a reboot inside the same 30 s slot would draw again (same seed, slot and IV_0). */
int  aesfh_overctr_reserve_n(aesfh_overctr *c, const aesfh_lease_io *io, uint32_t n);
/* Take the next over index into *over. Persists a new lease FIRST when the current one is spent.
 * Returns 1 = safe to use; 0 = the lease could not be persisted or the 19-bit space is exhausted —
 * the caller must treat IV uniqueness across a reboot as NOT guaranteed (and record a fault). *over
 * is still a value unique within this boot. */
int  aesfh_overctr_take(aesfh_overctr *c, const aesfh_lease_io *io, uint32_t *over);
/* Change the stored role (0/1) and mark it ASSIGNED. Writes a record so it survives a reboot; the over
 * counter is unaffected (it is one monotonic sequence across both roles). Returns 1 on a verified write. */
int  aesfh_overctr_set_role(aesfh_overctr *c, const aesfh_lease_io *io, uint8_t role);
/* Put back an EARLIER role exactly as it was read (`c->role`: bit0 role, bit1 ASSIGNED) — including
 * "unassigned", which set_role cannot express. An undone pairing must return the role WITH the seed it belongs to:
 * a seed restored under the new pairing's role can leave both radios of the old pair on the same IV_0 half.
 * Same record discipline as set_role. Returns 1 on a verified write. */
int  aesfh_overctr_put_role(aesfh_overctr *c, const aesfh_lease_io *io, uint8_t raw);

#endif
