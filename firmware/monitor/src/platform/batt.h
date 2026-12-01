/* batt.h — the battery gauge's decisions. Pure: no device, no globals; host-tested by uistatushost.c.
 *
 * The stock D878 firmware's gauge, reproduced (R-R3):
 *   sampler (main loop): a 4-conversion sample, 8 samples averaged ->
 *           cV = avg * 0x528 >> 12 + cal[0x11] - 100        (batt_read_cv() in adc.inc.c uses the same formula)
 *   levels  at boot, count the table [645, 685, 745] cV entries <= v  -> level 0..3;
 *           on each reading, move one step with hysteresis: up when v >= t[level] + 10,
 *           down when v < t[level-1]; skipped while transmitting, because the voltage sags under TX
 *   low     v < 601 cV -> low-battery state (screen + alert); v > 609 -> cleared.
 *           6.01 / 6.09 V on this 2S Li-ion pack. */
#ifndef BATT_H
#define BATT_H
#include <stdint.h>

static const uint16_t g_batt_thr[3] = { 645u, 685u, 745u };   /* stock thresholds, centivolts */
#define BATT_HYST_CV  10u     /* stock: the +10 on the way UP */
#define BATT_LOW_CV   601u    /* stock 0x259: below = low battery */
#define BATT_OK_CV    609u    /* stock 0x261: above = cleared */
#define BATT_LEVELS   4u      /* 0..3 */

/* Boot: the level a fresh reading belongs to. */
static uint8_t batt_level_init(uint16_t cv){
    uint8_t l = 0;
    while (l < 3u && g_batt_thr[l] <= cv) l++;
    return l;
}
/* Each new reading: at most one step, with stock's hysteresis. */
static uint8_t batt_level_step(uint8_t level, uint16_t cv){
    if (level < 3u && cv >= (uint16_t)(g_batt_thr[level] + BATT_HYST_CV)) return (uint8_t)(level + 1u);
    if (level > 0u && cv < g_batt_thr[level - 1u])                       return (uint8_t)(level - 1u);
    return level;
}
/* The low-battery latch (stock's 601 / 609 band). */
static uint8_t batt_low_step(uint8_t low, uint16_t cv){
    if (cv < BATT_LOW_CV) return 1u;
    if (cv > BATT_OK_CV)  return 0u;
    return low;
}
#endif
