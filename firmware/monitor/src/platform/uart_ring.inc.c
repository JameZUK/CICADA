/* uart_ring.inc.c — amalgamation unit. One single-producer/single-consumer byte ring, shared by
 * every interrupt-fed UART receiver.
 *
 * Why its own unit: the GPS (USART1) and the Bluetooth module (UART3) both need "an ISR drops
 * bytes in, the service thread takes them out". Those are two consumers of one data structure,
 * and a second copy of a lock-free ring lets a fix land in one place and not the other. It is
 * deliberately not in io.inc.c: an unused static there would add compiler warnings to a build
 * whose warning set is tracked.
 *
 * Discipline: exactly one ISR may push to a given ring and exactly one thread may pop from it.
 * Each side owns one index, so no critical section is needed and the ISR never waits on the
 * foreground. Break that rule and the lock-freedom is gone with no visible symptom.
 *
 * Host-testable: no MMIO, no dependency on io.inc.c. gpshost.c compiles it directly. */
#define MON_UNIT_UART_RING 1

#define URING_SZ 256u                 /* power of 2. At 9600 8N1 (960 B/s) this is 267 ms of slack */

typedef struct {
    uint8_t  buf[URING_SZ];
    volatile uint16_t head;           /* the ISR advances head */
    volatile uint16_t tail;           /* the service thread advances tail */
    volatile uint32_t dropped;
} uart_ring;

static void uring_init(uart_ring *r) { r->head = 0; r->tail = 0; r->dropped = 0; }

/* Drops the newest byte when full, which corrupts only the message in flight. Dropping the oldest
 * would corrupt a message that had already arrived intact. Every drop is counted: a silent drop is
 * indistinguishable from a device that went quiet. */
static int uring_push(uart_ring *r, uint8_t b)
{
    uint16_t h = r->head, n = (uint16_t)((h + 1u) & (URING_SZ - 1u));
    if (n == r->tail) { r->dropped++; return 0; }
    r->buf[h] = b; r->head = n; return 1;
}
static int uring_pop(uart_ring *r, uint8_t *out)
{
    uint16_t t = r->tail;
    if (t == r->head) return 0;
    *out = r->buf[t]; r->tail = (uint16_t)((t + 1u) & (URING_SZ - 1u)); return 1;
}
