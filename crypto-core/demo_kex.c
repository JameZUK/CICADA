/* End-to-end: X25519 pairing (pairwise + group) -> per-hour forward ratchet ->
 * the existing AESFH symmetric voice session. Two radios stay in lockstep; outsiders are locked out. */
#include "kex.h"
#include "derive.h"
#include <stdio.h>
#include <string.h>

static int fails=0;
#define OK(c,msg) do{int x=(c);printf("[%s] %s\n",x?"PASS":"FAIL",msg);if(!x)fails++;}while(0)

/* deterministic stand-in private keys (real radios use a CSPRNG) */
static void mkpriv(uint8_t p[32], uint8_t seed){ for(int i=0;i<32;i++)p[i]=seed^(i*7+1); }

int main(void){
    uint8_t a_priv[32],b_priv[32],e_priv[32],c_priv[32];
    uint8_t a_pub[32], b_pub[32], e_pub[32], c_pub[32];
    mkpriv(a_priv,0xA1); mkpriv(b_priv,0xB2); mkpriv(e_priv,0xEE); mkpriv(c_priv,0xC0);
    aesfh_pubkey(a_pub,a_priv); aesfh_pubkey(b_pub,b_priv);
    aesfh_pubkey(e_pub,e_priv); aesfh_pubkey(c_pub,c_priv);

    /* ---- L1 PAIRWISE: Alice & Bob agree a root over X25519 ---- */
    uint8_t ra[32], rb[32], re[32];
    aesfh_pair(ra, a_priv, b_pub);     /* Alice */
    aesfh_pair(rb, b_priv, a_pub);     /* Bob   */
    aesfh_pair(re, e_priv, a_pub);     /* Eve pairs with Alice's pub but lacks Bob's priv */
    OK(memcmp(ra,rb,32)==0, "pairwise: Alice & Bob derive identical root");
    OK(memcmp(ra,re,32)!=0, "pairwise: a third party gets a different root");

    /* ---- L1 GROUP: controller C wraps one group root to Alice & Bob ---- */
    uint8_t group_root[32]; for(int i=0;i<32;i++) group_root[i]=0x5A^i;
    uint8_t wA[AESFH_WRAP_LEN], wB[AESFH_WRAP_LEN];
    aesfh_group_wrap(wA, group_root, c_priv, a_pub);
    aesfh_group_wrap(wB, group_root, c_priv, b_pub);
    uint8_t gA[32], gB[32], gE[32];
    OK(aesfh_group_unwrap(gA, wA, a_priv, c_pub)==1 && memcmp(gA,group_root,32)==0,
       "group: Alice unwraps the group root");
    OK(aesfh_group_unwrap(gB, wB, b_priv, c_pub)==1 && memcmp(gB,group_root,32)==0,
       "group: Bob unwraps the same group root");
    OK(aesfh_group_unwrap(gE, wA, e_priv, c_pub)==0, "group: wrong member can't unwrap (CMAC rejects)");
    uint8_t wTamp[AESFH_WRAP_LEN]; memcpy(wTamp,wA,AESFH_WRAP_LEN); wTamp[5]^=0x10;
    OK(aesfh_group_unwrap(gE, wTamp, a_priv, c_pub)==0, "group: tampered wrap rejected");
    /* a RE-KEY to the same member must not reuse the keystream: with a fixed CTR block,
     * ct1 ^ ct2 == root1 ^ root2 and one known root opens the other (SIV: the tag is the CTR block). */
    { uint8_t r2[32], w2[AESFH_WRAP_LEN], g2[32]; int reuse = 1;
      for(int i=0;i<32;i++) r2[i]=(uint8_t)(0xC3^(i*7));
      aesfh_group_wrap(w2, r2, c_priv, a_pub);
      for(int i=0;i<32;i++) if((uint8_t)(wA[i]^w2[i]) != (uint8_t)(group_root[i]^r2[i])) reuse = 0;
      OK(!reuse, "group: re-wrapping a NEW root to the same member does not reuse the keystream");
      OK(aesfh_group_unwrap(g2, w2, a_priv, c_pub)==1 && memcmp(g2,r2,32)==0, "group: the re-keyed root unwraps");
      uint8_t wT2[AESFH_WRAP_LEN]; memcpy(wT2,w2,AESFH_WRAP_LEN); wT2[40]^=0x01;   /* tag/SIV tampered */
      OK(aesfh_group_unwrap(g2, wT2, a_priv, c_pub)==0, "group: a tampered SIV is rejected"); }

    /* ---- L2 FORWARD RATCHET: per-hour, lockstep, catch-up ---- */
    uint64_t t_pair = 1700000000ULL;             /* pairing time */
    aesfh_ratchet_t rcA={{0},0}, rcB={{0},0};
    memcpy(rcA.root,ra,32); rcA.epoch=aesfh_epoch(t_pair);
    memcpy(rcB.root,rb,32); rcB.epoch=aesfh_epoch(t_pair);
    uint8_t root_e5[32];
    /* both advance to "5 hours later"; Bob does it in one jump (catch-up), Alice hour by hour */
    uint32_t target = aesfh_epoch(t_pair + 5*3600);
    for(uint32_t e=rcA.epoch+1; e<=target; e++) aesfh_ratchet_advance(&rcA, e);
    aesfh_ratchet_advance(&rcB, target);
    OK(memcmp(rcA.root,rcB.root,32)==0, "ratchet: lockstep regardless of step size (catch-up)");
    memcpy(root_e5, rcA.root, 32);
    OK(memcmp(root_e5, ra, 32)!=0, "ratchet: epoch root != pairing root (it advanced)");
    /* one-way: from epoch5 you cannot recover epoch0 (we deleted it). Sanity: re-deriving
     * forward from the *pairing* root reproduces epoch5, but nothing reverses it. */
    aesfh_ratchet_t chk={{0},0}; memcpy(chk.root,ra,32); chk.epoch=aesfh_epoch(t_pair);
    aesfh_ratchet_advance(&chk, target);
    OK(memcmp(chk.root,root_e5,32)==0, "ratchet: forward derivation is deterministic");

    /* ---- L3 RUNTIME: voice session under the ratcheted epoch root ---- */
    aesfh_session sA, sB;
    uint64_t slot = (t_pair+5*3600)/30;  uint32_t txn=0x1234;
    aesfh_session_init(&sA, root_e5, slot, txn);
    aesfh_session_init(&sB, rcB.root, slot, txn);
    const char *msg="VOICE: paired+ratcheted, no shared seed ever typed";
    size_t len=strlen(msg); uint8_t ct[64], pt[64], tag[8];
    aesfh_frame_crypt(&sA,0,(const uint8_t*)msg,ct,len);
    aesfh_frame_tag(&sA,0,ct,len,tag);
    OK(aesfh_frame_check(&sB,0,ct,len,tag), "runtime: Bob authenticates Alice's frame");
    aesfh_frame_crypt(&sB,0,ct,pt,len);
    OK(memcmp(pt,msg,len)==0, "runtime: Bob decrypts Alice's voice frame");

    /* Eve, with her pairwise root, is locked out of the runtime too */
    aesfh_session sE; aesfh_session_init(&sE, re, slot, txn);
    OK(!aesfh_frame_check(&sE,0,ct,len,tag), "runtime: outsider auth rejected end-to-end");

    printf("\n%s (%d failures)\n", fails?"KEX DEMO FAILED":"AESFH KEX/PAIRING/RATCHET DEMO OK", fails);
    return fails?1:0;
}
