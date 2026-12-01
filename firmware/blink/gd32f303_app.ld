/* GD32F303VGT6 — custom application linked ABOVE the 16 KB Anytone bootloader.
 * Flash app base 0x08004000 (bootloader owns 0x08000000..0x08003FFF — never linked here).
 * The bootloader launches us as a standard Cortex-M image: word0 = initial SP, word1 = reset.
 *
 * ★★★★★★★ 2026-08-06 THIS IS A 96 KB PART BINARY, AND SAYS SO. History, because the old comment
 * here claimed the opposite and was load-bearing for a claim that had silently become false:
 *
 *   The script used to cap RAM at 64 KB "so ONE binary boots on the smallest GD32F303V part",
 *   asserting "we use <1 KB RAM + ~41 KB flash, so capping costs nothing". MEASURED 2026-08-06:
 *   .data + .bss = 65,488 B, leaving  _estack - _ebss = 48 BYTES  of stack on such a part —
 *   against a measured worst-case main() path of ~2,072 B. The 64 KB compatibility was already
 *   gone; only the comment still claimed it. (It appeared to work solely because startup relocated
 *   the MSP at runtime into the 32 KB ABOVE this map — i.e. into RAM the linker did not know about,
 *   and only on a part reporting >=1024 KB flash.)
 *
 * So: own it. RAM is the real 96 KB, _estack is the real top, the MSP is correct straight out of
 * the vector table, and the runtime relocation is deleted (see startup_gd32f303.c).
 * ⚠ This binary will NOT run on a 512 KB/64 KB part. Neither did the previous one; the difference
 *   is that this one fails at LINK time instead of scribbling on .bss at run time.
 *
 * ✅ VERIFIED SAFE vs the stock bootloader before changing _estack: jump_to_app @0x08001476 accepts
 *    the app only if (vector[0] & 0x2FFE0000) == 0x20000000, i.e. SP in 0x20000000..0x2001FFFF.
 *    0x20018000 is ACCEPTED (and 0x20020000 is refused, so the check is real, not vacuous). */
ENTRY(Reset_Handler)

MEMORY
{
  FLASH (rx)  : ORIGIN = 0x08004000, LENGTH = 476K   /* app region 0x08004000..0x0807B000 (★ #434 2026-11-09: +12 KB, the six retired settings pages); dfu staging lives at 0x08080000, 20 KB clear of the top */
  RAM   (xrw) : ORIGIN = 0x20000000, LENGTH = 96K    /* GD32F303VG: 96 KB SRAM (datasheet device table: 1024/2048/3072 KB flash -> 96 KB) */
}

_estack = ORIGIN(RAM) + LENGTH(RAM);   /* 0x20018000 — the real top of SRAM, and the initial MSP */

/* ★★★★ PERSISTENT-CONFIG PAGES — 2 KB bank0 pages (check_flash_map.py discovers them all) that must NEVER fall inside the app image.
 *   0x0807B000  v3lease_store.inc.c   (#193 the v3 over counter, A/B — and 0x0807B800; must NEVER roll back, so it never moves)
 *   0x0807C000..0x0807E7FF            RETIRED (#423 S3: RC bank B + the channel store's two banks) — erased once, never written
 *   0x0807E800  flash.inc.c           NVK_ADDR      (#423 the NAND arm record + the seed seal key)
 * ★ #434 (2026-11-09) 0x08078000..0x0807AFFF — the CH, RID, RC bank A, PREFS A/B and BPS pages #423 S3 retired (the settings
 * live in the NAND store now) — are the APP REGION's top 12 KB. They held the PLAINTEXT seed, so flash.inc.c's one-time erase
 * still clears any of them that lie ABOVE the image end (_eflash_image, below) and never one that holds code.
 * They live in the 20 KB gap between the top of the app region and DFU staging (0x08080000).
 *
 * ⛔ THIS ASSERT EXISTS BECAUSE THE INVARIANT WAS ALREADY WRITTEN DOWN — in a comment in
 * radio_id.inc.c — AND WAS SILENTLY VIOLATED ANYWAY. The pages were at 0x0803F000/0x0803F800, chosen
 * when the app was ~158 KB; the app grew to 438 KB and swallowed them, so `dmrid`, `name` and every
 * step of the CHANNEL KNOB erased a 2 KB page of LIVE CODE (bad-access fault on the next call into
 * it, persisting until reflash). A comment is not a guard. Breaking this must fail the BUILD.
 *
 * The addresses are duplicated as C #defines rather than exported symbols so they stay compile-time
 * constants; tools/check_flash_map.py parses BOTH this file and the C, and fails if they disagree,
 * if any page is misaligned or overlapping, or if a page escapes this reserved window.
 * ⛔ 2026-09-06: this comment used to name a host test `flash_map` THAT DID NOT EXIST — for months.
 * The reserve below also said 4K while three pages were already in use, so it bounded nothing. */
_cfg_pages_base = 0x0807B000;
_dfu_stage_base = 0x08080000;
ASSERT(ORIGIN(FLASH) + LENGTH(FLASH) <= _cfg_pages_base,
       "FLASH app region overlaps the persistent-config pages at _cfg_pages_base: shrink the app region, or move the pages — writing them would erase live code")
_cfg_pages_used = 16K;   /* 8 pages x 2 KB from 0x0807B000: the v3 lease A/B, the 5 retired pages above it (RC bank B + the
                          * channel store), NVK_ADDR 0x0807E800 — RAISE THIS when a page is added, and check_flash_map.py proves
                          * the C actually fits inside it. (★ #434: was 28K from 0x08078000; the 6 pages below the lease are app.) */
ASSERT(_cfg_pages_base + _cfg_pages_used <= _dfu_stage_base,
       "persistent-config pages collide with DFU staging at 0x08080000")

/* ★ #448 S2 (2026-11-11) THE FONT WINDOW — the main screen's smoothed font tables (font.inc.c FONT_BASE / FONT_SIZE, loaded by
 * `provision font=1`, drawn from in place). The last 8 x 4 KB bank-1 sectors of the 1 MB part. DFU staging is _dfu_stage_base +
 * at most LENGTH(FLASH) (dfu.inc.c DFU_MAXIMG = the app region) and `dfu recv` erases only the staged span, so a self-flash
 * never reaches it. font.inc.c READS these two symbols (no copy of the numbers); check_flash_map.py rule 11 proves the window is
 * whole 4 KB sectors, clear of the largest staging span and inside the part. */
_font_base = 0x080F8000;
_font_size = 32K;
ASSERT(_dfu_stage_base + LENGTH(FLASH) <= _font_base,
       "DFU staging (up to the app region's length) reaches the font window at _font_base")
ASSERT(_font_base + _font_size <= 0x08100000,
       "the font window runs past the end of the 1 MB flash")

/* Minimum MSP headroom between the end of .bss and the stack top. The MSP carries the pre-kernel
 * boot path (measured worst case ~2,072 B via -fstack-usage) and, once the RTOS is up, exception
 * frames only (<=104 B extended + handler locals) — the deep command trees run on the per-thread
 * PSP stacks in .bss, not here. 8 KB is ~4x the measured need. */
_min_msp_headroom = 8K;

SECTIONS
{
  .isr_vector : { . = ALIGN(4); KEEP(*(.isr_vector)) . = ALIGN(4); } > FLASH

  .text : {
    . = ALIGN(4);
    *(.text.dfu_crit)                       /* ★ dfu-critical code (cmd_dfu + dfu_crc32) pinned FIRST/low.
                                             * ⚠ 2026-08-06 THE ORIGINAL REASON FOR THIS IS OBSOLETE, AND THE CONSTRAINT IS KEPT ANYWAY —
                                             * deliberately, not by oversight. It used to read: "the in-built flasher staging writes to
                                             * 0x08040000+ and overwrites the app's tail, so keep the dfu handler out of the tail". Staging
                                             * moved to the UPPER bank at 0x08080000 on 2026-07-21 (dfu.inc.c DFU_STAGE), which is clear of
                                             * the app region, so `dfu recv` no longer writes over ANY running code.
                                             * Retained because "no longer necessary" is not the same as "verified harmless to remove": the
                                             * pinning costs nothing, and dropping it is a change to the flash layout of the one command that
                                             * rewrites the firmware. To retire it, confirm a full recv+go cycle with the section removed.
                                             * Same status for linking usb_cdc.c before main.c (see the monitor Makefile).
                                             * The install (ramfunc_dfu_install) is in .data.ramfunc (RAM) so it survives the copy regardless. */
    /* ★★ #464 HOT-PATH-BEGIN (operator 2026-11-14 "Pin the hot path low + A/B"). Linked FIRST, so it runs from the first 256 KB,
     * where the GD32F30x fetches instructions with no wait state (UM §2.1/§2.2: "a long delay when CPU fetches the instructions
     * out of the range"). Link order alone used to decide: ~103 KB of code — the whole crypto stack, the RX listen/decrypt loop,
     * control delivery, pairing — sat past 0x08040000. MEASURED on both radios (throwaway `diag flashbench`, 5833fe09/0195e3ea,
     * n=6 per arm): aes256_encrypt_block 450-456 us past the line vs 67.4 us below it (6.7x), hmac_sha256 718 vs 466 us; and the
     * #464 bisect saw the joiner's CONFIRM decode go 8/9 -> 1/5 across a one-commit layout shift. THE ONE LIST: interrupts,
     * scheduler, console I/O, crypto, the TX/RX relay, the SCT/AT1846S drivers, control + pairing, the hop engine.
     * ★ #5 (2026-11-17) THE LIST IS NO LONGER HAND-WRITTEN. The 52 name prefixes above it matched 417 functions and missed 351
     * real-time ones (41 of them past the line: every peripheral ISR — `*(.text.*_Handler)` does not match `EXTI0_IRQHandler` —
     * the pairing curve arithmetic, the per-frame v3 RX helpers, libgcc's divide in the beep ISR). It is now the call-graph
     * CLOSURE of the radio roots, generated by check_hot_flash.py into hot_path.ld (`make hotpath-update`); `hotflashcheck`
     * fails a build whose closure differs from it or lets any of it end past 0x08040000. Found on -L (the monitor links with
     * -L$(BLINK); a link in this directory finds it in place). */
    INCLUDE hot_path.ld
    /* HOT-PATH-END */
    *(.text*) *(.rodata*)
    . = ALIGN(4); _etext = .;
  } > FLASH

  _sidata = LOADADDR(.data);
  .data : {
    . = ALIGN(4); _sdata = .;
    *(.data*)
    . = ALIGN(4); _edata = .;
  } > RAM AT > FLASH
  /* ★ #434 THE END OF THE FLASHED IMAGE (.isr_vector + .text + .rodata + .data's load copy). flash.inc.c's one-time erase of
   * the retired settings pages may only touch a page at/above this address: below it is CODE. */
  _eflash_image = LOADADDR(.data) + SIZEOF(.data);

  .bss : {
    . = ALIGN(4); _sbss = .;
    *(.bss*) *(COMMON)
    . = ALIGN(4); _ebss = .;
  } > RAM

  /* ★★★★★ 2026-08-30 .noinit — RAM THAT SURVIVES A RESET.
   *
   * WHY IT EXISTS: the fault ring lives in .bss, so a reset destroys it. On 2026-08-30 the radios
   * soft-reset after a PTT lockup and every record of what led to it was gone before anyone could
   * look — leaving the operator reading error codes off the LCD to me. A log is only useful if it
   * outlives the failure it is describing.
   *
   * PLACEMENT IS THE WHOLE TRICK, and it is exact: startup zeroes .bss from _sbss to _ebss, then
   * PAINTS free RAM from _end upward for the stack high-water mark. Sitting between _ebss and _end
   * escapes both. Move this section either side of that gap and the log is silently destroyed by
   * one or the other — which would look exactly like "nothing was logged".
   *
   * NOLOAD: no flash cost and no initialiser. Contents after a POWER-ON are undefined by design,
   * which is why the log carries a magic word and validates itself rather than trusting the RAM. */
  .noinit (NOLOAD) : {
    . = ALIGN(8);
    _snoinit = .;
    *(.noinit*)
    . = ALIGN(8);
    _enoinit = .;
  } > RAM

  . = ALIGN(8);
  _end = .;
}

/* ★★★★★★★ 2026-08-06 THE GUARD THAT WAS MISSING. Before this line, .bss growth ate the stack
 * SILENTLY — there was no build-time signal at all, and the only symptom was intermittent
 * corruption of whatever sat at the top of .bss. This is the whole fix for the *silent* half:
 * if RAM ever gets tight again, the build FAILS here instead of shipping.
 * ⚠ If this ever trips, do NOT just lower the number — shrink .bss (the capture tapes and
 *   per-thread stacks are the large objects) or move buffers out of RAM. */
ASSERT(_estack - _end >= _min_msp_headroom,
       "MSP headroom exhausted: .bss has grown to within _min_msp_headroom of the stack top. Shrink .bss (see gd32f303_app.ld).")
