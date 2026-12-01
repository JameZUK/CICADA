/* varianthost — host self-check of variant.h: the factory-record decode and the stock firmware's TX/RX gates.
 * The radios it was developed on are variant 0 / Turbo-allowed, so the other 17 variants exist only here: every rule is
 * exercised on its firing and non-firing side. Two records read from real D878UV radios (their serial strings replaced
 * by neutral ones of the same character pattern) decode to 0. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#ifndef VARIANT_SRC
#define VARIANT_SRC "variant.h"
#endif
#include VARIANT_SRC

static int fails;
#define CK(c, ...) do{ if(!(c)){ fails++; printf("  FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } }while(0)

static const uint8_t MODEL[9] = { 'D','8','7','8','U','V',0,1,0 };
static radio_variant_t dec(uint8_t idx, uint8_t turbo, const char *code, const uint8_t *model, const char *serial){
    uint8_t rec[15] = { 0,0,0,idx,0,0,0x0d,0,0,1,turbo,' ',' ',' ',' ' };
    if(code) memcpy(rec + 11, code, 4);
    uint8_t ser[16]; memcpy(ser, serial ? serial : "0000000000000001", 16);
    return var_decode(rec, model ? model : MODEL, ser);
}
static radio_variant_t V(uint8_t idx){ radio_variant_t v = { idx, 1u, 0u, 0u, idx, 1u }; return v; }

int main(void){
    /* two real factory records */
    static const uint8_t rec_a[15] = {0,0,1,0,0,0,0x0d,0,0,1,1,0,0,0,0};
    static const uint8_t rec_b[15] = {0,0,0,0,1,1,0x09,0,0,1,1,0x20,0x20,0x20,0x20};
    radio_variant_t a = var_decode(rec_a, MODEL, (const uint8_t *)"0000000000000001");
    radio_variant_t b = var_decode(rec_b, MODEL, (const uint8_t *)"30000000E00F0005");
    CK(a.idx == 0 && a.turbo_ok && !a.reformat, "R-3C4D record must decode variant 0, Turbo, no reformat");
    CK(b.idx == 0 && b.turbo_ok && !b.reformat, "R-5E6F record must decode variant 0, Turbo, no reformat");
    /* decode rules */
    CK(dec(3, 1, 0, 0, 0).idx == 3, "variant 3 kept");
    CK(dec(0x12, 1, 0, 0, 0).idx == 0, "variant > 0x11 clamps to 0");
    CK(dec(0x0E, 1, 0, 0, 0).idx == 0, "variant 14 without 878# -> 0");
    CK(dec(0x0E, 1, "878#", 0, 0).idx == 14, "variant 14 with 878# stands");
    CK(dec(0x0E, 1, "878*", 0, 0).idx == 0, "a wrong code is not 878#");
    /* the stock firmware forces the Turbo flag to 1 at boot, so a stored 0 never withholds Turbo; it is kept for display. */
    CK(dec(0, 0, 0, 0, 0).turbo_ok && dec(0, 0, 0, 0, 0).raw_turbo == 0, "byte 10 = 0: Turbo still allowed (stock), stored 0 kept");
    CK(dec(0, 1, 0, 0, 0).turbo_ok && dec(0, 1, 0, 0, 0).raw_turbo == 1, "byte 10 = 1: Turbo allowed, stored 1 kept");
    static const uint8_t badmodel[9] = { 'D','8','6','8','U','V',0,1,0 };
    radio_variant_t r = dec(5, 0, 0, badmodel, 0);
    CK(r.reformat && r.idx == 0 && r.turbo_ok, "bad model -> stock reformat defaults (variant 0, Turbo)");
    r = dec(5, 0, 0, 0, "00000000000000a1");
    CK(r.reformat && r.idx == 0, "a lower-case serial char is not [0-9A-Z] -> reformat");
    r = dec(5, 0, 0, 0, "0000000000000\xff" "01");
    CK(r.reformat, "an erased serial byte -> reformat");
    /* TX gate */
    radio_variant_t v0 = V(0), v2 = V(2), v3 = V(3), v13 = V(13), v14 = V(14), v16 = V(16), v17 = V(17), v7 = V(7);
    CK(var_tx_ok(&v0, 440000) && var_tx_ok(&v0, 400000) && var_tx_ok(&v0, 480000), "v0 UHF 400..480 inclusive");
    CK(!var_tx_ok(&v0, 480001) && !var_tx_ok(&v0, 399999), "v0 UHF edges exclusive outside");
    CK(var_tx_ok(&v0, 145500) && var_tx_ok(&v0, 136000) && var_tx_ok(&v0, 174000) && !var_tx_ok(&v0, 174001), "v0 VHF 136..174");
    CK(var_tx_ok(&v3, 435000) && !var_tx_ok(&v3, 425000), "v3 TX UHF 430..440 only");
    CK(var_rx_ok(&v3, 425000), "v3 still RECEIVES 400..480");
    CK(!var_tx_ok(&v2, 147000) && var_tx_ok(&v2, 145000), "v2 TX VHF 144..146");
    CK(var_tx_ok(&v7, 147500) && !var_tx_ok(&v7, 150000), "v7 TX VHF 144..148");
    CK(var_tx_ok(&v13, 403000) && !var_tx_ok(&v13, 402000), "v13 TX UHF from 403");
    CK(!var_tx_ok(&v16, 435000) && !var_tx_ok(&v17, 435000), "v16/v17 never transmit UHF");
    CK(var_tx_ok(&v16, 145000) && var_tx_ok(&v17, 145000), "v16/v17 still transmit VHF");
    CK(var_rx_ok(&v16, 435000), "v16 still receives UHF");
    CK(var_tx_ok(&v14, 222000) && !var_tx_ok(&v14, 210000) && var_tx_ok(&v14, 515000), "v14: 220 band + UHF to 520");
    CK(!var_tx_ok(&v0, 222000), "v0 has no 220 band");
    CK(var_tx_ok(&v0, 300000) == 0 && var_rx_ok(&v0, 300000) == 0, "300 MHz is in neither table on v0");
    CK(var_force_narrow(&(radio_variant_t){1,1,0,0,1,1}) && !var_force_narrow(&v0), "variant 1 forces narrow, 0 does not");
    if(fails){ printf("varianthost: %d FAIL\n", fails); return 1; }
    printf("varianthost: OK\n");
    return 0;
}
