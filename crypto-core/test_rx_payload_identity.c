/* An offline analysis probe, not part of `make test`.
   Hypothesis: with txfec=0 the RX delivery should match g_txpat3 ITSELF (info bits), not
   ambe_fec_encode(g_txpat3). Score both, on every sub-frame alignment. */
#include <stdio.h>
#include <string.h>
#include "ambe_fec.h"
static int hexb(const char*h,unsigned char*o,int n){for(int i=0;i<n;i++){unsigned v;if(sscanf(h+2*i,"%2x",&v)!=1)return -1;o[i]=(unsigned char)v;}return 0;}
static int bits(const unsigned char*a,const unsigned char*b,int n){int m=0;for(int i=0;i<n;i++){unsigned char x=a[i]^b[i];for(int k=0;k<8;k++)if(!((x>>k)&1))m++;}return m;}
int main(int argc,char**argv){
    unsigned char pat[27]; hexb("66b657c267098ed993c22014f2f913771e0b884ad678c79fd9ff07",pat,27);
    unsigned char cod[27]; for(int f=0;f<3;f++) ambe_fec_encode(pat+f*9, cod+f*9);
    int P=0,C=0,N=0, exact6=0, nsf=0;
    for(int a=1;a<argc;a++){
        FILE*fp=fopen(argv[a],"r"); if(!fp) continue; char line[512];
        while(fgets(line,sizeof line,fp)){
            char*p=strstr(line,"] d"); if(!p) continue;
            p=strchr(p,' '); if(!p)continue; p=strchr(p+1,' '); if(!p)continue; p++;
            char hex[64]; int n=0;
            while(*p&&n<54&&((*p>='0'&&*p<='9')||(*p>='a'&&*p<='f'))) hex[n++]=*p++;
            if(n!=54) continue; hex[54]=0;
            unsigned char rec[27]; hexb(hex,rec,27);
            for(int f=0;f<3;f++){
                int bp=0,bc=0;
                for(int j=0;j<3;j++){ int t=bits(rec+f*9,pat+j*9,9); if(t>bp)bp=t;
                                      int u=bits(rec+f*9,cod+j*9,9); if(u>bc)bc=u; }
                P+=bp; C+=bc; N+=72; nsf++;
                for(int j=0;j<3;j++) if(memcmp(rec+f*9,pat+j*9,6)==0){ exact6++; break; }
            }
        }
        fclose(fp);
    }
    printf("sub-frames compared: %d\n\n", nsf);
    printf("  vs g_txpat3 ITSELF (info bits) : %d/%d = %.1f%%\n", P,N,100.0*P/N);
    printf("  vs ambe_fec_encode(g_txpat3)   : %d/%d = %.1f%%\n", C,N,100.0*C/N);
    printf("  chance                          : 50.0%%\n\n");
    printf("  sub-frames whose FIRST 6 BYTES are EXACTLY a pattern sub-frame: %d of %d\n", exact6, nsf);
    return 0;
}
