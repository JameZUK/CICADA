/* MON-TU-GUARD */
#ifndef MON_UNIT_IO
#error "phonebook.inc.c must be #included AFTER io.inc.c"
#endif
#ifndef MON_UNIT_CTLXCH
#error "phonebook.inc.c must be #included AFTER ctl_xch.inc.c — the NAME_ADVERT is an xch job"
#endif
#ifndef MON_UNIT_RADIO_ID
#error "phonebook.inc.c must be #included AFTER radio_id.inc.c — who we are is rid_get_name() + rid_dmr_id()"
#endif
#define MON_UNIT_PHONEBOOK 1
/* phonebook.inc.c — amalgamation unit. The roster: who else is on this net, and what to call them.
 *
 * ── What this is
 * crypto-core owns the phonebook — aesfh_pb_init/find/seen/set_name/find_dmrid/age, plus the NAME_ADVERT codec
 * (aesfh_name_advert / aesfh_name_open), all host-tested by crypto-core/test_control.c. This file is the firmware's
 * instance (g_pb) and its glue: nothing here re-implements the roster.
 *
 * ── Why it is load-bearing
 * A radio has two identities and they are not the same number:
 *     · the net index (idx) — what the authenticated control channel speaks: CALL, CALL_ACK, presence.
 *     · the 24-bit DMR ID  — what the air speaks: the LC of an actual voice call.
 * The call FSM works entirely in idx. The LC it must eventually address works entirely in DMR ID.
 * Without a map between them, an outgoing call could be set up but never addressed, and an incoming one could
 * only ever be labelled with a bare number.
 *
 * The binding arrives as one authenticated statement: `dmr_id[3] || name`, sent under the net root by the only radio
 * that knows its own binding, so "idx N is DMR ID X and is called Y" is asserted once, by the right party, and is
 * either authentic or discarded. control.h argues this at length and it is why the id rides with the name rather than
 * being correlated from two paths that may not line up. It rides three messages, one encoding (control.c
 * id_tail_put/get): the NAME_ADVERT, and the tail of every time-sync ask and reply — so a roster fills at the first
 * time sync, unattended.
 *
 * ── How the roster fills (no manual entry, by design)
 *   (a) Presence: every message that survives the trust boundary proves its sender is on the air, so
 *       ctlm_deliver calls pb_note_heard() for every authenticated message — not only for
 *       AESFH_CT_PRESENCE. A CALL_ACK is just as good evidence of presence as a presence beacon.
 *   (b) Identity: pb_learn() — the one writer of a peer's DMR ID and name — from the time-sync ask/reply tails
 *       (timesync_wire.inc.c) and from a NAME_ADVERT (pb_rx_ctl).
 *   (c) The store: the IDs and names (not presence, not RSSI) are kept in the NAND settings store, object NVO_PB, and
 *       come back at boot — named, not present, never heard this boot. The UTC hour each peer was last heard is kept
 *       beside them, object NVO_PBH (#116): who a Radio Check expects to answer after a reboot.
 * An entry is never deleted by aging — aesfh_pb_age only clears `present`, so a name learned once
 * survives the peer going quiet. That is deliberate: the name is the expensive part.
 *
 * ── What this file deliberately does not do
 *   1. It does not advert on a timer. An automatic periodic transmission is an emission nobody asked for. Names ride
 *      the time sync the radio already does (the ask/reply it would send anyway), and a NAME_ADVERT goes out only as
 *      pairing's last step (pb_pair_confirmed) or when asked (`pb advert`) — both as ctl_xch jobs, the one keyer.
 *   2. It does not switch the control plane to private addressing unconditionally. See call_emit:
 *      the peer's DMR ID is used when known and the existing group broadcast is the fallback, and
 *      the fallback is counted.
 * Threads: the console thread (ctlm_deliver, the idle tick, `pb`), except pb_note_caller (two stores from the RX hot
 * path). The store is never written while a call is up.
 */

/* ctl_msg.inc.c is included immediately after this file — it is the trust boundary that feeds the
 * roster, so it has to come later. Its seed test is the one thing this file needs from it, and a
 * forward-declared function is how this tree reaches forward (the cbstash_push / call_rx_ctl
 * precedent). Declaring the accessor, not duplicating the test, keeps one definition of "is there
 * a net root at all". */
static int ctlm_seed_present(void);
static int ctlm_enc_ready(void);   /* ctl_msg.inc.c: seed and a set clock (NAME_ADVERT is encrypted) */
static int radio_rx_call_active(void);   /* mode_dmr.inc.c (later): a store write is held while a call is up */

static aesfh_pb_t g_pb;
static uint8_t    g_pb_ready;
static uint32_t   g_pb_air;      /* bit i: entry i's ID/name came over the air this boot (else from the store) */

static uint32_t g_pb_heard;      /* authenticated messages attributed to a roster entry */
static uint32_t g_pb_adv_tx;     /* NAME_ADVERTs sent      */
static uint32_t g_pb_adv_rx;     /* NAME_ADVERTs accepted  */
static uint32_t g_pb_adv_bad;    /* NAME_ADVERTs that failed to open — bad MAC/replay/malformed */
static uint32_t g_pb_full;       /* upserts refused because the roster is at AESFH_PB_MAX */
static uint32_t g_pb_learned;    /* identities that changed an entry (a new peer, a new name, a new DMR ID) */

/* Not heard within this -> `present` clears. The entry and its name are kept (aesfh_pb_age only
 * touches the flag), so this is "is it here now", never "forget who it was". */
#define PB_TTL_MS   300000u      /* 5 minutes */
#define PB_AGE_MS     5000u      /* how often the sweep runs */

/* ── The store: object NVO_PB ───────────────────────────────────────────────────────────────────────────────────────────────
 * Only what a peer asserted (idx, DMR ID, name), in roster order. A save is made only when one of those changed (pb_learn,
 * pb_clear) — presence and RSSI are never stored, so traffic alone costs no NAND program here (the heard hour, NVO_PBH
 * below, costs one an hour at most). At most PB_STORE_N peers (one
 * store entry is NV_MAX = 264 B); with more named peers than that, the most recently heard are kept and the rest relearned at
 * their next handshake. Saved 2 s after the last change on the real-time clock (the channel store's rule), never while a call
 * is up. */
#define PB_VER              1u
#define PB_STORE_N          12u
#define PB_SAVE_DEBOUNCE_MS 2000u
typedef struct { uint8_t idx, id[3], len; char name[AESFH_PB_NAME]; } pb_srec;   /* 21 B: id big-endian, as on the wire */
typedef struct { uint8_t n, _pad[3]; pb_srec e[PB_STORE_N]; } pb_store_t;
_Static_assert(sizeof(pb_store_t) == 256u && sizeof(pb_store_t) <= NV_MAX, "the roster is one store object");
static uint8_t  g_pb_dirty;
static uint32_t g_pb_dirty_ms;   /* g_boot_ms when an ID or name last changed */
static uint32_t g_pb_saves, g_pb_save_fail, g_pb_loaded;
static void pb_mark_dirty(void) { g_pb_dirty = 1u; g_pb_dirty_ms = g_boot_ms; }
static uint8_t pb_name_len(const aesfh_pb_entry *e)
{ uint8_t n = 0; if (e->named) while (n < AESFH_PB_NAME && e->name[n]) n++; return n; }

static void pb_load(void)
{
    pb_store_t r;
    if (!nvs_get(NVO_PB, PB_VER, &r, sizeof r) || r.n > PB_STORE_N) return;
    for (uint8_t i = 0; i < r.n; i++) {
        const pb_srec *s = &r.e[i];
        const uint32_t id = ((uint32_t)s->id[0] << 16) | ((uint32_t)s->id[1] << 8) | s->id[2];
        if (s->len > AESFH_PB_NAME || (!id && !s->len)) continue;
        /* named + the ID; not present and never heard this boot (last_heard 0) — the same upsert an advert uses */
        if (!aesfh_pb_set_name(&g_pb, s->idx, id, s->name, s->len, 0u)) break;
        if (!s->len) aesfh_pb_find(&g_pb, s->idx)->named = 0;
        g_pb_loaded++;
    }
}
/* ── The hour each peer was last heard (#116): object NVO_PBH ────────────────────────────────────────────────────────────────
 * A Radio Check keeps stepping up power while a member it EXPECTS has not answered — one present now, or one heard within
 * AESFH_PB_RECENT_H hours by the clock (crypto-core aesfh_pb_expected; operator 2026-12-02 "Keep ramping for unheard",
 * "Store last-heard time"). The hour is the entry's heard_h (UTC hours, aesfh_pb_hour), stamped on every authenticated
 * message while the clock is plausible, and stored so a reboot keeps it: one record per heard peer, saved when an hour
 * changes (so at most once an hour while peers are heard), 2 s settled and never mid-call — the names' rule. A peer not
 * heard for more than a day is neither stored nor loaded. A peer with no stored name comes back from it as an unnamed
 * entry: not present, not heard this boot, but expected. */
#define PBH_VER 1u
typedef struct { uint16_t idx, h; } pbh_srec;
typedef struct { uint8_t n, _pad[3]; pbh_srec e[AESFH_PB_MAX]; } pbh_store_t;
_Static_assert(sizeof(pbh_store_t) <= NV_MAX, "the heard hours are one store object");
_Static_assert(NVO_PBH < NV_NOBJ, "the heard hours have an object of the settings store");
static uint8_t  g_pbh_dirty;
static uint32_t g_pbh_dirty_ms, g_pbh_saves, g_pbh_save_fail, g_pbh_loaded;
/* the clock's hour now, or 0 when the clock cannot be trusted (then a stored hour is neither stamped nor judged) */
static uint16_t pb_hour_now(void) { return rtc_plausible() ? aesfh_pb_hour(rtc_read()) : 0u; }
static int pbh_stale(uint16_t h, uint16_t now) { return now && (uint16_t)(now - h) > AESFH_PB_RECENT_H; }
static void pbh_load(void)
{
    pbh_store_t r; const uint16_t now = pb_hour_now();
    if (!nvs_get(NVO_PBH, PBH_VER, &r, sizeof r) || r.n > AESFH_PB_MAX) return;
    for (uint8_t i = 0; i < r.n; i++) {
        aesfh_pb_entry *e;
        if (!r.e[i].h || pbh_stale(r.e[i].h, now)) continue;          /* older than a day: forgotten */
        e = aesfh_pb_find(&g_pb, r.e[i].idx);
        if (!e) {                                                    /* heard, never named: an unnamed entry */
            if (!aesfh_pb_set_name(&g_pb, r.e[i].idx, 0u, "", 0u, 0u)) break;
            e = aesfh_pb_find(&g_pb, r.e[i].idx); e->named = 0;
        }
        e->heard_h = r.e[i].h;
        g_pbh_loaded++;
    }
}
static void pbh_save(void)
{
    pbh_store_t r; const uint16_t now = pb_hour_now(); unsigned n = 0;
    memset(&r, 0, sizeof r);                       /* every byte decided */
    for (uint16_t i = 0; i < g_pb.n; i++) {
        const aesfh_pb_entry *e = &g_pb.e[i];
        if (!e->heard_h || pbh_stale(e->heard_h, now)) continue;
        r.e[n].idx = e->idx; r.e[n].h = e->heard_h; n++;
    }
    r.n = (uint8_t)n;
    g_pbh_saves++;
    if (!nvs_put(NVO_PBH, PBH_VER, &r, sizeof r)) g_pbh_save_fail++;   /* E-0403 noted by the store; RAM keeps the hours */
}
static void pbh_mark_dirty(void) { g_pbh_dirty = 1u; g_pbh_dirty_ms = g_boot_ms; }

static void pb_save(void)
{
    pb_store_t r; uint8_t pick[AESFH_PB_MAX]; unsigned n = 0, i, k;
    memset(&r, 0, sizeof r);                       /* every byte decided: an unchanged roster stores the identical object */
    for (i = 0; i < g_pb.n; i++)
        if (g_pb.e[i].idx <= 0xFFu && (g_pb.e[i].dmr_id || pb_name_len(&g_pb.e[i]))) pick[n++] = (uint8_t)i;
    while (n > PB_STORE_N) {                       /* more than fit: drop the one heard longest ago (0 = not this boot) */
        unsigned old = 0;
        for (k = 1; k < n; k++) if ((int32_t)(g_pb.e[pick[k]].last_heard - g_pb.e[pick[old]].last_heard) < 0) old = k;
        pick[old] = pick[--n];
    }
    r.n = (uint8_t)n;
    for (i = 0; i < n; i++) {
        const aesfh_pb_entry *e = &g_pb.e[pick[i]]; pb_srec *s = &r.e[i];
        s->idx = (uint8_t)e->idx;
        s->id[0] = (uint8_t)(e->dmr_id >> 16); s->id[1] = (uint8_t)(e->dmr_id >> 8); s->id[2] = (uint8_t)e->dmr_id;
        s->len = pb_name_len(e);
        for (k = 0; k < s->len; k++) s->name[k] = e->name[k];
    }
    g_pb_saves++;
    if (!nvs_put(NVO_PB, PB_VER, &r, sizeof r)) g_pb_save_fail++;   /* E-0403 noted by the store; the entries stay in RAM */
}

/* g_menu_ms is the 1 ms tick the whole tree already uses (call_fsm, bt, tones), and it tracks real time. Deliberately
 * not rtc_read(): last-heard is an elapsed measure and wants a monotonic counter, not a wall clock that time sync or
 * GPS may legitimately step underneath it. */
static void pb_init(void)
{
    if (g_pb_ready) return;
    aesfh_pb_init(&g_pb); g_pb_air = 0u;
    g_pb_ready = 1;
#ifndef PB_FAULT_NO_LOAD                   /* R-C3: the store is written but never read back -> settingsstorehost FAILS */
    pb_load();
#endif
#ifndef PB_FAULT_HOURS_NO_LOAD             /* R-C3: the heard hours are written but never read back -> settingsstorehost FAILS */
    pbh_load();
#endif
}

/* Every authenticated message is evidence its sender exists. `rssi_raw` is that message's signal (raw 0x1B, the
 * in-slot peak across its bursts — ctlm_deliver), converted by the one rule (rssi_raw_rel: dB above the cal anchor).
 * Note: not a live read at delivery — by then that reads the idle floor or an arbitrary TDMA phase, not the sender's
 * signal (one fixed link read anywhere in a ~30 dB range that way). */
static void pb_note_heard(uint16_t idx, uint16_t rssi_raw)
{
    aesfh_pb_entry *e;
    pb_init();
    e = aesfh_pb_seen(&g_pb, idx, rssi_raw_rel(rssi_raw), g_menu_ms);
    if (!e) { g_pb_full++; return; }
    g_pb_heard++;
#ifdef PB_FAULT_DIRTY_ON_HEARD             /* R-C3: presence rewrites the store -> settingsstorehost FAILS */
    pb_mark_dirty();
#endif
    /* the hour it was heard (#116): a store write only when the hour moves on, never for each message */
    { const uint16_t h = pb_hour_now();
      if (h && e->heard_h != h) {
          e->heard_h = h;
#ifndef PB_FAULT_HOURS_NOT_STORED          /* R-C3: the hour is kept in RAM only -> settingsstorehost FAILS */
          pbh_mark_dirty();
#endif
      } }
}

/* The one writer of a peer's DMR ID and name, from an authenticated statement of it (a time-sync tail, a NAME_ADVERT).
 * dmr_id 0 + len 0 = the message carried none (an older peer; a radio whose encryption is not ready): nothing to learn. The
 * store is marked dirty only when what is stored changed — a peer's every handshake repeats the same identity. */
static void pb_learn(uint16_t idx, uint32_t dmr_id, const char *name, uint8_t len)
{
    aesfh_pb_entry *e; unsigned i; int same;
    if (!dmr_id && !len) return;
    if (len > AESFH_PB_NAME) len = AESFH_PB_NAME;
    pb_init();
    e = aesfh_pb_find(&g_pb, idx);
    same = e && e->dmr_id == dmr_id && pb_name_len(e) == len;
    for (i = 0; same && i < len; i++) same = e->name[i] == name[i];
    if (same) { g_pb_air |= 1u << (unsigned)(e - g_pb.e); return; }
    /* a DMR ID is one radio: another index still claiming it is stale (that radio was re-paired into another role) — its
     * binding goes, or pb_name_for_dmrid could name a caller after the wrong entry */
    for (i = 0; dmr_id && i < g_pb.n; i++)
        if (g_pb.e[i].idx != idx && g_pb.e[i].dmr_id == dmr_id) { g_pb.e[i].dmr_id = 0; g_pb.e[i].named = 0; g_pb.e[i].name[0] = 0; }
    if (!aesfh_pb_set_name(&g_pb, idx, dmr_id, name, len, g_menu_ms)) { g_pb_full++; return; }
    e = aesfh_pb_find(&g_pb, idx);
    if (!len) e->named = 0;
    g_pb_air |= 1u << (unsigned)(e - g_pb.e);
    g_pb_learned++;
    pb_mark_dirty();
    if (len) { char b[UI_MSG_MAX + 1]; char *q = b; const char *p = "KNOWN: ";
      while (*p) *q++ = *p++;
      for (i = 0; i < len && (q - b) < (int)UI_MSG_MAX - 1; i++) *q++ = name[i];
      *q = 0; ui_notify(UI_INFO, b); }
}

/* who this radio is, for an identity tail or a NAME_ADVERT: the radio name (the menu holds it to AESFH_PB_NAME) + DMR ID */
static void pb_me(aesfh_ident *me)
{
    char nm[AESFH_PB_NAME + 1]; uint8_t n = 0;
    rid_get_name(nm, sizeof nm);
    while (n < AESFH_PB_NAME && nm[n]) { me->name[n] = nm[n]; n++; }
    me->len = n; me->dmr_id = rid_dmr_id() & 0x00FFFFFFu;
}

/* The joiner announces after it hears the initiator. After a confirmed pairing the joiner's advert is held
 * (pb_pair_confirmed: the stagger is the timeout, used only if nothing is heard); the initiator's own advert, the moment it
 * is accepted here, releases this radio's PB_JOIN_AFTER_HEARD_MS later — past the initiator's second airing
 * (PB_ADVERT_GAP_MS after its first, ~1 s long). Once, then the flag is down: this radio's own airing, a console
 * `pb advert` or a released job all clear it, so a later advert never triggers more airings. */
static void pb_join_heard(void);          /* below: re-times the held advert (one pb_advert_request) */
static uint8_t  g_pb_join_wait;           /* 1 = this radio is the joiner and its advert waits for the initiator's */
static uint32_t g_pb_join_early;          /* since boot: held adverts released by hearing the initiator (else: the timeout) */

/* NAME_ADVERT in. Returns 1 if this message was ours to handle (the ctlm_deliver convention).
 * Opened a second time here with a local high-water, exactly as call_rx_ctl does: ctlm_open has
 * already proved the outer message authentic and advanced the real replay slot, so re-opening
 * against the shared slot would reject this very message. The local hw starts at 0 and is discarded —
 * this open parses the payload, it does not re-authorise it. */
static int pb_rx_ctl(uint8_t type, uint16_t from_idx, const uint8_t *msg, unsigned mlen)
{
    uint16_t idx = 0; uint32_t dmr_id = 0, hw = 0;
    char name[AESFH_PB_NAME]; uint8_t len = 0;
    if (type != AESFH_CT_NAME) return 0;
    pb_init();
    if (!aesfh_name_open(msg, mlen, ckey(), &idx, &dmr_id, name, &len, &hw)) {
        g_pb_adv_bad++; return 1;
    }
    /* The advert's own idx must match the envelope's. Both come from the same authenticated
     * message, so a mismatch is not an attack to repel — it is a bug, refused storage,
     * because an entry filed under the wrong index mislabels every future call from that radio. */
    if (idx != from_idx) { g_pb_adv_bad++; return 1; }
    g_pb_adv_rx++;
    pb_learn(idx, dmr_id, name, len);
#ifndef PB_FAULT_JOIN_IGNORES_HEARD        /* R-C3: the joiner keeps its timeout after hearing the initiator -> settingsstorehost FAILS */
    if (g_pb_join_wait) pb_join_heard();
#endif
    return 1;
}

/* ── The NAME_ADVERT out: an xch job (ctl_xch.inc.c, XCH_NAME), built at send time, never keyed here ─────────────────────── */
#define PB_ADVERT_GAP_MS 3000u    /* between a job's airings: the other radio's own advert can go in between */
static unsigned pb_build_advert(uint8_t *m, uint8_t level, uint16_t try_n)
{
    aesfh_ident me; (void)level; (void)try_n;
    if (!ctlm_enc_ready()) return 0u;          /* encrypted: no clock / role / counter = nothing aired (buildnil) */
    pb_me(&me);
    return (unsigned)aesfh_name_advert(m, ckey(), g_my_idx, ctl_next_seq(), me.dmr_id, me.name, me.len);
}
static void     pb_advert_sent(int ok, uint32_t air_ms, uint8_t level) { (void)air_ms; (void)level; if (ok) { g_pb_adv_tx++; g_pb_join_wait = 0u; } }
static uint32_t pb_advert_gap(void) { return PB_ADVERT_GAP_MS; }
/* quiet_ms 0 = foreground (asked for: `pb advert`); >0 = background (pairing's last step) */
static int pb_advert_request(uint32_t quiet_ms, uint32_t delay_ms, uint16_t tries)
{
    xch_spec s; unsigned i; uint8_t *p = (uint8_t *)&s;
    if (!ctlm_seed_present()) return 0;
    for (i = 0; i < sizeof s; i++) p[i] = 0;
    s.build = pb_build_advert; s.sent = pb_advert_sent; s.gap = pb_advert_gap;
    s.dst = g_dmr_tg; s.group = 1u; s.pwr = XCH_PWR_POLICY; s.tries = tries;
    s.quiet_ms = quiet_ms; s.delay_ms = delay_ms;
    xch_request(XCH_NAME, &s);
    g_pb_join_wait = 0u;                  /* any new request replaces a held one (pb_pair_confirmed sets the flag after) */
    return 1;
}

/* The caller of a call being received: the source DMR ID of its voice LC (call_wire.inc.c call_rx_lc, the RX hot path —
 * two stores). The roster is not touched here: whoever needs a name asks pb_label. */
static volatile uint32_t g_pb_caller, g_pb_caller_ms;   /* DMR ID (0 = none yet), g_menu_ms of its latest LC */
static void pb_note_caller(uint32_t dmr_id) { g_pb_caller_ms = g_menu_ms; g_pb_caller = dmr_id; }

/* A confirmed pairing (pair_decide) starts a new net: its indexes mean other radios, so the roster and the store are
 * cleared; then each radio announces itself (background, 2 airings) once `delay_ms` has passed — the caller's linger on
 * the rendezvous — so both are back on the net's channel to hear it. Time sync then keeps the names current.
 * pair_decide runs only where the exchange loaded a root (pair_hold): both sides of a pairing, and a join's JOINER. A
 * join's inviting master loads none — its net is unchanged (pair_complete; pairwirehost t_join, PAIR_FAULT_JOIN_REROOTS)
 * — so it never gets here, and its roster and heard hours survive every join; the joiner learns its name from its own
 * time sync. (#156, 2026-12-08: a suspected clear of the master's roster was read into this function from the source;
 * it never happens — HW controls on cc0a56fc kept the master's roster 2/2 — and its guard, 6161bc44, was reverted.) */
static void pb_clear(void)
{
    pb_init();
    aesfh_pb_init(&g_pb); g_pb_air = 0u; g_pb_caller = 0u;
    pb_mark_dirty();
    pbh_mark_dirty();                     /* the heard hours were the old indexes' too */
}
#define PB_PAIR_QUIET_MS 3000u
/* The two adverts would collide. Both radios reach pair_decide(confirm) within ~1 s of each other; with the same job
 * scheduled on both (same delay, quiet wait, gap, tries) each sent its 2 adverts and neither received any, while one
 * console `pb advert` alone was received. A half-duplex radio cannot hear while it keys. So the joiner goes second: it
 * waits PB_PAIR_STAGGER_MS more — the initiator's 2 airings (~1.0 s each, PB_ADVERT_GAP_MS apart, after a
 * PB_PAIR_QUIET_MS wait) plus ~2 s of skew between the two confirms. */
#define PB_PAIR_STAGGER_MS 8000u
static void pb_pair_confirmed(uint32_t delay_ms, int initiator)
{
#ifndef PB_FAULT_PAIR_KEEPS_ROSTER         /* R-C3: the old net's names survive a new pairing -> settingsstorehost FAILS */
    pb_clear();
#endif
#ifndef PB_FAULT_PAIR_SAME_TIME            /* R-C3: both sides announce at the same instant -> settingsstorehost FAILS */
    if (!initiator) delay_ms += PB_PAIR_STAGGER_MS;
#endif
    (void)pb_advert_request(PB_PAIR_QUIET_MS, delay_ms, 2u);
    g_pb_join_wait = initiator ? 0u : 1u;    /* the joiner's job above is the timeout; hearing the initiator releases it */
}
#define PB_JOIN_AFTER_HEARD_MS (PB_ADVERT_GAP_MS + 1500u)
static void pb_join_heard(void)
{
    g_pb_join_early++;
    (void)pb_advert_request(PB_PAIR_QUIET_MS, PB_JOIN_AFTER_HEARD_MS, 2u);   /* clears the flag */
}

/* ── The two lookups that unblock the call path ─────────────────────────────────────────────────── */

/* AIR -> NAME. Label an incoming call from the DMR ID in its LC. NULL when unknown, and the caller
 * then shows the raw ID: an honest number beats a confident wrong name. */
static const char *pb_name_for_dmrid(uint32_t dmr_id)
{
    aesfh_pb_entry *e;
    if (!g_pb_ready || !dmr_id) return 0;
    e = aesfh_pb_find_dmrid(&g_pb, dmr_id);
    return (e && e->named && e->name[0]) ? e->name : 0;
}

/* CONTROL -> AIR. The map the call FSM needs to address a peer it only knows by index.
 * 0 means "not learned yet" — never a guess, and callers must have a defined behaviour for 0. */
/* One past the highest net index this radio knows of (0 when none): the roster's, and the net's member registry's (a
 * member not heard yet still takes its turn; net_reg.inc.c nreg_idx_end). The last turn a radio this one knows of can
 * take (ping_wire.inc.c png_step_ms, timesync_wire.inc.c tsw_net_end), and the first index a join may be granted. */
static uint32_t nreg_idx_end(void);   /* net_reg.inc.c (later) */
static uint32_t pb_idx_end(void)
{
    uint32_t end = nreg_idx_end();
    if (g_pb_ready) for (uint16_t i = 0; i < g_pb.n; i++) if ((uint32_t)g_pb.e[i].idx + 1u > end) end = (uint32_t)g_pb.e[i].idx + 1u;
    return end;
}
static uint32_t pb_dmrid_for_idx(uint16_t idx)
{
    aesfh_pb_entry *e;
    if (!g_pb_ready) return 0;
    e = aesfh_pb_find(&g_pb, idx);
    return e ? e->dmr_id : 0;
}
/* The roster's i-th radio: its net index and the DMR ID it announced (0 = not yet). 0 = no such entry (net_reg.inc.c
 * nreg_take_roster walks it from 0). */
static int pb_entry_at(unsigned i, uint16_t *idx, uint32_t *dmr_id)
{
    if (!g_pb_ready || i >= g_pb.n) return 0;
    *idx = g_pb.e[i].idx; *dmr_id = g_pb.e[i].dmr_id;
    return 1;
}

/* The one label for a peer — the main screen's, `pb`'s: its name; else its DMR ID ("ID 2341201"); else its net index
 * ("Radio 1"). `e` may be 0 (then found by `dmr_id`). Writes at q, returns one past the end (no NUL). */
__attribute__((noinline)) static char *pb_label(char *q, const aesfh_pb_entry *e, uint32_t dmr_id)   /* one copy (3 callers) */
{
    const char *t;
    if (!e && dmr_id && g_pb_ready) e = aesfh_pb_find_dmrid(&g_pb, dmr_id);
    { const uint8_t n = e ? pb_name_len(e) : 0u;
      if (n) { for (uint8_t k = 0; k < n; k++) *q++ = e->name[k]; return q; } }
    if (!dmr_id && e) dmr_id = e->dmr_id;
#ifndef PB_FAULT_LABEL_NO_ID               /* R-C3: an unnamed caller labelled by index / nothing -> settingsstorehost FAILS */
    if (dmr_id) { for (t = "ID "; *t; ) *q++ = *t++; return ui_u32(q, dmr_id); }
#endif
    if (e) { for (t = "Radio "; *t; ) *q++ = *t++; return ui_u32(q, e->idx); }
    return q;
}

/* ── menu providers (menu_render.inc.c is included earlier and forward-declares these) ───────────── */
static unsigned pb_count(void)  { return g_pb_ready ? (unsigned)g_pb.n : 0u; }
static unsigned pb_present(void)
{
    unsigned n = 0;
    if (!g_pb_ready) return 0;
    for (uint16_t i = 0; i < g_pb.n; i++) if (g_pb.e[i].present) n++;
    return n;
}
/* How strongly this radio hears the net: the weakest present peer's last authenticated message (its own in-slot peak, dB
 * above this radio's cal anchor — pb_note_heard), or AESFH_PC_HEARD_NONE when nobody is present (PB_TTL_MS). Auto Power's
 * only evidence of which way an unanswered probe points (crypto-core control.h): loud = overload, thin = a weak path, none =
 * nobody there. */
static int16_t pb_heard_rel(void)
{
    int16_t w = AESFH_PC_HEARD_NONE;
    if (!g_pb_ready) return w;
    for (uint16_t i = 0; i < g_pb.n; i++)
        if (g_pb.e[i].present && (w == AESFH_PC_HEARD_NONE || g_pb.e[i].rssi < w)) w = g_pb.e[i].rssi;
    return w;
}
/* The most recently heard named peer — what "View Contact" shows when there is one. */
static const char *pb_recent_name(void)
{
    const char *best = 0; uint32_t bt = 0;
    if (!g_pb_ready) return 0;
    for (uint16_t i = 0; i < g_pb.n; i++) {
        const aesfh_pb_entry *e = &g_pb.e[i];
        if (!pb_name_len(e)) continue;
        if (!best || (uint32_t)(e->last_heard - bt) < 0x80000000u) { best = e->name; bt = e->last_heard; }
    }
    return best;
}
/* Who the main screen names. In a received call (`call_m0` = g_menu_ms at its start, nonzero): its caller, from an LC
 * seen since just before it began — else 0 ("Unknown radio"). Idle: whoever was heard last this boot — a voice caller, or a
 * radio heard on the control channel — with *heard = 1 and *age_s; 0 = nobody this boot. The label is pb_label's. */
#define PB_CALLER_LEAD_MS 2000u   /* an LC can arrive just ahead of the receive-call edge */
__attribute__((noinline)) static const char *pb_who(uint32_t call_m0, uint8_t *heard, uint32_t *age_s)
{
    static char b[AESFH_PB_NAME + 12u];
    const aesfh_pb_entry *best = 0; uint32_t bt = 0, c = g_pb_caller, cm = g_pb_caller_ms; char *q = b;
    *heard = 0;
    if (call_m0) {
        if (!c || (int32_t)(cm - (call_m0 - PB_CALLER_LEAD_MS)) < 0) return 0;
        *pb_label(q, 0, c) = 0; return b;
    }
    if (g_pb_ready)
        for (uint16_t i = 0; i < g_pb.n; i++) {
            const aesfh_pb_entry *e = &g_pb.e[i];
            if (e->last_heard && (!best || (int32_t)(e->last_heard - bt) > 0)) { best = e; bt = e->last_heard; }
        }
    if (c && (!best || (int32_t)(cm - bt) >= 0)) { q = pb_label(q, 0, c); bt = cm; }
    else if (best) q = pb_label(q, best, 0);
    else return 0;
    *q = 0; *heard = 1; *age_s = (uint32_t)(g_menu_ms - bt) / 1000u;
    return b;
}

/* Rate-limited sweep (console idle tick, main.c) + the store: loaded on the first pass, saved 2 s after a change. */
static void pb_service(void)
{
    static uint32_t last_ms;
    pb_init();
    if (g_pb_dirty && (uint32_t)(g_boot_ms - g_pb_dirty_ms) >= PB_SAVE_DEBOUNCE_MS && !g_tx_active && !radio_rx_call_active()) {
        g_pb_dirty = 0u; pb_save();
    }
    if (g_pbh_dirty && (uint32_t)(g_boot_ms - g_pbh_dirty_ms) >= PB_SAVE_DEBOUNCE_MS && !g_tx_active && !radio_rx_call_active()) {
        g_pbh_dirty = 0u; pbh_save();
    }
    if ((uint32_t)(g_menu_ms - last_ms) < PB_AGE_MS) return;
    last_ms = g_menu_ms;
    aesfh_pb_age(&g_pb, g_menu_ms, PB_TTL_MS);
}

/* ── `pb` ────────────────────────────────────────────────────────────────────────────────────────── */
static void cmd_pb(int argc, char *argv[])
{
    const char *s = argc > 1 ? argv[1] : "";
    pb_init();
    if (streq(s, "advert")) {
        /* Warning: keys the PA (one short control over) — as the one keyer's foreground job, like Sync Now */
        puts_(pb_advert_request(0u, 0u, 1u) ? "pb advert: QUEUED (`ctl xch` name-advert shows it airing)\n"
                                            : "pb advert: REFUSED (no seed)\n");
        return;
    }
    if (streq(s, "clear")) { pb_clear(); puts_("pb: roster cleared — the store follows in 2 s\n"); return; }

    puts_("pb roster "); putdec(pb_count()); puts_("/"); putdec(AESFH_PB_MAX);
    puts_("  present="); putdec(pb_present());
    puts_("  heard=");   putdec(g_pb_heard);
    puts_("  learned="); putdec(g_pb_learned);
    puts_("\n  adverts tx="); putdec(g_pb_adv_tx);
    puts_(" rx=");            putdec(g_pb_adv_rx);
    puts_(" bad=");           putdec(g_pb_adv_bad);
    puts_(" full=");          putdec(g_pb_full);
    puts_(" join-early=");    putdec(g_pb_join_early); if (g_pb_join_wait) puts_(" (WAITING for the initiator)");
    puts_("\n  store: loaded="); putdec(g_pb_loaded);
    puts_(" saves="); putdec(g_pb_saves); puts_(" failed="); putdec(g_pb_save_fail);
    puts_(g_pb_dirty ? " (a change PENDING)" : " (saved)");
    puts_("  hours: loaded="); putdec(g_pbh_loaded); puts_(" saves="); putdec(g_pbh_saves);
    puts_(" failed="); putdec(g_pbh_save_fail); puts_(g_pbh_dirty ? " (PENDING)" : "");
    { char b[24]; char *q = pb_label(b, 0, g_pb_caller); *q = 0;
      puts_("  last caller: "); puts_(g_pb_caller ? b : "-"); }
    putc_('\n');
    for (uint16_t i = 0; i < g_pb.n; i++) {
        aesfh_pb_entry *e = &g_pb.e[i];
        puts_("  idx "); putdec(e->idx);
        puts_(e->present ? "  HERE " : "  gone ");
        puts_(" id ");
        if (e->dmr_id) putdec(e->dmr_id); else puts_("--");
        puts_("  rssi "); putc_(e->rssi < 0 ? '-' : '+');                  /* dB above the cal anchor */
        putdec((uint32_t)(e->rssi < 0 ? -(int32_t)e->rssi : (int32_t)e->rssi)); puts_("dB  ");
        { char b[AESFH_PB_NAME + 12u]; char *q = pb_label(b, e, 0); *q = 0; puts_(b); }
        puts_((g_pb_air >> i) & 1u ? "  [air]" : (e->dmr_id || pb_name_len(e)) ? "  [stored]" : "");   /* where it came from */
        { const uint16_t now = pb_hour_now();     /* #116: by the clock — a Radio Check expects it within a day */
          if (e->heard_h && now) { puts_("  heard "); putdec((uint16_t)(now - e->heard_h)); puts_("h ago"); }
          puts_(aesfh_pb_expected(e, now, AESFH_PB_RECENT_H) ? " (expected)" : ""); }
        putc_('\n');
    }
    if (!g_pb.n) puts_("  (empty — nothing authenticated has been heard yet)\n");
}
