/* Offline replay of a CAPTURED real over (dmr2 rxcap dump) through aesfh_voice_rx_frame — reproduces
 * the on-radio decrypt against the REAL channel's junk/filler, the substrate the 2026-09-13 D1 attempt
 * lacked. Usage: replay_over <rxcap.txt> <nonce_hex> --seed <64 hex> --talker <DMR ID> [--nopi]  (v3 only since #197)
 *   (--seed is REQUIRED: the 32-byte seed the capture's two radios shared, as 64 hex; --talker is REQUIRED: the
 *   transmitter's DMR ID, decimal, the sender its voice key was derived for; --slot defaults to 0).
 * ★ #195 --v3pi: v3 WITH the PI anchor, nonce = the IV_0 the PI carried — the on-radio front-panel case
 *   when the PI arrived (pi-seeds=1). Decodes offline => the fault is on-radio state/timing, not the frames.
 * ★ #138 L2-M1 (2026-09-20): --nopi runs the BLIND path — NO aesfh_voice_rx_pi_anchor — so the receiver
 * must recover the nonce from the on-air MI alone (two-window cold-acquire, try_acquire). This is the
 * faithful measurement the front-panel service faces (pi-bursts=0); a recovered ses_nonce==nonce +
 * kp_ok>0 means blind cold-acquire works on real data; ses_nonce=0/kp_ok=0 means it does not (→ the
 * stock-faithful mid-call PI re-air is the fix, not a cold-lock tune).
 * ★ #336 K-LE4 (2026-10-18) --hold: the ON-RADIO path — hold_head=1 and the ordered feed/pop, 3 sub-frames per feed
 * (one CHAN_D delivery), exactly as dmr_rx_tick runs it. Run a capture with and without --hold: a lock that only the
 * un-held replay finds is a defect of the hold, not of the air. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include "voice_session.h"
#include "mi.h"
static const uint8_t TXPAT[9] = {0x66,0xb6,0x57,0xc2,0x67,0x09,0x8e,0xd9,0x93}; /* g_txpat3 slot 0 */
int main(int argc,char**argv){
    if(argc<3){ fprintf(stderr,"usage: %s rxcap.txt nonce_hex --seed <64 hex> --talker <DMR ID> [--slot N] [--nopi] [--hold] [--trace]\n",argv[0]); return 2; }
    FILE*f=fopen(argv[1],"r"); if(!f){ perror("open"); return 2; }
    uint32_t nonce=(uint32_t)strtoul(argv[2],0,16);
    int nopi=0, v3=0, trace=0, hold=0; const char *seedhex = 0; uint64_t slot = 0; uint32_t talker = 0;
    for(int a=3;a<argc;a++){ if(!strcmp(argv[a],"--nopi")) nopi=1; if(!strcmp(argv[a],"--v3")) { v3=1; nopi=1; }
        if(!strcmp(argv[a],"--v3pi")) { v3=1; nopi=0; }
        if(!strcmp(argv[a],"--seed") && a+1<argc) seedhex = argv[++a];
        if(!strcmp(argv[a],"--slot") && a+1<argc) slot = strtoull(argv[++a],0,10);
        if(!strcmp(argv[a],"--talker") && a+1<argc) talker = (uint32_t)strtoul(argv[++a],0,10);
        if(!strcmp(argv[a],"--trace")) trace=1;
        if(!strcmp(argv[a],"--hold")) hold=1; }
    static uint8_t sf[4096][9]; int N=0; char line[256];
    while(fgets(line,sizeof line,f)){
        int idx; char hex[64];
        if(sscanf(line,"RXCAP %d: %40s",&idx,hex)==2 && strlen(hex)>=18 && N<4096){
            for(int j=0;j<9;j++){ char b[3]={hex[j*2],hex[j*2+1],0}; sf[N][j]=(uint8_t)strtoul(b,0,16); }
            N++;
        }
    }
    fclose(f);
    uint8_t seed[32];
    if(!seedhex){ fprintf(stderr,"--seed <64 hex> is required: the seed the capture's two radios shared\n"); return 2; }
    { if(strlen(seedhex)!=64){ fprintf(stderr,"--seed needs 64 hex chars\n"); return 2; }
        for(int i=0;i<32;i++){ char b[3]={seedhex[i*2],seedhex[i*2+1],0}; seed[i]=(uint8_t)strtoul(b,0,16); } }
    aesfh_voice_rx rx; aesfh_voice_rx_start(&rx, seed, slot);
    if(aesfh_voice_rx_set_sender(&rx, talker) < 0){ fprintf(stderr,"--talker <DMR ID> is required (1..16777215): the sender the over was keyed for\n"); return 2; }
    (void)v3;   /* #197: v3 is the only codec; --v3/--v3pi kept as accepted no-ops for old command lines */
    if(!nopi) aesfh_voice_rx_pi_anchor(&rx, nonce);   /* --nopi: the blind acquire (no PI) */
    int kp_ok=0, emitted=0;
    if(hold){
        rx.hold_head = 1; int popped = 0, ok_n = 0;
        for(int k=0;k<N;k+=3){
            int n = (N-k) < 3 ? (N-k) : 3;
            aesfh_voice_rx_feed(&rx, sf[k], n*9);
            uint8_t b[9]; int ok;
            while((ok = aesfh_voice_rx_pop(&rx, b)) >= 0){ popped++; if(ok) ok_n++; }
        }
        printf("REPLAY N=%d mode=%s+HOLD  locks=%u first_sync=%u popped=%d decrypted=%d held_rec=%u held_drop=%u oq_overflow=%u\n",
            N, nopi?"v3-BLIND":"v3-PI-ANCHORED", rx.v3_locks + rx.pi_anchors, rx.dbg_first_sync, popped, ok_n,
            rx.held_recovered, rx.held_dropped, rx.oq_overflow);
        return 0;
    }
    for(int k=0;k<N;k++){
        uint8_t buf[9]; memcpy(buf,sf[k],9);
        int got = aesfh_voice_rx_frame(&rx, buf, 9);
        if(got>0){ emitted++; int m=0; for(int j=0;j<5;j++) if(buf[j]==TXPAT[j]) m++; if(m==5) kp_ok++;
            if(trace){ int hd=0; for(int j=0;j<5;j++) hd+=__builtin_popcount((unsigned)(buf[j]^TXPAT[j]));
                putchar(m==5?'o':(hd<10?'0'+hd:(hd<36?'a'+hd-10:'+'))); if(emitted%18==0) putchar('\n'); } }
    }
    if(trace) putchar('\n');
    printf("REPLAY N=%d mode=%s  v3_locked=%u v3_iv=%08x have_session=%u  v3_locks=%u v3_freewheels=%u v3_resyncs=%u v3_desyncs=%u  first_sync=%u last_desync=%u\n",
        N, nopi?"v3-BLIND":"v3-PI-ANCHORED", rx.v3_locked, rx.v3_iv, rx.have_session,
        rx.v3_locks, rx.v3_freewheels, rx.v3_resyncs, rx.v3_desyncs,
        rx.dbg_first_sync, rx.dbg_last_desync);
    printf("  emitted=%d kp_ok(bytes0-4)=%d  (v3_locks=0 => never acquired; freewheels>0 with locks=0 => decodable windows existed but no advance-consistent pair)\n", emitted, kp_ok);
    return 0;
}
