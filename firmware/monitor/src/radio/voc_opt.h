/* voc_opt.h — Audio > Vocoder: the vocoder's own options, a saved setting (default Stock).
 *
 * The baseband chip's field 0x02 VOCODER_CMODE is one byte of mode flags (CT3258 Packet Interface §1.2.2; the legend has
 * the bits): bit 3 NS = noise suppression, bit 0 AGC = the vocoder's own gain control, bit 4 = the MCU relay (stock sets
 * it with the relay on). Stock sends 0x18 / 0x08 — noise suppression on, the vocoder's AGC off — and so do the tables.
 * The setting Audio > Vocoder (SET_VOCODER, a stored prefs id) changes the two option bits of every 0x02 record at the
 * one substitution point (sct_canon_subst), so the tables keep stock's bytes and the gates that hold them still mean what
 * they say. It takes effect with the next key (the transmit arm sends 0x02 at every key) and acts on the radio that talks.
 * Stock is the default; the other three values are deliberate deviations the user may select (R-R2: stock's own
 * documented option bits, in stock's own record; 0x10 / 0x19 / 0x11 are accepted on the wire). The way back is the menu.
 * Shared with settingsapplyhost.c, which proves the bit function and its mutants on the host. */
#ifndef VOC_OPT_H
#define VOC_OPT_H
#include <stdint.h>

#define VOC_OPT_N    4u      /* 0 Stock, 1 No NS, 2 AGC, 3 No NS + AGC — the menu's option count and the apply's bound */
#define VOC_O_NS_OFF  1u      /* the setting's bit 0: noise suppression OFF (VOCODER_CMODE bit 3 cleared) */
#define VOC_O_AGC_ON  2u      /* the setting's bit 1: the vocoder's AGC ON (VOCODER_CMODE bit 0 set) */

/* A table's VOCODER_CMODE byte as the setting has it. Value 0 (Stock) and any value past the list return it unchanged;
 * the relay bit (bit 4) and every bit but 3 and 0 are never touched. */
/* always_inline: its caller sct_canon_subst is on the real-time send path — inlined, it adds no section for hot_path.ld to pin */
static inline __attribute__((always_inline)) uint8_t voc_cmode(uint8_t test, uint8_t v)
{
    if (test >= VOC_OPT_N) return v;
#ifndef VOC_FAULT_NS_TAKES_RELAY          /* fault injection (R-C3): NS clears the relay bit too; settingsapplyhost t_vocoder fails */
    if (test & VOC_O_NS_OFF) v = (uint8_t)(v & (uint8_t)~0x08u);
#else
    if (test & VOC_O_NS_OFF) v = (uint8_t)(v & (uint8_t)~0x18u);
#endif
#ifndef VOC_FAULT_AGC_WRONG_BIT           /* fault injection (R-C3): AGC sets the wrong bit; settingsapplyhost t_vocoder fails */
    if (test & VOC_O_AGC_ON) v = (uint8_t)(v | 0x01u);
#else
    if (test & VOC_O_AGC_ON) v = (uint8_t)(v | 0x02u);
#endif
    return v;
}

#endif /* VOC_OPT_H */
