/* Integration demo: two radios sharing root_seed stay in lockstep; an eavesdropper
 * (and a wrong-seed radio) cannot derive the key, verify tags, or follow the hop. */
#include "derive.h"
#include <stdio.h>
#include <string.h>

static int fails=0;
#define OK(cond,msg) do{ int c=(cond); printf("[%s] %s\n", c?"PASS":"FAIL", msg); if(!c)fails++; }while(0)
static void hex(const char*l,const uint8_t*b,int n){printf("%s",l);for(int i=0;i<n;i++)printf("%02x",b[i]);printf("\n");}

int main(void)
{
    /* shared secret (provisioned out-of-band) */
    uint8_t seed[32];      for(int i=0;i<32;i++) seed[i]=0xA0+i;
    uint8_t wrong[32];     for(int i=0;i<32;i++) wrong[i]=seed[i]^0x01;  /* off by one bit */

    uint64_t slot   = 0x0000000123456789ULL;   /* e.g. floor(unixtime/30) */
    uint32_t txn    = 0xDEADBEEF;               /* per-PTT nonce, sent in-band */

    /* ---- TX radio (Alice) and RX radio (Bob) derive the same session ---- */
    aesfh_session A, B, E;
    aesfh_session_init(&A, seed,  slot, txn);
    aesfh_session_init(&B, seed,  slot, txn);
    aesfh_session_init(&E, wrong, slot, txn);   /* eavesdropper / wrong key */

    /* a few "voice frames" (stand-ins for 36-byte vocoder payloads) */
    const char *frames[3] = {
        "VOICE-FRAME-0:hello over the air ",
        "VOICE-FRAME-1:still talking here  ",
        "VOICE-FRAME-2:roger out          " };

    printf("== encrypt/auth on Alice, decrypt/verify on Bob ==\n");
    int all_ok = 1, bob_auth_ok = 1, eve_auth_rejected = 1, eve_plain_differs = 1;
    for (uint32_t f=0; f<3; f++){
        size_t len = strlen(frames[f]);
        uint8_t ct[64], tag[8];
        aesfh_frame_crypt(&A, f, (const uint8_t*)frames[f], ct, len);   /* Alice encrypts */
        aesfh_frame_tag  (&A, f, ct, len, tag);                          /* Alice authenticates ciphertext */

        /* Bob: verify then decrypt */
        bob_auth_ok &= aesfh_frame_check(&B, f, ct, len, tag);
        uint8_t pt[64]; aesfh_frame_crypt(&B, f, ct, pt, len);
        all_ok &= (memcmp(pt, frames[f], len)==0);

        /* Eve (wrong seed): auth must reject, and her "decrypt" must be garbage */
        eve_auth_rejected &= !aesfh_frame_check(&E, f, ct, len, tag);
        uint8_t eg[64]; aesfh_frame_crypt(&E, f, ct, eg, len);
        eve_plain_differs &= (memcmp(eg, frames[f], len)!=0);

        if (f==0){ hex("  frame0 plaintext : ",(const uint8_t*)frames[f],16);
                   hex("  frame0 ciphertext: ",ct,16); }
    }
    OK(all_ok,            "Bob recovers Alice's plaintext (CTR round-trip)");
    OK(bob_auth_ok,       "Bob's CMAC verify accepts genuine frames");
    OK(eve_auth_rejected, "wrong-seed radio's CMAC verify REJECTS all frames");
    OK(eve_plain_differs, "wrong-seed radio decrypts to garbage (no plaintext leak)");

    /* ---- keystream uniqueness: same frame index, different tx_nonce => different keystream ---- */
    aesfh_session A2; aesfh_session_init(&A2, seed, slot, txn+1);
    uint8_t z[32]={0}, ks1[32], ks2[32];
    aesfh_frame_crypt(&A,  0, z, ks1, 32);
    aesfh_frame_crypt(&A2, 0, z, ks2, 32);
    OK(memcmp(ks1,ks2,32)!=0, "different tx_nonce => different keystream (no reuse)");
    uint8_t ks0b[32]; aesfh_frame_crypt(&A, 1, z, ks0b, 32);
    OK(memcmp(ks1,ks0b,32)!=0, "different frame index => different keystream");

    /* ---- tamper detection ---- */
    {
        uint8_t ct[64], tag[8]; size_t len=strlen(frames[0]);
        aesfh_frame_crypt(&A,0,(const uint8_t*)frames[0],ct,len);
        aesfh_frame_tag(&A,0,ct,len,tag);
        ct[3]^=0x40;                                   /* flip a ciphertext bit */
        OK(!aesfh_frame_check(&B,0,ct,len,tag), "flipped ciphertext bit is rejected");
    }

    /* ---- replay / stale-slot guard ---- */
    OK( aesfh_slot_acceptable(slot,   slot,   2), "current slot accepted");
    OK( aesfh_slot_acceptable(slot+2, slot,   2), "slot within window accepted");
    OK(!aesfh_slot_acceptable(slot+3, slot,   2), "stale slot beyond window rejected");

    /* ---- frequency hopping: same seed+time agree; wrong seed diverges ---- */
    printf("== hop selection (hopset N=8) ==\n");
    uint32_t N=8; int hop_match=1, hop_eve_differs=0;
    for (uint32_t c=0;c<6;c++){
        uint32_t ha=aesfh_hop_index(seed, slot, c, N);
        uint32_t hb=aesfh_hop_index(seed, slot, c, N);
        uint32_t he=aesfh_hop_index(wrong,slot, c, N);
        hop_match &= (ha==hb);
        hop_eve_differs |= (he!=ha);
        printf("  ptt %u: Alice=%u Bob=%u  Eve=%u\n", c, ha, hb, he);
    }
    OK(hop_match,       "Alice and Bob pick identical hop each PTT");
    OK(hop_eve_differs, "wrong-seed radio follows a different hop sequence");

    printf("\n%s (%d failures)\n", fails?"DEMO FAILED":"AESFH DERIVATION DEMO OK", fails);
    return fails?1:0;
}
