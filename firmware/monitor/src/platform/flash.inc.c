/* MON-TU-GUARD */  /* the include order in main.c is load-bearing; this makes a wrong order a compile error instead of a confusing one. */
#ifndef MON_UNIT_IO
#error "flash.inc.c must be #included AFTER io.inc.c"
#endif
#ifndef MON_UNIT_RF
#error "flash.inc.c must be #included AFTER rf.inc.c"
#endif
#define MON_UNIT_FLASH 1
/* flash.inc.c — amalgamation unit (not compiled separately).
 * #included by main.c in sequence so the whole monitor stays one translation unit
 * (preserves static-linkage inlining + exact bit-bang timing). Do not add include guards.
 * Contents: the external SPI-NAND (codeplug/calibration) reader + cmd_flash; the one NAND writer chokepoint (program /
 * erase, only inside the settings-store region nvregion.h approves, only once the radio is armed); the arm / seal-key
 * record; the settings store binding (nvs_*, nvstore.h over the writer) and cmd_nv. Not the MCU's own flash: that is
 * mcuflash.inc.c.
 *
 * Locking: every NAND transaction takes g_nand, a leaf lock (nothing else is taken while it is held); the store adds
 * g_nvs_lock above it. Readers: the cal loaders on the service thread and boot; writers: the console thread only
 * (settings save, `cfg`, `chan`, `plan`, pairing). A write is never made during a call.
 */
/* ===================== external SPI flash (codeplug + calibration) ===========
 * Bit-banged 4-wire, the same pins as stock:
 *   CS  =PB8  (GPIOB 0x40010C00 bit8/0x100 ; BRR@+0x14 assert, BSRR@+0x10 deassert)
 *   CLK =PB14 (GPIOB bit14/0x4000, idle low)
 *   MOSI=PB15 (GPIOB bit15/0x8000, driven while CLK low)
 *   MISO=PA15 (GPIOA 0x40010800, IDR@+0x08 bit15/0x8000)
 * Mode-0, MSB-first; fl_out drives MOSI then rising CLK, fl_in samples MISO while CLK low.
 * Note: the populated part is a Toshiba SPI-NAND (JEDEC mfr 0x98 / dev 0xC2, ~1Gbit, 2KB pages), not a
 * GD25Q NOR. `flash id` reading `ff 98 c2` is correct: the NAND emits 1 dummy byte after 0x9F, then mfr
 * 0x98, dev 0xC2. NAND has no NOR-style random read, so a plain 0x03+24-bit-addr read returns
 * high-entropy noise -> reads must use the page-load path (0x13 row -> poll OIP via 0x0F/0xC0 -> cache
 * read). Stock's 0x9F/0xC8 probe is a legacy/compat JEDEC path. `flash read` below auto-detects NAND and
 * uses the correct protocol. */
#define RFB_CRH   REG(RFB+0x04u)
#define GPIOA_CRH REG(0x40010804u)
#define GPIOA_IDR REG(0x40010808u)
#define GPIOA_ODR REG(0x4001080Cu)
#define FL_CS     (1u<<8)       /* PB8  */
#define FL_CLK    (1u<<14)      /* PB14 */
#define FL_MOSI   (1u<<15)      /* PB15 */
#define FL_MISO   (1u<<15)      /* PA15 (read GPIOA_IDR) */
#include "nvregion.h"            /* the table of known NAND parts + where the settings store may live */
/* One NAND transaction at a time. A program or erase keeps the chip busy (OIP) for up to ms, and a read issued then returns
 * garbage (the cal loaders read the NAND from the service thread). Every NAND transaction takes this lock: the reads
 * (fl_nand_read, fl_jedec_latch, fl_is_nand, `flash id`, the backup per page) and the writer for its whole operation,
 * busy wait included. A leaf lock: nothing is taken while it is held (the console and the service may already hold g_bus).
 * Pre-kernel it is a no-op, like every k_mutex (kernel.inc.c), which is right: boot is single-threaded. */
static k_mutex g_nand;

static int g_fl_ready = 0;
static void fl_ensure(void)
{
    if (g_fl_ready) return;
    rcu_gpio_on(0); rcu_gpio_on(1);                        /* GPIOA + GPIOB clocks */
    /* the shared config registers are read-modify-written under the mask (the SysTick / service thread write GPIOA/GPIOB
     * too), and the PA15 pull-up goes through BSRR: an ODR |= races every other GPIOA writer. */
    uint32_t pm = mon_irq_save();
    REG(0x40021018u) |= 1u;                                /* AFIO clock */
    REG(0x40010004u) = (REG(0x40010004u) & ~0x07000000u) | 0x04000000u; /* SWJ_CFG=100: free PA15(MISO=JTDI) */
    RFB_CRH = (RFB_CRH & ~((0xFu<<0)|(0xFu<<24)|(0xFu<<28)))   /* PB8,PB14,PB15 -> out PP */
              | (CFG_OUT_PP<<0) | (CFG_OUT_PP<<24) | (CFG_OUT_PP<<28);
    GPIOA_CRH = (GPIOA_CRH & ~(0xFu<<28)) | (0x8u<<28);   /* PA15 -> input PU (PA13/14 SWD untouched) */
    mon_irq_restore(pm);
    REG(0x40010810u) = (1u<<15);                           /* PA15 ODR=1 -> pull-up (GPIOA BSRR) */
    RFB_BSRR = FL_CS;  RFB_BRR = FL_CLK;                  /* CS idle high, CLK idle low */
    g_fl_ready = 1;
}
/* The bus runs at stock's edge rate: stock's byte out / byte in are one BRR/BSRR helper call per edge and nothing else, with
 * no delay loop (a delay after every edge makes a 2 KB page cost ~30 ms of CPU, ~10x stock per byte).
 * The chip is rated to 104 MHz (TC58CV datasheet fC) and needs 7.5 ns clock-low-to-output (tCLQV); the one wait kept is
 * fl_settle() between CLK low and a sample — ~8 cycles, the call overhead stock has there — so the pin is past the chip's
 * output delay and the GPIO input synchroniser (two APB2 cycles at 60 MHz). The MOSI edge needs none: the BSRR store that
 * raises CLK is ordered after the store that set MOSI, a full APB cycle (16 ns) past the chip's setup time. */
static inline __attribute__((always_inline)) void fl_settle(void){
    __asm__ volatile("nop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop" ::: "memory");
}
static void fl_out(uint8_t b)
{
/* ISR-atomic: bit-banged, so an ISR landing mid-byte moves an edge and corrupts it.
 * PRIMASK save/restore (never bare cpsid/cpsie) so it nests safely inside a masked caller.
 * Guarded per byte, not per transaction: masking across a whole 2 KB page would starve USB.
 * Same discipline as the SCT HPI strobes. */
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");

    for (int i=0;i<8;i++){                                /* as stock: CLK low, MOSI, CLK high */
        RFB_BRR = FL_CLK;
        if (b & 0x80) RFB_BSRR = FL_MOSI; else RFB_BRR = FL_MOSI;
        b <<= 1;
        RFB_BSRR = FL_CLK;                                /* flash samples MOSI on rising edge */
    }    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");

}
static uint8_t fl_in(void)
{
/* ISR-atomic, per byte, as fl_out. */
    uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");

    uint8_t v=0;
    for (int i=0;i<8;i++){                                /* as stock: CLK low, sample, CLK high */
        RFB_BRR = FL_CLK; fl_settle();    /* CLK low: flash presents MISO */
        v <<= 1;
        if (GPIOA_IDR & FL_MISO) v |= 1;  /* sample while CLK low (as stock) */
        RFB_BSRR = FL_CLK;                /* CLK high */
    }    __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");

    return v;
}
/* ===== SPI-NAND read: page-split + bad-block remap + ECC, as stock ====================
 * Stock reads NAND as a chunked read (splits a span at 2048-B page boundaries) over a page read (BBT-remap
 * the page addr, 0x13 page-load, poll OIP + check ECCS, read-from-cache). Both are ported, so any span /
 * any block reads correctly; a single page-load followed by a straight read of n bytes is correct only
 * while the span stays inside one 2048-B page. g_nand_ecc_uncorrectable / g_nand_ecc_fail_addr live in
 * rf.inc.c (included earlier in the amalgamation). */

/* ---- Bad-block table: stock's BBT reader + remap ----------
 * The BBT is a wear-leveled log in NAND block 0: up to 125 slots of 0x400 B; the LATEST valid slot
 * (marker 'U'=0x55 @ slot+500) holds 125 ushort bad-block numbers [blob 0..249], 125 ushort substitute
 * numbers [250..499], and a ushort count [502]. A read of a bad 128-KB block is remapped to its substitute.
 * Factory cal blocks are normally GOOD -> count 0 or no match -> no-op. SAFETY: g_fl_bbt_count stays 0
 * (no remap) unless a sane BBT (marker 'U', count <= 125) parses — the failure mode is "read as-is",
 * never "remap a good block to the wrong place". Loaded lazily on the first NAND read, un-remapped
 * (matches stock: the BBT bootstraps before remap is armed). */
static uint16_t g_fl_bbt_bad[125];
static uint16_t g_fl_bbt_sub[125];
static uint16_t g_fl_bbt_count = 0;
static int      g_fl_bbt_loaded = 0;
static uint32_t fl_bbt_remap(uint32_t a){
    if(g_fl_bbt_count==0) return a;                     /* no BBT / not loaded -> read as-is (safe) */
    uint16_t blk = (uint16_t)(a >> 17);                /* 128-KB block number (addr>>0x11, as stock) */
    for(uint32_t i=0;i<g_fl_bbt_count;i++)
        if(g_fl_bbt_bad[i]==blk) return ((uint32_t)g_fl_bbt_sub[i] << 17) | (a & 0x1FFFFu);
    return a;
}
/* read n bytes (n <= bytes left in the page) from ONE NAND page: remap, 0x13 page-load, poll OIP + ECCS
 * (checked when OIP clears = ECCS valid, stock timing), 0x03 read-from-cache. */
static uint16_t g_nand_oip_timeouts = 0;   /* page loads whose OIP never cleared (`flash` reports it) */
/* The one page read, in its two halves, so the backup (fl_backup, below) can read physical pages (no BBT remap) through
 * the same code every other NAND read uses. fl_nand_page is these two plus the remap and the sticky flags.
 * fl_nand_load: 0x13 page-load of physical page `page`, poll OIP (0x0F/0xC0) until it clears, and return the load's status:
 * bit5:4 ECCS only (valid once OIP clears, stock timing), or 0x01 = the load never finished (OIP still set is not a status
 * ECC can produce), counted in g_nand_oip_timeouts.
 * Only ECCS describes a page load. C0's PRG_F (bit 3) / ERS_F (bit 2) / WEL (bit 1) report the previous program / erase
 * (datasheet Table 12: "a program failure has occurred in the previous Program ... operation") and stay set until the next
 * one: after one P_FAIL, every page of a later erased block reads status 0x08 with every byte 0xFF, so a caller testing the
 * whole byte would see an erased block as not clean. Masked here, the one page read, so no caller can see them. The writer
 * reads PRG_F/ERS_F itself (fl_nand_busy_wait). */
static uint8_t fl_nand_load(uint32_t page){
    RFB_BRR=FL_CS; fl_out(0x13); fl_out((uint8_t)(page>>16)); fl_out((uint8_t)(page>>8)); fl_out((uint8_t)page); RFB_BSRR=FL_CS;
    for(int t=0;t<200000;t++){
        RFB_BRR=FL_CS; fl_out(0x0F); fl_out(0xC0); uint8_t st=fl_in(); RFB_BSRR=FL_CS;
        if(!(st&0x01u)) return (uint8_t)(st & 0x30u);   /* OIP clear: page-load done, ECCS now valid (and only ECCS is the load's) */
    }
    g_nand_oip_timeouts++;
    return 0x01u;
}
/* fl_nand_cache: read n bytes at column `col` of the page the last fl_nand_load put in the cache. The cache holds that page
 * until the next load, so a caller may read it in pieces, or twice.
 * Stock's x2 read: send `3B colhi collo 00` (stock's 4-byte form, chosen when the JEDEC reply starts 0x98; 0xC8 GigaDevice
 * parts take a 5-byte form not implemented here), turn PB15 (SI) into an input (GPIOB CRH[31:28] = 0x8), clock four times per
 * byte taking two bits per clock (IO1 = SO (PA15) the higher bit of each pair, IO0 = SI (PB15) the lower, as the datasheet's
 * 3Bh timing shows), and after CS rises give PB15 back as an output. Half the clocks per byte and no delay loop: ~1.4 ms a
 * page. The CRH read-modify-writes are masked, as fl_ensure's are (other threads write GPIOB too). */
/* The read in its three steps, so a caller can stream a whole page through one command (fl_backup): open = the 3Bh command and
 * PB15 to input; more = the next n bytes (callable repeatedly — the chip keeps clocking the cache out while CS stays low);
 * close = CS high and PB15 back to output. fl_nand_cache is open + more + close, which every other reader uses. */
static void fl_nand_cache_open(uint32_t col){
    RFB_BRR=FL_CS; fl_out(0x3B); fl_out((uint8_t)(col>>8)); fl_out((uint8_t)col); fl_out(0x00);
    { uint32_t pm = mon_irq_save(); RFB_CRH = (RFB_CRH & 0x0FFFFFFFu) | 0x80000000u; mon_irq_restore(pm); }   /* PB15 -> IO0 in */
}
static void fl_nand_cache_close(void){
    RFB_BSRR=FL_CS;
    { uint32_t pm = mon_irq_save(); RFB_CRH = (RFB_CRH & 0x0FFFFFFFu) | (CFG_OUT_PP << 28); mon_irq_restore(pm); }   /* PB15 -> SI out */
}
static void fl_nand_cache_more(uint8_t *dst, uint32_t n){
    for(uint32_t i=0;i<n;i++){
        uint32_t _pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(_pm) :: "memory");   /* per byte, as fl_in */
        uint32_t v = 0;
        RFB_BSRR = FL_CLK;
        for(int k=0;k<4;k++){
            RFB_BRR = FL_CLK; fl_settle();                         /* CLK low: the chip drives IO1/IO0 */
            v = (v << 1) | ((GPIOA_IDR >> 15) & 1u);               /* IO1 = SO, PA15 */
            v = (v << 1) | ((RFB_IDR   >> 15) & 1u);               /* IO0 = SI, PB15 */
            RFB_BSRR = FL_CLK;
        }
        __asm__ volatile("msr primask, %0" :: "r"(_pm) : "memory");
        dst[i] = (uint8_t)v;
    }
}
static void fl_nand_cache(uint32_t col, uint8_t *dst, uint32_t n){
    fl_nand_cache_open(col); fl_nand_cache_more(dst, n); fl_nand_cache_close();
}
static void fl_nand_page(uint32_t a, uint8_t *dst, uint32_t n){
    a = fl_bbt_remap(a);
    uint8_t st = fl_nand_load(a>>11);
    /* A page load that never finished is not a read: the cache still holds whatever the previous page left there. Mark it
     * through the flag every caller already checks (sticky per span; 0x01 = OIP still set, not a status ECC can produce)
     * and count it. */
    if(st & 0x01u){ g_nand_ecc_uncorrectable = 0x01u; g_nand_ecc_fail_addr = a; }
    else if((st&0x30u)==0x20u){ g_nand_ecc_uncorrectable=st; g_nand_ecc_fail_addr=a; }
    fl_nand_cache(a&0x7FFu, dst, n);
}
static void fl_bbt_load(void){
    if(g_fl_bbt_loaded) return;
    g_fl_bbt_loaded = 1;                                /* set first -> fl_bbt_remap is a no-op (count 0) during the load */
    uint32_t slot; uint8_t m=0;
    for(slot=0; slot<0x7du; slot++){ fl_nand_page(slot*0x400u + 500u, &m, 1); if(m!='U') break; }
    if(slot==0) slot=1;                                 /* stock: no valid slot -> use slot 0 */
    uint8_t blob[0x1f8];                                /* 504 B; (slot-1)*0x400 is 0x400-aligned so +0x1f8 stays in one page */
    fl_nand_page((slot-1)*0x400u, blob, sizeof(blob));
    uint16_t cnt = (uint16_t)(blob[502] | (blob[503]<<8));
    if(cnt>125u) return;                               /* garbage / no BBT -> leave count 0 (no remap) */
    for(uint32_t i=0;i<cnt;i++){
        g_fl_bbt_bad[i] = (uint16_t)(blob[i*2]     | (blob[i*2+1]<<8));
        g_fl_bbt_sub[i] = (uint16_t)(blob[250+i*2] | (blob[251+i*2]<<8));
    }
    g_fl_bbt_count = cnt;
}
/* Board identity. The NAND JEDEC id is the one hardware fact that tells the two supported models apart: the AT-D878UV
 * answers 98/C2 = Toshiba TC58CVG0S3, 1 Gbit; the AT-D878UVII Plus answers 98/EB = Kioxia TC58CVG1S3HRAIJ, 2 Gbit. Stock
 * binds its image to that size: the UVII Plus V4.00 app differs from the D878UV V4.00 app only in NAND/storage constants
 * (128 MB -> 256 MB), and the D878UV app errors at boot on a UVII Plus. The bootloader cannot tell them apart (both report
 * D878UV / V100) and neither can the MCU (same GD32F303, only the silicon revision differs).
 * Latched once on the first NAND access (the boot cal load, already on the bus) so `id` never touches the NAND. */
static uint8_t g_fl_jedec[3];   /* raw 0x9F reply: SPI-NAND = dummy, mfr, dev; 0 = not read yet */
static int     g_fl_jedec_ok = 0;
static void fl_jedec_latch(void)
{
    if (g_fl_jedec_ok) return;
    fl_ensure();
    k_mutex_lock(&g_nand);
    RFB_BRR=FL_CS; fl_out(0x9F);
    g_fl_jedec[0]=fl_in(); g_fl_jedec[1]=fl_in(); g_fl_jedec[2]=fl_in(); RFB_BSRR=FL_CS;
    g_fl_jedec_ok = 1;
    k_mutex_unlock(&g_nand);
}
/* SPI-NAND read of an arbitrary span — splits at 2048-B page boundaries (as stock's chunked read).
 * Used by the cal loaders + `flash nread`. Callers must check g_nand_ecc_uncorrectable before trusting
 * keyslot material (it is sticky across the whole span). */
static void fl_nand_read(uint32_t a, uint8_t *dst, uint32_t n)
{
    fl_ensure();
    fl_jedec_latch();                                   /* board identity, once (self-guarded) */
    k_mutex_lock(&g_nand);                              /* never interleaved with a program / erase */
    fl_bbt_load();                                      /* lazy BBT load (self-guarded; uses fl_nand_page, no recursion) */
    g_nand_ecc_uncorrectable = 0;                       /* clear per span; fl_nand_page sets it stickily on a bad page */
    while(n){
        uint32_t inpage = 0x800u - (a & 0x7FFu);        /* bytes remaining in the current 2048-B page */
        uint32_t chunk = (n < inpage) ? n : inpage;
        fl_nand_page(a, dst, chunk);
        a += chunk; dst += chunk; n -= chunk;
    }
    k_mutex_unlock(&g_nand);
}
/* Probe JEDEC: GD25Q NOR answers mfr 0xC8 in byte0 (no dummy); the Toshiba SPI-NAND on this board
 * emits a dummy (0xFF) then mfr 0x98. Returns 1 for NAND (anything not the 0xC8 NOR), 0 for NOR. */
static int fl_is_nand(void)
{
    fl_ensure();
    k_mutex_lock(&g_nand);
    RFB_BRR=FL_CS; fl_out(0x9F); uint8_t b0=fl_in(); RFB_BSRR=FL_CS;
    k_mutex_unlock(&g_nand);
    return b0 != 0xC8;
}
/* The one NAND dump, for `flash nread` and `flash read` on NAND (one page read: BBT remap, OIP timeout flagged). */
static void fl_nread_dump(uint32_t a, uint32_t n)
{
    if(n>512) n=512;
    /* the one page read: 16 bytes a row through fl_nand_read, which remaps, splits pages and flags. Do not hand-roll
     * a second page read here (it would miss the BBT remap and the OIP-timeout flag). */
    uint8_t row[16]; uint8_t bad = 0;
    for(uint32_t i=0;i<n;i+=16u){
        uint32_t k = (n-i) < 16u ? (n-i) : 16u;
        fl_nand_read(a+i, row, k); bad |= g_nand_ecc_uncorrectable;
        puthex(a+i,8); puts_(": "); for(uint32_t j=0;j<k;j++){ puthex(row[j],2); putc_(' '); } putc_('\n');
    }
    if(bad){ puts_("  Warning: NOT TRUSTWORTHY: status 0x"); puthex(bad,2); puts_(bad & 0x01u ? " (page load timed out)\n" : " (uncorrectable ECC)\n"); }
}
/* this chip's entry in the one part table (nvregion.h): its size and its settings-store region. 0 = a part not
 * identified: refused by the backup and the writer alike. */
static const nv_region_t *fl_region(void){ fl_ensure(); fl_jedec_latch(); return nv_region_of(g_fl_jedec[1], g_fl_jedec[2]); }
/* blocks of 128 KB on this chip, from its JEDEC id (fl_jedec_latch), never assumed: 98/C2 = TC58CVG0S3 1 Gbit (D878UV),
 * 98/EB = TC58CVG1S3 2 Gbit (D878UVII Plus; stock's UVII image moves its size constant 128 -> 256 MB). 0 = a part not
 * identified. From the part table, not a second copy of it. */
static uint32_t fl_nand_blocks(void){
    const nv_region_t *r = fl_region();
    return r ? r->blocks : 0u;
}
/* the MCU's CRC unit (GD32F30x UM ch.9: CRC-32 poly 0x04C11DB7, init 0xFFFFFFFF, one 32-bit word per write, no reflection,
 * no final XOR): the per-chunk check of both backup reads. A software SHA-256 here would sit past the first 256 KB of
 * flash, where the FMC "has a long delay when CPU fetches the instructions out of the range" (UM 2.2): 5.5 ms a page
 * against ~2 ms for the x2 read itself. The host keeps a SHA-256 of the whole image; on the radio the job is "did both
 * reads and the wire carry the same bytes", which a CRC-32 answers for non-adversarial errors. Only the backup and the arm
 * fingerprint use the unit. Clock: RCU_AHBEN bit 6 (CRCEN), set once, masked like every shared RCU write. */
#define CRC_DATA  REG(0x40023000u)
#define CRC_CTL   REG(0x40023008u)
static void fl_crc_reset(void){
    if(!(REG(0x40021014u) & (1u<<6))){ uint32_t pm = mon_irq_save(); REG(0x40021014u) |= (1u<<6); mon_irq_restore(pm); }
    CRC_CTL = 1u;                                         /* RST: DATA back to 0xFFFFFFFF */
}
/* One physical page through the CRC unit (fl_crc_reset first): its load status, and *all = the AND of its words
 * (0xFFFFFFFF = every byte reads erased). w = 64 words of scratch. The backup and the arm fingerprint both read pages
 * this way: one implementation. The caller holds g_nand (the page stays in the chip's cache for a second stream). */
static uint8_t fl_crc_page(uint32_t page, uint32_t *w, uint32_t *all){
    const uint8_t st = fl_nand_load(page);
    uint32_t a = 0xFFFFFFFFu;
    fl_nand_cache_open(0);                                /* one 3Bh stream for the whole page */
    for(uint32_t col = 0; col < 0x800u; col += 256u){
        fl_nand_cache_more((uint8_t *)w, 256u);
        for(uint32_t i = 0; i < 64u; i++){ CRC_DATA = w[i]; a &= w[i]; }
    }
    fl_nand_cache_close();
    *all = a;
    return st;
}
/* base64 (RFC 4648) of a page, streamed: the backup's data lines, a third fewer characters than hex, still plain text the
 * console and mon_client carry unchanged. carry holds 0-2 bytes between calls; fl_b64_flush ends the page with its padding. */
static const char FL_B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static void fl_b64(const uint8_t *p, uint32_t n, uint8_t *carry, uint32_t *nc){
    for(uint32_t i = 0; i < n; i++){
        carry[(*nc)++] = p[i];
        if(*nc == 3u){
            uint32_t v = ((uint32_t)carry[0] << 16) | ((uint32_t)carry[1] << 8) | carry[2];
            putc_(FL_B64[(v >> 18) & 63u]); putc_(FL_B64[(v >> 12) & 63u]); putc_(FL_B64[(v >> 6) & 63u]); putc_(FL_B64[v & 63u]);
            *nc = 0u;
        }
    }
}
static void fl_b64_flush(uint8_t *carry, uint32_t nc){
    if(!nc) return;
    uint32_t v = ((uint32_t)carry[0] << 16) | (nc > 1u ? ((uint32_t)carry[1] << 8) : 0u);
    putc_(FL_B64[(v >> 18) & 63u]); putc_(FL_B64[(v >> 12) & 63u]);
    putc_(nc > 1u ? FL_B64[(v >> 6) & 63u] : '='); putc_('=');
}
/* The NAND backup read: the whole chip is backed up before anything writes it. Reads every physical page of blocks
 * [first, first+n): no bad-block remap (the image is the chip as it is, so a restore can put it back block for block), the
 * 2048-B main area of each page (stock's NAND driver splits every read and write at 0x800 and never addresses the spare
 * area). Read-only: the firmware's writer (fl_nand_prog_page / fl_nand_erase_block, below) is refused everywhere outside
 * the settings-store region and on an un-armed radio. Each page is one 3Bh cache stream (x2, stock's).
 *   emit=1  `flash backup`: each page that is not erased-and-clean prints  P <page> <status> <2732 base64 chars>
 *   emit=0  `flash bkhash`: the SAME read, checked only — the second, independent read the host compares
 * Every block ends  B <block> <data pages in it>  (liveness, and a count a dropped P line cannot pass);
 * the span ends  NBEND ... crc=<the CRC unit's CRC-32 over every page's 2048 B, in order, erased pages included>.
 * A page is "erased" only if all 2048 B read 0xFF AND its load status is 0 — anything else is sent, so a page whose
 * ECC corrected or failed is never silently filled in as blank. All numbers hex (R-M5). Host side: the `nandbackup`
 * recipe, which rebuilds the image, checks it against both CRCs and the per-block counts, and retries a chunk.
 * ~2-3 ms a page. */
static void fl_backup(uint32_t first, uint32_t n, int emit)
{
    uint32_t total = fl_nand_blocks();
    if(!total){ puts_("flash backup: NAND id "); puthex(g_fl_jedec[1],2); puthex(g_fl_jedec[2],2);
                puts_(" is not a part this firmware knows the size of — refusing to guess\n"); return; }
    if(n == 0u || first >= total || n > total - first){ puts_("flash backup: blocks outside the chip (this one has 0x"); puthex(total,3); puts_(")\n"); return; }
    uint32_t w[64];                                       /* 256 B, word-aligned for the CRC unit */
    uint8_t *b = (uint8_t *)w;
    uint32_t data = 0, ecc1 = 0, ecc2 = 0, oip = 0, t0 = g_boot_ms;
    fl_crc_reset();
    puts_("NANDBK v2 jedec="); puthex(g_fl_jedec[1],2); puthex(g_fl_jedec[2],2); puts_(" blocks="); puthex(total,3);
    puts_(" first="); puthex(first,3); puts_(" n="); puthex(n,3); puts_(emit ? " mode=data\n" : " mode=hash\n");
    for(uint32_t blk = first; blk < first + n; blk++){
        uint32_t bdata = 0;
        for(uint32_t pg = 0; pg < 64u; pg++){
            uint32_t page = blk * 64u + pg;
            uint32_t all;
            k_mutex_lock(&g_nand);                        /* the load, the CRC stream and the data stream as one */
            const uint8_t st = fl_crc_page(page, w, &all);
            if(st & 0x01u) oip++; else if((st & 0x30u) == 0x20u) ecc2++; else if(st & 0x30u) ecc1++;
            if(!(all == 0xFFFFFFFFu && st == 0u)){
                data++; bdata++;
                if(emit){                                 /* the cache still holds this page: stream it again, as base64 */
                    uint8_t carry[3]; uint32_t nc = 0;
                    puts_("P "); puthex(page,5); putc_(' '); puthex(st,2); putc_(' ');
                    fl_nand_cache_open(0);
                    for(uint32_t col = 0; col < 0x800u; col += sizeof w){ fl_nand_cache_more(b, sizeof w); fl_b64(b, sizeof w, carry, &nc); }
                    fl_nand_cache_close();
                    fl_b64_flush(carry, nc);
                    putc_('\n');
                }
            }
            k_mutex_unlock(&g_nand);
            console_loop_alive();
        }
        puts_("B "); puthex(blk,3); putc_(' '); puthex(bdata,2); putc_('\n');
    }
    uint32_t crc = CRC_DATA;
    puts_("NBEND first="); puthex(first,3); puts_(" n="); puthex(n,3); puts_(" data="); puthex(data,5);
    puts_(" ecc1="); puthex(ecc1,5); puts_(" ecc2="); puthex(ecc2,5); puts_(" oip="); puthex(oip,5);
    puts_(" ms="); puthex(g_boot_ms - t0,8); puts_(" crc="); puthex(crc,8); putc_('\n');
}
/* ===================== The NAND writer: the one program / erase chokepoint =====================
 * What: fl_nand_prog_page() programs one physical page, once; fl_nand_erase_block() erases one physical block. Nothing
 * else in the firmware may send a NAND write opcode. nandwritecheck proves it, and that 0x2A (Protect Execute: permanent,
 * datasheet 4.11) is sent nowhere and feature B0 (ECC / protect / bad-block-inhibit) is never written.
 * Where: only inside this chip's settings-store region (nvregion.h: D878UV blocks 1020..1023, UVII Plus 1788..1791) and
 * only on an armed radio (the arm record below: a verified backup of this chip exists; every radio's stock NAND is backed
 * up before anything writes it). Anything else is refused before a byte reaches the bus, counted, and captured as E-0403.
 * How: stock's sequence (D878 and UVII alike):
 *   program: 06 Write Enable; 02 col_hi col_lo <data> (Program Load clears the page buffer to FF, so the rest of the page
 *            programs as FF — datasheet 4.4); 10 <row: 3 bytes>; poll 0F C0 until OIP clears; bit 3 = P_FAIL.
 *   erase:   06; D8 <row of page 0>; poll; bit 2 = E_FAIL.
 *   The UVII's 2 Gbit row is 17 bits: the 3-byte row carries bit 16 (stock sets it in the first row byte).
 * The block lock is this firmware's, not stock's (a deliberate difference). Stock unlocks every block once at boot and never
 * locks again, so under stock the cal is writable for as long as the radio is on. This chip powers up all locked (A0
 * BL2..0 = 111), and the lock fractions only cover upper parts of the chip, so no setting protects the cal while leaving
 * the store open (datasheet 4.10, table 16). Therefore: unlocked only inside one operation here, relocked (and read back)
 * before returning. A program / erase on a locked block fails P_FAIL / E_FAIL (provoked on hardware).
 * Physical addresses only (no stock-BBT remap): a store block listed bad is never used (nvstore.h's isbad). */
static uint32_t g_nv_refused = 0, g_nv_pfail = 0, g_nv_efail = 0, g_nv_tmo = 0, g_nv_relock = 0, g_nv_progs = 0, g_nv_erases = 0;
static int nvk_armed(void);                               /* the arm record, below */
static int fl_nand_write_ok(uint32_t block, int prog){
    const nv_region_t *r = fl_region();
    if(nv_block_allowed(r, block) && nvk_armed()) return 1;
    g_nv_refused++;
    fault_note(E_NAND_WRITE, (uint8_t)(prog ? 0xF0 : 0xF1), (uint8_t)block, (uint8_t)(block >> 8));
    return 0;
}
static uint8_t fl_nand_feature_get(uint8_t a){
    RFB_BRR = FL_CS; fl_out(0x0F); fl_out(a); const uint8_t v = fl_in(); RFB_BSRR = FL_CS;
    return v;
}
/* the ONLY Set Feature this firmware sends: register A0 (block lock). Never B0. */
static void fl_nand_lock_set(uint8_t v){
    RFB_BRR = FL_CS; fl_out(0x1F); fl_out(0xA0); fl_out(v); RFB_BSRR = FL_CS;
}
static uint8_t fl_nand_busy_wait(void){                   /* the status the operation ended on; 0x01 = it never ended */
    for(uint32_t t = 0; t < 400000u; t++){ const uint8_t st = fl_nand_feature_get(0xC0); if(!(st & 0x01u)) return st; }
    g_nv_tmo++;
    return 0x01u;
}
static uint8_t fl_nand_unlock(void){
    const uint8_t a0 = fl_nand_feature_get(0xA0);
    fl_nand_lock_set((uint8_t)(a0 & 0x83u));                          /* clear BL2..0: stock's unlock mask */
    return a0;
}
static void fl_nand_relock(uint8_t a0){
    fl_nand_lock_set((uint8_t)((a0 & 0x83u) | 0x38u));               /* every block locked again: the power-up state */
    if((fl_nand_feature_get(0xA0) & 0x38u) != 0x38u){ g_nv_relock++; fault_note(E_NAND_WRITE, 0x38, 0, 0); }
}
/* the writer's one caller is the settings store's nv_io binding (below, nvs_*). */
/* program physical page `page` (0..63) of `block`: src[0..n) at column 0, the rest FF. 1 = the chip reported success. */
static int fl_nand_prog_page(uint32_t block, uint32_t page, const uint8_t *src, uint32_t n){
    if(!fl_nand_write_ok(block, 1)) return 0;
    if(page >= 64u || n > 0x800u) return 0;
    const uint32_t row = block * 64u + page;
    k_mutex_lock(&g_nand);
    const uint8_t a0 = fl_nand_unlock();
    RFB_BRR = FL_CS; fl_out(0x06); RFB_BSRR = FL_CS;                          /* Write Enable */
    RFB_BRR = FL_CS; fl_out(0x02); fl_out(0x00); fl_out(0x00);               /* Program Load, column 0 */
    for(uint32_t i = 0; i < n; i++) fl_out(src[i]);
    RFB_BSRR = FL_CS;
    RFB_BRR = FL_CS;
    fl_out(0x10);
    fl_out((uint8_t)(row >> 16)); fl_out((uint8_t)(row >> 8)); fl_out((uint8_t)row);
    RFB_BSRR = FL_CS;                                                        /* Program Execute */
    const uint8_t st = fl_nand_busy_wait();
    fl_nand_relock(a0);
    k_mutex_unlock(&g_nand);
    g_nv_progs++;
    if(st & 0x01u){ fault_note(E_NAND_WRITE, 0x01, (uint8_t)block, (uint8_t)page); return 0; }
    if(st & 0x08u){ g_nv_pfail++; fault_note(E_NAND_WRITE, 0x08, (uint8_t)block, (uint8_t)page); return 0; }
    return 1;
}
static int fl_nand_erase_block(uint32_t block){
    if(!fl_nand_write_ok(block, 0)) return 0;
    const uint32_t row = block * 64u;
    k_mutex_lock(&g_nand);
    const uint8_t a0 = fl_nand_unlock();
    RFB_BRR = FL_CS; fl_out(0x06); RFB_BSRR = FL_CS;
    RFB_BRR = FL_CS; fl_out(0xD8); fl_out((uint8_t)(row >> 16)); fl_out((uint8_t)(row >> 8)); fl_out((uint8_t)row); RFB_BSRR = FL_CS;
    const uint8_t st = fl_nand_busy_wait();
    fl_nand_relock(a0);
    k_mutex_unlock(&g_nand);
    g_nv_erases++;
    if(st & 0x01u){ fault_note(E_NAND_WRITE, 0x01, (uint8_t)block, 0xFF); return 0; }
    if(st & 0x04u){ g_nv_efail++; fault_note(E_NAND_WRITE, 0x04, (uint8_t)block, (uint8_t)(block >> 8)); return 0; }
    return 1;
}
/* read n bytes at column `col` of physical page `page` of `block` (no BBT remap): the load status */
static uint8_t fl_nand_read_phys(uint32_t block, uint32_t page, uint32_t col, uint8_t *dst, uint32_t n){
    k_mutex_lock(&g_nand);
    const uint8_t st = fl_nand_load(block * 64u + page);
    fl_nand_cache(col, dst, n);
    k_mutex_unlock(&g_nand);
    return st;
}

/* ===================== The arm record: internal flash page NVK_ADDR =====================
 * The NAND writer is refused until this record says a verified whole-NAND backup of this radio exists. `nv arm <crc>`
 * writes it, and only when <crc> (the CRC-unit CRC the backup host computed over block 0 (stock's bad-block table) and
 * blocks 376..383 (cal A/B, identity A/B, Cal-2) of the verified image) equals the radio's own CRC of those blocks, read
 * now: the backup is of this chip, as it is. Bound to this MCU's UID and this NAND's JEDEC id, so a record copied to
 * another radio (or a swapped NAND) does not arm it. The `nandbackup` recipe sends it (arm=1).
 * The same record holds the seal key (kek) of the settings store's sealed objects (the root seed's
 * record): all FF = none yet — the first sealed save makes one (nvs_kek). Erasing it (`cfg wipe`, nvk_kek_clear) makes every
 * sealed copy still on the NAND unreadable, old banks included: a crypto-erase. A re-arm keeps it. */
#define NVK_ADDR   0x0807E800u
#define NVK_MAGIC  0x414B564Eu                            /* "NVKA" little-endian */
#define NVK_VER    1u
typedef struct {
    uint32_t magic, ver;
    uint32_t uid[3];                                      /* 0x1FFFF7E4 / E8 / EC — the words `id` prints */
    uint8_t  mfr, dev, _pad[2];                           /* the NAND it was armed for */
    uint32_t fp;                                          /* the fingerprint the backup verified */
    uint8_t  kek[32];                                     /* the seal key; all FF = none (nvs_kek makes one) */
    uint32_t crc;                                         /* dfu_crc32 of everything before it */
} nvk_rec_t;
_Static_assert(sizeof(nvk_rec_t) == 64u, "the arm record is 16 words");
static uint32_t dfu_crc32(const uint8_t *p, uint32_t n);  /* dfu.inc.c (later in the amalgamation) */
static int nvk_rec_ok(const nvk_rec_t *k){
    return k->magic == NVK_MAGIC && k->ver == NVK_VER && dfu_crc32((const uint8_t *)k, 60u) == k->crc;
}
static int nvk_armed(void){
    const nvk_rec_t *k = (const nvk_rec_t *)NVK_ADDR;
    if(!nvk_rec_ok(k)) return 0;
    if(k->uid[0] != REG(0x1FFFF7E4u) || k->uid[1] != REG(0x1FFFF7E8u) || k->uid[2] != REG(0x1FFFF7ECu)) return 0;
    fl_ensure(); fl_jedec_latch();
    return k->mfr == g_fl_jedec[1] && k->dev == g_fl_jedec[2];
}
/* the fingerprint: the CRC unit over every physical page of block 0, then blocks NVK_FP_FIRST..NVK_FP_END-1, in order.
 * Note: nandlib.py FP_FIRST / FP_END mirror these two (the host computes the same CRC from the image); nandwritecheck R6. */
#define NVK_FP_FIRST 376u                                 /* cal A/B 379/380, identity A/B 381/382, Cal-2 383, and 376..378 */
#define NVK_FP_END   384u
static uint32_t nvk_fingerprint(void){
    uint32_t w[64], all;
    fl_crc_reset();
    for(uint32_t blk = 0; blk < NVK_FP_END; blk = blk ? blk + 1u : NVK_FP_FIRST){
        for(uint32_t pg = 0; pg < 64u; pg++){
            k_mutex_lock(&g_nand); (void)fl_crc_page(blk * 64u + pg, w, &all); k_mutex_unlock(&g_nand);
        }
        console_loop_alive();
    }
    return CRC_DATA;
}
/* The one writer of the record (arm, seal key, crypto-erase): its CRC, the IRQ-off page write, the read-back. 1 = it verified.
 * The record is wiped from the caller's stack by the caller (it carries the seal key). */
static int nvk_write(nvk_rec_t *k){
    k->crc = dfu_crc32((const uint8_t *)k, 60u);
    { uint32_t ipm = mon_irq_save(); ramfunc_flash_wrblock(NVK_ADDR, (const uint32_t *)k, 16); mon_irq_restore(ipm); }
    const uint32_t *f = (const uint32_t *)NVK_ADDR, *v = (const uint32_t *)k;
    for(uint32_t i = 0; i < 16u; i++) if(f[i] != v[i]){ fault_note(E_FLASH_WRITE, 0xA4, (uint8_t)i, 0); return 0; }
    return 1;
}
static int nvk_arm(uint32_t want){
    fl_ensure(); fl_jedec_latch();
    if(!fl_region()){ puts_("nv arm: REFUSED unknown NAND\n"); return 0; }
    const uint32_t fp = nvk_fingerprint();
    if(fp != want){
        puts_("nv arm: REFUSED fp="); puthex32(fp); puts_(" backup="); puthex32(want); putc_('\n');   /* not this chip, or it changed */
        return 0;
    }
    nvk_rec_t k; uint8_t *kb = (uint8_t *)&k;
    for(uint32_t i = 0; i < sizeof k; i++) kb[i] = 0xFFu;
    const nvk_rec_t *old = (const nvk_rec_t *)NVK_ADDR;
    if(nvk_rec_ok(old)) for(uint32_t i = 0; i < 32u; i++) k.kek[i] = old->kek[i];   /* keep the seal key */
    k.magic = NVK_MAGIC; k.ver = NVK_VER;
    k.uid[0] = REG(0x1FFFF7E4u); k.uid[1] = REG(0x1FFFF7E8u); k.uid[2] = REG(0x1FFFF7ECu);
    k.mfr = g_fl_jedec[1]; k.dev = g_fl_jedec[2]; k._pad[0] = k._pad[1] = 0; k.fp = fp;
    const int ok = nvk_write(&k);
    aesfh_wipe(&k, sizeof k);
    if(!ok){ puts_("nv arm: record verify FAILED\n"); return 0; }
    puts_("nv arm: ARMED fp="); puthex32(fp); putc_('\n');
    return 1;
}

/* ===================== The settings store on the NAND: nvstore.h bound to the writer above =====================
 * What: every setting the firmware keeps (radio identity (RID), the radio record with the root seed (RC, sealed), the menu
 * prefs (PREFS), the FH band plan (BPS), the selected channel (CH), the 64 memory channels (CHAN0..7) and the channel hop
 * plans) is one object of nvstore.h's append log in this chip's region (nvregion.h). Only the v3 IV lease (V3L, it must
 * never roll back) and the arm / seal-key record above stay in internal flash.
 * How: nv_io's five functions are this chip's physical pages (no stock-BBT remap): read = fl_nand_read_phys; erased = a load
 * that is clean and every byte 0xFF; program / erase = the writer chokepoint (region + arm checked there again); bad = a block
 * stock's BBT lists, or whose page 0 reads 0x00 (a factory-bad block reads 0x00 throughout): never erased, never used.
 * g_nvs_lock serialises the store; the I/O inside takes the leaf lock g_nand.
 * Who: writers and readers are the console thread (the settings save, `cfg`, `chan`, `plan`, pairing's confirm, the knob's
 * debounced slot save) and the boot loads (single-threaded, after USB is up). A save with the radio not armed is refused ONCE
 * here (counted, E-0403 a=0xA7) instead of four refusals at the chokepoint.
 * The objects' own magic/version/CRC validators stay: a store entry is still untrusted input (old codeplug data must never
 * crash the radio), and a length or version that is not this build's reads as absent. */
static uint32_t nv_crc32(const uint8_t *p, uint32_t n){ return dfu_crc32(p, n); }   /* nvstore.h's CRC: the image's one */
#include "nvobj.h"                /* nvstore.h + the object ids (shared with the host tests) */
static k_mutex  g_nvs_lock;
static nv_state g_nvs;
static uint8_t  g_nvs_scanned = 0u, g_nvs_badk = 0u, g_nvs_bad = 0u;   /* badk/bad: per bank, known / bad (this boot) */
static uint32_t g_nvs_putfail = 0u, g_nvs_unarmed = 0u, g_nvs_sealfail = 0u;
static int nvs_read(void *c, uint32_t b, uint32_t p, uint32_t off, uint8_t *dst, uint32_t n){
    (void)c; const nv_region_t *r = fl_region();
    if(!r || b >= r->n || p >= NV_PPB || off + n > NV_PAGE) return 0x20;
    const uint8_t st = fl_nand_read_phys(r->first + b, p, off, dst, n);
    return (st & 0x01u) || (st & 0x30u) == 0x20u;               /* ECCS 01/11 = corrected: clean; 10 = uncorrectable */
}
static int nvs_erased(void *c, uint32_t b, uint32_t p){
    (void)c; const nv_region_t *r = fl_region();
    if(!r || b >= r->n || p >= NV_PPB) return 0;
    uint32_t w[16], and_ = 0xFFFFFFFFu;
    k_mutex_lock(&g_nand);
    const uint8_t st = fl_nand_load((r->first + b) * NV_PPB + p);
    fl_nand_cache_open(0);
    for(uint32_t col = 0; col < NV_PAGE; col += sizeof w){ fl_nand_cache_more((uint8_t *)w, sizeof w); for(uint32_t i = 0; i < 16u; i++) and_ &= w[i]; }
    fl_nand_cache_close();
    k_mutex_unlock(&g_nand);
    return st == 0u && and_ == 0xFFFFFFFFu;
}
static int nvs_program(void *c, uint32_t b, uint32_t p, const uint8_t *src, uint32_t n){
    (void)c; const nv_region_t *r = fl_region();
    return r && b < r->n && fl_nand_prog_page(r->first + b, p, src, n);
}
static int nvs_erase(void *c, uint32_t b){
    (void)c; const nv_region_t *r = fl_region();
    return r && b < r->n && fl_nand_erase_block(r->first + b);
}
static int nvs_isbad(void *c, uint32_t b){
    (void)c; const nv_region_t *r = fl_region();
    if(!r || b >= r->n || b >= 8u) return 1;
    if(g_nvs_badk & (1u << b)) return (g_nvs_bad >> b) & 1u;
    const uint32_t blk = r->first + b;
    int bad = 0;
    k_mutex_lock(&g_nand); fl_bbt_load();
    for(uint32_t i = 0; i < g_fl_bbt_count; i++) if(g_fl_bbt_bad[i] == blk) bad = 1;
    k_mutex_unlock(&g_nand);
    if(!bad){ uint32_t w[16], any = 0; (void)fl_nand_read_phys(blk, 0, 0, (uint8_t *)w, sizeof w); for(uint32_t i = 0; i < 16u; i++) any |= w[i]; bad = !any; }
    g_nvs_badk |= (uint8_t)(1u << b); if(bad) g_nvs_bad |= (uint8_t)(1u << b);
    return bad;
}
static nv_io g_nvs_io = { nvs_read, nvs_erased, nvs_program, nvs_erase, nvs_isbad, 0u, 0 };
static void nvs_ready(void){                                    /* caller holds g_nvs_lock */
    if(g_nvs_scanned) return;
    const nv_region_t *r = fl_region();
    g_nvs_io.nbanks = r ? r->n : 0u;
    nv_scan(&g_nvs_io, &g_nvs);
    g_nvs_scanned = 1u;
}
/* An object: 1 = it is stored with exactly this version and length (anything else is not this build's record: absent). */
static int nvs_get(uint32_t id, uint32_t ver, void *dst, uint32_t n){
    k_mutex_lock(&g_nvs_lock); nvs_ready();
    const int ok = nv_get_exact(&g_nvs_io, &g_nvs, id, ver, (uint8_t *)dst, n);
    k_mutex_unlock(&g_nvs_lock);
    return ok;
}
/* an object the store holds but cannot read now (nvstore.h nv_unreadable): a caller must not rewrite it blind */
static int nvs_unreadable(uint32_t id){
    k_mutex_lock(&g_nvs_lock); nvs_ready();
    const int bad = nv_unreadable(&g_nvs_io, &g_nvs, id);
    k_mutex_unlock(&g_nvs_lock);
    return bad;
}
/* Store an object (n = 0: delete it). 1 = committed and read back, or already stored exactly so (no write). */
static int nvs_put(uint32_t id, uint32_t ver, const void *src, uint32_t n){
    if(!nvk_armed()){ g_nvs_unarmed++; fault_note(E_NAND_WRITE, 0xA7, (uint8_t)id, 0); return 0; }
    k_mutex_lock(&g_nvs_lock); nvs_ready();
    const int ok = nv_put(&g_nvs_io, &g_nvs, id, ver, (const uint8_t *)src, n);
    k_mutex_unlock(&g_nvs_lock);
    if(!ok){ g_nvs_putfail++; fault_note(E_NAND_WRITE, 0xA5, (uint8_t)id, 0); }
    return ok;
}
/* Delete an object. Not stored = nothing to do (1), with no arm check: a wipe of an empty store is not a write. */
static int nvs_del(uint32_t id){
    k_mutex_lock(&g_nvs_lock); nvs_ready();
    const int have = id < NV_NOBJ && g_nvs.active >= 0 && g_nvs.pg[id];
    k_mutex_unlock(&g_nvs_lock);
    return have ? nvs_put(id, 0u, 0, 0u) : 1;
}

/* ---- The seal: the seed is stored encrypted, the key that opens it never on the NAND (nvseal.h) ----
 * The seal key (kek) is this record's; the UID salts the keys. A save draws a fresh 16-byte nonce from the pairing scalar's
 * generator (a failed health test refuses the save, E-0601). No kek (never made, or crypto-erased) = the object reads as
 * absent: the radio has no seed and is re-paired. */
#include "nvseal.h"
static int nvs_kek(uint8_t kek[32], int make){
    const nvk_rec_t *k = (const nvk_rec_t *)NVK_ADDR;
    if(!nvk_armed()) return 0;
    uint8_t all = 0xFFu;
    for(uint32_t i = 0; i < 32u; i++){ kek[i] = k->kek[i]; all &= k->kek[i]; }
    if(all != 0xFFu) return 1;
    if(!make) return 0;
    nvk_rec_t n = *k; int ok = gen_scalar32(n.kek) && nvk_write(&n);
    for(uint32_t i = 0; i < 32u; i++) kek[i] = n.kek[i];
    aesfh_wipe(&n, sizeof n);
    return ok;
}
/* `cfg wipe`: forget the seal key — every sealed copy on the NAND, in every bank, becomes unreadable. 1 = none is left. */
static int nvk_kek_clear(void){
    const nvk_rec_t *k = (const nvk_rec_t *)NVK_ADDR;
    if(!nvk_rec_ok(k)) return 1;                                /* no record: no key */
    uint8_t all = 0xFFu; for(uint32_t i = 0; i < 32u; i++) all &= k->kek[i];
    if(all == 0xFFu) return 1;                                  /* none to forget: no page write */
    nvk_rec_t n = *k; for(uint32_t i = 0; i < 32u; i++) n.kek[i] = 0xFFu;
    const int ok = nvk_write(&n);
    aesfh_wipe(&n, sizeof n);
    return ok;
}
static void nvs_seal_keys(const uint8_t kek[32], uint8_t k[64]){
    const uint32_t uid[3] = { REG(0x1FFFF7E4u), REG(0x1FFFF7E8u), REG(0x1FFFF7ECu) };
    nvseal_keys(kek, (const uint8_t *)uid, k);
}
static int nvs_put_sealed(uint32_t id, uint32_t ver, const void *src, uint32_t n){
    uint8_t kek[32], k[64], r[32], blob[NVSEAL_MAX + NVSEAL_OVER]; int ok = 0;
    if(n <= NVSEAL_MAX && nvs_kek(kek, 1) && gen_scalar32(r)){
        nvs_seal_keys(kek, k);
        ok = nvseal_wrap(k, id, ver, r, (const uint8_t *)src, n, blob) && nvs_put(id, ver, blob, n + NVSEAL_OVER);
    } else g_nvs_sealfail++;
    aesfh_wipe(kek, sizeof kek); aesfh_wipe(k, sizeof k); aesfh_wipe(r, sizeof r); aesfh_wipe(blob, sizeof blob);
    return ok;
}
static int nvs_get_sealed(uint32_t id, uint32_t ver, void *dst, uint32_t n){
    uint8_t kek[32], k[64], blob[NVSEAL_MAX + NVSEAL_OVER]; int ok = 0;
    if(n <= NVSEAL_MAX && nvs_get(id, ver, blob, n + NVSEAL_OVER)){
        if(nvs_kek(kek, 0)){ nvs_seal_keys(kek, k); ok = nvseal_open(k, id, ver, blob, n, (uint8_t *)dst); }
        if(!ok) g_nvs_sealfail++;                               /* stored, but not openable here: no key, or not ours */
    }
    aesfh_wipe(kek, sizeof kek); aesfh_wipe(k, sizeof k); aesfh_wipe(blob, sizeof blob);
    return ok;
}

/* ---- The internal pages the store replaced, erased once (no migration; they could hold a plaintext seed).
 * Not #defines on purpose: check_flash_map discovers config pages by #define, and these are no longer pages anything uses;
 * its rule proves this list is exactly the retired pages and never the V3L lease (0x0807B000/B800) or NVK_ADDR. One page
 * per call, from the console thread's idle tick, never during a call (an IRQ-off erase is a hole in the relay), and only
 * after boot (k_started). A blank page is skipped by reading it, so a radio pays this once.
 * The six pages below the v3 lease (0x08078000..0x0807AFFF) are inside the app region: a page that starts below the image
 * end (_eflash_image) holds code (the DFU install already erased and rewrote it, so no seed copy is left in it) and is
 * skipped, never erased; one above the image end may still hold an old plaintext seed and is erased. */
static const uint32_t NV_RETIRED_PAGES[] = {
    0x08078000u,   /* CH    the selected channel slot          */
    0x08078800u,   /* RID   name + DMR identity                */
    0x08079000u,   /* RC    bank A: radio record + plaintext seed */
    0x08079800u,   /* PREFS bank A                             */
    0x0807A000u,   /* PREFS bank B                             */
    0x0807A800u,   /* BPS   the FH band plan                   */
    0x0807C000u,   /* RC    bank B                             */
    0x0807C800u, 0x0807D000u, 0x0807D800u, 0x0807E000u,   /* CST the channel store's two 2-page banks */
};
#define NV_RETIRED_N (sizeof NV_RETIRED_PAGES / sizeof NV_RETIRED_PAGES[0])
static uint8_t  g_nv_retired_next = 0u;
static uint32_t g_nv_retired_erased = 0u;
static int radio_rx_call_active(void);                          /* mode_dmr.inc.c (later) */
static void nv_retired_erase_step(void){
    if(!k_started || g_nv_retired_next >= NV_RETIRED_N || g_tx_active || radio_rx_call_active()) return;
    const uint32_t a = NV_RETIRED_PAGES[g_nv_retired_next];
#ifndef NV_FAULT_RETIRED_ERASES_CODE   /* fault injection (R-C3): the erase takes a page of live code; check_flash_map rule 10 must fail */
    if(a < (uint32_t)_eflash_image){ g_nv_retired_next++; return; }   /* below the image end = code: never erased */
#endif
    const uint32_t *p = (const uint32_t *)a; uint32_t all = 0xFFFFFFFFu;
    for(uint32_t i = 0; i < 0x800u / 4u; i++) all &= p[i];
    if(all != 0xFFFFFFFFu){
        { uint32_t ipm = mon_irq_save(); ramfunc_flash_erase1(a); mon_irq_restore(ipm); }
        all = 0xFFFFFFFFu; for(uint32_t i = 0; i < 0x800u / 4u; i++) all &= p[i];
        if(all != 0xFFFFFFFFu){ fault_note(E_FLASH_WRITE, 0xA6, g_nv_retired_next, 0); g_nv_retired_next = (uint8_t)NV_RETIRED_N; return; }
        g_nv_retired_erased++;
    }
    g_nv_retired_next++;
}

/* `nv`: the NAND settings store's status (read-only, key=value: the nandbackup recipe parses `first=` `n=` `armed=`;
 * the second line is the store itself: the active bank, its generation, the next free page, which objects it holds)
 * | `nv arm <crc>` (the nandbackup recipe sends it after a verified image) */
static void cmd_nv(int argc, char *argv[]){
    if(argc > 2 && streq(argv[1], "arm")){
        int ok = 1; const uint32_t want = parse_num(argv[2], &ok);
        if(!ok){ puts_("usage: nv arm <crc, HEX>\n"); return; }
        (void)nvk_arm(want); return;
    }
    const nv_region_t *r = fl_region();
    k_mutex_lock(&g_nand); const uint8_t a0 = fl_nand_feature_get(0xA0); k_mutex_unlock(&g_nand);
    puts_("nv: jedec="); puthex(g_fl_jedec[1], 2); putc_('/'); puthex(g_fl_jedec[2], 2);
    if(!r){ puts_(" unknown part: no store\n"); return; }
    puts_(" blocks="); putdec(r->blocks); puts_(" first="); putdec(r->first); puts_(" n="); putdec(r->n);
    puts_(" armed="); puts_(nvk_armed() ? "1" : "0"); puts_(" lock=0x"); puthex(a0, 2);
    puts_(" progs="); putdec(g_nv_progs); puts_(" erases="); putdec(g_nv_erases); puts_(" refused="); putdec(g_nv_refused);
    puts_(" pfail="); putdec(g_nv_pfail); puts_(" efail="); putdec(g_nv_efail); puts_(" tmo="); putdec(g_nv_tmo);
    puts_(" relockfail="); putdec(g_nv_relock); putc_('\n');
    k_mutex_lock(&g_nvs_lock); nvs_ready();
    uint64_t objs = 0; for(uint32_t i = 0; i < NV_NOBJ; i++) if(g_nvs.pg[i]) objs |= 1ull << i;   /* 36 ids */
    puts_("nv store: bank="); if(g_nvs.active < 0) putc_('-'); else putdec((uint32_t)g_nvs.active); puts_(" gen="); putdec(g_nvs.gen);
    puts_(" next="); putdec(g_nvs.next); puts_(" objects=0x"); puthex((uint32_t)(objs >> 32), 2); puthex((uint32_t)objs, 8); puts_(" dead=0x"); puthex(g_nvs.dead, 2);
    puts_(" torn="); putdec(g_nvs.torn); puts_(" invalid="); putdec(g_nvs.invalid); puts_(" compactions="); putdec(g_nvs.compactions);
    k_mutex_unlock(&g_nvs_lock);
    puts_(" putfail="); putdec(g_nvs_putfail); puts_(" unarmed="); putdec(g_nvs_unarmed); puts_(" sealfail="); putdec(g_nvs_sealfail);
    puts_(" retired-erased="); putdec(g_nv_retired_erased); putc_('/'); putdec(g_nv_retired_next); putc_('/'); putdec(NV_RETIRED_N); putc_('\n');
}

static void cmd_flash(int argc, char *argv[])
{
    fl_ensure();
    char *s = argc>1 ? argv[1] : "id";
    if (streq(s,"id")){
        k_mutex_lock(&g_nand);
        RFB_BRR=FL_CS; fl_out(0x9F);
        uint8_t b0=fl_in(), b1=fl_in(), b2=fl_in(); RFB_BSRR=FL_CS;
        k_mutex_unlock(&g_nand);
        if (b0==0xC8){                                     /* GD25Q NOR: mfr,memtype,cap (no dummy) */
            puts_("JEDEC: mfr="); puthex(b0,2); puts_(" type="); puthex(b1,2); puts_(" cap="); puthex(b2,2);
            puts_("  (GigaDevice GD25Q NOR");
            if (b2>=0x10&&b2<=0x20){ puts_(", 2^"); putdec(b2); puts_(" B)\n"); } else puts_(")\n");
        } else {                                           /* SPI-NAND: 0x9F -> 1 dummy, then mfr, dev */
            puts_("JEDEC: dummy="); puthex(b0,2); puts_(" mfr="); puthex(b1,2); puts_(" dev="); puthex(b2,2);
            puts_(b1!=0x98 ? "  (SPI-NAND? reads via page-load, use `flash nread`)\n"
                : b2==0xEB ? "  (Kioxia TC58CVG1S3, 2 Gbit = D878UVII Plus, 2KB pages -> reads via page-load)\n"
                : b2==0xC2 ? "  (Toshiba TC58CVG0S3, 1 Gbit = D878UV, 2KB pages -> reads via page-load)\n"
                :            "  (Toshiba/Kioxia SPI-NAND, unknown size, 2KB pages -> reads via page-load)\n");
        }
    } else if (streq(s,"read") && argc>3){
        int o1=1,o2=1; uint32_t a=parse_num(argv[2],&o1), n=parse_num(argv[3],&o2);
        if(!o1||!o2){ puts_("usage: flash read <addr> <len>\n"); return; }
        if (fl_is_nand()){                                 /* NAND: no random read -> page-load path */
            fl_nread_dump(a, n);
        } else {                                           /* GD25Q NOR: direct 0x03 random read */
            if(n>256) n=256;
            RFB_BRR=FL_CS; fl_out(0x03); fl_out((uint8_t)(a>>16)); fl_out((uint8_t)(a>>8)); fl_out((uint8_t)a);
            for(uint32_t i=0;i<n;i++){ if((i&15)==0){ if(i)putc_('\n'); puthex(a+i,8); puts_(": "); } puthex(fl_in(),2); putc_(' '); }
            RFB_BSRR=FL_CS; putc_('\n');
        }
    /* The address column is eight digits, not six, in all three dump paths (this one and both branches
     * of `read`). puthex() prints the low `digits` nibbles, so a 6-digit label silently drops the top
     * nibble of any address over 0x00FFFFFF, and the NAND cal banks live at 0x02F60000 / 0x02F80000; a
     * host parser keying on a truncated column would reassemble the wrong span or reject a good read. */
    } else if (streq(s,"nread") && argc>3){
        /* SPI-NAND (Toshiba mfr 0x98, 2048B pages): 0x13 row(page)->cache, poll OIP, 0x03 col+dummy->data.
         * Stock's cal-read path. Linear byte addr -> page=addr/2048, col=addr%2048. */
        int o1=1,o2=1; uint32_t a=parse_num(argv[2],&o1), n=parse_num(argv[3],&o2);
        if(!o1||!o2){ puts_("usage: flash nread <addr> <len>\n"); return; }
        fl_nread_dump(a, n);   /* the one NAND dump (`flash read` on NAND comes here too) */
        puts_("  oip-timeouts since boot="); putdec(g_nand_oip_timeouts); putc_('\n');
    } else if ((streq(s,"backup") || streq(s,"bkhash")) && argc>3){
        /* the whole-chip backup read, a chunk of blocks at a time (the `nandbackup` recipe drives it) */
        int o1=1,o2=1; uint32_t b0=parse_num(argv[2],&o1), nb=parse_num(argv[3],&o2);
        if(!o1||!o2){ puts_("usage: flash backup|bkhash <first block> <blocks>  (HEX)\n"); return; }
        fl_backup(b0, nb, streq(s,"backup"));
    } else puts_("usage: flash id | read <addr> <len> | nread <addr> <len> (NAND) | backup|bkhash <block> <n> (NAND, HEX)\n");
}

