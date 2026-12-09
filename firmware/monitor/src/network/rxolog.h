/* rxolog.h — the receive log's event classes (#145): one definition for the three units that feed it — sct.inc.c (every
 * 0x77 burst and its slot refusal), voice.inc.c (the carrier events) and ctl_burst_rx.inc.c (the log itself, and what the
 * router did with each burst). A copy in any of them would be a second, drifting source (P1). The log is described where
 * it lives, ctl_burst_rx.inc.c. */
#ifndef RXOLOG_H
#define RXOLOG_H
/* the counters of one received over, in the order an OVER entry stores them (after its duration) */
enum { RXO_T_LC = 0,   /* every 0x77 burst the chip passed up, any class, before any filter */
       RXO_T_SLOT,     /* ...of which refused for their timeslot (lc77_note's slot filter) */
       RXO_T_HDR,      /* data headers that reached the router */
       RXO_T_BLK,      /* data blocks that reached the router */
       RXO_T_BULK,     /* bursts the bulk park took (#129) */
       RXO_T_FLAG,     /* data bursts the chip flagged failed (FrameProperty bit 6) */
       RXO_T_DROP,     /* bursts the stash could not take (full or oversized) */
       RXO_T_CC,       /* carrier events (0x0C) */
       RXO_T_CL,       /* carrier-lost events (0x0D) */
       RXO_T_N };
#endif
