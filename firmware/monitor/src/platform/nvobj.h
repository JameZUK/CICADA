/* nvobj.h — the object ids of the NAND settings store: which setting is which nvstore.h object. One list, included by
 * the firmware's binding (flash.inc.c) and by the host tests that run the settings units over the chip model
 * (settingsstorehost.c), so the two cannot disagree. Ids are 0..NV_NOBJ-1; an id's meaning never changes, and a retired
 * object's id is not reused (its old entries would be read as the new object's). */
#ifndef NVOBJ_H
#define NVOBJ_H
#include "nvstore.h"
enum {
    NVO_RID   = 0,      /* radio_id.inc.c    name + DMR identity                         */
    NVO_RC    = 1,      /* radio_cfg.inc.c   the radio record with the root seed (sealed) */
    NVO_PREFS = 2,      /* settings_store.inc.c  the menu prefs                          */
    NVO_BPS   = 3,      /* bandplan_store.inc.c  the FH band plan                        */
    NVO_CH    = 4,      /* channels.inc.c    the selected channel slot                   */
    NVO_CHAN0 = 5,      /* channels.inc.c    the 64 channels, 8 a group: CHAN0..CHAN7 = 5..12 */
    NVO_PB    = 13,     /* phonebook.inc.c   the roster's learned DMR IDs + names (not presence) */
    NVO_PLAN0 = 14,     /* bandplan_chan.inc.c each channel's own hop plan, 3 a group: PLAN0..+21 = 14..35 */
    NVO_NID   = 36,     /* net_ident.inc.c   this radio's net identity: member index + frozen DMR ID */
    NVO_REG   = 37,     /* net_reg.inc.c     the net's member registry (index -> DMR ID, the next index) */
    NVO_PBH   = 38      /* phonebook.inc.c   the UTC hour each peer was last heard (#116: who a Radio Check expects) */
};
#define NVO_NCHAN 8u
#define NVO_NPLAN 22u      /* 22 x 3 = 66 >= the 64 channel slots (bandplan_chan.inc.c asserts it) */
_Static_assert(NVO_CHAN0 + NVO_NCHAN <= NVO_PB && NVO_PB < NVO_PLAN0 && NVO_PLAN0 + NVO_NPLAN <= NVO_NID,
               "every settings object has an id, none shared");   /* NVO_NID / NVO_REG < NV_NOBJ: their units assert it */
#endif
