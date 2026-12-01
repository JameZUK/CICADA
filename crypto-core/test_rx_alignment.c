/* An offline analysis probe, not part of `make test`.
   Where are the real 9-byte codeword boundaries? Concatenate 8 CONSECUTIVE records and slide a
   9-byte window across every byte offset, scoring each alignment by FEC validity on REAL data.
   A byte offset genuinely breaks codeword integrity, so unlike a rotation this DOES discriminate:
   the true alignment should show far fewer uncorrectable sub-frames than the others. */
#include <stdio.h>
#include <string.h>
#include "ambe_fec.h"
static int hexb(const char*h,unsigned char*o,int n){for(int i=0;i<n;i++){unsigned v;if(sscanf(h+2*i,"%2x",&v)!=1)return -1;o[i]=(unsigned char)v;}return 0;}
int main(int argc,char**argv){
    unsigned char buf[8*27]; int nrec=0;
    char line[512];
    FILE *f=fopen(argv[1],"r");
    while(fgets(line,sizeof line,f)){
        char *p=strstr(line,"] d");
        if(!p) continue;
        p=strchr(p,' '); if(!p) continue; p=strchr(p+1,' '); if(!p) continue; p++;
        char hex[64]; int n=0;
        while(*p && n<54 && ((*p>='0'&&*p<='9')||(*p>='a'&&*p<='f'))) hex[n++]=*p++;
        if(n!=54) continue;
        hex[54]=0; hexb(hex, buf+nrec*27, 27); nrec++;
        if(nrec==8) break;
    }
    fclose(f);
    printf("%s: %d consecutive records (%d bytes)\n\n", argv[1], nrec, nrec*27);
    if(nrec<2){ printf("not enough records\n"); return 1; }
    int total = nrec*27;
    printf("  off  sub-frames  clean  uncorrectable  mean-corrections\n");
    int best=-1, bestbad=1<<30;
    for(int off=0; off<27; off++){
        int nsf=(total-off)/9, bad=0, corr=0, clean=0;
        for(int k=0;k<nsf;k++){
            unsigned char info[AMBE_INFO_BYTES];
            int e=ambe_fec_decode(buf+off+k*9, info);
            if(e<0) bad++; else { corr+=e; if(e==0) clean++; }
        }
        printf("  %2d   %3d         %3d    %3d            %.1f\n",
               off, nsf, clean, bad, nsf-bad ? (double)corr/(nsf-bad) : 0.0);
        if(bad<bestbad){ bestbad=bad; best=off; }
    }
    printf("\nfewest uncorrectable at offset %d (%d bad)\n", best, bestbad);
    return 0;
}
