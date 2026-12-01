/* menuknob.h — the channel knob's route while the menu is open. Inside the menu the knob moves the cursor, and changes
 * the value under an edit; on the main screen it changes channel.
 *
 * This follows the stock firmware's shape: the knob's ISR only records a step, and a second routine turns it into key
 * code 0x11/0x12 through the one key dispatcher, so the screen that owns the keys gives the knob its meaning. Here the
 * EXTI ISR (channels.inc.c chan_enc_edge) reads g_menu_knob_on — published by the menu's tick on t_ui — and queues the
 * step for the menu (g_menu_knob, consumed on t_ui through menu_key_route: the keys' own path, R-U1) or for the channel
 * (g_chan_pending, chan_service), never both. A detent that lands in the menu's counter after it closed is dropped,
 * never applied to the channel.
 * Included by channels.inc.c and menu_render.inc.c (either may come first in a host build). */
#ifndef MENUKNOB_H
#define MENUKNOB_H
static volatile uint8_t  g_menu_knob_on;                /* the menu is open (t_ui writes it every tick; the ISR reads it) */
/* Steps routed to the menu since boot, each way (+1 = the way that raises the channel). Only the ISR writes them: the
 * menu keeps its own copies of what it has taken and steps by the difference — no read-and-clear, so nothing to mask
 * and nothing lost. `chan` prints their sum (R-M1: since boot, report deltas). */
static volatile uint32_t g_menu_knob_up, g_menu_knob_dn;
#endif
