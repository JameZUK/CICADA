/* An offline analysis probe, not part of `make test`.
   With txfec=0 the delivery is the INFO word. The session locks on the MI nibble at info bits
   44..47, and needs a CONTIGUOUS run of correct nibbles (2 superframes = 36) to confirm.
   So: how accurate is each info bit now, and specifically the MI nibble? */
#include <stdio.h>
#include <string.h>
#include <math.h>
static int hexb(const char*h,unsigned char*o,int n){for(int i=0;i<n;i++){unsigned v;if(sscanf(h+2*i,"%2x",&v)!=1)return -1;o[i]=(unsigned char)v;}return 0;}
static int gb(const unsigned char*b,int i){return (b[i>>3]>>(7-(i&7)))&1;}
int main(int argc,char**argv){
    unsigned char pat[27]; hexb("66b657c267098ed993c22014f2f913771e0b884ad678c79fd9ff07",pat,27);
    int ok[49]={0}, tot=0, nib_ok=0, nib_tot=0;
    for(int a=1;a<argc;a++){
        FILE*fp=fopen(argv[a],"r"); if(!fp)continue; char line[512];
        while(fgets(line,sizeof line,fp)){
            char*p=strstr(line,"] d"); if(!p)continue;
            p=strchr(p,' '); if(!p)continue; p=strchr(p+1,' '); if(!p)continue; p++;
            char hex[64]; int n=0;
            while(*p&&n<54&&((*p>='0'&&*p<='9')||(*p>='a'&&*p<='f'))) hex[n++]=*p++;
            if(n!=54)continue; hex[54]=0;
            unsigned char rec[27]; hexb(hex,rec,27);
            for(int f=0;f<3;f++){
                int bestj=0,bestm=-1;
                for(int j=0;j<3;j++){int m=0;for(int b=0;b<49;b++)if(gb(rec+f*9,b)==gb(pat+j*9,b))m++;if(m>bestm){bestm=m;bestj=j;}}
                for(int b=0;b<49;b++) if(gb(rec+f*9,b)==gb(pat+bestj*9,b)) ok[b]++;
                tot++;
                int g=0,w=0; for(int b=44;b<48;b++){g=(g<<1)|gb(rec+f*9,b); w=(w<<1)|gb(pat+bestj*9,b);}
                nib_tot++; if(g==w) nib_ok++;
            }
        }
        fclose(fp);
    }
    printf("sub-frames: %d\n\nper-bit accuracy (info bits), txfec=0:\n", tot);
    for(int b=0;b<49;b++){ if(b%12==0)printf("\n  "); printf("%2d:%3.0f%%%s ",b,100.0*ok[b]/tot,(b>=44&&b<48)?"*":" "); }
    printf("\n  (* = the MI nibble)\n\n");
    printf("MI NIBBLE correct in %d of %d sub-frames = %.1f%%\n", nib_ok, nib_tot, 100.0*nib_ok/nib_tot);
    double p=(double)nib_ok/nib_tot;
    printf("=> P(36 CONSECUTIVE nibbles correct, what the lock needs) = %.3g\n", pow(p,36));
    return 0;
}
