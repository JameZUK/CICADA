/* Print the TX MI nibble sequence for sfc=0..N-1 (one hex digit per nibble), for a given nonce/slot.
 * An offline analysis aid: compare it with a receiver's nibble dump to locate the filler nibbles.
 * Host tool, not part of the firmware image. */
#include "mi.h"
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: mi_seq <nonce_hex> <slot> <nsf>\n"); return 2; }
    uint32_t nonce = (uint32_t)strtoul(argv[1], 0, 16);
    uint64_t slot  = (uint64_t)strtoull(argv[2], 0, 0);
    int nsf = atoi(argv[3]);
    for (int s = 0; s < nsf; s++) {
        uint8_t nib[AESFH_MI_NIBBLES];
        aesfh_mi_encode((uint16_t)s, nonce, slot, nib);
        for (int i = 0; i < AESFH_MI_NIBBLES; i++) printf("%x", nib[i] & 0xf);
    }
    printf("\n");
    return 0;
}
