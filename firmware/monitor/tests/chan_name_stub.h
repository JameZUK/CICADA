/* chan_name_stub.h — the channel-in-use name seam (channels.inc.c chan_cur_name / chan_set_name) for the host tests that
 * include settings.inc.c without the channel unit (settingshost, menurenderhost, uirender, settingsapplyhost). One copy (P1).
 * A real variable, so a rename round-trips: the stub decides nothing (settings.inc.c itself refuses an empty name). */
#ifndef CHAN_NAME_STUB_H
#define CHAN_NAME_STUB_H
static char g_chan_name_stub[13] = "UHF 440.000";
static const char *chan_cur_name(void) { return g_chan_name_stub; }
static int g_chan_no_stub = 8;                                   /* the channel-in-use number seam (channels.inc.c chan_cur_no) */
static int chan_cur_no(void) { return g_chan_no_stub; }
static int chan_set_name(const char *s)
{ unsigned i = 0; if (!s) return 0; while (s[i] && i < 12u) { g_chan_name_stub[i] = s[i]; i++; } g_chan_name_stub[i] = 0; return 1; }
#endif
