/* Hybrid blob entry: reached through a patched `bl` in the stock board-init, right after its RF read.
 * The blob's RAM lives in the free region above the stock firmware's stack (see gd32f303_blob.ld), so it
 * does not corrupt the stock state and can return cleanly into board-init. No interrupt masking or
 * watchdog handling is needed: the read is quick.
 *   main() (HYBRID) returns 0 if reg0==0x1846 -> the blob returns -> board-init resumes -> the radio boots.
 *   If reg0!=0x1846, main() halts and the radio stays at the AnyTone logo: normal screen vs logo is the answer. */
#include <stdint.h>
extern uint32_t _sidata,_sdata,_edata,_sbss,_ebss;
extern int main(void);
__attribute__((section(".entry"),used))
int blob_entry(void){
#ifdef HYBRID_COOP
    /* Cooperative console: the blob is re-entered every RF-thread iteration. Init .data/.bss only on the
     * first call (guard flag at 0x2000FEF0, above the blob's .bss so it is not zeroed) so USB/console state
     * persists across ticks. Repeat calls jump straight to main() to service USB and return quickly. */
    volatile uint32_t *coop_magic=(volatile uint32_t*)0x2000FEF0u;
    if(*coop_magic==0xC0FFEE42u) return main();
#endif
    uint32_t *s=&_sidata,*d=&_sdata;
    while(d<&_edata) *d++=*s++;
    for(d=&_sbss; d<&_ebss;) *d++=0;
#ifdef HYBRID_COOP
    *(volatile uint32_t*)0x2000FEF0u=0xC0FFEE42u;
#endif
    return main();
}
