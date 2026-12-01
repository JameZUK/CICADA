/* Fleet-CA cert: valid cert accepted; wrong CA / tamper / expiry rejected; and the
 * cert's kex pubkey drives an authenticated pairwise root (cert-gated ECDH). */
#include "identity.h"
#include "ed25519.h"
#include "kex.h"
#include <stdio.h>
#include <string.h>
static int fails=0;
#define OK(c,m) do{int x=(c);printf("[%s] %s\n",x?"PASS":"FAIL",m);if(!x)fails++;}while(0)
static void sd(uint8_t s[32],uint8_t v){ for(int i=0;i<32;i++) s[i]=v^(i*5+3); }

int main(void){
    uint8_t ca_seed[32], ca_pub[32], evil_seed[32], evil_pub[32];
    sd(ca_seed,0xCA); ed25519_pubkey(ca_pub,ca_seed);
    sd(evil_seed,0xEE); ed25519_pubkey(evil_pub,evil_seed);

    /* radio 42's identity (Ed25519) + kex (X25519) keys */
    uint8_t id_seed[32], id_pub[32], kex_priv[32], kex_pub[32];
    sd(id_seed,0x42); ed25519_pubkey(id_pub,id_seed);
    sd(kex_priv,0x4B); aesfh_pubkey(kex_pub,kex_priv);

    uint8_t cert[AESFH_CERT_LEN];
    aesfh_cert_make(cert, 42, id_pub, kex_pub, /*valid_until*/2000000000u, ca_seed);

    OK(aesfh_cert_verify(cert, ca_pub, 1700000000u)==1, "valid cert accepted by fleet CA");
    OK(aesfh_cert_radio_id(cert)==42, "radio_id reads back");
    OK(memcmp(aesfh_cert_kex_pub(cert),kex_pub,32)==0, "kex pubkey reads back");
    OK(aesfh_cert_verify(cert, evil_pub, 1700000000u)==0, "wrong CA rejected");
    OK(aesfh_cert_verify(cert, ca_pub, 2100000000u)==0, "expired cert rejected");
    uint8_t bad[AESFH_CERT_LEN]; memcpy(bad,cert,AESFH_CERT_LEN); bad[10]^=0x20;
    OK(aesfh_cert_verify(bad, ca_pub, 1700000000u)==0, "tampered cert rejected");

    /* cert-gated pairing: peer B presents a CA-signed cert; A pairs to its kex pubkey */
    uint8_t b_kex_priv[32], b_kex_pub[32], b_id_seed[32], b_id_pub[32], certB[AESFH_CERT_LEN];
    sd(b_kex_priv,0xB1); aesfh_pubkey(b_kex_pub,b_kex_priv);
    sd(b_id_seed,0xB2); ed25519_pubkey(b_id_pub,b_id_seed);
    aesfh_cert_make(certB, 7, b_id_pub, b_kex_pub, 2000000000u, ca_seed);
    uint8_t rootA[32], rootB[32];
    if (aesfh_cert_verify(certB, ca_pub, 1700000000u))
        aesfh_pair(rootA, kex_priv, aesfh_cert_kex_pub(certB));   /* A pairs using B's cert */
    aesfh_pair(rootB, b_kex_priv, kex_pub);
    OK(memcmp(rootA,rootB,32)==0, "cert-gated pairing yields a shared root");

    printf("\n%s (%d failures)\n", fails?"IDENTITY FAILED":"ALL FLEET-CERT TESTS PASS", fails);
    return fails?1:0;
}
