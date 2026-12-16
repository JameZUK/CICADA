/* txpower.h — the TX power levels, defined once.
 *
 * Five levels: 0..4 = Very Low / Low / Mid / High / Turbo. Very Low sits below stock's four (the D878 has Low/Mid/High/
 * Turbo only, chan[8] bits[3:2] = 0..3). Every unit that counts, names or maps levels includes this: rf.inc.c (the APC
 * lookup), ctl_burst_tx.inc.c (the Auto ramp), radiocheck.h (the screen), the menu / settings / radio_cfg persistence,
 * and the host tests that compile those units without rf.inc.c. A second copy of any of these would drift (P1).
 *
 * Why a fifth level (R-R2, a deliberate deviation — stock has four): at close range even Low overloads the far
 * receiver (every message aired clean on a HackRF, yet the radios rejected or missed them; at a lower link level every
 * boot was clean). Very Low is a normal-use level for radios close together, and Auto and pairing start at it.
 *
 * Note: the level is not stock's index. pwr_stock_pl() maps back (Very Low -> 0, the Low class) for every stock formula
 * (cal_apc, the 0x7a +0x14 rule). The APC itself comes only from rf_apc_level() in rf.inc.c. */
#ifndef TXPOWER_H
#define TXPOWER_H
#include <stdint.h>

#define PWR_VLOW   0u
#define PWR_LOW    1u
#define PWR_MID    2u
#define PWR_HIGH   3u
#define PWR_TURBO  4u
#define PWR_LEVELS 5u
/* The Tx Power setting value that means Auto. A setting, not a level: the auto-power loop (ping_wire.inc.c) picks one
 * of the five levels above. */
#define PWR_SET_AUTO PWR_LEVELS
/* PWR_LEVELS == AESFH_PING_LEVELS (crypto-core control.h, the level byte on the wire) is asserted in ctl_xch.inc.c,
 * which sees both; this header stays free of crypto-core so uirender.c can include it. */

/* console names (`rf pwr`, `ptt pwr`, `ctl pwr`) — by NAME only; see pwr_parse in rf.inc.c */
static const char *const PWR_NAME[PWR_LEVELS] = { "vlow", "low", "mid", "high", "turbo" };

/* A level by name only (vlow|low|mid|high|turbo), else 0xFF. Warning: not a number. With five levels a number would
 * shift silently (`rf pwr 0` once meant Low and would now mean Very Low); a refused number is loud, a shifted one is not.
 * Self-contained (no streq): the host tests include this without io.inc.c. */
static inline uint8_t pwr_parse(const char *a)
{
    for (uint8_t i = 0; i < PWR_LEVELS; i++) {
        const char *n = PWR_NAME[i], *p = a;
        while (*p && *p == *n) { p++; n++; }
        if (*p == *n) return i;
    }
    return 0xFFu;
}

/* The Auto ramp, once: the level for try `step` (0 = first). `fixed1` = 0 for Auto (Very Low first, one level up per
 * try, capped at Turbo), else a fixed level + 1 (`ctl pwr`), held for every try. ctlb_level_for() in ctl_burst_tx.inc.c
 * is this over g_ctlb_pwr; the host tests that stub that unit call it too, so a stub cannot drift from the rule. */
static inline uint8_t pwr_ramp_level(uint8_t fixed1, uint8_t step)
{
    if (fixed1) return (uint8_t)(fixed1 - 1u > PWR_TURBO ? PWR_TURBO : fixed1 - 1u);
    return (uint8_t)(step > PWR_TURBO - PWR_VLOW ? PWR_TURBO : PWR_VLOW + step);
}

/* The pairing power ladder. Every pairing over (offer, reply, confirm, the hop-plan handover and its ACKs) is keyed at
 * a fraction of this radio's own Very Low APC, never at a user level. Pairing is done side by side, and the receiver
 * overloads: with the stock receive word restored after every un-key the receiver has its full sensitivity, and at Very
 * Low/Low the peer decoded none of the pairing frames, while at the bench link level (~0.8 of Very Low on the test
 * radios) it decoded them. The rungs cycle with the airing count (an exchange's repeats sweep the window, and whichever
 * try is heard first wins), starting just under that level; window 0 never goes above Very Low (an unanswered pairing
 * climbs, below). Stock has no pairing: a deliberate deviation (R-R2).
 * The ladder is a search, not a calibration. Below Low each PA's curve is its own and the factory cal holds no point
 * there, so a rung's output is not predicted, and need not be: every exchange is judged by the peer's authenticated
 * reply, and the 8/8 rung is the measured Very Low, so the ladder can never do worse than Very Low alone. A rung below a
 * PA's floor is a silent airing, a rung above the peer's overload point a missed one; the cycle reaches whichever
 * lands. Open: whether the ladder beats Very Low alone is undecided (the comparison was confounded).
 * The ladder is only for pairing traffic — never voice, never a user-facing level (those floor at Very Low).
 * Note: a rung is not a level and never reaches the wire: it travels as a pl1 code (PL1_PAIR) that only dmr_data_key
 * turns into an APC (rf_apc_pair). An unrecognised code must never fall through to Turbo. */
#define PAIR_RUNGS 4u
static const uint8_t PAIR_RUNG_8THS[PAIR_RUNGS] = { 6u, 7u, 5u, 8u };   /* eighths of Very Low, in airing order */
static inline uint8_t pair_rung_8ths(uint16_t try_n) { return PAIR_RUNG_8THS[try_n % PAIR_RUNGS]; }
/* the over-power code (engine_ctx.pl1): 0 = the radio's setting, 1..5 = level+1, PL1_PAIR_F|e = e/8 of Very Low */
#define PL1_PAIR_F 0x80u
#define PL1_PAIR(e8) ((uint8_t)(PL1_PAIR_F | ((e8) & 0x0Fu)))
/* The ladder climbs, then starts again. Window 0 is the ladder above (fractions of Very Low), so side-by-side pairing
 * works as before. Each further sweep of PAIR_RUNGS airings moves the window's top up one power level, to the channel's
 * power (pair_win_tops), and after the top the next sweep starts again at window 0, so a peer that overloads side by
 * side meets a low window again within one cycle. An answer pulls the radio's count back to the start of the window
 * that was heard (pair_answered, pair_wire.inc.c), so a pairing climbs only while it goes unanswered; an ACKed handover
 * try holds the count at that try's own rung (pair_heard_at, #165), so the next message starts at the rung that was
 * heard. With the channel at Very Low/Low there is no window above, and the ladder is exactly window 0. Why: on a placement where one radio's Very
 * Low = Low = APC 42 and its link level was 56, its replies aired at 31/36 were never heard. A deliberate deviation
 * (R-R2): stock has no pairing.
 * The sweep rides pl1 bits 4..6 (PL1_PAIR_F | sweep<<4 | e8); the radio picks the window as sweep % its window count
 * when it keys (rf_apc_pair), because only it knows its cal and the channel. */
#define PAIR_SWEEPS 8u
static inline uint8_t pair_pl1(uint16_t try_n)
{ return (uint8_t)(PL1_PAIR(pair_rung_8ths(try_n)) | ((((unsigned)try_n / PAIR_RUNGS) % PAIR_SWEEPS) << 4)); }
/* A retry climbs a window. The pairing's short xch jobs air many times and walk the ladder one rung per airing, but a
 * confirmed send (the plan handover's ARQ, its ACKs) has 5 tries, and one rung per try never leaves the bottom window
 * (a handover chunk tried at 49/57/41/65/63 APC against a link level of 68 was refused as garbled every time). A try
 * moves PAIR_TRY_STRIDE = PAIR_RUNGS + 1 along the ladder — the next window and the next rung — so with one window
 * (channel at Low) the tries are the plain rungs (6,7,5,8,6 eighths), and with more windows each unanswered try is one
 * level louder. */
#define PAIR_TRY_STRIDE (PAIR_RUNGS + 1u)
/* the ladder position try `try_n` keys at, from `base` (pair_try_pl1's, and what an ACKed try is held at — #165) */
static inline uint16_t pair_try_pos(uint16_t base, uint16_t try_n)
{
#ifndef PWR_FAULT_PAIR_TRY_RUNG_ONLY             /* fault injection (R-C3): a try moves one rung, not a window -> ctlbursttxhost fails */
    return (uint16_t)(base + try_n * PAIR_TRY_STRIDE);
#else
    return (uint16_t)(base + try_n);
#endif
}
static inline uint8_t pair_try_pl1(uint16_t base, uint16_t try_n) { return pair_pl1(pair_try_pos(base, try_n)); }
static inline uint8_t pl1_pair_e8(uint8_t pl1)    { return (uint8_t)(pl1 & 0x0Fu); }
static inline uint8_t pl1_pair_sweep(uint8_t pl1) { return (uint8_t)((pl1 >> 4) & 0x07u); }
/* the rung's APC from a window's top APC: e8/8 of it, never above it (rf_apc_pair in rf.inc.c is the caller) */
static inline uint8_t pair_apc(uint8_t vlow_apc, uint8_t e8)
{ return (uint8_t)(((uint16_t)vlow_apc * (e8 > 8u ? 8u : e8)) / 8u); }
/* The windows' tops: Very Low first, then each level's APC above the last top and under the cap, then the cap.
 * lvl[] = this radio's APC at Very Low..Turbo on the channel, cap = the channel's power. Returns how many (1 = no climb). */
static inline unsigned pair_win_tops(uint8_t tops[PWR_LEVELS + 1u], const uint8_t lvl[PWR_LEVELS], uint8_t cap)
{
    unsigned n = 0u, i; uint8_t last = lvl[0];
    tops[n++] = last;                                 /* window 0: Very Low — the base ladder */
#ifndef PWR_FAULT_PAIR_NO_CLIMB                       /* fault injection (R-C3): the ladder never climbs -> xchhost t_pair_climb fails */
    for (i = 1u; i < PWR_LEVELS; i++) if (lvl[i] > last && lvl[i] < cap) tops[n++] = last = lvl[i];
    if (cap > last) tops[n++] = cap;
#else
    (void)i; (void)cap;
#endif
    return n;
}
/* A pairing code's APC from the windows' tops: e8/8 of the top of window (sweep % windows); 0 tops = PA off. */
static inline uint8_t pair_win_apc(const uint8_t *tops, unsigned n, uint8_t pl1)
{ return n ? pair_apc(tops[pl1_pair_sweep(pl1) % n], pl1_pair_e8(pl1)) : 0u; }

/* The Very Low APC from this radio's Low cal APC and its measured Very Low (`rf vlow`, 0 = never measured). Unmeasured
 * -> Low: the factory-calibrated floor, never a calculated value (a Low-15 fallback was -33 dB on one radio and unknown
 * on any other). Low uncalibrated (0) -> 0 = PA off. Never above Low. */
static inline uint8_t pwr_vlow_apc(uint8_t low_apc, uint8_t measured)
{
    if (low_apc == 0u) return 0u;
#ifndef PWR_FAULT_VLOW_DERIVED                 /* fault injection (R-C3): the calculated fallback comes back -> ctlbursttxhost fails */
    if (measured == 0u) return low_apc;
#else
    if (measured == 0u) return (uint8_t)(low_apc > 15u ? low_apc - 15u : low_apc);
#endif
    return measured < low_apc ? measured : low_apc;
}

/* a level (clamped) -> stock's 0..3 power index */
static inline uint8_t pwr_stock_pl(uint8_t lvl)
{ return (uint8_t)(lvl == PWR_VLOW ? 0u : (lvl > PWR_TURBO ? 3u : lvl - 1u)); }
#endif
