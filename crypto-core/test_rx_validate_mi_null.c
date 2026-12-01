/* An offline analysis probe, not part of `make test`.
   The MI-nibble figure used the SAME best-of-3 selection, so its null is NOT 1/16.
   Compute the true null by running random data through the identical procedure. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
static int hexb(const char*h,unsigned char*o,int n){for(int i=0;i<n;i++){unsigned v;if(sscanf(h+2*i,"%2x",&v)!=1)return -1;o[i]=(unsigned char)v;}return 0;}
static int gb(const unsigned char*b,int i){return (b[i>>3]>>(7-(i&7)))&1;}
static void mi(const char*label,unsigned char*recs,int nrec,const unsigned char*pat){
    int ok=0,tot=0;
    for(int r=0;r<nrec;r++) for(int f=0;f<3;f++){
        int bj=0,bm=-1;
        for(int j=0;j<3;j++){int m=0;for(int b=0;b<49;b++)if(gb(recs+r*27+f*9,b)==gb(pat+j*9,b))m++;if(m>bm){bm=m;bj=j;}}
        int g=0,w=0; for(int b=44;b<48;b++){g=(g<<1)|gb(recs+r*27+f*9,b); w=(w<<1)|gb(pat+bj*9,b);}
        tot++; if(g==w) ok++;
    }
    printf("    %-34s %2d/%3d = %5.1f%%\n", label, ok, tot, 100.0*ok/tot);
}
int main(int argc,char**argv){
    unsigned char pat[27]; hexb("66b657c267098ed993c22014f2f913771e0b884ad678c79fd9ff07",pat,27);
    printf("=== MI-NIBBLE NULL (identical procedure, RANDOM data) ===\n");
    static unsigned char rnd[400*27]; srandom(999);
    for(unsigned i=0;i<sizeof rnd;i++) rnd[i]=random()&0xff;
    mi("random data (the TRUE null)", rnd,400,pat);
    printf("\n=== FIXTURE: the pattern itself (must be 100%%) ===\n");
    mi("pattern", pat,1,pat);
    static unsigned char recs[64*27]; int nrec=0;
    for(int a=1;a<argc;a++){
        FILE*fp=fopen(argv[a],"r"); if(!fp)continue; char line[512];
        while(fgets(line,sizeof line,fp)&&nrec<64){
            char*p=strstr(line,"] d"); if(!p)continue;
            p=strchr(p,' '); if(!p)continue; p=strchr(p+1,' '); if(!p)continue; p++;
            char hex[64]; int n=0;
            while(*p&&n<54&&((*p>='0'&&*p<='9')||(*p>='a'&&*p<='f'))) hex[n++]=*p++;
            if(n!=54)continue; hex[54]=0; hexb(hex,recs+nrec*27,27); nrec++;
        }
        fclose(fp);
    }
    printf("\n=== REAL CAPTURES (%d records) ===\n", nrec);
    mi("measured MI-nibble accuracy", recs,nrec,pat);
    return 0;
}
