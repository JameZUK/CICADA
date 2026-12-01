/* settingshost_chan_stubs.h — the radio seams, one copy for the two host tests that include settings_apply / settings_store
 * (settingsapplyhost.c, settingsstorehost.c). Each stub records its call so a test can prove the menu's Mode and Frequency
 * rows reach the one implementation (hw_set_mode / radio_set_channel_khz) — and do not, when refused.
 * MODE_* mirror sct.inc.c's order ([MODE_OFF, MODE_ANALOG, MODE_DMR, MODE_DPMR]). */
#ifndef SETTINGSHOST_CHAN_STUBS_H
#define SETTINGSHOST_CHAN_STUBS_H
enum { MODE_OFF = 0, MODE_ANALOG = 1, MODE_DMR = 2, MODE_DPMR = 3 };
static uint8_t  g_mode = MODE_DMR;
static uint32_t g_cur_khz = 440000u, g_chan_khz = 440000u;
static int32_t  g_chan_txoff_khz;                  /* rf.inc.c's: the FM split */
#include "chanrec.h"                               /* cs_tx_of, the one TX rule (the record half of the channel store) */
static uint8_t  g_chan_retune;
static uint32_t g_hop_n_stub;                       /* hop_N(): >0 = a plan is running */
static uint32_t hop_N(void) { return g_hop_n_stub; }
#ifndef SETTINGSHOST_REAL_PLAN   /* settingsstorehost runs the real bandplan.inc.c */
static int bp_band_of(uint32_t k) { return (k >= 400000u && k <= 480000u) ? 2 : (k >= 136000u && k <= 174000u) ? 1 : 0; }
#endif
static unsigned g_setch_n; static uint32_t g_setch_last; static int g_setch_tune;
static int radio_set_channel_khz(uint32_t khz, int tune_now)
{ g_setch_n++; g_setch_last = khz; g_setch_tune = tune_now; g_chan_khz = khz; if (tune_now || !g_hop_n_stub) g_cur_khz = khz; return 1; }
static unsigned g_hwmode_n; static uint8_t g_hwmode_last; static int g_hwmode_ret;   /* -4 = the pairing refusal */
static void (*g_hwmode_during)(void);   /* runs inside the entry: the console thread's drain, concurrently */
static int hw_set_mode(uint8_t m) {
    g_hwmode_n++; g_hwmode_last = m;
    if (g_hwmode_during) g_hwmode_during();
    if (g_hwmode_ret >= 0) g_mode = m;
    return g_hwmode_ret;
}
/* pairing's take-over seams (pair_wire.inc.c in firmware). No pairing runs in these hosts, so the operator's values are the
 * live ones: the stubs behave as the real setters do with the take-over off (pairwirehost proves the take-over itself).
 * g_host_takeover = a pairing is borrowing the radio: the keepers answer the operator's values (g_host_keep_*), not the
 * borrowed live ones — what the channel write-back must store. */
static int     g_host_takeover; static uint8_t g_host_keep_mode = MODE_DMR, g_host_keep_cc = 1u, g_host_keep_ts = 1u;
static uint8_t pair_keep_mode(void) { return g_host_takeover ? g_host_keep_mode : g_mode; }
static uint8_t pair_keep_cc(void)   { return g_host_takeover ? g_host_keep_cc : (uint8_t)(g_dmr_cc & 0x0Fu); }
static uint8_t pair_keep_ts(void)   { return g_host_takeover ? g_host_keep_ts : g_dmr_ts; }
static void pair_cc_set_operator(uint8_t cc) { cc &= 0x0Fu; g_dmr_cc = cc; g_pttp_cc = cc; }
static void pair_ts_set_operator(uint8_t ts) { g_dmr_ts = (uint8_t)(ts == 2u ? 2u : 1u); }
static unsigned g_pair_chan_n; static uint32_t g_pair_chan_last;   /* the wizard's channel page reached the ONE setter */
static int pair_chan_set(uint32_t khz) { g_pair_chan_n++; g_pair_chan_last = khz; return bp_band_of(khz) ? 1 : 0; }
#ifndef SETTINGSHOST_REAL_CHANNELS
/* the memory-channel entry points (channels.inc.c), counted: settingsapplyhost proves the menu's channel actions reach the
 * one implementation. settingsstorehost includes the real unit instead (it defines SETTINGSHOST_REAL_CHANNELS). */
static unsigned g_chsel_n, g_chnew_n, g_chdel_n; static int g_chsel_last = -1, g_chdel_last = -1, g_chsel_ret = 1;
static int chan_select(int slot) { g_chsel_n++; g_chsel_last = slot; return g_chsel_ret; }
static int chan_new(void)        { g_chnew_n++; return 11; }
static int chan_del(int slot)    { g_chdel_n++; g_chdel_last = slot; return 1; }
static int chan_cur_slot(void)   { return 7; }                 /* the channel in use, for the menu's Delete */
static unsigned g_chan_marks; static void chan_edit_mark(uint8_t id) { (void)id; g_chan_marks++; }   /* an operator edit */
static unsigned g_chl_open_n; static void chanlist_open(void) { g_chl_open_n++; }   /* ui_tick.inc.c: the Channels view */
#include "chan_name_stub.h"
#endif
#endif
