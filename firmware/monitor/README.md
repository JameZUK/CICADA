# D868/D878 interactive hardware monitor

A serial REPL we flash to `0x08004000` to **interrogate the radio live** — peek/poke memory and
registers, configure and drive GPIOs, hunt the LED, inspect the clock tree — driven interactively,
with a human reporting what the hardware does (LED lit? display changed? etc.). This is our primary
bring-up tool; it replaces blind blink-and-guess.

## Build & flash
```
make                 # -> monitor.bin   (needs arm-none-eabi-gcc 16+: see docs/developer/building.md)
make flash BENCH=1   # SWD program to 0x08004000; bootloader untouched (BENCH=1: a target that reaches hardware)
make release         # -> release/: the published image + both models' .spi packages + SHA256SUMS
```

## First contact — self-probing UART
We don't yet know which MCU UART the programming connector is wired to, so on boot the monitor
brings up the three likely ports at **115200 8N1** and prints a banner on all of them:

| probe idx | UART | TX | RX |
|---|---|---|---|
| 0 | USART0 | PA9  | PA10 |
| 1 | USART1 | PA2  | PA3  |
| 2 | USART2 | PB10 | PB11 |

Open a serial terminal (115200 8N1) on the radio's port and **press any key**. The monitor locks to
whichever port first receives a byte and runs the REPL there. (USART0 is the bootloader's own port,
so probe 0 is the most likely.)  ~~If nothing appears on any port, rebuild with `EXTRA=-DREMAP0` to try
USART0 on PB6/PB7.~~ ⛔ RETRACTED 2026-10-13 (#316 U8): no current code reads REMAP0 — the define is a no-op — and PB6/PB7 are the AIC3204/RDA bit-bang I2C bus (audio.inc.c g_i2c_scl/sda), so it must not be re-implemented. The console is USB CDC. The locked index is also exposed at `g_active_uart` (read over SWD).

**Never blind:** `g_heartbeat` increments forever and is readable over SWD (ST-Link), so even with a
dead serial link you can confirm the firmware runs and which UART (if any) locked.

## Commands
```
help                 list commands
ping                 -> pong  (liveness)
id                   IDCODE (DBGMCU), flash size (KB), 96-bit UID
rcu                  clock-tree status (decodes SCSS / PLLMF; expect 120 MHz)
md <addr> [n]        memory dump, n words (default 8)
mw <addr> <val>      write word
rb|rh|rw <addr>      read  8|16|32-bit
wb|wh|ww <addr> <v>  write 8|16|32-bit
gpio <P> <pin> o|i|a configure: output-PP | input-pullup | alt-function
s <P> <pin>          drive pin HIGH (auto-configures output)
c <P> <pin>          drive pin LOW
p <P> <pin>          read pin level
ledscan [P]          step every pin high<->low; ENTER advances, q quits.
                     Tell me which pin lights the LED -> that's the LED pin.
hpi pins|rd|wr <b>   low-level SCT GPIOD-HPI probe: dump pins / read / write a byte
hpi cs|wr1|rd1 0|1   drive CS(PD2)/nWR(PD3)/nRD(PD4) manually (reverse the protocol live)
hpi delay <n>        tune the inter-strobe delay
sct <type> <f..>     send one SCT3258 frame (84 A9 61|LEN|TYPE|fields), read reply
sct keyup <cc> <own> <called>   run the 6-step DMR voice-TX keying sequence
sct boot [mode][addr] download the SCT boot loader (blob @0x080784e6) -> SCT runs the
                     protocol; mode 0=raw/1/2/3=framed (one of them = DPMR). Polls 17 01.
rf id                read AT1846S reg 0 (expect 0x1846 — confirms the PB3/4/5 bus)
rf r <reg>           read an AT1846S register
rf w <reg> <val16>   write an AT1846S register
rf freq <kHz>        retune: writes reg 0x29/0x2A = kHz*16 (the hop primitive)
rf delay <n>         tune the 3-wire bit timing
flash id             read the external SPI NOR JEDEC id (GigaDevice GD25Q; PB8/14/15+PA15)
flash read <a> <n>   dump n bytes from the codeplug/calibration flash at address a
rtc                  read the backup-domain RTC seconds counter (+ derived slot)
rtc set <seconds>    set the RTC (e.g. a Unix time)
rtc init             bring up the RTC clock (LSE 32768 Hz, else LSI) + 1 Hz prescaler
adc [ch]             read ADC0 channel (12=battery/PC2, 11=calibrated/PC1, 10=volume/PC0)
hop seed <hex>       set the 32-byte root seed (hex, zero-padded)
hop add <kHz>        append a channel to the hopset (up to 16)
hop slot <n>         set the time slot manually; resets counter
hop slot rtc         set the slot from the RTC  (= rtc_seconds / 30)
hop step             one hop: idx=aesfh_hop_index(seed,slot,ctr,N) -> retune
hop run [count]      free-running auto-hop (counter increments locally)
hop auto [dwell]     TIME-LOCKED hop: channel = f(seed, RTC); two radios lock to the
                     wall clock with no counter exchanged. dwell = sec/channel (def 10)
hop / hop clear      show state / clear the hopset
voice keyup [nonce]  derive the per-PTT session; no arg -> tx_nonce from the ADC CSPRNG
voice rng [n]        show n CSPRNG tx_nonces (ADC VREFINT noise + DWT/RTC, SHA-256 conditioned)
voice health [n]     SP800-90B-style RCT+APT health tests on the raw ADC stream (stuck/degraded)
voice pi             send the DMR PI (Privacy Indicator) header — carries tx_nonce as the 32-bit MI
voice mac            send the per-superframe MAC in a manufacturer-specific LC (DMR_FLC 0x76, FID 0x04)
voice test [sf]      on-device self-test over `sf` superframes (3x 9-byte AMBE each) + DWT cycles
voice enc <hex9>     encrypt one 9-byte AMBE codeword (length-preserving, no inline tag)
voice send <hex9>    ship a 9-byte encrypted frame over the SCT codec-bypass path (TYPE 0x85)
voice dpmr io <v>    set VOCODER_IO_SET (0x50=TX intercept, 0x0c=RX intercept)
voice dpmr cap [n]   capture CHAN_D from the SCT — confirms raw 36B AMBE reaches the host
voice dpmr loop [n]  pass CHAN_D frames back unmodified (proves we're in the modulator path)
voice dpmr tx|rx [n] AES-CTR each 36B/80ms CHAN_D frame (the DPMR encrypted-voice path)
voice dpmr keyup [tx|rx] authoritative DPMR call-setup (from the SetupSCT scripts)
voice dpmr route <m>  WORK_MODE vocoder->host routing: speech(DEBUG_SPEECH_HPI)|mloop|amloop|aloop
voice dpmr report [m] REPORT_FIELD 0x1D (which fields the SCT reports back; default 0x7f)
pair pw a|b <phrase>  start SPAKE2 passphrase pairing (prints our element to exchange)
pair fin <peerHex64>  finish SPAKE2 -> shared 32B root loaded as the hop/voice seed (+SAS)
pair pub | x <hex64>  X25519 public-key pairing (print our pubkey / finish with peer's)
```
`P` = port letter `A`..`G`. Numbers are hex by default (`0x` optional); prefix `d` for decimal.

**Fault-safe:** an `md`/`rw` on an unmapped/illegal address bus-faults — the monitor catches it
(custom HardFault handler + setjmp/longjmp) and returns to the prompt instead of hanging. So you can
explore the address space freely; worst case you see `<recovered from fault>`.

**SCT/HPI (Stage-1):** the `hpi`/`sct` commands bit-bang the GPIOD parallel bus to the SCT3258
baseband (see [the hardware page](../../docs/developer/hardware.md)). The PD2/PD4 strobe roles + reset/ready lines
are still unconfirmed, so use `hpi pins`/`hpi cs`/`hpi wr1`/`hpi rd1`/`hpi rd` to reverse the exact handshake on
the bench first; the strobe timing is runtime-tunable via `hpi delay`. The `sct keyup` frame bytes
are already verified host-side (`make frames`).

### Worked examples
- **Find the LED:** `ledscan` (or `ledscan E` to limit to PE). Watch the radio; press ENTER when it
  lights — the prompt shows the exact `Pxn`.
- **Probe the display/backlight:** `gpio C 13 o` then `s C 13` / `c C 13` and report what changes.
- **Read chip identity:** `id`  → confirms GD32F303 + flash size + UID.
- **Inspect a peripheral:** `md 0x40021000 8` dumps the RCU block.
- **First DMR keyup:** confirm the HPI strobes with `hpi`, then `sct keyup 1 1234567 1234560`.
- **Confirm the RF bus + retune:** `rf id` (expect `0x1846`), then `rf freq 145500` to tune 145.5 MHz
  (bench/dummy-load; no TX is keyed). This is the frequency-hopping retune primitive.
- **Frequency hopping (the full loop):** the `hop` command links the crypto hop derivation
  (`aesfh_hop_index` from `crypto-core`) to the RF retune — `idx = f(seed, slot, counter) mod N`,
  then tune `hopset[idx]`. Two radios with the same seed + slot land on the same channel each step.
  ```
  hop seed 11        # 32-byte root seed (zero-padded; use the real paired/PAKE root in practice)
  hop add 145100 ; hop add 145300 ; hop add 145500 ; hop add 433000
  hop slot 0
  hop run            # cycles channels; press a key to stop
  ```
  With that exact setup the sequence is deterministic (verify on a receiver/analyzer):
  `ctr0→ch2(145500) ctr1→ch1(145300) ctr2→ch2 ctr3→ch2 ctr4→ch0(145100) ctr5→ch2 …`
  (set the band reg once with `rf w 5 <val>` if your hopset crosses bands).
- **Time-locked hopping (RTC-driven):** the channel becomes a pure function of `(seed, clock)`, so
  two radios need no counter exchange — they just share the seed and a synced clock:
  ```
  rtc init ; rtc set 1700000000     # once per radio (or rely on the stock-set RTC)
  hop seed <paired/PAKE root> ; hop add 145100 ; hop add 145300 ; hop add 145500
  hop auto 10                       # retunes every 10 s on the wall-clock boundary
  ```
  Verified on host: two radios with the same seed + clock agree on the channel at every second over
  10000 s. In production the seed is the paired/PAKE root; the clock comes from the RTC (LSE) + GPS.
  *(RTC backup-domain bring-up is bench-unverified — confirm `rtc`/`rtc init` on first hardware.)*
- **AES voice bridge:** operates on the real DMR unit — **9-byte AMBE codewords, 3 per 60 ms
  superframe**. `voice keyup` derives the per-PTT session (same seed+slot as the hopper); `voice test`
  runs encrypt(3×9 B)→MAC(per superframe)→verify→decrypt on the GD32 + DWT cycles vs the 60 ms budget;
  `voice send <hex9>` ships one length-preserving 9-byte frame over codec-bypass (the MAC rides
  in signalling, not the voice slot). `voice pi` sends the **DMR PI-header** at key-up carrying the
  `tx_nonce` as the standard 32-bit Message Indicator (so RX derives the same session) — frame bytes
  verified by `make frames`. Typical key-up: `voice keyup <nonce>` → `voice pi` → stream `voice send`.
  Design: [voice encryption](../../docs/developer/protocols/voice-encryption.md).

## Driving it from the host (`monitor_console.py`)
Stdlib-only (no pyserial). One-shot or interactive:
```
python3 monitor_console.py /dev/ttyUSB0 -c 'id'          # send a command, print reply
python3 monitor_console.py /dev/ttyUSB0 -c 'ledscan E'   # then watch the radio
python3 monitor_console.py /dev/ttyUSB0 --wake           # lock the self-probing UART
python3 monitor_console.py /dev/ttyUSB0                  # interactive console
```
This lets the assistant drive the monitor directly over your serial port and only ask you for the
physical observations (LED/display/etc.).

## Safety
Stage-0 bench tool. It never keys the PA or baseband, but it **will drive any GPIO you ask** — use a
benched unit into a dummy load/attenuator, and keep the `PF3+PTT` serial-recovery path ready. The
bootloader at `0x08000000` is never written, so recovery to stock is always available.

## Roadmap
- **`sct` command (Stage-1): implemented** — bit-bangs the GPIOD HPI (data PD8–PD15, strobes
  PD2/PD4) and builds the `84 A9 61 | LEN | TYPE | fields` frames; `sct keyup` runs the full 6-step
  DMR voice-TX sequence (frame bytes verified by `make frames`). **First hardware task:** confirm the
  PD2/PD4 strobe roles + reset/ready lines with `hpi`, tune `hpi delay`, then validate `sct keyup`.
- Integrate `crypto-core/` into a codec-bypass voice path (TYPE bit7/6) once the HPI handshake is
  proven — that's the Stage-2 AES voice bridge.
- Add `dump <addr> <len>` (xmodem/base64) to exfiltrate calibration / flash regions over serial.
