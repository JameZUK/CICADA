/* An offline analysis probe, not part of `make test`.
   Do the MI nibble bits (info bits 44..47) survive the SCT round trip? That is the ONLY part of
   the payload the session lock actually reads. txpat overwrites the MI with the pattern's own
   bits, so "recovered correctly" means: decoded bits 44..47 == the pattern's bits 44..47. */
#include <stdio.h>
#include "ambe_fec.h"
static int hexb(const char *h, unsigned char *o, int n){
    for(int i=0;i<n;i++){ unsigned v; if(sscanf(h+2*i,"%2x",&v)!=1) return -1; o[i]=(unsigned char)v; }
    return 0; }
static int gb(const unsigned char*b,int i){ return (b[i>>3]>>(7-(i&7)))&1; }
int main(void){
    unsigned char pat[27]; hexb("66b657c267098ed993c22014f2f913771e0b884ad678c79fd9ff07", pat, 27);
    const char *caps[]={"e572a2573b856474050eb52ad190ae293103ef57178414a2084102",
                        "e572a2573b856434050eb52ad192ae293103ef57178414a2084102",
                        "e572a2573b856474050eb52ad190ae293103ef5717841422084102"};
    int mi_ok=0, mi_tot=0, per_bit_ok[49]={0}, per_bit_tot=0;
    for(unsigned c=0;c<3;c++){
        unsigned char cap[27]; hexb(caps[c],cap,27);
        printf("capture %u (rot 1):", c);
        for(int f=0;f<3;f++){
            unsigned char info[AMBE_INFO_BYTES];
            if(ambe_fec_decode(cap+((f+1)%3)*9, info)<0){ printf(" sub%d UNCORR", f); continue; }
            int got=0, want=0;
            for(int b=44;b<48;b++){ got=(got<<1)|gb(info,b); want=(want<<1)|gb(pat+f*9,b); }
            printf("  sub%d MI got=%X want=%X %s", f, got, want, got==want?"OK":"XX");
            mi_tot++; if(got==want) mi_ok++;
            for(int b=0;b<49;b++) if(gb(info,b)==gb(pat+f*9,b)) per_bit_ok[b]++;
            per_bit_tot++;
        }
        printf("\n");
    }
    printf("\nMI NIBBLE (bits 44..47) recovered correctly in %d of %d sub-frames\n", mi_ok, mi_tot);
    printf("\nper-bit reliability across %d sub-frames (bit: correct/%d):\n", per_bit_tot, per_bit_tot);
    for(int b=0;b<49;b++){
        if(b%12==0) printf("\n  ");
        printf("%2d:%d/%d%s ", b, per_bit_ok[b], per_bit_tot, (b>=44&&b<48)?"*":"");
    }
    printf("\n  (* = the MI nibble)\n");
    return 0;
}
