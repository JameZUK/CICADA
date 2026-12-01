/* Stage-0 proof-of-life for the D868/D878 custom firmware (GD32F303VGT6).
 *
 * Three independent signals, strongest first:
 *
 *   (a) `g_heartbeat` increments forever. Read it over SWD in the debugger: it needs no GPIO
 *       knowledge and proves that reset, startup and the 120 MHz clock path work.
 *
 *   (b) LED-pin scanner (default). The LED's port and pin are not assumed: the scanner sweeps
 *       the candidate output ports (PA/PB/PC/PE, the ports the stock firmware drives) one pin
 *       at a time, blinking each candidate for a visible window. Whichever window lights the
 *       LED identifies the real (port, pin); the active candidate is mirrored in
 *       `g_scan_port`/`g_scan_pin` so a halted debugger can read it.
 *
 *   (c) Once the pin is known, define LED_KNOWN below to compile a plain blink on that pin.
 *
 * Safety: nothing else runs (no RF, no baseband keying), so briefly driving candidate GPIOs as
 * push-pull outputs on a bench unit is acceptable. Do it into a dummy load with the PA disabled,
 * and keep the PF3+PTT serial-recovery path ready.
 */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))

/* --- debugger-observable heartbeat (in .data so it's easy to find) --- */
volatile uint32_t g_heartbeat = 0xC0FFEE00u;

/* --- GD32F1/STM32F1-style GPIO + RCU --- */
#define RCU_APB2EN   REG(0x40021018u)            /* IOPxEN bits; AFIOEN=bit0 */
#define GPIO_BASE(p) (0x40010800u + (p) * 0x400u)/* p: 0=A 1=B 2=C 3=D 4=E 5=F 6=G */
#define GPIO_CRL(b)  REG((b) + 0x00u)
#define GPIO_CRH(b)  REG((b) + 0x04u)
#define GPIO_BSRR(b) REG((b) + 0x10u)            /* write 1<<pin = set, 1<<(pin+16) = reset */

/* configure one pin as push-pull output, 50 MHz (mode/cnf nibble = 0b0011) */
static void gpio_out(uint32_t pidx, uint32_t pin)
{
    RCU_APB2EN |= (1u << (2u + pidx));           /* IOPxEN: A=bit2 .. G=bit8 */
    uint32_t b = GPIO_BASE(pidx);
    if (pin < 8u) {
        uint32_t s = pin * 4u;
        GPIO_CRL(b) = (GPIO_CRL(b) & ~(0xFu << s)) | (0x3u << s);
    } else {
        uint32_t s = (pin - 8u) * 4u;
        GPIO_CRH(b) = (GPIO_CRH(b) & ~(0xFu << s)) | (0x3u << s);
    }
}
static inline void gpio_set(uint32_t pidx, uint32_t pin, int on)
{
    GPIO_BSRR(GPIO_BASE(pidx)) = on ? (1u << pin) : (1u << (pin + 16u));
}
static void delay(volatile uint32_t n) { while (n--) { __asm__ volatile("nop"); } }

/* ~0.4 s and ~0.12 s at 120 MHz, O2 (rough — only needs to be human-visible) */
#define D_LONG   6000000u
#define D_SHORT  1800000u

/* index: 0=PA 1=PB 2=PC 4=PE — the ports the stock firmware actually drives */
static const uint8_t g_cand_ports[] = { 0u, 1u, 2u, 4u };
volatile uint32_t g_scan_port = 0xFFFFFFFFu;     /* current candidate (debugger-readable) */
volatile uint32_t g_scan_pin  = 0xFFFFFFFFu;

#ifdef LED_KNOWN
/* Fill these in once the scanner identifies the real LED, then `make CFLAGS+=-DLED_KNOWN`. */
#define LED_PORT_IDX 4u   /* e.g. PE */
#define LED_PIN      0u
#endif

int main(void)
{
#ifdef LED_KNOWN
    gpio_out(LED_PORT_IDX, LED_PIN);
    for (;;) {
        gpio_set(LED_PORT_IDX, LED_PIN, 1); delay(D_LONG);
        gpio_set(LED_PORT_IDX, LED_PIN, 0); delay(D_LONG);
        g_heartbeat++;
    }
#else
    /* Scanner: blink each candidate pin a few times, then advance. When the LED lights,
     * g_scan_port/g_scan_pin name the pin. */
    for (;;) {
        for (uint32_t ci = 0; ci < sizeof(g_cand_ports); ci++) {
            uint32_t pidx = g_cand_ports[ci];
            for (uint32_t pin = 0; pin < 16u; pin++) {
                g_scan_port = pidx;
                g_scan_pin  = pin;
                gpio_out(pidx, pin);
                /* three short blinks so a lit LED is unmistakable vs. a steady rail */
                for (int k = 0; k < 3; k++) {
                    gpio_set(pidx, pin, 1); delay(D_SHORT);
                    gpio_set(pidx, pin, 0); delay(D_SHORT);
                }
                g_heartbeat++;          /* proof-of-life continues regardless of LED */
                delay(D_LONG);          /* gap so adjacent candidates are distinguishable */
            }
        }
    }
#endif
}
