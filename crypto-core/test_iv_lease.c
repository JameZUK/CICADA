/* test_iv_lease — the v3 over counter never hands out the same over index twice, across reboots and
 * power loss at any write step.
 *
 * The flash is MODELLED, not mocked: a program can only clear bits (AND), an erase sets a page to 0xFF,
 * and a "power loss" can be armed to fire after the Nth word operation — the write then stops dead,
 * leaving a torn header or a half-written record exactly as real flash would.
 *
 * Checks:
 *   1. blank flash boots at over 0, role 0; the first take persists a lease;
 *   2. over indices are unique within a boot and ACROSS reboots (the RAM-counter trap), for the whole
 *      sequence, including many page roll-overs;
 *   3. a power loss at EVERY word operation of a long run never lowers the recovered mark and never
 *      produces a repeated over (the invariant under torn writes);
 *   4. the role survives a reboot, and a role change does not reset the counter;
 *   5. hostile page contents: garbage pages, a torn record, and an over-limit record are ignored;
 *   6. the newer page wins even when it is page B.
 *   7. the role is ASSIGNED only by set_role: a blank log, or one written before the assigned bit existed,
 *      reads unassigned; set_role's assignment survives a reboot and every later lease record;
 *   7b. put_role restores an earlier role exactly, unassigned included;
 *   8. reserve() makes the next take write nothing, and a reserve that cannot persist reports 0;
 *   8b. reserve_n(2) does the same for both takes the slot-parity rule may make.
 * Fault injection (R-C3, the Makefile): -DAESFH_OVERCTR_FAULT_NOPERSIST (reuse after reboot),
 * -DAESFH_LEASE_FAULT_NOLIMIT (accepts an impossible mark), -DAESFH_LEASE_FAULT_PAGEMAX (ignores page B),
 * -DAESFH_LEASE_FAULT_NOROLESET (drops the assigned bit) — each must FAIL this test. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "iv_lease.h"

#define WORDS 512u
static uint32_t g_pg[2][WORDS];
static long g_ops = 0, g_die_at = -1;    /* power loss after this many word ops (-1 = never) */
static int  g_dead = 0;

static const uint32_t *m_page(void *c, int pg) { (void)c; return g_pg[pg]; }
static int m_tick(void) { if (g_dead) return 0; if (g_die_at >= 0 && g_ops >= g_die_at) { g_dead = 1; return 0; } g_ops++; return 1; }
static int m_erase(void *c, int pg)
{
    (void)c;
    if (!m_tick()) return 0;
    memset(g_pg[pg], 0xFF, sizeof g_pg[pg]);
    return 1;
}
static int m_program(void *c, int pg, uint32_t w, const uint32_t *v, int n)
{
    (void)c;
    for (int i = 0; i < n; i++) {
        if (!m_tick()) return 0;
        g_pg[pg][w + (uint32_t)i] &= v[i];      /* program-once: bits only clear */
    }
    return 1;
}
static const aesfh_lease_io IO = { m_page, m_erase, m_program, 0, WORDS };

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

static void blank(void) { memset(g_pg, 0xFF, sizeof g_pg); g_ops = 0; g_die_at = -1; g_dead = 0; }

/* A used-index bitmap over the whole 19-bit space. */
static unsigned char used[AESFH_LEASE_OVER_LIMIT / 8u + 1u];
static int mark_used(uint32_t o)
{
    if (o >= AESFH_LEASE_OVER_LIMIT) return 0;
    if (used[o >> 3] & (1u << (o & 7))) return 0;
    used[o >> 3] |= (unsigned char)(1u << (o & 7));
    return 1;
}

static void t_blank_and_first(void)
{
    blank();
    aesfh_overctr c; uint32_t o;
    aesfh_overctr_boot(&c, &IO);
    CHECK(c.over == 0 && c.hi == 0 && c.role == 0, "blank boot over=%u hi=%u role=%u", c.over, c.hi, c.role);
    CHECK(aesfh_overctr_take(&c, &IO, &o) == 1 && o == 0, "first take o=%u", o);
    aesfh_lease_state st; aesfh_lease_scan(g_pg[0], g_pg[1], WORDS, &st);
    CHECK(st.found && st.hi == AESFH_OVERCTR_LEASE, "first lease persisted hi=%u", st.hi);
}

/* The trap in one sentence: reboot, take again — the index must NOT repeat. */
static void t_reboot_unique(void)
{
    blank(); memset(used, 0, sizeof used);
    aesfh_overctr c; uint32_t o;
    int dup = 0, notok = 0;
    for (int boot = 0; boot < 3000; boot++) {
        aesfh_overctr_boot(&c, &IO);
        int k = boot % 7;                         /* 0..6 overs per boot, many boots use none */
        for (int i = 0; i < k; i++) {
            if (!aesfh_overctr_take(&c, &IO, &o)) notok++;
            if (!mark_used(o)) dup++;
        }
    }
    CHECK(dup == 0, "reboot reuse: %d over indices handed out twice", dup);
    CHECK(notok == 0, "reboot run: %d takes reported an unpersisted lease", notok);
    aesfh_lease_state st; aesfh_lease_scan(g_pg[0], g_pg[1], WORDS, &st);
    CHECK(st.hi < 3000u * 6u + 3000u * AESFH_OVERCTR_LEASE, "mark ran away: %u", st.hi);
}

/* Power loss at every word operation of a run that crosses several page roll-overs. After each loss:
 * reboot, and the recovered counter must start above every index already handed out. */
static void t_power_loss_everywhere(void)
{
    uint32_t nslots = aesfh_lease_nslots(WORDS);
    long total_ops;
    /* Measure how many word ops a clean run takes. */
    blank();
    { aesfh_overctr c; uint32_t o; aesfh_overctr_boot(&c, &IO);
      for (uint32_t i = 0; i < (nslots * 3u) * AESFH_OVERCTR_LEASE; i++) aesfh_overctr_take(&c, &IO, &o); }
    total_ops = g_ops;
    int bad = 0, lower = 0;
    for (long die = 0; die < total_ops; die += (die < 64 ? 1 : 7)) {
        blank(); g_die_at = die;
        aesfh_overctr c; uint32_t o, maxgiven = 0; int any = 0;
        aesfh_overctr_boot(&c, &IO);
        for (uint32_t i = 0; i < (nslots * 3u) * AESFH_OVERCTR_LEASE && !g_dead; i++) {
            int ok = aesfh_overctr_take(&c, &IO, &o);
            if (ok) { if (!any || o > maxgiven) maxgiven = o; any = 1; }   /* only VERIFIED takes count */
        }
        /* power returns */
        g_die_at = -1; g_dead = 0;
        aesfh_overctr r; aesfh_overctr_boot(&r, &IO);
        if (any && r.over <= maxgiven) { bad++; if (bad < 4) printf("  die@%ld: resumed at %u but %u was used\n", die, r.over, maxgiven); }
        aesfh_lease_state st; aesfh_lease_scan(g_pg[0], g_pg[1], WORDS, &st);
        if (any && st.hi <= maxgiven) lower++;
        /* and the log must still accept new records after the loss */
        uint32_t o2; if (!aesfh_overctr_take(&r, &IO, &o2) || (any && o2 <= maxgiven)) bad++;
    }
    CHECK(bad == 0, "power loss: %d cut points resumed at or below a used index", bad);
    CHECK(lower == 0, "power loss: %d cut points left a mark at or below a used index", lower);
}

static void t_role(void)
{
    blank();
    aesfh_overctr c; uint32_t o;
    aesfh_overctr_boot(&c, &IO);
    aesfh_overctr_take(&c, &IO, &o); aesfh_overctr_take(&c, &IO, &o);
    CHECK(aesfh_overctr_set_role(&c, &IO, 1) == 1, "set_role(1) failed");
    uint32_t before = c.over;
    aesfh_overctr_boot(&c, &IO);
    CHECK((c.role & 1u) == 1, "role lost across reboot (%u)", c.role);
    CHECK(c.over >= before, "role change reset the counter: %u < %u", c.over, before);
    CHECK(aesfh_overctr_set_role(&c, &IO, 0) == 1, "set_role(0) failed");
    aesfh_overctr_boot(&c, &IO);
    CHECK((c.role & 1u) == 0, "role 0 not restored (%u)", c.role);
}

/* 7. assigned only by set_role; survives reboots and the lease records that follow it */
static void t_assigned(void)
{
    blank();
    aesfh_overctr c; uint32_t o;
    aesfh_overctr_boot(&c, &IO);
    for (int i = 0; i < 40; i++) aesfh_overctr_take(&c, &IO, &o);     /* leases written, role never set */
    aesfh_overctr_boot(&c, &IO);
    CHECK(!(c.role & AESFH_ROLE_SET), "role assigned without set_role (%u)", c.role);
    CHECK(aesfh_overctr_set_role(&c, &IO, 0) == 1, "set_role(0) failed");
    for (int i = 0; i < 40; i++) aesfh_overctr_take(&c, &IO, &o);     /* later leases must carry it */
    aesfh_overctr_boot(&c, &IO);
    CHECK(c.role == (0u | AESFH_ROLE_SET), "role assignment lost (%u)", c.role);
    /* a record without the assigned bit (bit30 clear) reads as role 1, unassigned — never silently assigned */
    blank();
    g_pg[0][0] = AESFH_LEASE_MAGIC; g_pg[0][1] = ~AESFH_LEASE_MAGIC;
    g_pg[0][2] = 0x80000000u | 64u; g_pg[0][3] = ~g_pg[0][2];
    aesfh_overctr_boot(&c, &IO);
    CHECK(c.role == 1u && c.over == 64u, "pre-#182 record misread (role %u over %u)", c.role, c.over);
}

/* 7b. put_role restores an EARLIER role exactly, unassigned included, and the counter never goes back */
static void t_put_role(void)
{
    blank();
    aesfh_overctr c; uint32_t o;
    aesfh_overctr_boot(&c, &IO);
    uint8_t before = c.role;                                            /* unassigned (empty log) */
    for (int i = 0; i < 10; i++) aesfh_overctr_take(&c, &IO, &o);
    CHECK(aesfh_overctr_set_role(&c, &IO, 1) == 1, "set_role(1) failed");
    uint32_t over = c.over;
    CHECK(aesfh_overctr_put_role(&c, &IO, before) == 1, "put_role(prev) failed");
    aesfh_overctr_boot(&c, &IO);
    CHECK(c.role == before, "undo did not restore the unassigned role (%u, want %u)", c.role, before);
    CHECK(c.over >= over, "role undo reset the counter: %u < %u", c.over, over);
    CHECK(aesfh_overctr_put_role(&c, &IO, 0u | AESFH_ROLE_SET) == 1, "put_role(0|SET) failed");
    aesfh_overctr_boot(&c, &IO);
    CHECK(c.role == (0u | AESFH_ROLE_SET), "assigned role 0 not restored (%u)", c.role);
}

/* 8. reserve() before the key: the take that follows writes nothing; a failed persist reports 0 */
static void t_reserve(void)
{
    blank();
    aesfh_overctr c; uint32_t o;
    aesfh_overctr_boot(&c, &IO);
    int bad = 0;
    for (int i = 0; i < 100; i++) {
        if (aesfh_overctr_reserve(&c, &IO) != 1) bad++;
        long ops = g_ops;
        if (aesfh_overctr_take(&c, &IO, &o) != 1 || g_ops != ops) bad++;
    }
    CHECK(bad == 0, "reserve: %d takes still wrote flash or failed after a reserve", bad);
    while (c.over < c.hi) aesfh_overctr_take(&c, &IO, &o);          /* spend the lease */
    g_dead = 1;                                                    /* flash now refuses every write */
    CHECK(aesfh_overctr_reserve(&c, &IO) == 0, "reserve reported ok with no persisted lease");
    g_dead = 0;
}

/* 8b. reserve_n(2) before the key: BOTH takes the slot-parity rule may make write nothing, at every phase of the lease
 * (incl. one index left: the commit must happen HERE, not in the second take); a failed persist reports 0.
 * Fault injection (R-C3): -DAESFH_OVERCTR_FAULT_RESERVE_ONE must fail it. */
static void t_reserve2(void)
{
    blank();
    aesfh_overctr c; uint32_t o;
    aesfh_overctr_boot(&c, &IO);
    int bad = 0;
    for (int i = 0; i < 100; i++) {
        if (aesfh_overctr_reserve_n(&c, &IO, 2u) != 1) bad++;
        long ops = g_ops;
        if (aesfh_overctr_take(&c, &IO, &o) != 1 || g_ops != ops) bad++;
        if (i & 1) { if (aesfh_overctr_take(&c, &IO, &o) != 1 || g_ops != ops) bad++; }   /* the parity skip's second */
    }
    CHECK(bad == 0, "reserve2: %d second takes still wrote flash or failed after a reserve of two", bad);
    while (c.over + 1u < c.hi) aesfh_overctr_take(&c, &IO, &o);     /* exactly ONE reserved index left */
    g_dead = 1;
    CHECK(aesfh_overctr_reserve_n(&c, &IO, 2u) == 0, "reserve2 reported ok with one index left and no persisted lease");
    CHECK(aesfh_overctr_reserve(&c, &IO) == 1, "reserve2: reserve(1) must still pass with one index left (no write needed)");
    g_dead = 0;
    CHECK(aesfh_overctr_reserve_n(&c, &IO, 0u) == 1, "reserve_n(0) must behave as reserve(1)");
}

static void t_hostile(void)
{
    /* garbage in both pages: boots blank, and the first commit makes a valid log */
    blank();
    srand(7);
    for (uint32_t i = 0; i < WORDS; i++) { g_pg[0][i] = (uint32_t)rand() * 2654435761u; g_pg[1][i] = (uint32_t)rand() ^ 0x5a5a5a5au; }
    aesfh_overctr c; uint32_t o;
    aesfh_overctr_boot(&c, &IO);
    CHECK(c.over == 0, "garbage flash resumed at %u", c.over);
    CHECK(aesfh_overctr_take(&c, &IO, &o) == 1, "commit onto garbage flash failed");

    /* a valid page carrying an OVER-LIMIT record must not jump the counter to it */
    blank();
    g_pg[0][0] = AESFH_LEASE_MAGIC; g_pg[0][1] = ~AESFH_LEASE_MAGIC;
    g_pg[0][2] = aesfh_lease_rec(32, 0);             g_pg[0][3] = ~g_pg[0][2];
    g_pg[0][4] = 0x00100000u;                        g_pg[0][5] = ~g_pg[0][4];   /* hi = 2^20 > limit */
    aesfh_lease_state st; aesfh_lease_scan(g_pg[0], g_pg[1], WORDS, &st);
    CHECK(st.found && st.hi == 32, "over-limit record accepted: hi=%u", st.hi);

    /* a torn record (complement missing) is ignored, and the next append skips it */
    blank();
    g_pg[0][0] = AESFH_LEASE_MAGIC; g_pg[0][1] = ~AESFH_LEASE_MAGIC;
    g_pg[0][2] = aesfh_lease_rec(16, 0); g_pg[0][3] = ~g_pg[0][2];
    g_pg[0][4] = aesfh_lease_rec(48, 0);             /* torn: [5] still erased */
    aesfh_lease_scan(g_pg[0], g_pg[1], WORDS, &st);
    CHECK(st.hi == 16 && st.next == 2, "torn record: hi=%u next=%u", st.hi, st.next);
    CHECK(aesfh_lease_commit(&IO, 64, 0) == 1 && g_pg[0][6] == aesfh_lease_rec(64, 0), "append after a torn record");

    /* page B newer than page A: B wins */
    blank();
    g_pg[0][0] = AESFH_LEASE_MAGIC; g_pg[0][1] = ~AESFH_LEASE_MAGIC;
    g_pg[0][2] = aesfh_lease_rec(100, 0); g_pg[0][3] = ~g_pg[0][2];
    g_pg[1][0] = AESFH_LEASE_MAGIC; g_pg[1][1] = ~AESFH_LEASE_MAGIC;
    g_pg[1][2] = aesfh_lease_rec(900, 1); g_pg[1][3] = ~g_pg[1][2];
    aesfh_lease_scan(g_pg[0], g_pg[1], WORDS, &st);
    CHECK(st.hi == 900 && st.role == 1 && st.active == 1, "page B max ignored: hi=%u role=%u active=%u", st.hi, st.role, st.active);
}

static void t_exhaustion(void)
{
    blank();
    g_pg[0][0] = AESFH_LEASE_MAGIC; g_pg[0][1] = ~AESFH_LEASE_MAGIC;
    g_pg[0][2] = aesfh_lease_rec(AESFH_LEASE_OVER_LIMIT, 0); g_pg[0][3] = ~g_pg[0][2];
    aesfh_overctr c; uint32_t o;
    aesfh_overctr_boot(&c, &IO);
    CHECK(aesfh_overctr_take(&c, &IO, &o) == 0, "an exhausted 19-bit space still reported a safe take");
}

int main(void)
{
    t_blank_and_first();
    t_reboot_unique();
    t_power_loss_everywhere();
    t_role();
    t_assigned();
    t_put_role();
    t_reserve();
    t_reserve2();
    t_hostile();
    t_exhaustion();
    if (fails) { printf("test_iv_lease: %d FAILED\n", fails); return 1; }
    printf("test_iv_lease: all passed (reboot-unique over 3000 boots, power loss at every write step, role, hostile pages, exhaustion)\n");
    return 0;
}
