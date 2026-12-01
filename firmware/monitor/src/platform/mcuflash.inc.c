/* MON-TU-GUARD */  /* the include order in main.c is load-bearing; this makes a wrong order a compile error instead of a confusing one. */
#ifndef MON_UNIT_IO
#error "mcuflash.inc.c must be #included AFTER io.inc.c"
#endif
#define MON_UNIT_MCUFLASH 1
/* mcuflash.inc.c — amalgamation unit (not compiled separately).
 * #included by main.c in sequence so the whole monitor stays one translation unit
 * (preserves static-linkage inlining + exact bit-bang timing). Do not add include guards.
 * Contents: the RAM-resident internal MCU flash (FMC) erase/program routines.
 *
 * Note: not the same device as flash.inc.c. This unit is the GD32's own on-chip flash (FMC, 0x40022000,
 * the app region 0x08004000+). flash.inc.c is the external SPI-NAND holding the codeplug and the
 * factory calibration. Keeping each unit about one device is why they are separate files.
 *
 * These are the only routines in the firmware that can write internal flash: the entire brick-risk
 * surface, kept in one file so an audit of "what can write internal flash?" starts and ends here.
 * Consumers: dfu.inc.c (self-flash), v3lease_store.inc.c (the v3 IV lease) and flash.inc.c (the NAND arm /
 * seal-key record, and the one-time erase of the retired settings pages). The settings stores (radio id,
 * radio cfg, prefs, plan, channels) live on the NAND and are not consumers.
 *
 * Safety contract: each routine runs from .data (copied flash->RAM by startup) so its busy-wait is fetched
 * from RAM, and a single-bank flash-busy stall cannot deadlock the fetch. Every one must be called with
 * IRQs off, because an ISR would fetch from the stalled flash. They are self-contained by design: no
 * external calls. Do not add one.
 *
 * erase1 / program are separate primitives for DFU. A page write costs an erase (~30 ms) plus 512
 * word-programs (~25-30 ms); in one IRQ-off window that is long enough for the USB host to drop the
 * device mid-transfer. Splitting them lets `dfu recv` (a) pre-erase the whole staging span before the host
 * starts streaming, and (b) program in small chunks with interrupts re-enabled and USB serviced between
 * them, so no IRQ-off window is longer than a few ms. ramfunc_flash_wrblock keeps its own signature for
 * its other callers.
 * There is no console command that writes an arbitrary internal page (check_flash_map.py refuses one).
 * Note: bank granularity must be kept exactly. Bank1 (>=0x08080000) erases 4 KB sectors; erasing per 2 KB
 * page there wipes the page just programmed. */
__attribute__((section(".data.ramfunc"), noinline, used))
static void ramfunc_flash_erase1(uint32_t addr){
    volatile uint32_t *K,*S,*C,*ADDR;
    if(addr < 0x08004000u) return;   /* never erase the bootloader (< app base): that bricks the radio.
                                      * The floor lives here, at the chokepoint every writer uses, so a
                                      * mis-computed page address in any caller cannot destroy the
                                      * serial-recovery net. Cheap, ramfunc-safe. */
    if(addr >= 0x08080000u){ K=(volatile uint32_t*)0x40022044; S=(volatile uint32_t*)0x4002204C;
                             C=(volatile uint32_t*)0x40022050; ADDR=(volatile uint32_t*)0x40022054; }
    else { K=(volatile uint32_t*)0x40022004; S=(volatile uint32_t*)0x4002200C;
           C=(volatile uint32_t*)0x40022010; ADDR=(volatile uint32_t*)0x40022014; }
    *K=0x45670123u; *K=0xCDEF89ABu;
    while(*S&1u){}
    *C|=(1u<<1); *ADDR=addr&~0x7FFu; *C|=(1u<<6); while(*S&1u){} *C&=~(1u<<1);
    *C|=(1u<<7);
}
/* Program n words with NO erase: the caller must have erased first. Call with IRQs off. */
__attribute__((section(".data.ramfunc"), noinline, used))
static void ramfunc_flash_program(uint32_t addr, const uint32_t *data, int n){
    volatile uint32_t *K,*S,*C;
    if(addr < 0x08004000u) return;   /* never program below the app base (bootloader) */
    if(addr >= 0x08080000u){ K=(volatile uint32_t*)0x40022044; S=(volatile uint32_t*)0x4002204C;
                             C=(volatile uint32_t*)0x40022050; }
    else { K=(volatile uint32_t*)0x40022004; S=(volatile uint32_t*)0x4002200C;
           C=(volatile uint32_t*)0x40022010; }
    *K=0x45670123u; *K=0xCDEF89ABu;
    while(*S&1u){}
    for(int i=0;i<n;i++){ *C|=1u; *(volatile uint32_t*)(addr+(uint32_t)i*4)=data[i]; while(*S&1u){} *C&=~1u; }
    *C|=(1u<<7);
}

/* RAM-resident: erase the page once, then program n words from a RAM buffer. Call with IRQs off. */
__attribute__((section(".data.ramfunc"), noinline, used))
static void ramfunc_flash_wrblock(uint32_t addr, const uint32_t *data, int n){
    volatile uint32_t *K,*S,*C,*ADDR;
    if(addr < 0x08004000u) return;   /* never erase+program below the app base (bootloader): that bricks the radio */
    if(addr >= 0x08080000u){ K=(volatile uint32_t*)0x40022044; S=(volatile uint32_t*)0x4002204C;
                             C=(volatile uint32_t*)0x40022050; ADDR=(volatile uint32_t*)0x40022054; }
    else { K=(volatile uint32_t*)0x40022004; S=(volatile uint32_t*)0x4002200C;
           C=(volatile uint32_t*)0x40022010; ADDR=(volatile uint32_t*)0x40022014; }
    *K=0x45670123u; *K=0xCDEF89ABu;
    while(*S&1u){}
    /* Bank1 (>=0x08080000) erase granularity is a 4 KB sector, not a 2 KB page: erasing the 2nd 2 KB page of a
     * sector (addr & 0xFFF == 0x800) would wipe the 1st page just programmed (every even page would end 0xFFFFFFFF).
     * So for bank1, erase only on the 1st 2 KB page of each 4 KB sector (addr & 0xFFF == 0); the 2nd page inherits
     * the already-erased sector. Bank0 (2 KB pages) erases every page. */
    if(addr < 0x08080000u || (addr & 0xFFFu) == 0u){
        *C|=(1u<<1); *ADDR=addr&~0x7FFu; *C|=(1u<<6); while(*S&1u){} *C&=~(1u<<1);      /* erase page/sector */
    }
    for(int i=0;i<n;i++){ *C|=1u; *(volatile uint32_t*)(addr+(uint32_t)i*4)=data[i]; while(*S&1u){} *C&=~1u; }
    *C|=(1u<<7);
}
