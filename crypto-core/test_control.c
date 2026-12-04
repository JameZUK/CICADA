/* Host tests for the AESFH control channel (control.c) — the auth'd wire primitive plus the three features
 * (auto power / config sync / named presence), selective call, the phone book and the time-based counter.
 * No hardware. Built and run by `make -C crypto-core`, which also builds the AESFH_PC_MUTANT and AESFH_PC_FAULT_*
 * mutants and requires each to FAIL here (R-C3). The Makefile matches the PASS/FAIL labels: change them there too. */
#include "control.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define OK(c,m) do{int x=(c);printf("  [%s] %s\n",x?"PASS":"FAIL",m);if(!x)fails++;}while(0)
#ifdef AESFH_PC_MUTANT   /* fault injection (R-C3): each mutant is one way the law could regress */
static int pc_mut(aesfh_pc_t *p, int o, int16_t r, int16_t h){
    int8_t i0 = p->idx; int ret = aesfh_pc_update(p, o, r, h);
#if AESFH_PC_MUTANT == 1                                   /* every error steps up 2 */
    if (o == AESFH_PC_ERR) { p->idx = i0 + 2 > p->max ? p->max : i0 + 2; p->down_run = 0; ret = p->idx; }
#elif AESFH_PC_MUTANT == 2                                 /* steps down on a single loud sample */
    if (r > p->hi && o != AESFH_PC_NONE && p->idx == i0 && i0 > p->min) { p->idx = i0 - 1; p->down_run = 0; ret = p->idx; }
#elif AESFH_PC_MUTANT == 3                                 /* no reply always steps up (no last-known-good) */
    if (o == AESFH_PC_NONE) { p->idx = i0 + 1 > p->max ? p->max : i0 + 1; ret = p->idx; }
#endif
    return ret; }
#define aesfh_pc_update pc_mut
#endif
static void mkroot(uint8_t s[32], uint8_t v){ for(int i=0;i<32;i++) s[i]=(uint8_t)(v^(i*7+3)); }

int main(void){
    printf("=== AESFH control-channel tests ===\n");
    uint8_t root[32], bad[32]; mkroot(root,0x5A); mkroot(bad,0xEE);

    /* ---- wire primitive: build/open, plaintext + encrypted ---- */
    { uint8_t msg[AESFH_CTRL_MAX], pl[16], out[64]; uint8_t type,plen; uint16_t idx; uint32_t ctr;
      for(int i=0;i<16;i++) pl[i]=(uint8_t)(0xA0+i);
      size_t n = aesfh_ctrl_build(msg,root,AESFH_CT_PWRCTL,7,42,pl,16,0);
      OK(aesfh_ctrl_open(msg,n,root,&type,&idx,&ctr,out,&plen,NULL)
         && type==AESFH_CT_PWRCTL && idx==7 && ctr==42 && plen==16 && !memcmp(out,pl,16),
         "ctrl: plaintext build/open round-trips (type,idx,counter,payload)");

      size_t ne = aesfh_ctrl_build(msg,root,AESFH_CT_PWRCTL,7,43,pl,16,1);   /* encrypted */
      OK((msg[1]&AESFH_CF_ENC) && memcmp(msg+AESFH_CTRL_HDR,pl,16)!=0,
         "ctrl: encrypted payload is not cleartext on the wire");
      OK(aesfh_ctrl_open(msg,ne,root,&type,&idx,&ctr,out,&plen,NULL) && !memcmp(out,pl,16),
         "ctrl: encrypted build/open recovers the payload"); }

    /* ---- tamper + wrong-root rejection ---- */
    { uint8_t msg[AESFH_CTRL_MAX], pl[8]={1,2,3,4,5,6,7,8}, out[64],plen; uint8_t type; uint16_t idx;
      size_t n = aesfh_ctrl_build(msg,root,AESFH_CT_CFG_ADVERT,1,100,pl,8,0);
      uint8_t t=msg[AESFH_CTRL_HDR+2]; msg[AESFH_CTRL_HDR+2]^=1;
      OK(!aesfh_ctrl_open(msg,n,root,&type,&idx,NULL,out,&plen,NULL), "ctrl: single-bit tamper rejected");
      msg[AESFH_CTRL_HDR+2]=t;                                   /* restore */
      OK(aesfh_ctrl_open(msg,n,root,&type,&idx,NULL,out,&plen,NULL), "ctrl: restored message verifies");
      OK(!aesfh_ctrl_open(msg,n,bad,&type,&idx,NULL,out,&plen,NULL), "ctrl: wrong-root outsider rejected"); }

    /* ---- replay / rollback via high-water counter ---- */
    { uint8_t m5[AESFH_CTRL_MAX], m6[AESFH_CTRL_MAX], out[64],plen; uint8_t type; uint16_t idx;
      uint32_t hw=0, ctr;
      size_t n5=aesfh_ctrl_build(m5,root,AESFH_CT_PRESENCE,3,5,(const uint8_t*)"x",1,0);
      size_t n6=aesfh_ctrl_build(m6,root,AESFH_CT_PRESENCE,3,6,(const uint8_t*)"y",1,0);
      OK(aesfh_ctrl_open(m6,n6,root,&type,&idx,&ctr,out,&plen,&hw) && hw==6, "ctrl: fresh counter 6 accepted, hw=6");
      OK(!aesfh_ctrl_open(m5,n5,root,&type,&idx,&ctr,out,&plen,&hw), "ctrl: replayed older counter 5 rejected");
      OK(!aesfh_ctrl_open(m6,n6,root,&type,&idx,&ctr,out,&plen,&hw), "ctrl: exact-replay of 6 rejected (not >hw)"); }

    /* ---- (3) rotating pseudonym ---- */
    { uint8_t a0[8],a1[8],b0[8]; uint32_t ep=45000;
      aesfh_pseudonym(a0,root,0,ep); aesfh_pseudonym(a1,root,0,ep+1); aesfh_pseudonym(b0,root,1,ep);
      OK(memcmp(a0,a1,8)!=0, "pseudonym: same radio rotates every epoch (untrackable)");
      OK(memcmp(a0,b0,8)!=0, "pseudonym: different radios differ in the same epoch");
      OK(aesfh_pseudonym_resolve(a0,root,8,ep,1)==0, "pseudonym: paired radio resolves radio 0");
      OK(aesfh_pseudonym_resolve(b0,root,8,ep,1)==1, "pseudonym: paired radio resolves radio 1");
      OK(aesfh_pseudonym_resolve(a1,root,8,ep,1)==0, "pseudonym: resolves across ±1 epoch guard");
      OK(aesfh_pseudonym_resolve(a0,bad,8,ep,1)==-1, "pseudonym: outsider (wrong root) cannot resolve"); }

    /* ---- (3) presence liveness handshake ---- */
    { uint8_t beac[AESFH_CTRL_MAX], ack[AESFH_CTRL_MAX]; uint32_t ep=45000, nA=0xAAAA1111, nB=0xBBBB2222;
      uint8_t type,pl[AESFH_CTRL_MAXPL],plen; uint16_t idx;
      size_t nb = aesfh_presence_beacon(beac,root,0,10,ep,nA);              /* A -> */
      OK(aesfh_ctrl_open(beac,nb,root,&type,&idx,NULL,pl,&plen,NULL)
         && type==AESFH_CT_PRESENCE && aesfh_pseudonym_resolve(pl,root,8,ep,1)==0,
         "presence: B opens A's beacon and resolves it to radio 0");
      size_t na = aesfh_presence_ack(ack,root,1,20,ep,nA,nB);              /* B -> A, echo nA */
      uint32_t got=0;
      OK(aesfh_presence_ack_check(ack,na,root,8,ep,1,nA,&got)==1 && got==nB,
         "presence: A accepts ack echoing its nonce -> peer=1 live, learns nB");
      OK(aesfh_presence_ack_check(ack,na,root,8,ep,1,0xDEAD,&got)==-1,
         "presence: ack with wrong echoed nonce rejected (replay/liveness)"); }

    /* ---- (2) config sync: accept newer+valid, reject rollback + tamper ---- */
    { uint8_t blob[32]; for(int i=0;i<32;i++) blob[i]=(uint8_t)i; uint8_t dig[8];
      aesfh_cfg_digest(dig,root,7,blob,32);
      OK(aesfh_cfg_accept(5,7,root,blob,32,dig)==1, "config: newer version (7>5) with valid digest accepted");
      OK(aesfh_cfg_accept(7,7,root,blob,32,dig)==0, "config: equal version rejected (anti-rollback)");
      OK(aesfh_cfg_accept(9,7,root,blob,32,dig)==0, "config: older version rejected (anti-rollback)");
      blob[0]^=1;
      OK(aesfh_cfg_accept(5,7,root,blob,32,dig)==0, "config: tampered blob rejected (digest mismatch)");
      blob[0]^=1;
      OK(aesfh_cfg_accept(5,7,bad,blob,32,dig)==0, "config: wrong-root digest rejected"); }
    /* a blob past AESFH_CFG_BLOB_MAX is refused, never judged on a truncated prefix: two blobs that differ only past
     * byte 512 must not share an accepted digest */
    { static uint8_t big[AESFH_CFG_BLOB_MAX + 1u], big2[AESFH_CFG_BLOB_MAX + 1u]; uint8_t d[8];
      for (unsigned i = 0; i < sizeof big; i++) big[i] = big2[i] = (uint8_t)i;
      big2[AESFH_CFG_BLOB_MAX] ^= 0x5Au;                     /* differs only in the byte past the cut */
      aesfh_cfg_digest(d, root, 7, big, sizeof big);
      OK(aesfh_cfg_accept(5,7,root,big,sizeof big,d)==0, "★ #337 K4 config: an over-long blob is refused (not truncated)");
      OK(aesfh_cfg_accept(5,7,root,big2,sizeof big2,d)==0, "★ #337 K4 config: a tail-tampered over-long blob is refused"); }

    /* ---- (4) selective / individual call ---- */
    { uint8_t call[AESFH_CTRL_MAX], ack[AESFH_CTRL_MAX], end[AESFH_CTRL_MAX];
      uint32_t cn=0xC0FFEE01, sn=0x5E551011; uint8_t type; aesfh_call_t c;
      /* radio 0 calls radio 1 (voice) */
      size_t nc=aesfh_call_request(call,root,0,1, 1, cn, sn, AESFH_CALL_VOICE);
      OK(aesfh_call_open(call,nc,root,1,&type,&c,NULL)==1 && type==AESFH_CT_CALL
         && c.from_idx==0 && c.to_idx==1 && c.call_nonce==cn && c.sess_nonce==sn && (c.flags&AESFH_CALL_VOICE),
         "call: radio 1 receives a call addressed to it (from=0, nonces+voice flag intact)");
      OK(aesfh_call_open(call,nc,root,2,&type,&c,NULL)==0,
         "call: radio 2 (not addressed) does NOT ring");
      OK(aesfh_call_open(call,nc,root,AESFH_CALL_ANY,&type,&c,NULL)==1 && c.to_idx==1,
         "call: observer (ANY) still sees who's being called (net awareness)");
      OK(aesfh_call_open(call,nc,bad,1,&type,&c,NULL)==0,
         "call: outsider (wrong root) can't open the call at all");
      OK(memcmp(call+AESFH_CTRL_HDR, "\0\0\1\0", 4)!=0,
         "call: payload is encrypted (to/from not in clear)");
      /* radio 1 accepts, echoing the call nonce */
      size_t na=aesfh_call_answer(ack,root,1,5, cn, AESFH_CALL_ACCEPT);
      OK(aesfh_call_open(ack,na,root,0,&type,&c,NULL)==1 && type==AESFH_CT_CALL_ACK
         && c.from_idx==1 && c.status==AESFH_CALL_ACCEPT && c.call_nonce==cn,
         "call: caller gets ACCEPT ack echoing its call nonce");
      /* hangup */
      size_t ne=aesfh_call_end(end,root,1,6, cn);
      OK(aesfh_call_open(end,ne,root,0,&type,&c,NULL)==1 && type==AESFH_CT_CALL_END && c.call_nonce==cn,
         "call: CALL_END round-trips (echoes the call nonce)");
      /* replay + tamper */
      uint32_t hw=0; aesfh_call_open(call,nc,root,1,&type,&c,&hw);
      OK(aesfh_call_open(call,nc,root,1,&type,&c,&hw)==0, "call: replayed CALL rejected (high-water)");
      call[AESFH_CTRL_HDR+5]^=1;
      OK(aesfh_call_open(call,nc,root,1,&type,&c,NULL)==0, "call: tampered CALL rejected"); }

    /* ---- (5) auto-populating phone book ---- */
    { aesfh_pb_t pb; aesfh_pb_init(&pb);
      /* (a) presence auto-adds heard radios — zero manual entry */
      aesfh_pb_seen(&pb, 3, -70, 1000);
      aesfh_pb_seen(&pb, 7, -85, 1000);
      OK(pb.n==2 && aesfh_pb_find(&pb,3) && aesfh_pb_find(&pb,7),
         "phonebook: presence auto-adds heard radios (idx 3 & 7)");
      OK(aesfh_pb_find(&pb,3)->present && aesfh_pb_find(&pb,3)->rssi==-70 && !aesfh_pb_find(&pb,3)->named,
         "phonebook: entry has RSSI + present, name still blank");
      aesfh_pb_seen(&pb, 3, -55, 1002);                    /* re-hearing updates in place, no dup */
      OK(pb.n==2 && aesfh_pb_find(&pb,3)->rssi==-55, "phonebook: re-hearing updates in place (no duplicate)");
      /* (b) a NAME_ADVERT auto-fills the friendly name */
      uint8_t adv[AESFH_CTRL_MAX]; size_t na=aesfh_name_advert(adv,root,3,1,0x123456u,"Bravo-Six",9);
      uint16_t sidx; char nm[AESFH_PB_NAME]={0}; uint8_t nl;
      uint32_t sid=0;
      OK(aesfh_name_open(adv,na,root,&sidx,&sid,nm,&nl,NULL)==1 && sidx==3 && sid==0x123456u && nl==9 && !memcmp(nm,"Bravo-Six",9),
         "phonebook: NAME_ADVERT decodes (idx 3 -> 'Bravo-Six')");
      OK(memcmp(adv+AESFH_CTRL_HDR,"Bravo-Six",9)!=0, "phonebook: the name is encrypted on the wire");
      OK(aesfh_name_open(adv,na,bad,&sidx,&sid,nm,&nl,NULL)==0, "phonebook: outsider can't read a name advert");
      aesfh_pb_set_name(&pb, sidx, sid, nm, nl, 1003);
      OK(aesfh_pb_find(&pb,3)->named && !memcmp(aesfh_pb_find(&pb,3)->name,"Bravo-Six",9),
         "phonebook: name auto-filled from the advert (no manual entry)");
      /* THE BINDING IS THE POINT: one advert taught us idx->name AND idx->DMR ID, so a call whose
       * LC carries that DMR ID can now be labelled with a name we never typed. */
      OK(aesfh_pb_find(&pb,sidx)->dmr_id==0x123456u, "phonebook: the advert carried the DMR ID");
      OK(aesfh_pb_find_dmrid(&pb,0x123456u)==aesfh_pb_find(&pb,sidx),
         "phonebook: an incoming call's DMR ID resolves to the same entry");
      OK(aesfh_pb_find_dmrid(&pb,0x999999u)==0, "phonebook: an unknown DMR ID resolves to nothing");
      OK(aesfh_pb_find_dmrid(&pb,0)==0, "phonebook: DMR ID 0 (not learned) never matches");
      /* A later advert with no id must NOT erase a learned one. Note: re-assert the SAME name — the
       * auto-fill assertion above reads this shared state, and a test must not mutate what a later
       * test reads. */
      aesfh_pb_set_name(&pb, sidx, 0u, nm, nl, 1004);
      OK(aesfh_pb_find(&pb,sidx)->dmr_id==0x123456u, "phonebook: id 0 does not overwrite a real id");
      /* a malformed advert (no room for the id) must be refused, not read as a name */
      { uint8_t bad2[AESFH_CTRL_MAX]; uint8_t two[2]={1,2};
        size_t nb2=aesfh_ctrl_build(bad2,root,AESFH_CT_NAME,3,9,two,2,1);
        uint16_t bi; uint32_t bid; char bn[AESFH_PB_NAME]; uint8_t bl2;
        OK(aesfh_name_open(bad2,nb2,root,&bi,&bid,bn,&bl2,NULL)==0,
           "phonebook: an advert too short to carry the DMR ID is REFUSED"); }
      /* (c) aging marks stale radios not-present but keeps the entry + name */
      aesfh_pb_age(&pb, 1003+3600, 900);
      OK(!aesfh_pb_find(&pb,3)->present && aesfh_pb_find(&pb,3)->named,
         "phonebook: stale radio -> not present, name retained");
      aesfh_pb_seen(&pb, 3, -60, 1003+3600);
      OK(aesfh_pb_find(&pb,3)->present && aesfh_pb_find(&pb,3)->rssi==-60,
         "phonebook: re-heard radio marked present again"); }

    /* ---- #116: the hour a peer was last heard, and who a Radio Check expects to answer ---- */
    { const uint32_t E = AESFH_PB_HOUR_EPOCH;
      OK(aesfh_pb_hour(E - 1u) == 0u && aesfh_pb_hour(0u) == 0u, "pbhour: before the epoch (no clock) is 0, none");
      OK(aesfh_pb_hour(E) == 1u && aesfh_pb_hour(E + 3599u) == 1u, "pbhour: the epoch's own hour reads 1, never 0");
      OK(aesfh_pb_hour(E + 3600u * 8000u + 5u) == 8000u, "pbhour: hours since 2026-01-01");
      OK(aesfh_pb_hour(E + 3600u * 65536u) == 1u, "pbhour: a wrap reads 1, never 0");
      aesfh_pb_t pb; aesfh_pb_init(&pb);
      aesfh_pb_entry *e = aesfh_pb_seen(&pb, 4, 10, 1000);
      OK(e && e->heard_h == 0u, "pbhour: a new entry starts with no hour (heard_h 0)");
      const uint16_t NOW = 8000u;
      OK(aesfh_pb_expected(e, NOW, AESFH_PB_RECENT_H), "pbexpect: a present peer is expected");
      OK(aesfh_pb_expected(e, 0u, AESFH_PB_RECENT_H), "pbexpect: a present peer is expected with no clock too");
      e->present = 0; e->heard_h = (uint16_t)(NOW - 23u);
      OK(aesfh_pb_expected(e, NOW, AESFH_PB_RECENT_H), "pbexpect: ★ not present, heard 23 h ago: expected");
      e->heard_h = (uint16_t)(NOW - 24u);
      OK(aesfh_pb_expected(e, NOW, AESFH_PB_RECENT_H), "pbexpect: heard 24 h ago (the bound): expected");
      e->heard_h = (uint16_t)(NOW - 25u);
      OK(!aesfh_pb_expected(e, NOW, AESFH_PB_RECENT_H), "pbexpect: ★ heard 25 h ago: NOT expected (a retired index, a radio off)");
      e->heard_h = (uint16_t)(NOW - 1u);
      OK(!aesfh_pb_expected(e, 0u, AESFH_PB_RECENT_H), "pbexpect: no clock now: the stored hour is not used");
      e->heard_h = 0u;
      OK(!aesfh_pb_expected(e, NOW, AESFH_PB_RECENT_H), "pbexpect: never heard by the clock: not expected");
      e->heard_h = 65530u;
      OK(aesfh_pb_expected(e, 5u, AESFH_PB_RECENT_H), "pbexpect: across the 16-bit wrap, 11 h ago is recent"); }

    /* ---- (1) auto TX power loop — the law (control.h). Window = the firmware's: lo +35 / hi +80 dB above the peer's
     * anchor, dstep 15 / hyst 6, settle 3; levels 0..4 = VLO..TURBO. LINK[] = what one test radio measured another at
     * per level (n=5 pings per level, medians): VLO +16, LOW +57, MID +69, HIGH +72, TURBO +74 — LOW..TURBO ALL inside
     * the window, so a law without seek-down holds whatever level it has climbed to. H = a `heard` value inside the
     * window; NH = nobody heard (AESFH_PC_HEARD_NONE). */
    { enum { LO = 35, HI = 80, DS = 15, HY = 6, ST = 3 }; static const int16_t LINK[5] = { 16, 57, 69, 72, 74 };
      const int16_t H = 50, NH = AESFH_PC_HEARD_NONE;
      aesfh_pc_t p; int i;
      aesfh_pc_init(&p,0,4,0,LO,HI,DS,HY,ST);
      for(i=0;i<20;i++) aesfh_pc_update(&p,AESFH_PC_OK,LINK[p.idx],H);
      OK(p.idx==1 && p.lkg==1, "power#226: from VLO (+16, below the window) it climbs to LOW (+57) and holds there");
      aesfh_pc_init(&p,0,4,0,LO,HI,DS,HY,ST);
      for(i=0;i<20;i++) aesfh_pc_update(&p,AESFH_PC_OK,10,H);
      OK(p.idx==4, "power#226: persistently weak ramps to max and clamps");
      aesfh_pc_init(&p,0,4,3,LO,HI,DS,HY,ST);
      aesfh_pc_update(&p,AESFH_PC_OK,90,H);
      OK(p.idx==3, "power#226: ONE loud sample does not step down");
      aesfh_pc_update(&p,AESFH_PC_OK,90,H); aesfh_pc_update(&p,AESFH_PC_OK,90,H);
      OK(p.idx==2, "power#226: settle (3) consecutive loud samples step down ONE");
      aesfh_pc_init(&p,0,4,3,LO,HI,DS,HY,ST);
      aesfh_pc_update(&p,AESFH_PC_OK,90,H); aesfh_pc_update(&p,AESFH_PC_OK,90,H); aesfh_pc_update(&p,AESFH_PC_OK,50,H);
      aesfh_pc_update(&p,AESFH_PC_OK,90,H); aesfh_pc_update(&p,AESFH_PC_OK,90,H);
      OK(p.idx==3, "power#226: an in-window sample with no room below (+50: +35 below) resets the down run");
      aesfh_pc_init(&p,0,4,3,LO,HI,DS,HY,ST);
      aesfh_pc_update(&p,AESFH_PC_ERR,95,H);
      OK(p.idx==3, "power#226: OVERLOAD (error + loud) never steps UP, and not down on one sample");
      aesfh_pc_update(&p,AESFH_PC_ERR,95,H); aesfh_pc_update(&p,AESFH_PC_ERR,95,H);
      OK(p.idx==2, "power#226: sustained overload steps DOWN");
      aesfh_pc_init(&p,0,4,2,LO,HI,DS,HY,ST);
      aesfh_pc_update(&p,AESFH_PC_ERR,50,H);
      OK(p.idx==3, "power#226: an error at a sane level steps up ONE (not the old +2)");
      /* closed loop against an overloading peer: >= MID reaches it at +90 and errors; LOW is clean at +57. */
      aesfh_pc_init(&p,0,4,4,LO,HI,DS,HY,ST); int moves=0, prev;
      for(i=0;i<40;i++){ prev=p.idx; int loud=p.idx>=2;
          aesfh_pc_update(&p, loud?AESFH_PC_ERR:AESFH_PC_OK, loud?90:LINK[p.idx], H); if(i>=20 && p.idx!=prev) moves++; }
      OK(p.idx==1 && moves==0, "power#226: from TURBO into an overloading peer it walks DOWN to LOW and stays (no hunting)");

      /* SEEK-DOWN — the window must not hold whatever level was reached. From TURBO on the MEASURED link it must walk
       * down to the lowest level with margin (LOW) and stay; VLO (+16, 41 dB below LOW — larger than dstep) is tried
       * ONCE, measured, and never hunted again. */
      { int vlo_visits=0, last=-1;
        aesfh_pc_init(&p,0,4,4,LO,HI,DS,HY,ST);
        for(i=0;i<60;i++){ aesfh_pc_update(&p,AESFH_PC_OK,LINK[p.idx],H); if(p.idx==0 && last!=0) vlo_visits++; last=p.idx; }
        OK(p.idx==1 && vlo_visits==1 && p.step[0]==41,
           "power#461 seekdown: from TURBO on the measured link it walks DOWN to LOW and stays; VLO tried once, its 41 dB step learned"); }
      { aesfh_pc_init(&p,0,4,1,LO,HI,DS,HY,ST);                 /* the peer comes closer: VLO now clears the margin */
        static const int16_t NEAR[5] = { 47, 88, 99, 102, 104 };
        for(i=0;i<20;i++) aesfh_pc_update(&p,AESFH_PC_OK,NEAR[p.idx],H);
        OK(p.idx==0 && p.lkg==0, "power#461 seekdown: at close range (LOW +88) it steps down to VLO (+47, in the window) and holds"); }
      { aesfh_pc_init(&p,0,4,2,LO,HI,DS,HY,ST);                 /* no room below: +55 - 15 = +40 < +35+6 -> hold */
        for(i=0;i<10;i++) aesfh_pc_update(&p,AESFH_PC_OK,55,H);
        OK(p.idx==2, "power#461 hyst: in the window with no predicted margin one level down, it HOLDS (no hunting)"); }

      /* NO-REPLY — a no-reply is AMBIGUOUS and must not ratchet the level up. */
      aesfh_pc_init(&p,0,4,1,LO,HI,DS,HY,ST);
      aesfh_pc_update(&p,AESFH_PC_OK,57,H);                      /* LOW proven good */
      aesfh_pc_update(&p,AESFH_PC_NONE,0,H);
      OK(p.idx==1 && p.none_run==1, "power#461 confirm: ONE lost exchange holds the level (not evidence)");
      { int maxi=p.idx, mini=p.idx;
        for(i=0;i<30;i++){ aesfh_pc_update(&p,AESFH_PC_NONE,0,H); if(p.idx>maxi) maxi=p.idx; if(p.idx<mini) mini=p.idx; }
        OK(maxi==2 && mini==1, "power#461 bounded: 30 no-replies with the peer heard in the window stay within LOW..MID (lkg..lkg+1)"); }
      aesfh_pc_init(&p,0,4,3,LO,HI,DS,HY,ST);                    /* a down-step that failed: below lkg, the peer silent */
      for(i=0;i<3;i++) aesfh_pc_update(&p,AESFH_PC_OK,95,H);     /* too loud at HIGH x settle -> MID; HIGH is lkg */
      aesfh_pc_update(&p,AESFH_PC_NONE,0,H); aesfh_pc_update(&p,AESFH_PC_NONE,0,H);
      OK(p.lkg==3 && p.idx==3, "power#461 bounded: BELOW last-known-good a confirmed no-reply goes back TO it, not one above");
      aesfh_pc_init(&p,0,4,1,LO,HI,DS,HY,ST);
      aesfh_pc_update(&p,AESFH_PC_OK,57,H);
      aesfh_pc_update(&p,AESFH_PC_OK,20,H); aesfh_pc_update(&p,AESFH_PC_OK,20,H);   /* fade: up to 3 */
      { int up=p.idx; aesfh_pc_update(&p,AESFH_PC_NONE,0,NH); aesfh_pc_update(&p,AESFH_PC_NONE,0,NH);
        OK(up==3 && p.idx==1, "power#461 absent: confirmed no-reply with NOBODY heard falls back to last-known-good"); }
      for(i=0;i<20;i++) aesfh_pc_update(&p,AESFH_PC_NONE,0,NH);
      OK(p.idx==1, "power#461 absent: and holds there — a silent channel never climbs (the peer in FM / away / off)");
      aesfh_pc_init(&p,0,4,3,LO,HI,DS,HY,ST); aesfh_pc_update(&p,AESFH_PC_OK,60,H);
      aesfh_pc_update(&p,AESFH_PC_NONE,0,95); aesfh_pc_update(&p,AESFH_PC_NONE,0,95);
      OK(p.idx==2, "power#461 overload: confirmed no-reply while we hear the peer LOUD (> hi) steps DOWN");
      aesfh_pc_init(&p,0,4,1,LO,HI,DS,HY,ST); aesfh_pc_update(&p,AESFH_PC_OK,57,H);
      for(i=0;i<10;i++) aesfh_pc_update(&p,AESFH_PC_NONE,0,20);
      OK(p.idx==4, "power#461 weak: confirmed no-replies while we hear the peer THIN (< lo) climb (a real fade is followed)");
      aesfh_pc_init(&p,0,4,0,LO,HI,DS,HY,ST);
      for(i=0;i<10;i++) aesfh_pc_update(&p,AESFH_PC_NONE,0,NH);
      OK(p.idx==0 && p.lkg==-1, "power#461 search: never proven + nobody heard -> holds at the start (no climb into an empty channel)");
      { int maxi=0; aesfh_pc_init(&p,0,4,0,LO,HI,DS,HY,ST);
        for(i=0;i<20;i++){ aesfh_pc_update(&p,AESFH_PC_NONE,0,H); if(p.idx>maxi) maxi=p.idx; }
        OK(maxi==1 && p.lkg==-1,
           "power#461 bounded: never proven + the peer heard in the window -> 20 no-replies stay within start..start+1 (the bench's deaf-from-the-start arm)"); }
      aesfh_pc_init(&p,0,4,0,LO,HI,DS,HY,ST);
      for(i=0;i<10;i++) aesfh_pc_update(&p,AESFH_PC_NONE,0,20);
      OK(p.idx==4, "power#461 weak: never proven + the peer heard THIN -> it climbs (a genuinely far peer is reached)"); }

    /* ---- the counter survives a reboot (time-based) + the receiver's freshness window ----
     * Run on BOTH clock bases the radios can hold: a net's own shared clock (~2.3e6 s, as measured on two
     * radios — a Unix-epoch assumption is inert there) and a GPS/Unix clock (~1.79e9 s). */
    { const uint32_t BASES[2] = { 2284062u, 1790680092u };
      for (int b = 0; b < 2; b++) {
      const uint32_t T = BASES[b]; char lbl[16]; snprintf(lbl, sizeof lbl, "%s", b ? "unix" : "bench");
      uint32_t before = 0, c; int mono = 1; char m_[120];
      for (int i = 0; i < 50; i++) { c = aesfh_ctrl_counter_next(before, T); if (c <= before) mono = 0; before = c; }
      snprintf(m_, sizeof m_, "ctr#229[%s]: 50 sends in one second stay strictly increasing", lbl); OK(mono, m_);
      /* THE REFLASH: 1000 messages at the fastest the AIR allows (<= 1/s — one control message is >= ~1 s),
       * then the sender reboots (RAM counter = 0) and sends again after a 5 s boot. */
      { uint32_t hw = 0, pre = 0;
        for (int i = 0; i < 1000; i++) pre = aesfh_ctrl_counter_next(pre, T + (uint32_t)i);
        hw = pre;                                                     /* the peer's stored high-water */
        c = aesfh_ctrl_counter_next(0u, T + 1000u + 5u);              /* first send after the reboot */
        snprintf(m_, sizeof m_, "ctr#229[%s]: first counter after a reboot is ABOVE the peer's high-water", lbl); OK(c > hw, m_);
        uint8_t m[AESFH_CTRL_MAX], out[64], ty, pl; uint16_t ix; uint32_t ct;
        size_t n = aesfh_ctrl_build(m, root, AESFH_CT_PRESENCE, 3, c, (const uint8_t*)"hi", 2, 0);
        snprintf(m_, sizeof m_, "ctr#229[%s]: ...and the peer ACCEPTS it", lbl);
        OK(aesfh_ctrl_open(m, n, root, &ty, &ix, &ct, out, &pl, &hw), m_); }
      /* THE BOUNDARY, pinned: 2 sends in a second, reboot, send 1 s later: still above. */
      { uint32_t p = 0; for (int i = 0; i < 2; i++) p = aesfh_ctrl_counter_next(p, T);
        snprintf(m_, sizeof m_, "ctr#229[%s]: 2 sends in a second, reboot, send 1 s later: still above", lbl);
        OK(aesfh_ctrl_counter_next(0u, T + 1u) > p, m_); }
      c = aesfh_ctrl_counter_next(0u, T);
      snprintf(m_, sizeof m_, "fresh#229[%s]: a just-minted counter is fresh", lbl); OK(aesfh_ctrl_counter_fresh(c, T, AESFH_CTR_FRESH_S), m_);
      snprintf(m_, sizeof m_, "fresh#229[%s]: 1 h of clock skew is tolerated (= pseudonym guard)", lbl);
      OK(aesfh_ctrl_counter_fresh(c, T + 3600u, AESFH_CTR_FRESH_S), m_);
      snprintf(m_, sizeof m_, "fresh#229[%s]: a 3 h old capture replayed at a REBOOTED receiver is refused", lbl);
      OK(!aesfh_ctrl_counter_fresh(c, T + 3u*3600u, AESFH_CTR_FRESH_S), m_);
      snprintf(m_, sizeof m_, "fresh#229[%s]: a counter 3 h in the future is refused", lbl);
      OK(!aesfh_ctrl_counter_fresh(aesfh_ctrl_counter_next(0u, T + 3u*3600u), T, AESFH_CTR_FRESH_S), m_);
      snprintf(m_, sizeof m_, "fresh#229[%s]: an old-style small counter (15) is refused by a clocked receiver", lbl);
      OK(!aesfh_ctrl_counter_fresh(15u, T, AESFH_CTR_FRESH_S), m_); }
      OK(aesfh_ctrl_counter_next(41u, 0u) == 42u, "ctr#229: clock reads 0 (never set) -> prev+1, the old behaviour");
      OK(aesfh_ctrl_counter_next(0xFFFFFFFFu, 2284062u) == 0xFFFFFFFFu, "ctr#229: an exhausted counter never wraps");
      OK(aesfh_ctrl_counter_fresh(7u, 0u, AESFH_CTR_FRESH_S), "fresh#229: a receiver whose clock reads 0 cannot judge -> high-water only"); }

    printf("\n%s (%d failures)\n", fails?"CONTROL TESTS FAILED":"CONTROL TESTS OK", fails);
    return fails?1:0;
}
