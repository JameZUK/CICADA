/* SystemInit for GD32F303VGT6: 120 MHz from HSE via the PLL.
 *
 * The register sequence is the stock firmware's own clock configuration, so the writes are known-good
 * on this silicon:
 *   - clock source = HSE crystal -> PLL (stock sets HSEON and waits for HSERDY);
 *   - flash = 2 wait states (not zero-wait). GD32F30x has no prefetch bit; see step 2;
 *   - APB1 prescaler = /2 (APB1 = 60 MHz);
 *   - PLL source = HSE, PLLMF written with the GD32 encoding (the stock value), not the STM32F1
 *     (mul-2) formula. Copying the exact bits avoids the GD32/STM32 mismatch;
 *   - VTOR set to the app base 0x08004000.
 *
 * HSE frequency is 12 MHz: the stock write RCU_CFG0 |= 0x00210000 sets bit16 (PLLSEL=HSE) and bit21,
 * i.e. PLLMF[3:0] (bits[21:18]) = 0b1000 = 8 with the high bits (bit29/bit27) clear. On GD32F30x
 * CFG0_PLLMF(8) == RCU_PLL_MUL10 (the GD32 table is mul = field+2), so PLL = HSE x10, and SYSCLK is
 * 120 MHz, so HSE = 12 MHz. PREDV0 is left at reset (/1). Full tree: AHB /1 = 120, APB1 /2 = 60,
 * APB2 /1 = 120, flash 2 WS.
 *
 * Difference from stock: stock spins on HSERDY with a ~0xFFFF timeout, then falls back to HSI; this
 * code spins unconditionally, so a dead HSE is noticed rather than masked.
 */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))

#define RCU_CTL    REG(0x40021000u)   /* RCC_CR   : HSEON16 HSERDY17 PLLON24 PLLRDY25 */
#define RCU_CFG0   REG(0x40021004u)   /* RCC_CFGR : SCS1:0 SCSS3:2 PPRE1@10 PLLSEL16 PLLMF[21:18] */
#define FMC_WS     REG(0x40022000u)   /* GD32 FMC_WS: WSCNT[2:0] only; bits31:3 reserved (no prefetch) */
#define SCB_CPACR  REG(0xE000ED88u)   /* FPU access */
#define SCB_VTOR   REG(0xE000ED08u)
#define RCU_APB2EN REG(0x40021018u)   /* IOPCEN @bit4 */
#define GPIOC_CRL  REG(0x40011000u)
#define GPIOC_BSRR REG(0x40011010u)

void SystemInit(void)
{
    /* 0) FPU on (Cortex-M4F, we build hard-float) */
    SCB_CPACR |= (3u << 20) | (3u << 22);
    __asm__ volatile("dsb"); __asm__ volatile("isb");

    /* 1) HSE on, wait ready */
    RCU_CTL |= (1u << 16);                          /* HSEON  */
    while (!(RCU_CTL & (1u << 17))) { }             /* HSERDY */

    /* 2) Flash = 2 wait states for 120 MHz.
     *    GD32F30x FMC_WS (0x40022000) has only WSCNT[2:0]; bits 31:3 are reserved ("must be
     *    kept at reset value", UM Rev2.9 §2.4.1). There is no prefetch-enable bit: do not add
     *    the STM32F1 PRFTBE write (bit 4).
     *    Note: WSCNT is honoured only when FMC_WSEN.WSEN (0x400220FC bit0, unlock-protected) is
     *    set; the stock bootloader sets it before the app runs, so the app inherits 120 MHz-safe
     *    flash timing (GigaDevice's own SystemInit likewise sets WSCNT only). To confirm the
     *    wait states are active, read FMC_WS/FMC_WSEN on hardware. */
    FMC_WS = (FMC_WS & ~0x7u) | 0x2u;               /* WSCNT = 2 (bits[2:0]) */

    /* 3) APB1 = /2 */
    RCU_CFG0 |= (1u << 10);                         /* PPRE1 = /2 (0x400) */

    /* 4) PLL: source = HSE, multiplier = stock PLLMF bits (replicated, GD32 encoding) */
    RCU_CFG0 &= ~0x003F0000u;                       /* clear PLLSEL+PLLMF[3:0] area */
    RCU_CFG0 |=  0x00210000u;                       /* PLLSEL=HSE | PLLMF (stock) -> 120 MHz */

    /* 5) PLL on, wait ready */
    RCU_CTL |= (1u << 24);                          /* PLLON  */
    while (!(RCU_CTL & (1u << 25))) { }             /* PLLRDY */

    /* 6) Switch SYSCLK to PLL, wait until applied (SCSS == 0b10) */
    RCU_CFG0 = (RCU_CFG0 & ~0x3u) | 0x2u;           /* SCS = PLL */
    while ((RCU_CFG0 & 0xCu) != 0x8u) { }           /* SCSS = PLL */

    /* 6.5) Power-hold latch: drive PC3 high, as the stock boot does. PC3 keeps the radio's
     * regulator on; without it the radio powers off when the power button is released. */
    RCU_APB2EN |= (1u << 4);                         /* GPIOC clock (IOPCEN) */
    GPIOC_CRL = (GPIOC_CRL & ~(0xFu << 12)) | (0x3u << 12);  /* PC3 -> output push-pull */
    GPIOC_BSRR = (1u << 3);                          /* PC3 = HIGH -> hold power on */

    /* 7) Vector table at the app base (stock SystemInit sets this too) */
    SCB_VTOR = 0x08004000u;
}
