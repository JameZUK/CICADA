/* ctl_seq.inc.c — the control-message counter (CTR counter + replay counter of every encrypted control payload), its BKP
 * floor, and when it restarts for a new key. Its own unit so ctlseqhost can run the real code with the BKP registers and
 * the clock stubbed. Included by rtc_hop.inc.c; needs REG, PMU_CTL, rtc_clk_on, rtc_read and aesfh_ctrl_counter_next
 * (control.h). Every control-message build calls it; it costs one BKP register write per message (no flash wear). */
/* Control-message anti-replay sequence — separate from g_hop_ctr. The hop counter is 0 at boot and reset to 0 whenever
 * a hopset arms/clears (it indexes the FH sequence), so it can never be the >=1 monotonic nonce the control trust
 * boundary needs: aesfh_ctrl_open rejects `counter <= high_water` and a fresh replay slot starts at high_water=0, so a
 * counter of 0 is refused outright. Used by every control-message build (ctl/presence/name/call/cfg/ping/time); not by
 * pairing (SPAKE2, before the trust boundary) or by the hop-index math.
 * Time-based, so it survives a reboot: a RAM-only counter restarting at 1 would have the peer refuse every message as a
 * replay after a reflash until it crawled past its stored high-water. aesfh_ctrl_counter_next() (crypto-core, host-tested
 * with fault injection) mints max(prev+1, rtc_seconds x2) — in whatever base the net clock runs (the bench reads ~2.3e6 s,
 * not Unix: do not assume Unix) — from the RTC the time-rotating key already depends on; the receiver's half (the
 * freshness window) is in ctlm_open. */
static uint32_t g_ctl_seq  = 0;
/* The control counter is never reused across a reboot. It is the AES-CTR counter of every encrypted control payload (and
 * the replay counter), derived from the clock (x2/s) and held monotonic in RAM by aesfh_ctrl_counter_next — but RAM
 * restarts at 0 each boot, so after a reboot the counter would fall back to the clock. Whenever the last counter used was
 * ahead of the clock (a time-sync step back, or more than 2 messages a second before the reboot) the same counter — the
 * same keystream under the same root — would go on air twice: a two-time pad on control payloads (the peer's replay window
 * refuses the second message, but only after it has aired). So the last counter is kept in BKP data registers (the RTC's
 * battery-backed domain, beside rtc_fine's residue: no flash wear, a register write per message) and the first counter
 * after a boot starts above it. A lost backup domain (dead VBAT / `rtc init cold`) also loses the clock, and encrypted
 * control is refused until the clock is set again, which is then later than any old counter. */
/* Two slots, written in turn, and the floor is the larger valid one. With one slot, a reset that landed inside a write
 * (invalidated, not yet re-checked) would read back as "no floor" and fall back to the clock. With two, a torn write
 * leaves the other slot holding the previous counter: never above a counter that aired (each counter is written before it
 * is returned), so nothing that went on air can be minted again. */
#define BKP_DATA2 REG(0x40006C0Cu)
#define BKP_DATA3 REG(0x40006C10u)
#define BKP_DATA4 REG(0x40006C14u)
#define BKP_DATA5 REG(0x40006C18u)
#define BKP_DATA6 REG(0x40006C1Cu)
#define BKP_DATA7 REG(0x40006C20u)
#define CTL_SEQ_CHK 0x5EC1u
static uint8_t g_ctl_seq_loaded = 0u;
static uint8_t g_ctl_seq_hold;          /* (defined below, with its reason) */
static uint8_t g_ctl_seq_slot = 0u;     /* the slot the next write goes to (the one not holding the newest) */
static int ctl_seq_slot_read(uint32_t lo, uint32_t hi, uint32_t ck, uint32_t *v)
{
    lo &= 0xFFFFu; hi &= 0xFFFFu; ck &= 0xFFFFu;
    if (ck != ((lo ^ hi ^ CTL_SEQ_CHK) & 0xFFFFu)) return 0;   /* unwritten / torn */
    *v = (hi << 16) | lo; return 1;
}
static uint32_t ctl_seq_floor_read(void)
{
    uint32_t a = 0u, b = 0u;
    int va = ctl_seq_slot_read(BKP_DATA2, BKP_DATA3, BKP_DATA4, &a);
    int vb = ctl_seq_slot_read(BKP_DATA5, BKP_DATA6, BKP_DATA7, &b);
#ifdef CTLSEQ_FAULT_ONE_SLOT             /* R-C3: only slot A is believed -> ctlseqhost t_torn FAILS */
    vb = 0;
#endif
    if (!va) a = 0u;
    if (!vb) b = 0u;
    g_ctl_seq_slot = (va && (!vb || a >= b)) ? 1u : 0u;      /* overwrite the OLDER (or invalid) slot next */
    return a > b ? a : b;
}
static void ctl_seq_floor_write(uint32_t c)
{
    rtc_clk_on(); PMU_CTL |= (1u<<8);                /* BKPWEN — backup-domain write (as rtc_res_persist) */
    uint32_t ck = ((c & 0xFFFFu) ^ (c >> 16) ^ CTL_SEQ_CHK) & 0xFFFFu;
    if (g_ctl_seq_slot == 0u) { BKP_DATA4 = 0u; BKP_DATA2 = c & 0xFFFFu; BKP_DATA3 = c >> 16; BKP_DATA4 = ck; }
    else                      { BKP_DATA7 = 0u; BKP_DATA5 = c & 0xFFFFu; BKP_DATA6 = c >> 16; BKP_DATA7 = ck; }
    g_ctl_seq_slot ^= 1u;
}
/* The floor lowered on purpose (a new key's restarted counter landing): both slots, or the max() would keep the old
 * key's floor. Torn half-way, the other slot still holds the higher old value — refused, never re-used. */
static void ctl_seq_floor_set(uint32_t c)
{
    g_ctl_seq_slot = 0u; ctl_seq_floor_write(c); ctl_seq_floor_write(c);
}
static void ctl_seq_load(void)
{
    if (!g_ctl_seq_loaded) { uint32_t f = ctl_seq_floor_read(); g_ctl_seq_loaded = 1u; if (f > g_ctl_seq) g_ctl_seq = f; }
}
/* The last counter minted, its BKP floor loaded first: the own-index twin test (ctl_msg) must not read g_ctl_seq raw —
 * it is 0 from boot until the first mint, so every reflection in that window would count as a twin */
static uint32_t ctl_seq_last(void) { ctl_seq_load(); return g_ctl_seq; }
/* A wild clock must not use up the counter. A clock read past 2^31 s (a corrupt RTC, a bad time-sync step) would make
 * ctr_from_time() saturate, so one message would mint 0xFFFFFFFF and write it to the BKP floor: every reboot after that
 * would come up exhausted and refuse encrypted control until a new pairing. Pings and time sync mint without the
 * encrypted-send gate (they are how a clock is repaired), so nothing upstream stops it. A clock outside the counter's
 * range is not fed in: the counter just steps prev+1 (still unique), and rtc_plausible() reports the clock bad.
 * (2^31 s is 2038-01-19 in Unix time — the design limit of this x2/s counter; noted, not solved.) */
#define CTL_SEQ_CLOCK_MAX (0xFFFFFFFFu / AESFH_CTR_PER_SEC)
static uint32_t ctl_next_seq(void)
{
    ctl_seq_load();
    uint32_t t = rtc_read();
#ifndef CTLSEQ_FAULT_WILD_CLOCK          /* R-C3: the wild clock saturates the counter -> ctlseqhost t_wild_clock FAILS */
    if (t > CTL_SEQ_CLOCK_MAX) t = 0u;
#endif
    g_ctl_seq = aesfh_ctrl_counter_next(g_ctl_seq, t);
    if (!g_ctl_seq_hold) ctl_seq_floor_write(g_ctl_seq);   /* a restart for an unsaved key never lowers it */
    return g_ctl_seq;
}
/* The counter can run out, and then it repeats. aesfh_ctrl_counter_next() holds at 0xFFFFFFFF once reached (a clock read
 * past 2^31 s saturates it), and the BKP floor carries that across every reboot — so each later message of a type would
 * re-use one (type, idx, counter) CTR block under the net key: a two-time pad on encrypted payloads, not merely a stuck
 * counter. ctlm_enc_ready() refuses an encrypted send on an exhausted counter (an authenticated-only repeat is just
 * replay-refused by the receiver). Uniqueness is per key, so a fresh pairing root starts it again (ctl_seq_key_pending
 * below) — never `hop seed stored`, which can bring an old key back. */
static int ctl_seq_exhausted(void){ ctl_seq_load(); return g_ctl_seq == 0xFFFFFFFFu; }
/* When the counter restarts for a new key, and when the floor may come down. Restarting at the pairing's CONFIRM is too
 * late: the new root has already sealed the initiator's handover (CFG_ADVERT/CHUNK) and TIMEREQs at counters carried over
 * from the old key, and whenever those were ahead of 2x the clock (a time-sync step back; >2 msgs/s, which the push itself
 * is) the counter would walk back through values already used under the same root — a two-time pad, and the peer
 * refusing every CFG_* as a replay. Writing the BKP floor 0 before the key save would, on a failed save or a power loss,
 * boot the old key on floor 0 with its blocks reused. And an exhausted counter would refuse the handover itself
 * (CTR_OUT), so the pairing would undo and never reach the reset.
 * So: the counter is one monotonic sequence across keys (uniqueness per key holds a fortiori) — it restarts only when it
 * is exhausted, and then at the moment the new root goes into use (pair_hold, before the swap), so no new-root message
 * precedes the restart. While that restart is pending the BKP floor is not lowered: the old key, still in flash, keeps
 * its exhausted floor (refused, never reused) until the new key's save has verified; an undo puts the old counter back. */
static uint32_t g_ctl_seq_prev = 0u;     /* the exhausted counter a pending pairing restarted (an undo gives it back) */
static uint8_t  g_ctl_seq_hold = 0u;     /* 1 = restarted for a key not yet saved: the floor stays where the stored key needs it */
static void ctl_seq_key_pending(void)    /* pair_hold: the new root is about to go into use */
{
#ifndef CTLSEQ_FAULT_RESET_AT_CONFIRM
    if (ctl_seq_exhausted()) { g_ctl_seq_prev = g_ctl_seq; g_ctl_seq = 0u; g_ctl_seq_hold = 1u; }
#endif
}
static void ctl_seq_key_decided(int confirmed, int saved)   /* pair_decide: CONFIRM (+ did the key save verify) / UNDO */
{
#ifdef CTLSEQ_FAULT_RESET_AT_CONFIRM                       /* R-C3: the reset placed at CONFIRM — after the new root was used */
    if (confirmed) { g_ctl_seq = 0u; g_ctl_seq_loaded = 1u; ctl_seq_floor_set(0u); }
    (void)saved; return;
#endif
    if (!g_ctl_seq_hold) return;
    if (!confirmed) { g_ctl_seq = g_ctl_seq_prev; g_ctl_seq_hold = 0u; return; }   /* the old key is back: so is its counter */
    if (saved) { g_ctl_seq_hold = 0u; ctl_seq_floor_set(g_ctl_seq); }            /* the new key is stored: its floor may land */
    /* confirmed, not saved: a reboot brings the old key back — keep holding its exhausted floor */
}
/* The hold ends with the key it was for; pair_decide is not its only release.
 * — While a restart is held (pending, or confirmed-not-saved), any other writer of g_hseed (`hop seed stored`, `hop seed
 *   <hex>`, the stored record re-loaded) would put a key in use on the restarted counter. `hop seed stored` brings back
 *   exactly the key whose counter was exhausted: its blocks from 0 again — the two-time pad the hold exists to prevent.
 *   Every such writer calls ctl_seq_key_replaced(): the held (exhausted) counter comes back, so the replaced key is
 *   refused, never reused.
 * — A confirm whose key save failed would hold the floor forever: a later successful `cfg save` / menu Save stores the
 *   new key, but the floor would stay exhausted and the next boot refuse every encrypted control send under a key that
 *   had used almost none of its counter. A verified save of the key in use lands the floor (ctl_seq_key_saved). */
static void ctl_seq_key_replaced(void)   /* any g_hseed writer except pairing (pair_hold / pair_decide) */
{
#ifndef CTLSEQ_FAULT_REPLACE_KEEPS_RESTART
    if (!g_ctl_seq_hold) return;
    g_ctl_seq = g_ctl_seq_prev; g_ctl_seq_hold = 0u;
#endif
}
static void ctl_seq_key_saved(void)      /* a verified save whose stored seed IS g_hseed */
{
#ifndef CTLSEQ_FAULT_SAVE_KEEPS_HOLD
    if (!g_ctl_seq_hold) return;
    g_ctl_seq_hold = 0u; ctl_seq_floor_set(g_ctl_seq);
#endif
}
