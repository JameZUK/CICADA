/* Minimal C startup + vector table for GD32F303 custom app @ 0x08004000.
 * The .isr_vector section is placed first by the linker, so [0]=SP, [1]=Reset. */
#include <stdint.h>

extern uint32_t _sidata, _sdata, _edata, _sbss, _ebss, _estack, _end;
extern int  main(void);
extern void SystemInit(void);

/* Stack. The linker script (gd32f303_app.ld) owns the full 96 KB of SRAM, so _estack is the top of SRAM
 * and the MSP is correct straight from the vector table. The script's ASSERT on (_estack - _end) guards
 * the stack against .bss growth at build time. Note: this binary requires a 96 KB part; the linker
 * script explains why, and covers the bootloader's SP-validation check.
 *
 * The margin matters: with the FPU enabled, a Cortex-M4 exception entry pushes an extended frame of
 * 104 bytes, and the top of .bss (console state) sits directly below the stack, so an overflow
 * corrupts that state silently instead of faulting.
 *
 * The free RAM between .bss and the stack is painted so the high-water mark is measured (`id`
 * reports it), not assumed. */
#define STK_PAINT 0xC0FFEE5Au
uint32_t g_stack_top  = 0;   /* MSP top (= _estack) */
uint32_t g_stack_base = 0;   /* bottom of the painted region (= _end) */

void Reset_Handler(void)
{
    /* copy .data from flash to RAM */
    uint32_t *src = &_sidata, *dst = &_sdata;
    while (dst < &_edata) *dst++ = *src++;
    /* zero .bss */
    for (dst = &_sbss; dst < &_ebss; ) *dst++ = 0;

    SystemInit();          /* clock tree + flash wait states + FPU */

    /* Paint the free RAM below the stack so `id` can report the real high-water mark.
     * Bounded by the live stack pointer (minus a guard) rather than by _estack: this function's
     * own frame is live up there, and painting over its saved lr would return into 0xC0FFEE5A.
     * Note: the reported peak includes this small unpainted cap, so the figure is a lower bound
     * on free space (a frame allocated but never written also leaves paint behind). */
    {
        uint32_t sp;
        __asm__ volatile ("mov %0, sp" : "=r"(sp));
        g_stack_base = (uint32_t)&_end;
        g_stack_top  = (uint32_t)&_estack;
        for (uint32_t *p = (uint32_t *)&_end; p < (uint32_t *)(sp - 64u); p++) *p = STK_PAINT;
    }

    main();
    for (;;) { }           /* main() should never return */
}

void Default_Handler(void) { for (;;) { } }

#define WEAK __attribute__((weak, alias("Default_Handler")))
void NMI_Handler(void)        WEAK;
void HardFault_Handler(void)  WEAK;
void MemManage_Handler(void)  WEAK;
void BusFault_Handler(void)   WEAK;
void UsageFault_Handler(void) WEAK;
void SVC_Handler(void)        WEAK;
void DebugMon_Handler(void)   WEAK;
void PendSV_Handler(void)     WEAK;
void SysTick_Handler(void)    WEAK;

/* External IRQ vectors, in GD32F30x NVIC order (F103xE-compatible for these entries): position is what
 * matters, the names are documentation. All are weak aliases of Default_Handler, so an enabled but
 * unhandled interrupt traps in a spin loop. Without these entries an enabled IRQ would fetch its vector
 * from past the end of the table and branch into whatever flash follows, possibly with the PA keyed.
 * A strong definition anywhere in the app overrides its slot. Adding vectors enables nothing: an IRQ
 * fires only once its NVIC ISER bit is set.
 *
 * EXTI0 (index 6) is the one in use: PD0 = the SCT3258's RF_TIMING slot clock (the DMR slot gate). */
void WWDGT_IRQHandler(void)            WEAK;   /*  0 */
void LVD_IRQHandler(void)              WEAK;   /*  1 */
void TAMPER_IRQHandler(void)           WEAK;   /*  2 */
void RTC_IRQHandler(void)              WEAK;   /*  3 */
void FMC_IRQHandler(void)              WEAK;   /*  4 */
void RCU_CTC_IRQHandler(void)          WEAK;   /*  5 */
void EXTI0_IRQHandler(void)            WEAK;   /*  6 PD0 = SCT RF_TIMING (DMR slot gate) */
void EXTI1_IRQHandler(void)            WEAK;   /*  7 */
void EXTI2_IRQHandler(void)            WEAK;   /*  8 */
void EXTI3_IRQHandler(void)            WEAK;   /*  9 */
void EXTI4_IRQHandler(void)            WEAK;   /* 10 */
void DMA0_Channel0_IRQHandler(void)    WEAK;   /* 11 */
void DMA0_Channel1_IRQHandler(void)    WEAK;   /* 12 */
void DMA0_Channel2_IRQHandler(void)    WEAK;   /* 13 */
void DMA0_Channel3_IRQHandler(void)    WEAK;   /* 14 */
void DMA0_Channel4_IRQHandler(void)    WEAK;   /* 15 */
void DMA0_Channel5_IRQHandler(void)    WEAK;   /* 16 */
void DMA0_Channel6_IRQHandler(void)    WEAK;   /* 17 */
void ADC0_1_IRQHandler(void)           WEAK;   /* 18 */
void USBD_HP_CAN0_TX_IRQHandler(void)  WEAK;   /* 19 */
void USBD_LP_CAN0_RX0_IRQHandler(void) WEAK;   /* 20 */
void CAN0_RX1_IRQHandler(void)         WEAK;   /* 21 */
void CAN0_EWMC_IRQHandler(void)        WEAK;   /* 22 */
void EXTI5_9_IRQHandler(void)          WEAK;   /* 23 */
void TIMER0_BRK_IRQHandler(void)       WEAK;   /* 24 */
void TIMER0_UP_IRQHandler(void)        WEAK;   /* 25 */
void TIMER0_TRG_CMT_IRQHandler(void)   WEAK;   /* 26 */
void TIMER0_Channel_IRQHandler(void)   WEAK;   /* 27 */
void TIMER1_IRQHandler(void)           WEAK;   /* 28 */
void TIMER2_IRQHandler(void)           WEAK;   /* 29 */
void TIMER3_IRQHandler(void)           WEAK;   /* 30 */
void I2C0_EV_IRQHandler(void)          WEAK;   /* 31 */
void I2C0_ER_IRQHandler(void)          WEAK;   /* 32 */
void I2C1_EV_IRQHandler(void)          WEAK;   /* 33 */
void I2C1_ER_IRQHandler(void)          WEAK;   /* 34 */
void SPI0_IRQHandler(void)             WEAK;   /* 35 */
void SPI1_IRQHandler(void)             WEAK;   /* 36 */
void USART0_IRQHandler(void)           WEAK;   /* 37 */
void USART1_IRQHandler(void)           WEAK;   /* 38 */
void USART2_IRQHandler(void)           WEAK;   /* 39 */
void EXTI10_15_IRQHandler(void)        WEAK;   /* 40 */
void RTC_Alarm_IRQHandler(void)        WEAK;   /* 41 */
void USBD_WKUP_IRQHandler(void)        WEAK;   /* 42 */
void TIMER7_BRK_IRQHandler(void)       WEAK;   /* 43 */
void TIMER7_UP_IRQHandler(void)        WEAK;   /* 44 */
void TIMER7_TRG_CMT_IRQHandler(void)   WEAK;   /* 45 */
void TIMER7_Channel_IRQHandler(void)   WEAK;   /* 46 */
void ADC2_IRQHandler(void)             WEAK;   /* 47 */
void EXMC_IRQHandler(void)             WEAK;   /* 48 */
void SDIO_IRQHandler(void)             WEAK;   /* 49 */
void TIMER4_IRQHandler(void)           WEAK;   /* 50 */
void SPI2_IRQHandler(void)             WEAK;   /* 51 */
void UART3_IRQHandler(void)            WEAK;   /* 52 */
void UART4_IRQHandler(void)            WEAK;   /* 53 */
void TIMER5_IRQHandler(void)           WEAK;   /* 54 */
void TIMER6_IRQHandler(void)           WEAK;   /* 55 */
void DMA1_Channel0_IRQHandler(void)    WEAK;   /* 56 */
void DMA1_Channel1_IRQHandler(void)    WEAK;   /* 57 */
void DMA1_Channel2_IRQHandler(void)    WEAK;   /* 58 */
void DMA1_Channel3_4_IRQHandler(void)  WEAK;   /* 59 */

/* Vector [0] is the initial stack pointer; [1] is Reset. */
__attribute__((section(".isr_vector"), used))
void (* const g_pfnVectors[])(void) = {
    (void (*)(void)) &_estack,
    Reset_Handler,
    NMI_Handler,
    HardFault_Handler,
    MemManage_Handler,
    BusFault_Handler,
    UsageFault_Handler,
    0, 0, 0, 0,            /* reserved */
    SVC_Handler,
    DebugMon_Handler,
    0,                     /* reserved */
    PendSV_Handler,
    SysTick_Handler,
    /* --- external IRQ 0..59 (GD32F30x order) --- */
    WWDGT_IRQHandler, LVD_IRQHandler, TAMPER_IRQHandler, RTC_IRQHandler,
    FMC_IRQHandler, RCU_CTC_IRQHandler,
    EXTI0_IRQHandler,                                   /* 6 PD0 = SCT RF_TIMING */
    EXTI1_IRQHandler, EXTI2_IRQHandler, EXTI3_IRQHandler, EXTI4_IRQHandler,
    DMA0_Channel0_IRQHandler, DMA0_Channel1_IRQHandler, DMA0_Channel2_IRQHandler,
    DMA0_Channel3_IRQHandler, DMA0_Channel4_IRQHandler, DMA0_Channel5_IRQHandler,
    DMA0_Channel6_IRQHandler,
    ADC0_1_IRQHandler,
    USBD_HP_CAN0_TX_IRQHandler, USBD_LP_CAN0_RX0_IRQHandler,
    CAN0_RX1_IRQHandler, CAN0_EWMC_IRQHandler,
    EXTI5_9_IRQHandler,
    TIMER0_BRK_IRQHandler, TIMER0_UP_IRQHandler, TIMER0_TRG_CMT_IRQHandler,
    TIMER0_Channel_IRQHandler,
    TIMER1_IRQHandler, TIMER2_IRQHandler, TIMER3_IRQHandler,
    I2C0_EV_IRQHandler, I2C0_ER_IRQHandler, I2C1_EV_IRQHandler, I2C1_ER_IRQHandler,
    SPI0_IRQHandler, SPI1_IRQHandler,
    USART0_IRQHandler, USART1_IRQHandler, USART2_IRQHandler,
    EXTI10_15_IRQHandler,
    RTC_Alarm_IRQHandler, USBD_WKUP_IRQHandler,
    TIMER7_BRK_IRQHandler, TIMER7_UP_IRQHandler, TIMER7_TRG_CMT_IRQHandler,
    TIMER7_Channel_IRQHandler,
    ADC2_IRQHandler, EXMC_IRQHandler, SDIO_IRQHandler,
    TIMER4_IRQHandler, SPI2_IRQHandler, UART3_IRQHandler, UART4_IRQHandler,
    TIMER5_IRQHandler, TIMER6_IRQHandler,
    DMA1_Channel0_IRQHandler, DMA1_Channel1_IRQHandler, DMA1_Channel2_IRQHandler,
    DMA1_Channel3_4_IRQHandler,
};
