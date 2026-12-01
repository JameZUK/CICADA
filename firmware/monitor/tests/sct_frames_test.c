/* sct_frames_test.c — host self-check of the SCT3258 keying frame bytes (no hardware needed).
 * Mirrors sct_send()/id_to_bcd() and checks the 6-step DMR voice-TX keying sequence against the CT3258 packet spec.
 * Run: the Makefile `frames` target. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint8_t buf[64]; static int blen;
static void emit(uint8_t b){ buf[blen++]=b; }
/* identical logic to main.c */
static void sct_send(uint8_t type, const uint8_t *fields, uint32_t n){
    uint8_t hdr[6]={0x84,0xA9,0x61,(uint8_t)(n>>8),(uint8_t)n,type};
    uint32_t total=6+n;
    for(int i=0;i<6;i++) emit(hdr[i]);
    for(uint32_t i=0;i<n;i++) emit(fields[i]);
    if(total&1) emit(0x00);
}
static void id_to_bcd(uint32_t id, uint8_t out[4]){
    for(int i=3;i>=0;i--){ out[i]=(uint8_t)((id%10)|(((id/10)%10)<<4)); id/=100; }
}

/* The iocap record, in one mirror of the real path: sct_send_raw feeds the same header + fields to the wire and to
 * iocap_note_hpi_tx, so a record can never disagree with what was sent. cap[] is what the iocap record holds: the whole
 * wire frame (not the even-pad byte). */
static uint8_t cap[64]; static int caplen;
static void sct_send_rec(uint8_t type, const uint8_t *fields, uint32_t n){
    uint8_t hdr[6]={0x84,0xA9,0x61,(uint8_t)(n>>8),(uint8_t)n,type};
    uint32_t total=6+n;
    caplen=0;
    for(uint32_t i=0;i<6u+n;i++) cap[caplen++] = (i<6u)?hdr[i] : fields[i-6u];
    for(int i=0;i<6;i++) emit(hdr[i]);
    for(uint32_t i=0;i<n;i++) emit(fields[i]);
    if(total&1) emit(0x00);
}

static int fails=0;
static void check(const char *name, const char *hexexp){
    uint8_t exp[64]; int n=strlen(hexexp)/2;
    for(int i=0;i<n;i++){unsigned v;sscanf(hexexp+i*2,"%2x",&v);exp[i]=v;}
    int ok = (n==blen) && memcmp(buf,exp,n)==0;
    printf("[%s] %-16s ", ok?"PASS":"FAIL", name);
    for(int i=0;i<blen;i++) printf("%02x ",buf[i]);
    if(!ok){ printf("  EXPECTED %s", hexexp); fails++; }
    printf("\n");
    blen=0;
}

int main(void){
    uint8_t f[5], bcd[4];

    /* BCD sanity */
    id_to_bcd(1234567,bcd);
    printf("id_to_bcd(1234567) = %02x %02x %02x %02x %s\n",bcd[0],bcd[1],bcd[2],bcd[3],
           (bcd[0]==0x01&&bcd[1]==0x23&&bcd[2]==0x45&&bcd[3]==0x67)?"(ok)":"(BAD)");
    if(!(bcd[0]==0x01&&bcd[1]==0x23&&bcd[2]==0x45&&bcd[3]==0x67)) fails++;

    /* the 6-step keyup: cc=1, own=1234567, called=7654321 */
    f[0]=0x77; f[1]=1;                       sct_send(0x05,f,2);
    check("DMR_CC",            "84a9610002057701");
    f[0]=0x18;f[1]=0x03;f[2]=0;f[3]=0;       sct_send(0x00,f,4);
    check("WORK_MODE_DUPLEX",  "84a96100040018030000");
    f[0]=0x1A;f[1]=0x03;                     sct_send(0x00,f,2);
    check("PROCESS_MODE",      "84a9610002001a03");
    f[0]=0x7E; id_to_bcd(1234567,f+1);       sct_send(0x05,f,5);
    check("DMR_OWN_ID_BCD",    "84a9610005057e0123456700");   /* total 11 odd -> pad 00 */
    f[0]=0x7D; id_to_bcd(7654321,f+1);       sct_send(0x05,f,5);
    check("DMR_CALLED_ID_BCD", "84a9610005057d0765432100");
    f[0]=0x78;                               sct_send(0x05,f,1);
    check("DMR_CALL_START",    "84a9610001057800");           /* total 7 odd -> pad 00 */

    /* PI header (nonce=0xA1B2C3D4): field 0x43 | FrameProperty=00 (PI) | len=09 |
     *   AlgID 21 | KeyID 00 | MI 4B | reserved 3B  -> mirrors `voice pi` */
    uint8_t pf[12]={0x43,0x00,0x09, 0x21,0x00,0xA1,0xB2,0xC3,0xD4,0x00,0x00,0x00};
    sct_send(0x05,pf,12);
    check("PI_HEADER(MI)",     "84a961000c054300092100a1b2c3d4000000");

    /* DMR_FLC (0x76) MFID declaration for the MAC LC (sf=0): {FLCO=0x30}{FID=0x04}{SO=0} */
    uint8_t flc[4]={0x76,0x30,0x04,0x00};
    sct_send(0x05,flc,4);
    check("DMR_FLC(MFID)",     "84a96100040576300400");
    /* the MFID LC body envelope (dummy MAC deadbeef) — value is crypto-verified by demo_voice */
    uint8_t mlc[12]={0x43,0x01,0x09, 0x30,0x04,0x00, 0xDE,0xAD,0xBE,0xEF, 0x00,0x00};
    sct_send(0x05,mlc,12);
    check("MFID_MAC_LC",       "84a961000c05430109300400deadbeef0000");


    /* the iocap record must be the SAME bytes as the wire frame, and its length what the frame declares */
    f[0]=0x16; f[1]=0x00; sct_send_rec(0x00, f, 2);
    check("FRAME_0x16", "84a9610002001600");
    {   static const uint8_t want[8]={0x84,0xa9,0x61,0x00,0x02,0x00,0x16,0x00};
        int ok = (caplen==8) && memcmp(cap, want, 8)==0;
        printf("[%s] %-16s ", ok?"PASS":"FAIL", "IOCAP_TX_REC");
        for(int i=0;i<caplen;i++) printf("%02x ",cap[i]);
        if(!ok) fails++;
        printf(" (declares len_lo=%d -> +6 = %d, recorded %d)\n", cap[4], cap[4]+6, caplen);
        if(cap[4]+6 != caplen){ printf("      FAIL record length disagrees with the frame's own declaration\n"); fails++; }
    }
    /* odd total: the wire carries the even-pad byte, the record does not */
    f[0]=0x16; sct_send_rec(0x00, f, 1);
    check("FRAME_PAD", "84a9610001001600");
    if(caplen != 7 || cap[4]+6 != caplen){ printf("      FAIL padded frame's record must be 7 bytes = its declaration\n"); fails++; }

    printf("\n%s (%d failures)\n", fails?"FRAME CHECK FAILED":"ALL STAGE-1 KEYING FRAMES OK", fails);
    return fails?1:0;
}
