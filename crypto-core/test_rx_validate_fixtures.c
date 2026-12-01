/* An offline analysis probe, not part of `make test`.
   VALIDATE THE ANALYSIS ITSELF, before believing anything it said.
   Three fixtures with KNOWN answers, run through the EXACT same scoring procedure:
     A  known-good : feed the pattern itself           -> must score 100%
     B  null       : feed uniform random bytes         -> gives the TRUE chance baseline
     C  coded      : feed ambe_fec_encode(pattern)     -> must favour the coded reference
   Then the real captures, scored BOTH ways: best-of-3 (the first analysis) and a FIXED mapping. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "ambe_fec.h"
static int hexb(const char*h,unsigned char*o,int n){for(int i=0;i<n;i++){unsigned v;if(sscanf(h+2*i,"%2x",&v)!=1)return -1;o[i]=(unsigned char)v;}return 0;}
static int bm(const unsigned char*a,const unsigned char*b,int n){int m=0;for(int i=0;i<n;i++){unsigned char x=~(a[i]^b[i]);for(int k=0;k<8;k++)if((x>>k)&1)m++;}return m;}

static void score(const char*label,unsigned char*recs,int nrec,const unsigned char*ref,int fixedmap){
    int tot=0,n=0;
    for(int r=0;r<nrec;r++) for(int f=0;f<3;f++){
        int best=-1;
        if(fixedmap){ best=bm(recs+r*27+f*9, ref+((f+1)%3)*9, 9); }   /* fixed: the rot-1 mapping */
        else for(int j=0;j<3;j++){ int t=bm(recs+r*27+f*9, ref+j*9, 9); if(t>best)best=t; }
        tot+=best; n+=72;
    }
    printf("    %-28s %5.1f%%\n", label, 100.0*tot/n);
}
int main(int argc,char**argv){
    unsigned char pat[27]; hexb("66b657c267098ed993c22014f2f913771e0b884ad678c79fd9ff07",pat,27);
    unsigned char cod[27]; for(int f=0;f<3;f++) ambe_fec_encode(pat+f*9, cod+f*9);
    printf("=== FIXTURE A: feed the PATTERN itself (must be 100%%) ===\n");
    score("vs pattern  [best-of-3]", pat,1,pat,0); score("vs pattern  [fixed map]", pat,1,pat,1);
    printf("\n=== FIXTURE B: NULL — 200 records of uniform RANDOM bytes ===\n");
    printf("    this is the TRUE chance baseline for each procedure:\n");
    static unsigned char rnd[200*27]; srandom(12345);
    for(unsigned i=0;i<sizeof rnd;i++) rnd[i]=random()&0xff;
    score("vs pattern  [best-of-3]", rnd,200,pat,0); score("vs pattern  [fixed map]", rnd,200,pat,1);
    printf("\n=== FIXTURE C: feed ambe_fec_encode(pattern) ===\n");
    score("vs pattern  [best-of-3]", cod,1,pat,0); score("vs coded    [best-of-3]", cod,1,cod,0);
    /* real captures */
    static unsigned char recs[64*27]; int nrec=0;
    for(int a=1;a<argc;a++){
        FILE*fp=fopen(argv[a],"r"); if(!fp)continue; char line[512];
        while(fgets(line,sizeof line,fp) && nrec<64){
            char*p=strstr(line,"] d"); if(!p)continue;
            p=strchr(p,' '); if(!p)continue; p=strchr(p+1,' '); if(!p)continue; p++;
            char hex[64]; int n=0;
            while(*p&&n<54&&((*p>='0'&&*p<='9')||(*p>='a'&&*p<='f'))) hex[n++]=*p++;
            if(n!=54)continue; hex[54]=0; hexb(hex,recs+nrec*27,27); nrec++;
        }
        fclose(fp);
    }
    printf("\n=== REAL CAPTURES (%d records, txfec=0) ===\n", nrec);
    score("vs pattern  [best-of-3]", recs,nrec,pat,0);
    score("vs pattern  [FIXED map]", recs,nrec,pat,1);
    score("vs coded    [best-of-3]", recs,nrec,cod,0);
    score("vs coded    [FIXED map]", recs,nrec,cod,1);
    return 0;
}
