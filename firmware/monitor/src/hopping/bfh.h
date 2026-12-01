/* bfh.h — the burst FH intervals: one list, read by the engine (rtc_hop.inc.c, mode_dmr.inc.c), the channel record's
 * encoding (chanrec.h CS_F_BFH), the Chan Set > Burst FH options (menu.inc.c OPT_BFH), `chan burst`, `hop burst` and the
 * host tests (P1: no second copy to keep in step). Pure C, no I/O.
 * The encoding (record, menu, apply): 0 Off, v = 1..BFH_EVERY_N = hop every BFH_EVERY[v-1] TDMA bursts. */
#ifndef BFH_H
#define BFH_H
#include <stdint.h>
#define BFH_EVERY_N        4u
#define BFH_EVERY_DEFAULT  1u   /* index: every 2nd burst — what `hop burst on` takes from Off */
/* divisors of 6 (the bursts in a superframe): a hop block never straddles a superframe, so every superframe starts a block */
__attribute__((unused)) static const uint8_t BFH_EVERY[BFH_EVERY_N] = { 1u, 2u, 3u, 6u };
/* the bench override (`hop burst on|off|every N`, rtc_hop.inc.c g_bfh_ovr) uses the same encoding; this = none */
#define BFH_OVR_NONE       0xFFu
/* the live setting: the bench override if one is set, else the channel's; anything out of range reads Off */
static inline uint8_t bfh_cur_of(uint8_t chan, uint8_t ovr){
    const uint8_t v = (ovr != BFH_OVR_NONE) ? ovr : chan;
    return v <= BFH_EVERY_N ? v : 0u;
}
/* Burst-FH concealment, live: the bench override (`hop burst conceal on|off`, 0/1; BFH_OVR_NONE = none) if one is set,
 * else the user's setting (Security > Hop Conceal, prefs SET_BFH_CONCEAL). One resolver: the engine and the host tests
 * read it, so a bench run's override can never be mistaken for — or saved as — the user's choice. */
static inline uint8_t bfh_flag_of(uint8_t set, uint8_t ovr){
    return (ovr != BFH_OVR_NONE) ? (ovr ? 1u : 0u) : (set ? 1u : 0u);
}
/* bfh_flag_of is the resolver of a burst-FH on/off setting against its bench override; concealment and the carrier-lost
 * park (g_bfh_clpark / g_bfh_clpark_ovr, `hop burst clpark on|off`) both read it — one rule, two users. */
static inline uint8_t bfh_conceal_of(uint8_t set, uint8_t ovr){ return bfh_flag_of(set, ovr); }
/* the same rule for a multi-valued setting (Talk Permit 0/1/2): the bench override if set, else the setting — not normalised */
static inline uint8_t bfh_value_of(uint8_t set, uint8_t ovr){ return (ovr != BFH_OVR_NONE) ? ovr : set; }
/* The TX lead-in — the transmitter's carrier on ahead of each burst (Hopping > Advanced > TX Lead-in, prefs SET_TX_LEADIN).
 * The encoding (setting, menu OPT_TXLEAD, apply): 0 Off = stock's slot gating, 1 Full = the carrier held through this
 * radio's off-slot. (Timed lead-ins would take the values after these; the prefs slot is this one.)
 * txlead_hold_of = does this over hold its carrier: the bench override (`hw slotgate hold|gate` = 1 / 0; BFH_OVR_NONE =
 * none) decides alone and on any channel — an A/B needs both arms on a fixed channel too; otherwise the user's setting,
 * and only on a channel that hops (Slow or Burst: hop_N() != 0). One resolver: slotgate_arm's policy (rtc_hop.inc.c
 * slotgate_hold_policy) and settingsstorehost read it. */
#define TXLEAD_OFF   0u
#define TXLEAD_FULL  1u
#define TXLEAD_N     2u      /* how many values there are: the menu's option count and the apply's bound */
static inline uint8_t txlead_hold_of(uint8_t set, uint8_t ovr, int fh_on){
#ifndef TXLEAD_FAULT_OVR_IGNORED     /* R-C3: settingsstorehost t_tx_leadin FAILS with it (the A/B's control arm is gone) */
    if(ovr != BFH_OVR_NONE) return ovr ? 1u : 0u;
#else
    (void)ovr;
#endif
#ifndef TXLEAD_FAULT_FIXED_TOO       /* R-C3: settingsstorehost t_tx_leadin FAILS with it (a fixed channel holds its carrier) */
    return (set != TXLEAD_OFF && set < TXLEAD_N && fh_on) ? 1u : 0u;
#else
    (void)fh_on; return (set != TXLEAD_OFF && set < TXLEAD_N) ? 1u : 0u;
#endif
}
/* an interval in bursts -> the encoding; 0 = not one of BFH_EVERY (`chan burst N`, `hop burst every N`) */
static inline uint8_t bfh_enc_of_every(uint32_t n){
    for(uint8_t k = 0; k < BFH_EVERY_N; k++) if(BFH_EVERY[k] == n) return (uint8_t)(k + 1u);
    return 0u;
}
#endif
