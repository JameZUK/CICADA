/* chanrec.h — the memory channel record: its format and the field rules every user shares. Pure C, no I/O, no libc.
 *
 * What: the stock firmware keeps its channels as codeplug records (Chan Set rows are per channel, not Radio Set
 * bytes). This is CICADA's: 64 slots of a 32-byte record carrying stock's Chan Set fields (Channel Type, Rx/Tx Freq,
 * Tx Power, Band width, CC, Time Slot, Talk Group, Call Type, Digi Encrypt, Name, and the CTC/DCS tones).
 * Where they are kept: in the NAND settings store (nvstore.h; channels.inc.c packs 8 slots into each of the objects
 * CHAN0..7); nvstorehost.c proves that store against a power cut. This header is the record half: the format, the
 * flags and the field rules. */
#ifndef CHANREC_H
#define CHANREC_H
#include <stdint.h>
#include "bfh.h"            /* the Burst FH encoding of CS_F_BFH */
#include "hopbands.h"       /* the Hop Bands encoding (HB_OWN / HB_BOTH) */

#define CS_SLOTS        64u
#define CS_REC_WORDS    8u                     /* 32-byte record                                   */
#define CS_NAME_LEN     12u                    /* NUL-padded; a full 12-char name has no NUL       */

/* flags */
#define CS_F_TS2        0x01u                  /* Time Slot 2 (else 1)                             */
#define CS_F_GROUP      0x02u                  /* Call Type = Group (else Private)                 */
#define CS_F_ENC        0x04u                  /* Digi Encrypt on                                  */
#define CS_F_NARROW     0x08u                  /* Band width = Narrow (else Wide)                  */
#define CS_F_SQTONE     0x10u                  /* Squelch mode = CTC/DCS (else Carrier)            */
/* Burst FH, bits 5-7: 0 Off, 1..4 = hop every BFH_EVERY[v-1] bursts (rtc_hop.inc.c: 1, 2, 3, 6). 5..7 are read as
 * Off. */
#define CS_F_BFH_SHIFT  5u
#define CS_F_BFH_MASK   0xE0u

typedef struct {
    uint32_t rx_khz;        /* Rx Freq, kHz                                                    */
    uint32_t tx_khz;        /* Tx Freq, kHz — rx_khz + the FM split offset (= rx: simplex)     */
    uint32_t tg;            /* Talk Group (24-bit DMR ID)                                      */
    uint8_t  type;          /* Channel Type = the menu's OPT_MODE index: 0 DMR, 1 FM           */
    uint8_t  power;         /* Tx Power = the menu's OPT_POWER index (incl. Auto)              */
    uint8_t  cc_hb;         /* bits 0-3 Colour Code, bit 4 Hop Bands (retired), bit 5 Freq Hop OFF — cs_*_of only */
    uint8_t  flags;         /* CS_F_*                                                          */
    uint16_t tx_tone;       /* TCDT, subaudio.h value (0 Off, 1..51 CTCSS, 52..1075 DCS N/I)   */
    uint16_t rx_tone;       /* RCDT, the same encoding                                         */
    char     name[CS_NAME_LEN];
} cs_rec;
_Static_assert(sizeof(cs_rec) == CS_REC_WORDS * 4u, "the record is exactly 8 words");

/* A channel's number is slot + 1 (1..CS_SLOTS) — on the glass (the Channels list, the main screen's badge) and on the
 * console (`chan <n>|get|del|new|list`, `cfg show`): these two conversions are the only ones, and the store keeps
 * slots 0..63. */
static inline uint32_t cs_no_of_slot(int slot){
#ifndef CHAN_FAULT_CONSOLE_0BASED   /* R-C3: settingsstorehost t_chan_console / t_chan_getset FAIL (0-based) */
    return (uint32_t)slot + 1u;
#else
    return (uint32_t)slot;
#endif
}
static inline int cs_slot_of_no(uint32_t n){   /* -1 = not a channel number (0, past CS_SLOTS, or a parse failure) */
#ifndef CHAN_FAULT_CONSOLE_0BASED
    return (n >= 1u && n <= CS_SLOTS) ? (int)(n - 1u) : -1;
#else
    return n < CS_SLOTS ? (int)n : -1;
#endif
}
/* The FM transmit frequency of a receive frequency, as the stock firmware computes it: TX = RX + the channel's stored
 * offset (direction 2 = minus), so the split follows every receive change. Applies only to the channel's receive
 * frequency (`khz == chan_khz`): a bench retune or an explicit `hw atx <other>` keys where it is told. 0 offset =
 * simplex. One implementation: the FM over (mode_fm.inc.c), the Tx Freq row's read-back (settings_store.inc.c) and the
 * record (channels). */
static inline uint32_t cs_tx_of(uint32_t khz, uint32_t chan_khz, int32_t off){
    const int32_t tx = (int32_t)khz + off;
    return (off != 0 && khz == chan_khz && tx > 0) ? (uint32_t)tx : khz;
}
/* the record's Burst FH (CS_F_BFH): bfh.h's encoding — 0 Off, 1..BFH_EVERY_N = every BFH_EVERY[v-1] bursts; anything
 * else (5..7 in the 3 bits) reads Off. */
#define CS_BFH_MAX      BFH_EVERY_N
_Static_assert(CS_BFH_MAX <= (CS_F_BFH_MASK >> CS_F_BFH_SHIFT), "the Burst FH encoding fits its record bits");
static inline uint32_t cs_bfh_valid(uint32_t v){ return v <= CS_BFH_MAX ? v : 0u; }
static inline uint32_t cs_bfh_of(const cs_rec *r){ return cs_bfh_valid(((uint32_t)r->flags & CS_F_BFH_MASK) >> CS_F_BFH_SHIFT); }
/* The cc byte carries two fields. The record is exactly 8 words with no spare byte, and the Colour Code uses 4 bits of
 * its byte, so the channel's Hop Bands (hopbands.h: 0 Own band, 1 Both) is bit 4; a record that never set it reads
 * Own. Bit 5 is the channel's Freq Hop (below); bits 6-7 are spare. The member is named cc_hb so no reader can take the
 * byte as a Colour Code: the compiler sends every one of them here. */
#define CS_CC_MASK      0x0Fu
#define CS_HB_SHIFT     4u
#define CS_HB_MASK      0x10u
_Static_assert(HB_N - 1u <= (CS_HB_MASK >> CS_HB_SHIFT), "the Hop Bands encoding fits its record bit");
static inline uint32_t cs_cc_of(const cs_rec *r){ return (uint32_t)r->cc_hb & CS_CC_MASK; }
static inline uint32_t cs_hb_of(const cs_rec *r){ return ((uint32_t)r->cc_hb & CS_HB_MASK) >> CS_HB_SHIFT; }
static inline void cs_set_cc(cs_rec *r, uint32_t cc){ r->cc_hb = (uint8_t)((r->cc_hb & ~CS_CC_MASK) | (cc & CS_CC_MASK)); }
static inline void cs_set_hb(cs_rec *r, uint32_t hb){
    r->cc_hb = (uint8_t)((r->cc_hb & ~CS_HB_MASK) | (((hb == HB_BOTH) ? 1u : 0u) << CS_HB_SHIFT));
}
/* The channel's Freq Hop, the cc byte's bit 5, stored as OFF so a record that never set it reads 0 = On (the old
 * radio-wide switch's default); a radio whose switch was Off has every channel turned off once at the upgrade
 * (channels.inc.c chan_fh_migrate). With Burst FH (flags bits 5-7) it is the channel's FH mode: Off / slow (On,
 * Burst Off) / burst every N (On, Burst N). */
#define CS_FHOFF_MASK   0x20u
static inline uint32_t cs_fh_of(const cs_rec *r){ return (r->cc_hb & CS_FHOFF_MASK) ? 0u : 1u; }
static inline void cs_set_fh(cs_rec *r, uint32_t on){ r->cc_hb = (uint8_t)((r->cc_hb & ~CS_FHOFF_MASK) | (on ? 0u : CS_FHOFF_MASK)); }
#endif
