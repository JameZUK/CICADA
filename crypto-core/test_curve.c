/* X25519 KATs (RFC 7748) + a Diffie-Hellman agreement check. */
#include "curve25519.h"
#include <stdio.h>
#include <string.h>

static int fails=0;
static void hx(const char *h, uint8_t *o){ int n=strlen(h)/2; for(int i=0;i<n;i++){unsigned v;sscanf(h+2*i,"%2x",&v);o[i]=v;} }
static int chk(const char*name,const uint8_t*got,const char*hexexp){
    uint8_t e[32]; hx(hexexp,e); int ok=memcmp(got,e,32)==0;
    printf("[%s] %s\n", ok?"PASS":"FAIL", name);
    if(!ok){ printf("  got "); for(int i=0;i<32;i++)printf("%02x",got[i]);
             printf("\n  exp %s\n",hexexp); fails++; }
    return ok;
}
int main(void){
    uint8_t s[32],u[32],out[32];
    /* RFC 7748 §5.2 vector 1 */
    hx("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4",s);
    hx("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c",u);
    x25519(out,s,u);
    chk("rfc7748 vec1",out,"c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552");
    /* RFC 7748 §5.2 vector 2 */
    hx("4b66e9d4d1b4673c5ad22691957d6af5c11b6421e0ea01d42ca4169e7918ba0d",s);
    hx("e5210f12786811d3f4b7959d0538ae2c31dbe7106fc03c3efc4cd549c715a493",u);
    x25519(out,s,u);
    chk("rfc7748 vec2",out,"95cbde9476e8907d7aade45cb4b873f88b595a68799fa152e6f8f7647aac7957");

    /* RFC 7748 §6.1 X25519 Diffie-Hellman */
    uint8_t apriv[32],bpriv[32],apub[32],bpub[32],ka[32],kb[32];
    hx("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a",apriv);
    hx("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb",bpriv);
    x25519_base(apub,apriv);
    chk("alice pub",apub,"8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a");
    x25519_base(bpub,bpriv);
    chk("bob pub",bpub,"de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f");
    x25519(ka,apriv,bpub);
    x25519(kb,bpriv,apub);
    chk("shared (a)",ka,"4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742");
    printf("[%s] shared secrets match\n", memcmp(ka,kb,32)==0?"PASS":"FAIL");
    if(memcmp(ka,kb,32)) fails++;

    printf("\n%s (%d failures)\n", fails?"X25519 FAILED":"ALL X25519 KATs PASS", fails);
    return fails?1:0;
}
