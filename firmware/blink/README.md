# Stage-0 blink — our first custom image for the D868/D878 (GD32F303)

Minimal, self-contained proof-of-life: bare-metal Cortex-M4F image linked at **`0x08004000`**
(above the Anytone bootloader), which the bootloader launches like any standard Cortex-M app.

## Files
- `gd32f303_app.ld` — linker script (FLASH @0x08004000 / 1008K, RAM @0x20000000 / 96K).
- `startup_gd32f303.c` — vector table (SP, Reset, faults) + `.data`/`.bss` init.
- `system_gd32f303.c` — `SystemInit`: HSE→PLL to 120 MHz, **explicit flash wait states**, FPU on.
- `main.c` — increments `g_heartbeat` forever (debugger-observable) + blinks a placeholder LED pin.
- `Makefile` — `make` → `blink.bin`; `make flash` (SWD); `make probe` (read RDP byte). Both need `BENCH=1`.

## Build & flash
```
make                 # needs arm-none-eabi-gcc 16+
make probe BENCH=1   # Stage-0: openocd reads RDP @0x1FFFF800 (0xA5 = unprotected)
make flash BENCH=1   # program 0x08004000 over ST-Link; bootloader untouched
```

## How we confirm it ran
1. **Primary (no GPIO knowledge needed):** halt over SWD and read `g_heartbeat` — if it’s
   incrementing past `0xC0FFEE00`, our reset/startup/clock path works.
2. **LED-pin scanner (default `main.c`):** we don't know the real LED pin yet (no schematic; can't
   pin it from the stripped stock image). So the firmware **sweeps candidate output pins** — ports
   **PE, PA, PB, PC** (the only ports the stock app meaningfully drives: 43/36/28/14 literal refs),
   all 16 pins each — blinking each three times before advancing. On first hardware contact, watch
   the radio: when its LED blinks, **halt and read `g_scan_port`/`g_scan_pin`** to capture the exact
   (port,pin). Then set `LED_KNOWN` + the two defines in `main.c` for a plain single-pin blink.

## Status of the unknowns (after reversing the stock 868 SystemInit)
- ✅ **Clock config** — `SystemInit` now REPLICATES the stock 868 routine (reversed @0x08004228):
  HSE→PLL, **flash WS=2 + prefetch (confirmed, not zero-wait)**, APB1 /2, PLLMF via the stock
  GD32 encoding, and **`VTOR=0x08004000`** (which our first draft was missing).
- ✅ **HSE crystal frequency — CONFIRMED 12 MHz.** Decoded the stock PLL config: `RCU_CFG0 |=
  0x00210000` ⇒ PLLSEL=HSE + PLLMF field = 8, and on GD32F30x `CFG0_PLLMF(8)` = `RCU_PLL_MUL10`
  (×10). PLL = HSE×10 = 120 MHz ⇒ HSE = 12 MHz (PREDV0 = /1). No longer inferred.
- 🔍 **LED port/pin** — not statically resolvable (no schematic; stripped image). `main.c` now ships
  an empirical **scanner** over candidate ports PE/PA/PB/PC instead of guessing; the real pin gets
  captured on first hardware contact via `g_scan_port`/`g_scan_pin`. `g_heartbeat` is still the
  primary, GPIO-independent proof-of-life.

## Recovery
If a flash goes wrong: the bootloader at `0x08000000` is never written, so `PF3+PTT` power-on →
serial update of an official `.spi` always restores stock. Keep your Stage-0 full-flash backup too.
