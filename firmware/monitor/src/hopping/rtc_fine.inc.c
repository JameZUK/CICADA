/* rtc_fine.inc.c — amalgamation unit. The arithmetic of the sub-second RTC read, with no MMIO.
 *
 * Why this is its own unit. rtc_hop.inc.c cannot be compiled on the host: it opens with a MON-TU-GUARD demanding
 * io.inc.c and rf.inc.c, and every line of it touches REG(). But the part of the fine clock that can actually be wrong
 * is not the register access — it is three pieces of integer arithmetic, each of which is wrong in a way that still
 * produces a plausible number:
 *
 *   1. the divider direction. Get it backwards and every reading is mirrored — 0.2 s reads as 0.8 s.
 *      A mirrored clock looks completely healthy: monotonic, in range, ~1 Hz.
 *   2. the period. PSC vs PSC+1 is a 30 ppm error at 32768 Hz. Invisible by inspection, and exactly
 *      the size of the drift the whole exercise exists to remove.
 *   3. floor vs truncating division when folding a negative correction. C truncates toward zero, so
 *      -1500/1000 is -1 and the remainder is -500 — a residue outside [0,1000) that then carries the
 *      wrong way on the next read. Corrections one way would work and the other way would not.
 *
 * None of those is caught by a compiler, by a build, or by looking at the radio. All three are caught
 * in a millisecond by rtcfinehost.c, which is why they live here.
 *
 * ── The semantics, from the datasheet
 * GD32F30x User Manual Figure 15-2: with RTC_PSC = 3 the divider runs  2 1 0 3 2 1 0 3 ...  and
 * RTC_CNT increments on the same edge that reloads the divider to PSC. Therefore:
 *      the divider counts down;  one second is PSC+1 ticks;  elapsed = PSC - DIV.
 * UM 15.4.5/15.4.6 mark DIVH/DIVL read-only; UM 15.3.2 and 15.4.3/15.4.4 make PSCH/PSCL write-only,
 * which is why the reload value has to be carried as a shadow and passed in here.
 *
 * Host-testable: no MMIO, no io.inc.c, no mon.h. rtcfinehost.c compiles it directly. */
#define MON_UNIT_RTC_FINE 1

/* Milliseconds elapsed into the current second, from the prescaler countdown.
 * psc is the reload value (32767 for LSE, 39999 for LSI), div the current counter, div <= psc.
 * Range is [0, 999]: at div==0 this is psc*1000/(psc+1), which is 999 for both our prescalers — it
 * can never reach 1000, so the caller's carry can never be forced by this alone.
 * No overflow: (psc-div) <= 39999 and 39999*1000 = 39,999,000, well inside uint32. */
static uint16_t rtc_ms_from_div(uint32_t psc, uint32_t div)
{
    if (!psc || div > psc) return 0;          /* caller must reject these; belt and braces */
    return (uint16_t)(((psc - div) * 1000u) / (psc + 1u));
}

/* Add the software residue (a forward offset in [0,1000) ms) to a raw hardware reading.
 * At most one carry, because both inputs are < 1000. */
static void rtc_carry_off(uint32_t *sec, uint16_t *ms, uint16_t off)
{
    uint32_t t = (uint32_t)*ms + (uint32_t)off;
    if (t >= 1000u) { t -= 1000u; (*sec)++; }
    *ms = (uint16_t)t;
}

/* Split a signed millisecond total into whole seconds plus a non-negative remainder in [0,1000).
 * Note: floor, not truncation. C's / truncates toward zero, so a plain t/1000 gives -1 rem -500 for
 * t = -1500; the correction would then be applied as "one second back and minus half a second", and
 * a negative residue breaks rtc_carry_off's single-carry invariant on every subsequent read.
 * Returns 0 and writes nothing outside +/-RTC_FOLD_MAX_MS. That bound is not arbitrary: a caller may
 * legitimately add the residue (< 1000 ms) to a delta before folding, and 2000000000 + 999 still fits
 * in int32_t, so one constant serves both the fold and every caller's pre-check. Keep it one constant:
 * a tighter copy in a caller would be two sources of truth for a single overflow argument. */
#define RTC_FOLD_MAX_MS 2000000000
static int rtc_fold_ms(int32_t t, int32_t *whole, int32_t *rem)
{
    int32_t w, r;
    if (t > RTC_FOLD_MAX_MS || t < -RTC_FOLD_MAX_MS) return 0;
    w = t / 1000;
    r = t - w * 1000;
    if (r < 0) { r += 1000; w -= 1; }
    *whole = w; *rem = r;
    return 1;
}

/* Writing RTC_CNT or RTC_PSC restarts the second. GD32F30x UM 15.4.6 (RTC_DIVL): "The RTC divider register is
 * reloaded by hardware when the RTC prescaler or RTC counter register updated." So the fraction of the second that had
 * elapsed at the write is thrown away by the hardware. A correction that folded only (residue + delta) and wrote the
 * whole seconds would land 0..999 ms short (~500 ms mean) — measured as a >250 ms residual that fired a second
 * correction a minute after the first. The prescaler write at boot loses the fraction the same way.
 * The plan: fold the elapsed hardware fraction in as well, so after the write (phase = 0) the clock reads
 * exactly old + delta:  total = hw_ms + residue + delta;  CNT = hw_s + floor(total/1000);  residue = rem.
 * Returns 0 and writes nothing outside the fold bound. */
static int rtc_adjust_plan(uint32_t hw_s, uint16_t hw_ms, uint16_t residue, int32_t delta_ms,
                           uint32_t *cnt_out, uint16_t *residue_out)
{
    int32_t w, r;
    if (delta_ms > RTC_FOLD_MAX_MS - 2000 || delta_ms < -(RTC_FOLD_MAX_MS - 2000)) return 0;
    if (!rtc_fold_ms((int32_t)hw_ms + (int32_t)residue + delta_ms, &w, &r)) return 0;
    *cnt_out = (uint32_t)((int32_t)hw_s + w);
    *residue_out = (uint16_t)r;
    return 1;
}
/* The residue survives a reboot in two BKP data registers (the RTC's own battery-backed domain, UM 4.4.1 — so the
 * counter and its residue live and die together). DATA0 = residue, DATA1 = residue ^ CHK. A backup-domain reset leaves
 * both 0, which fails the check: the residue restores as 0, never as garbage. */
#define RTC_RES_CHK 0xA5C3u
static uint16_t rtc_res_check(uint16_t res) { return (uint16_t)(res ^ RTC_RES_CHK); }
static int rtc_res_restore(uint16_t d0, uint16_t d1, uint16_t *res)
{
    if (d0 >= 1000u || (uint16_t)(d0 ^ RTC_RES_CHK) != d1) return 0;
    *res = d0;
    return 1;
}
