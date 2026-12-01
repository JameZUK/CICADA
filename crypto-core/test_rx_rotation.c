/* Does de-rotation + ambe_fec_decode recover the transmitted pattern from the REAL RX captures?
   Uses the same ambe_fec.c the firmware links, and bytes copied verbatim from a two-way capture.
   An offline analysis probe, not part of `make test`. */
#include <stdio.h>
#include <string.h>
#include "ambe_fec.h"

static int hexb(const char *h, unsigned char *o, int n){
    for(int i=0;i<n;i++){ unsigned v; if(sscanf(h+2*i,"%2x",&v)!=1) return -1; o[i]=(unsigned char)v; }
    return 0;
}
int main(void){
    const char *pat_hex = "66b657c267098ed993c22014f2f913771e0b884ad678c79fd9ff07";
    const char *caps[] = {
        "e572a2573b856474050eb52ad190ae293103ef57178414a2084102",
        "e572a2573b856434050eb52ad192ae293103ef57178414a2084102",
        "e572a2573b856474050eb52ad190ae293103ef5717841422084102",
    };
    unsigned char pat[27]; hexb(pat_hex, pat, 27);
    for(unsigned c=0;c<sizeof caps/sizeof caps[0];c++){
        unsigned char cap[27]; hexb(caps[c], cap, 27);
        printf("capture %u:\n", c);
        for(int r=0;r<3;r++){
            int err=0, ok=1, matched=0, bits=0;
            for(int f=0; f<3; f++){
                unsigned char info[AMBE_INFO_BYTES];
                int e = ambe_fec_decode(cap + ((f+r)%3)*9, info);
                if(e<0){ ok=0; break; }
                err+=e;
                /* compare the 49 info bits against the pattern's sub-frame f */
                for(int b=0;b<49;b++){
                    int gi=(info[b>>3]>>(7-(b&7)))&1;
                    int pi=(pat[f*9+(b>>3)]>>(7-(b&7)))&1;
                    if(gi==pi) bits++;
                }
                if(memcmp(info, pat+f*9, 6)==0) matched++;
            }
            if(!ok){ printf("  rot %d: UNCORRECTABLE\n", r); continue; }
            printf("  rot %d: fec-corrections=%-3d  info-bits matching pattern %3d/147 (%.0f%%)  sub-frames with first 6 B exact: %d/3\n",
                   r, err, bits, 100.0*bits/147.0, matched);
        }
    }
    return 0;
}
