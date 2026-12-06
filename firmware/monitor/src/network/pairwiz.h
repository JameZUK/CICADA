/* pairwiz.h — the pairing wizard's status, defined once (P1).
 *
 * The radio owns the exchange and publishes where it is (R-U2): pair_wire.inc.c fills a pair_wiz_view and the
 * panel's painter (ui.inc.c) reads it, never the other way round. The type lives here, not in either unit,
 * because ui.inc.c is included long before pair_wire.inc.c in the amalgamation and both must agree on it —
 * uirender.c and pairwirehost.c include this same header (the radiocheck.h precedent).
 *
 * The design: one guided "Pair Radios"; the radios check the code themselves (SPAKE2 key confirmation — no code
 * to compare); no keep/undo question (success saves, failure changes nothing); the hop plan share is a wizard
 * step and PAIRED means it arrived. */
#ifndef PAIRWIZ_H
#define PAIRWIZ_H
#include <stdint.h>

/* where the exchange is — the order is the order the screens appear in */
enum {
    PWZ_IDLE = 0,
    PWZ_OFFER,      /* initiator: the code is shown, the offer beacons, waiting for a joiner        */
    PWZ_LISTEN,     /* joiner: the code is typed, listening for the offer                            */
    PWZ_CONFIRM,    /* joiner: replied with its proof; waiting for the initiator's proof              */
    PWZ_PLAN,       /* both proven; the hop plan is being handed over (initiator sends, joiner waits) */
    PWZ_DONE,       /* saved on this radio                                                            */
    PWZ_FAIL        /* nothing was changed — `fail` says why                                          */
};
/* why it failed — each has its own sentence on the panel (ui.inc.c pairwiz_fail_text) */
enum {
    PWZF_NONE = 0,
    PWZF_CANCEL,     /* the user cancelled                                                            */
    PWZF_NOPEER,     /* the window closed and no radio answered                                       */
    PWZF_OTHERCODE,  /* joiner: a radio WAS heard pairing, on a different code                         */
    PWZF_MISMATCH,   /* the proofs did not match: the codes differed (or an impostor)                  */
    PWZF_LOST,       /* the other radio stopped answering part-way                                     */
    PWZF_LOCKED,     /* too many wrong codes: the lockout is running                                   */
    PWZF_NOCLOCK,    /* initiator: the clock is not set, so the (encrypted) hop plan cannot be sent    */
    PWZF_NOSTART,    /* could not start (entropy draw failed)                                          */
    PWZF_PLAN,       /* initiator: the hop plan was not acknowledged · joiner: it refused the plan      */
    PWZF_MODE,       /* could not start: the radio is not in DMR (every pairing over is a DMR data burst) */
    PWZF_UNDECIDED,  /* could not start: another (manual) pairing is armed or undecided */
    PWZF_DMRID,      /* join: the joiner's DMR ID cannot join this net (already a member, its low 16 bits taken, reserved) */
    PWZF_NETFULL,    /* join: the net's master could not add another member                                         */
    PWZF_OLDVER,     /* the other radio runs an earlier pairing version: update both                                */
    PWZF_NOTMASTER,  /* invite: only the net's master invites                                                       */
    PWZF_NONET,      /* invite: this radio's net is not ready (no stored key, an unknown member, a plan to save)    */
    PWZF__N
};

#define PWZ_NAME_MAX 16u
typedef struct {
    uint8_t  step, fail;
    uint8_t  role;           /* 0 = this radio started (initiator), 1 = it joined                    */
    uint8_t  found;          /* the other radio has been heard on our code                           */
    uint8_t  matched;        /* the other radio PROVED it holds the same key                         */
    uint8_t  plan_follows;   /* a hop plan is part of this pairing                                   */
    uint8_t  plan_done;      /* ...and it has been delivered (initiator) / adopted (joiner)          */
    uint8_t  save_failed;    /* DONE, in use, but the key or plan write did not verify (E-0401)       */
    uint32_t peer;           /* the other radio's DMR ID, 0 = not yet known                          */
    uint32_t left_ms;        /* until the current step gives up (0 when not timed)                   */
    uint32_t gen;            /* bumped on every change: the panel raises/repaints on it              */
    char     code[8];        /* initiator: the 6-digit code to show (NUL-terminated)                 */
    char     name[PWZ_NAME_MAX + 1u];   /* the other radio's roster name, "" if unknown              */
    uint32_t ch_khz;         /* the pairing channel (the one this exchange is on, else the next one's)       */
    uint16_t ch_refused;     /* channel settings refused so far (not this radio's band / mid-pairing)       */
    uint8_t  join;           /* this exchange is a JOIN: an invite (initiator) / into an existing net (joiner) */
    uint8_t  can_invite;     /* this radio is the master of a net: the wizard offers "Invite to my net"        */
    uint16_t idx;            /* a join's member index: granted (initiator) / received (joiner)                 */
    uint8_t  key_pct;        /* the other radio's ML-KEM key arriving (its ek / ct blob): 0 = nothing yet, 1..100 = the
                              * share parked — the count `pair` prints as blob=have/198, kept across airings (#129 S4) */
} pair_wiz_view;

/* the panel's own page, before (and while) it follows the radio — owned by menu_render.inc.c's key handler, drawn by
 * ui.inc.c's pairwiz_paint. Nothing on CHOOSE or ENTER touches the radio.
 * The wizard opens on the pairing channel (shown + editable): CHANNEL -> CHOOSE. */
enum { PWUI_CHOOSE = 0, PWUI_ENTER, PWUI_FOLLOW, PWUI_CHANNEL, PWUI_CHEDIT };
typedef struct {
    uint8_t  page;       /* PWUI_*                                                                         */
    uint8_t  sel;        /* CHOOSE: 0 = start here, 1 = join, 2 = invite to my net (the master only)        */
    uint8_t  n;          /* ENTER: digits typed                                                            */
    char     dig[8];     /* ENTER: the code so far (also shown while listening)                           */
    uint32_t gen_req;    /* FOLLOW: the radio's gen when we asked — until it moves, the request is queued */
    uint32_t ch_drawn;   /* CHANNEL: the channel the page was last drawn with (menu_tick repaints when the radio's moves) */
    uint16_t ref0;       /* CHANNEL: the radio's ch_refused when the page asked for a channel ...           */
    uint16_t ref_drawn;  /* ...and the one the page last drew                                                  */
    uint8_t  asked;      /* a channel was asked for since the wizard opened (else no refusal line)            */
} pairwiz_ui;

#endif
