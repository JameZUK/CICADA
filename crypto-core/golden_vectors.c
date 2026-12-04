/* Golden reference vectors — the canonical (host) outputs the firmware MUST reproduce
 * bit-for-bit on the bench. The host crypto-core is the source of truth; on the radio,
 * run the monitor commands shown and compare. Any divergence = a host<->M4 bug
 * (endianness / frame-index / KDF label) to fix BEFORE trusting the link. */
#include "derive.h"
#include "voice_session.h"
#include "control.h"
#include <stdio.h>
static void ph(const char*l,const uint8_t*b,int n){ printf("%s",l); for(int i=0;i<n;i++)printf("%02x",b[i]); printf("\n"); }

int main(void){
    /* Fixed test inputs — match these on the radio:
     *   seed = 0x11 then 31 zero bytes   (monitor: `hop seed 11`)
     *   slot = 0                          (monitor: `hop slot 0`)
     *   IV_0 = 0xABCD                     (the voice session; the sender is the DMR ID below)
     *   hopset size N = 4                 (monitor: add 4 channels) */
    uint8_t seed[32]={0x11}; uint64_t slot=0; uint32_t nonce=0xABCD; uint32_t N=4;

    printf("# AESFH GOLDEN VECTORS (host crypto-core = source of truth)\n");
    ph  ("# seed(32) = ", seed, 32);
    printf("# slot=0  tx_nonce=0xABCD  hopset N=4\n\n");

    printf("## hop index sequence  [reproduce: hop seed 11; hop slot 0; add 4 ch; hop run]\n");
    for(uint32_t c=0;c<10;c++) printf("  ctr %u -> idx %u\n", c, aesfh_hop_index(seed,slot,c,N));

    printf("\n## time-locked hop (counter=0, slot varies) [hop auto]\n");
    for(uint64_t t=0;t<6;t++) printf("  slot %llu -> idx %u\n",(unsigned long long)t, aesfh_hop_index(seed,t,0,N));

    /* the voice session (v2 key: the sender's DMR ID in the derivation): IV_0 = 0xABCD, sender = DMR ID 1234567 */
    { const uint32_t sender = 1234567u; aesfh_voice_tx tx; uint8_t sf[9];
      printf("\n## voice v2  [IV_0=0x%08x, sender DMR ID %u: the AMBE sub-frame encryption of 9x00, MI nibble in byte 8]\n", nonce, sender);
      aesfh_voice_tx_start_v3(&tx, seed, slot, nonce, sender);
      for (int t = 0; t < 19; t++) { uint8_t z9[9] = {0}; for (int j = 0; j < 9; j++) sf[j] = z9[j]; aesfh_voice_tx_subframe(&tx, sf);
          if (t == 0 || t == 17 || t == 18) { char l[64]; snprintf(l, sizeof l, "  sub-frame %2d (superframe %d) = ", t, t / 18); ph(l, sf, 9); } } }
    /* range mode: freq_kHz = 433000 + hop_index(seed,slot,ctr,N=80)*12.5   [hop range 433000 12500 80] */
    printf("\n## range-mode hop (base 433000 kHz, step 12500 Hz, N=80) [hop range 433000 12500 80; hop run]\n");
    for(uint32_t c=0;c<6;c++){ uint32_t i=aesfh_hop_index(seed,slot,c,80); unsigned hz=433000u*1000u+i*12500u;
        printf("  ctr %u -> idx %u -> %u.%03u kHz\n", c, i, hz/1000u, hz%1000u); }

    /* ---- control channel (root = seed above) ---- */
    printf("\n## control: rotating pseudonym (epoch=45000)  [who]\n");
    { uint8_t id[8]; uint32_t ep=45000;
      aesfh_pseudonym(id,seed,0,ep);   ph("  radio0 @45000 = ", id, 8);
      aesfh_pseudonym(id,seed,1,ep);   ph("  radio1 @45000 = ", id, 8);
      aesfh_pseudonym(id,seed,0,ep+1); ph("  radio0 @45001 (rotated) = ", id, 8); }

    printf("\n## control: presence beacon bytes (radio0, ctr=10, epoch=45000, nonce=0xAAAA1111)\n");
    { uint8_t msg[AESFH_CTRL_MAX]; size_t n=aesfh_presence_beacon(msg,seed,0,10,45000,0xAAAA1111u);
      printf("  len=%zu  ", n); ph("bytes = ", msg, (int)n); }

    printf("\n## control: config digest (version=7, blob=00..1f)  [cfg]\n");
    { uint8_t blob[32]; for(int i=0;i<32;i++) blob[i]=(uint8_t)i; uint8_t dig[8];
      aesfh_cfg_digest(dig,seed,7,blob,32); ph("  digest8 = ", dig, 8); }

    printf("\n## control: CALL frame (from0 -> to1, voice, ctr=1, cn=0xC0FFEE01, sn=0x5E551011)  [call 1 voice]\n");
    { uint8_t msg[AESFH_CTRL_MAX];
      size_t n=aesfh_call_request(msg,seed,0,1,1,0xC0FFEE01u,0x5E551011u,AESFH_CALL_VOICE);
      printf("  len=%zu  ", n); ph("bytes = ", msg, (int)n); }

    printf("\n## control: NAME_ADVERT (idx0, ctr=1, name='Alpha-One')  [who name Alpha-One; who advert]\n");
    { uint8_t msg[AESFH_CTRL_MAX]; size_t n=aesfh_name_advert(msg,seed,0,1,0x00ABCDEFu,"Alpha-One",9);
      printf("  len=%zu  ", n); ph("bytes = ", msg, (int)n); }

    printf("\n## control: auto-power trajectory #226 (start idx2 in [0,4], window +35..+80 dB, dstep 15 hyst 6, settle3, heard +50)  [txpwr]\n");
    { aesfh_pc_t p; aesfh_pc_init(&p,0,4,2,35,80,15,6,3);
      int16_t rssi[10]={20,20,57,90,90,90,90,90,90,60}; int out[10]={AESFH_PC_OK,AESFH_PC_OK,AESFH_PC_OK,AESFH_PC_ERR,
          AESFH_PC_ERR,AESFH_PC_ERR,AESFH_PC_OK,AESFH_PC_OK,AESFH_PC_OK,AESFH_PC_NONE};
      for(int i=0;i<10;i++) printf("  step %d (out %d rssi %d) -> idx %d\n", i, out[i], rssi[i], aesfh_pc_update(&p,out[i],rssi[i],50)); }
    return 0;
}
