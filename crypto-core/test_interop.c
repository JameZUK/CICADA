/* Two-radio END-TO-END interop simulation — the host "dress rehearsal" that proves
 * the whole AESFH system as a closed loop BEFORE hardware: pairing -> matched hop
 * sequence -> encrypted voice -> MAC verify/replay/tamper -> outsider rejected ->
 * forward ratchet. Mirrors the firmware flow (DPMR = 36-byte frames; same seed/slot/
 * nonce/frame-index discipline the monitor uses). Run under `make test`. */
#include "spake2.h"
#include "ed25519.h"
#include "kex.h"
#include "derive.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
#ifndef HOP_NET_GOLDEN
#define HOP_NET_GOLDEN 230565u   /* computed once (the printed line below); pins label, order, widths */
#endif
#ifndef BFH_NET_GOLDEN
#define BFH_NET_GOLDEN 987958u
#endif
#ifndef CHAN_KEY_GOLDEN
#define CHAN_KEY_GOLDEN 0x13d36630u  /* computed once (the printed line below): the first 4 key bytes for rootA, netA */
#endif
#define OK(c,m) do{int x=(c);printf("  [%s] %s\n",x?"PASS":"FAIL",m);if(!x)fails++;}while(0)
static void scal(uint8_t s[32], uint8_t v){ for(int i=0;i<32;i++) s[i]=(uint8_t)(v^(i*7+3)); }

int main(void){
    printf("=== AESFH two-radio interop (host dress rehearsal) ===\n");
    uint8_t rootA[32], rootB[32];

    /* L1 pairing: passphrase SPAKE2 (operators agree "thunder-7" out loud) */
    { spake2_ctx A,B; uint8_t x[32],y[32]; scal(x,0x11); scal(y,0x22);
      spake2_start(&A,0,(const uint8_t*)"thunder-7",9,x);
      spake2_start(&B,1,(const uint8_t*)"thunder-7",9,y);
      spake2_finish(rootA,&A,0,B.T); spake2_finish(rootB,&B,1,A.T); }
    OK(memcmp(rootA,rootB,32)==0, "SPAKE2 passphrase pairing -> both radios derive the same root");
    /* RFC 9382: a peer element whose difference from w*N is of SMALL order gives K = identity (after the
     * cofactor) — a key that does not depend on the password. spake2_finish must refuse it. */
    { spake2_ctx A,B; uint8_t x[32],y[32],bad[32],r[32]; scal(x,0x11); scal(y,0x22);
      static const uint8_t L2[32] = { 0xec,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
                                      0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x7f }; /* order 2 */
      spake2_start(&A,0,(const uint8_t*)"thunder-7",9,x);
      spake2_start(&B,1,(const uint8_t*)"thunder-7",9,y);
      /* B's element minus B's own x*B = w*N exactly: diff = identity at A */
      { uint8_t yB[32]; ed25519_scalarbase(yB, y); ed25519_point_sub(bad, B.T, yB); }
      OK(spake2_finish(r,&A,0,bad) == -1, "K9 a peer element of exactly w*N (diff = identity) is REFUSED");
      { uint8_t yB[32], wn[32]; ed25519_scalarbase(yB, y); ed25519_point_sub(wn, B.T, yB); ed25519_point_add(bad, wn, L2); }
      OK(spake2_finish(r,&A,0,bad) == -1, "K9 a peer element w*N + (order-2 point) is REFUSED (cofactor cleared)");
      OK(spake2_finish(r,&A,0,B.T) == 0, "K9 control: the honest element is still accepted"); }

    /* X25519 public-key pairing path also agrees */
    { uint8_t pa[32],pb[32],qa[32],qb[32],ra[32],rb[32]; scal(pa,0xA1); scal(pb,0xB2);
      aesfh_pubkey(qa,pa); aesfh_pubkey(qb,pb);
      aesfh_pair(ra,pa,qb); aesfh_pair(rb,pb,qa);
      OK(memcmp(ra,rb,32)==0, "X25519 pairing -> both radios derive the same root");
      OK(aesfh_pair(ra,pa,qb)==0, "X25519 pairing with a valid peer key returns 0"); }

    /* low-order peer points (RFC 7748 §6.1): the X25519 result is all-zero, i.e. a PUBLIC
     * "secret". aesfh_pair must refuse each one (-1) and zero the root, never hand back a usable key. */
    { static const uint8_t lo[3][32] = {
          {0},                                                     /* u = 0 */
          {1},                                                     /* u = 1 */
          {0xe0,0xeb,0x7a,0x7c,0x3b,0x41,0xb8,0xae,0x16,0x56,0xe3,0xfa,0xf1,0x9f,0xc4,0x6a,
           0xda,0x09,0x8d,0xeb,0x9c,0x32,0xb1,0xfd,0x86,0x62,0x05,0x16,0x5f,0x49,0xb8,0x00} }; /* order 8 */
      uint8_t pa[32], r[32]; int all = 1; scal(pa,0xA1);
      for (int k = 0; k < 3; k++) {
          memset(r, 0x5a, 32);
          int rc = aesfh_pair(r, pa, lo[k]);
          uint8_t acc = 0; for (int i = 0; i < 32; i++) acc |= r[i];
          if (rc != -1 || acc) all = 0;
      }
      OK(all, "X25519 pairing REFUSES the 3 low-order peer points (-1, root zeroed)"); }

    uint64_t slot = 1700000000ULL/30;

    /* L3 hopping: both radios pick the same channels; outsider diverges */
    { uint32_t N=8; int same=1;
      for(uint32_t c=0;c<1000;c++) if(aesfh_hop_index(rootA,slot,c,N)!=aesfh_hop_index(rootB,slot,c,N)) same=0;
      OK(same,"hop: identical channel sequence over 1000 counters");
      same=1; for(uint64_t t=slot;t<slot+2000;t++) if(aesfh_hop_index(rootA,t,0,N)!=aesfh_hop_index(rootB,t,0,N)) same=0;
      OK(same,"hop: identical channel over 2000 time-slots (time-locked, no counter exchanged)");
      uint8_t bad[32]; scal(bad,0xEE); int diff=0;
      for(uint32_t c=0;c<64;c++) if(aesfh_hop_index(rootA,slot,c,N)!=aesfh_hop_index(bad,slot,c,N)) diff=1;
      OK(diff,"hop: wrong-seed radio lands on different channels"); }

    /* EACH CHANNEL ITS OWN NET: the net (firmware: (kHz << 4) | colour code) keys the hop sequence.
     * Same net on two radios -> together; another channel (or colour code) -> independent; net 0 = the v1 sequence exactly. */
    { uint32_t N=2000, netA=(440000u<<4)|1u, netB=(433000u<<4)|1u, netC=(440000u<<4)|2u;
      int eq0=1, eqb0=1, same=1, sameb=1; unsigned coinc=0, coincb=0, coincc=0;
      for(uint32_t c=0;c<1000;c++){
          if(aesfh_hop_index_net(rootA,0u,slot,c,N)!=aesfh_hop_index(rootA,slot,c,N)) eq0=0;
          if(aesfh_bfh_index_net(rootA,0u,slot,0x12345000u,c,1,N)!=aesfh_bfh_index(rootA,slot,0x12345000u,c,1,N)) eqb0=0;
          if(aesfh_hop_index_net(rootA,netA,slot,c,N)!=aesfh_hop_index_net(rootB,netA,slot,c,N)) same=0;
          if(aesfh_bfh_index_net(rootA,netA,slot,0x12345000u,c,1,N)!=aesfh_bfh_index_net(rootB,netA,slot,0x12345000u,c,1,N)) sameb=0;
          if(aesfh_hop_index_net(rootA,netA,slot,c,N)==aesfh_hop_index_net(rootB,netB,slot,c,N)) coinc++;
          if(aesfh_hop_index_net(rootA,netA,slot,c,N)==aesfh_hop_index_net(rootB,netC,slot,c,N)) coincc++;
          if(aesfh_bfh_index_net(rootA,netA,slot,0x12345000u,c,1,N)==aesfh_bfh_index_net(rootB,netB,slot,0x12345000u,c,1,N)) coincb++;
      }
      OK(eq0 && eqb0, "net 0 IS the v1 sequence (hop + burst): every earlier vector holds");
      OK(same && sameb, "net: two radios on the SAME channel hop the identical sequence (hop + burst)");
      /* chance agreement over N=2000 is ~0.5 of 1000; >= 8 would mean the net is not reaching the PRF */
      printf("     different channel: %u/1000 coincide, other colour code: %u/1000, burst: %u/1000 (chance ~0.5)\n", coinc, coincc, coincb);
      OK(coinc < 8u && coincc < 8u && coincb < 8u, "net: another channel / another colour code hops independently (chance agreement only)");
      /* the message layout is pinned: a value computed once, so a changed label, order or width fails here */
      printf("     golden: hop_net=%uu bfh_net=%uu\n", aesfh_hop_index_net(rootA,netA,slot,7u,1000003u),
             aesfh_bfh_index_net(rootA,netA,slot,0x12345000u,12345u,1,1000003u));
      OK(aesfh_hop_index_net(rootA,netA,slot,7u,1000003u)==HOP_NET_GOLDEN, "net: golden aesfh_hop_index_net value (layout pinned)");
      OK(aesfh_bfh_index_net(rootA,netA,slot,0x12345000u,12345u,1,1000003u)==BFH_NET_GOLDEN, "net: golden aesfh_bfh_index_net value (layout pinned)");
      /* A KEY PER CHANNEL from the one pairing root: the same on both radios of a channel, unrelated across
       * channels and colour codes, never the root itself; its derivation pinned by a value computed once */
      uint8_t kA[32], kB[32], kO[32], kC[32];
      aesfh_chan_key(kA, rootA, netA); aesfh_chan_key(kB, rootB, netA); aesfh_chan_key(kO, rootA, netB); aesfh_chan_key(kC, rootA, netC);
      OK(memcmp(kA, kB, 32) == 0, "chan key: two radios paired to one root derive the SAME key on the same channel");
      OK(memcmp(kA, kO, 32) != 0 && memcmp(kA, kC, 32) != 0 && memcmp(kO, kC, 32) != 0,
         "chan key: another channel / another colour code derives an unrelated key");
      OK(memcmp(kA, rootA, 32) != 0, "chan key: never the root itself");
      { uint8_t kE[32], bad2[32]; scal(bad2, 0xEE); aesfh_chan_key(kE, bad2, netA); OK(memcmp(kA, kE, 32) != 0, "chan key: another root, another key"); }
      const uint32_t kg = ((uint32_t)kA[0] << 24) | ((uint32_t)kA[1] << 16) | ((uint32_t)kA[2] << 8) | kA[3];
      printf("     golden: chan_key=0x%08xu\n", kg);
      OK(kg == CHAN_KEY_GOLDEN, "chan key: golden aesfh_chan_key value (salt, info width and order pinned)"); }

    /* Encrypted voice A->B, DPMR 36-byte frames, per-frame MAC */
    uint32_t txn=0xABCD;
    aesfh_session sA,sB,sE; uint8_t bad[32]; scal(bad,0xEE);
    aesfh_session_init(&sA,rootA,slot,txn);
    aesfh_session_init(&sB,rootB,slot,txn);          /* B learns txn from the PI/header */
    aesfh_session_init(&sE,bad,  slot,txn);          /* outsider, wrong root */
    int voice_ok=1, mac_ok=1, out_rej=1;
    for(uint32_t f=0; f<25; f++){                    /* ~2 s of dPMR voice */
        uint8_t pt[36],ct[36],rx[36],tag[8];
        for(int i=0;i<36;i++) pt[i]=(uint8_t)(f*36+i);
        aesfh_frame_crypt(&sA,f,pt,ct,36);
        aesfh_frame_tag(&sA,f,ct,36,tag);
        if(!aesfh_frame_check(&sB,f,ct,36,tag)) mac_ok=0;
        aesfh_frame_crypt(&sB,f,ct,rx,36);
        if(memcmp(pt,rx,36)) voice_ok=0;
        if(aesfh_frame_check(&sE,f,ct,36,tag)) out_rej=0;
    }
    OK(voice_ok,"voice: B decrypts every frame to A's plaintext (25 frames)");
    OK(mac_ok,  "voice: B authenticates every frame");
    OK(out_rej, "voice: wrong-key outsider rejects every frame");
    { uint8_t pt[36],ct[36],tag[8]; memset(pt,7,36);
      aesfh_frame_crypt(&sA,5,pt,ct,36); aesfh_frame_tag(&sA,5,ct,36,tag); ct[10]^=1;
      OK(!aesfh_frame_check(&sB,5,ct,36,tag),"voice: single-bit tamper rejected"); }
    { uint8_t pt[36],ct[36],tag[8]; memset(pt,9,36);
      aesfh_frame_crypt(&sA,3,pt,ct,36); aesfh_frame_tag(&sA,3,ct,36,tag);
      OK(!aesfh_frame_check(&sB,4,ct,36,tag),"voice: frame replayed at wrong index rejected"); }

    /* Forward ratchet lockstep + forward secrecy */
    { aesfh_ratchet_t ra,rb; memcpy(ra.root,rootA,32); memcpy(rb.root,rootB,32);
      ra.epoch=rb.epoch=aesfh_epoch(1700000000ULL);
      aesfh_ratchet_advance(&ra,ra.epoch+1); aesfh_ratchet_advance(&rb,rb.epoch+1);
      OK(memcmp(ra.root,rb.root,32)==0,"ratchet: both advance to the same next-epoch root");
      aesfh_ratchet_t rc; memcpy(&rc,&rb,sizeof rc); aesfh_ratchet_advance(&rc,rc.epoch+5);
      OK(memcmp(ra.root,rc.root,32)!=0,"ratchet: a radio 5 epochs ahead differs (forward secrecy)"); }

    /* FULL-DUPLEX (TDD): two CONCURRENT voice streams A->B and B->A, each an independent
     * unidirectional session keyed by its OWN per-PTT nonce. */
    { uint32_t nonceA=0x1111, nonceB=0x2222;
      aesfh_session aTX,bRX,bTX,aRX;
      aesfh_session_init(&aTX, rootA, slot, nonceA);   /* A encrypts A->B */
      aesfh_session_init(&bRX, rootB, slot, nonceA);   /* B decrypts A->B (B learned nonceA) */
      aesfh_session_init(&bTX, rootB, slot, nonceB);   /* B encrypts B->A */
      aesfh_session_init(&aRX, rootA, slot, nonceB);   /* A decrypts B->A */
      int dup_ok=1, dmac=1, indep=1;
      for(uint32_t f=0; f<25; f++){
          uint8_t ab[36],ba[36], abct[36],bact[36], abrx[36],barx[36], t1[8],t2[8];
          for(int i=0;i<36;i++){ ab[i]=(uint8_t)(0x40+f+i); ba[i]=(uint8_t)(0x80+f+i); }
          aesfh_frame_crypt(&aTX,f,ab,abct,36); aesfh_frame_tag(&aTX,f,abct,36,t1);   /* A->B */
          aesfh_frame_crypt(&bTX,f,ba,bact,36); aesfh_frame_tag(&bTX,f,bact,36,t2);   /* B->A (same time) */
          if(!aesfh_frame_check(&bRX,f,abct,36,t1)) dmac=0;
          if(!aesfh_frame_check(&aRX,f,bact,36,t2)) dmac=0;
          aesfh_frame_crypt(&bRX,f,abct,abrx,36); if(memcmp(ab,abrx,36)) dup_ok=0;    /* B hears A */
          aesfh_frame_crypt(&aRX,f,bact,barx,36); if(memcmp(ba,barx,36)) dup_ok=0;    /* A hears B */
          if(!memcmp(abct,bact,36)) indep=0;   /* the two directions must differ even if audio matched */
      }
      OK(dup_ok,"full-duplex: each radio decrypts the OTHER's concurrent stream (both directions, 25 frames)");
      OK(dmac,  "full-duplex: both directions' per-frame MACs verify");
      OK(indep, "full-duplex: A->B and B->A use independent keystreams (per-direction nonce)"); }

    /* hop RANGE-mode frequency mapping — mirror the firmware math (hop_freq_hz + hop_tune):
     *   hz = base_kHz*1000 + idx*step_Hz ;  AT1846S word = hz*16/1000   (62.5 Hz LSB). */
    { uint32_t base_khz=433000, step=12500;       /* 12.5 kHz raster */
      uint32_t hz0 = base_khz*1000u + 0u*step, hz1 = base_khz*1000u + 1u*step, hz79 = base_khz*1000u + 79u*step;
      uint32_t w0=(uint32_t)((uint64_t)hz0*16u/1000u), w1=(uint32_t)((uint64_t)hz1*16u/1000u),
               w79=(uint32_t)((uint64_t)hz79*16u/1000u);
      OK(w0==6928000u,        "hop range: 433.000 MHz -> exact word 6928000");
      OK(w1-w0==200u,         "hop range: 12.5 kHz step = exactly 200 word units (no rounding)");
      OK(w79==6943800u && hz79==433987500u, "hop range: ch79 = 433.9875 MHz exact (top of an 80-ch sweep)"); }

    /* PRIVATE CALL (AESFH_CALL_PRIVATE): a call keyed to a PAIRWISE X25519 root is
     * unreadable even by a net-mate C who holds the shared group root. (Selective
     * calls without the flag reuse the net key -> private only from outsiders.) */
    { uint8_t netroot[32]; scal(netroot,0x77);                 /* A,B,C all hold this */
      uint8_t pa[32],pb[32],qa[32],qb[32],pairAB[32],pairBA[32];
      scal(pa,0xA1); scal(pb,0xB2); aesfh_pubkey(qa,pa); aesfh_pubkey(qb,pb);
      aesfh_pair(pairAB,pa,qb); aesfh_pair(pairBA,pb,qa);       /* A<->B pairwise root */
      uint32_t sn=0x5E551011;
      aesfh_session ca,cb,cc;
      aesfh_session_init(&ca,pairAB, slot,sn);                  /* caller A, pairwise   */
      aesfh_session_init(&cb,pairBA, slot,sn);                  /* callee B, pairwise   */
      aesfh_session_init(&cc,netroot,slot,sn);                  /* net-mate C, group key */
      uint8_t pt[36],ct[36],rx[36],cx[36];
      for(int i=0;i<36;i++) pt[i]=(uint8_t)(i*3+1);
      aesfh_frame_crypt(&ca,0,pt,ct,36);
      aesfh_frame_crypt(&cb,0,ct,rx,36);
      aesfh_frame_crypt(&cc,0,ct,cx,36);
      OK(memcmp(pt,rx,36)==0, "private call: the called radio (pairwise key) decodes the audio");
      OK(memcmp(pt,cx,36)!=0, "private call: a net-mate with only the group root canNOT decode it"); }

    printf("\n%s (%d failures)\n", fails?"TWO-RADIO INTEROP FAILED":"TWO-RADIO INTEROP OK", fails);
    return fails?1:0;
}
