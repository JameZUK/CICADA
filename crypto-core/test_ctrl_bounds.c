/* test_ctrl_bounds — aesfh_ctrl_open must refuse a LEN byte above AESFH_CTRL_MAXPL even when the CMAC is valid.
 * The build side caps plen, but LEN comes off the air: a key holder (or a buggy sender) could MAC a 65..255-byte
 * payload and overrun every caller's pl[AESFH_CTRL_MAXPL] stack buffer. This includes control.c so it can MAC
 * an over-long message exactly as a real sender would (ctrl_keys is file-static). Run under `make test`, which also
 * builds a mutant control.c without the check (sed) and requires it to FAIL here (R-C3). */
#include "control.c"
#include <stdio.h>

int main(void){
    uint8_t root[32]; for (int i = 0; i < 32; i++) root[i] = (uint8_t)(0x31 + i);
    for (unsigned plen = AESFH_CTRL_MAXPL; plen <= AESFH_CTRL_MAXPL + 1u; plen++) {
        uint8_t msg[AESFH_CTRL_HDR + 255 + AESFH_CTRL_TAG], mac[32], enc[32], full[16];
        msg[0] = 0x11; msg[1] = 0; msg[2] = 0; msg[3] = 1; put32(msg + 4, 7u); msg[8] = (uint8_t)plen;
        for (unsigned i = 0; i < plen; i++) msg[AESFH_CTRL_HDR + i] = (uint8_t)i;
        ctrl_keys(root, msg[0], mac, enc);
        aes256_ctx mc; aes256_init(&mc, mac);
        aes256_cmac(&mc, msg, AESFH_CTRL_HDR + plen, full);
        memcpy(msg + AESFH_CTRL_HDR + plen, full, AESFH_CTRL_TAG);
        struct { uint8_t pl[AESFH_CTRL_MAXPL]; uint8_t canary[16]; } buf;
        memset(buf.canary, 0xA5, sizeof buf.canary);
        uint8_t type, plo; uint16_t idx; uint32_t ctr;
        int ok = aesfh_ctrl_open(msg, AESFH_CTRL_HDR + plen + AESFH_CTRL_TAG, root, &type, &idx, &ctr,
                                 buf.pl, &plo, NULL);
        int canary_ok = 1; for (int i = 0; i < 16; i++) if (buf.canary[i] != 0xA5) canary_ok = 0;
        int want = (plen <= AESFH_CTRL_MAXPL);
        printf("  [%s] plen %u, valid MAC: %s%s\n", (ok == want && canary_ok) ? "PASS" : "FAIL", plen,
               ok ? "accepted" : "refused", canary_ok ? "" : " — BUFFER OVERRUN");
        if (ok != want || !canary_ok) { printf("CTRL BOUNDS FAILED\n"); return 1; }
    }
    printf("CTRL BOUNDS OK (MAXPL %u accepted, MAXPL+1 refused before the copy)\n", AESFH_CTRL_MAXPL);
    return 0;
}
