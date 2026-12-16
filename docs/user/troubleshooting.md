# Troubleshooting

This page helps you find out what is wrong with a CICADA radio: where it records faults, what every fault code and message
means, the common symptoms and their causes, and how to recover a radio through its bootloader.

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Read the [disclaimer](../../DISCLAIMER.md) and
> [legal and safety](../legal-and-safety.md) first.

## Where the radio tells you

- **On the main screen.** A fault since start-up puts an amber warning triangle in the status bar, and the latest fault's
  code in an amber chip on the activity line (`E-0302 x3`: that code, three times) while it is pending. Messages appear
  on the same line for a few seconds.
- **System > About > Faults** shows the count and the latest code; **Fault Log** lists them with their time since
  start-up, newest first.

  <img src="../../assets/screens/about_faultlog.png" width="320" alt="The fault log: code, details, time since start-up">

- **System > About > Boot Errors** shows the record of the last start-up, kept across restarts. To watch every boot step
  as it happens, hold **GREEN** while you switch the radio on.

  <img src="../../assets/screens/about_bootlog.png" width="320" alt="The retained boot log"> <img src="../../assets/screens/bootlog.png" width="320" alt="The boot log shown while starting with GREEN held">

- **On the console** (`firmware/tools/monitor_console.py /dev/ttyACM0`): `fault` lists every fault this session,
  `fault list` prints the whole table of codes below, `fault clear` clears them, and `id` prints the build and a fault
  summary.

## Fault codes

A code is `E-` and four hexadecimal digits: the first two name the part of the radio, the last two the fault. Codes never
change meaning.

| Code | Meaning | What to do |
|---|---|---|
| E-0101 | An audio codec write was rejected by the baseband. | Note it; restart if the audio is wrong. |
| E-0102 | An audio codec write got no reply after retries. | As E-0101. |
| E-0201 | The baseband rejected a setting. | Restart if the radio misbehaves. |
| E-0202 | The baseband did not report a loaded, running firmware at start-up. | Switch the radio off and on. |
| E-0203 | A baseband reply was not a valid frame. | Restart if it repeats. |
| E-0204 | The baseband is restarting over and over ("SCT DIED", "SCT FAILED - POWER CYCLE"). | **Switch the radio off and on** with the power knob; a software restart is not enough. |
| E-0301 | The RF chip did not identify itself correctly. | Switch off and on. If it stays, check **About > RFIC** (`1846 OK` is normal). |
| E-0302 | The RF chip's synthesiser reported unlocked. | Occasional ones are retried automatically. If constant, note the frequency. |
| E-0303 | A retune never reached lock, even after a retry; that channel may be deaf. | Check the frequency is inside the radio's bands. |
| E-0304 | An RF chip write did not read back. | Restart. |
| E-0305 | The radio keyed while the synthesiser was unlocked: that over went out as nothing. | Key again; report it if it repeats. |
| E-0306 | Transmit refused: the frequency is outside this radio's permitted transmit band. | Use a frequency the radio may transmit on. |
| E-0307 | Transmit refused: the battery is below 6.01 V, as stock refuses. | Charge or change the battery. |
| E-0308 | Transmit refused: the power knob is at OFF and the radio is shutting down. | |
| E-0401 | An internal flash write did not verify. | Restart; if a pairing showed "NOT saved", pair again. |
| E-0402 | A NAND record failed its error check (the factory record is not trusted). | Note it; the radio uses safe defaults. |
| E-0403 | A NAND write was refused or failed: the settings store did not change. | Usually the settings store is **not armed** yet: see [installing](installing.md), step 6. |
| E-0501 | Transmit safety: the transmitter was on for 5 minutes and was **forced off**. | Expected if PTT was held that long; otherwise a stuck key. See [legal and safety](../legal-and-safety.md#the-transmitters-runaway-interlock). |
| E-0601 | The random-number health test failed when a transmit key was drawn. | Restart; report it if it repeats. |
| E-0602 | The key-stream position could not be saved, so a restart might reuse key stream. Encrypted transmit is refused (`NO KEY: IV LEASE`). | Restart; if it repeats, pair again. |
| E-0701 | A clock write did not complete; the clock may not have been set. | Set the clock again ([time sync](time-sync.md)). |
| E-0801 | A start-up step failed. | **About > Boot Errors** says which. |
| E-0901 | The radio gave up applying a setting the hardware kept refusing. | Restart. |
| E-0A01 | The hop schedule found no channel in its hop set, because the hop plan changed at that instant; the radio stayed on its channel for that moment. A firmware defect. | Nothing to do: the next moment hops normally. Report it. |

## Messages

| Message | Meaning |
|---|---|
| `NO KEY: PAIR FIRST` | Encrypted transmit refused: the radio is not paired. [Pair](pairing.md) it. |
| `NO KEY: CLOCK NOT SET` | Encrypted transmit refused: the clock reads before the firmware's build date. [Set it](time-sync.md). |
| `NO KEY: IV LEASE` | Encrypted transmit refused: see E-0602. |
| `Channel busy` | You pressed PTT while a call was coming in. With **Busy Hold** on, the radio keys once the call ends, if you are still holding PTT. |
| `BUSY - AFTER THE CALL` | Reset or wipe refused during a call. Try again when it ends. |
| `SAVE AFTER CALL` | A setting will be saved when the call ends. |
| `SAVE FAILED`, `CHANNEL NOT SAVED`, `PAIR SAVE FAILED`, `PLAN NOT SAVED` | A NAND write failed: see E-0403. |
| `FREQ NOT ALLOWED`, `TX FREQ NOT ALLOWED`, `CHANNEL NOT ALLOWED` | The frequency is outside what this radio may transmit on. |
| `FREQ NO LOCK` | The radio could not tune that frequency. |
| `LAST CHANNEL` | The last channel cannot be deleted. |
| `CHANNELS FULL` | All 64 channel slots are in use. |
| `PLAN: MASTER ONLY` | Only the plan master may edit the hop plan ([hopping](hopping.md#mastership)). |
| `FH PLAN MISMATCH` | The other radio's hop plan differs from this one's. Compare **Plan ID** on both, then **Send to Net** from the master. |
| `AUTO PWR HELD: CLOCKS DIFFER` | Auto Power is not raising the power, because the missing replies come from the clocks disagreeing, not from range. Fix the time first. |
| `LOW BATTERY - CHARGE` | The battery is below 6.01 V. The radio will not transmit. |
| `PA FORCED OFF` | See E-0501. |
| `PEER SHARES OUR INDEX` | Another radio is using this radio's half of the key space (for example after a manual seed). Pair the two radios again. |
| `RADIO CHECK: NOT PAIRED`, `Range test: not paired` | Radio Check needs a paired radio. |
| `RADIO CHECK: DMR ONLY`, `TIME SYNC: DMR ONLY` | These work on DMR channels only. |

## Common problems

| Symptom | Check, in this order |
|---|---|
| **The two radios do not hear each other** | Same channel: same frequency **and** colour code ([channel](menus/channels.md)). Same time slot. Both paired with each other. On a hopping channel: same **Hopping** setting, same **Plan ID**, Time Sync on and both clocks agreeing. Then **Tools > Radio Check**. |
| **Encrypted calls play as noise, or are muted** | The two radios are not paired with each other, are on different channels, or their clocks are far apart. **Garble Mute** mutes rather than playing noise. Pair again if needed. |
| **Hopping worked, then stopped** | Clocks drifted: check **Time & GPS > Source** on the follower (`SYNC ...`, not `NOT SYNCED`). Run **Sync Now**. Check the Plan IDs still match. |
| **Burst hopping sounds broken up** | At close range burst hopping loses about a third of its frames; this is expected. Move the radios apart, lower the power, or use **Slow** ([hopping](hopping.md#what-hopping-costs)). |
| **Pairing fails part-way** | Move the radios 2-3 m apart, check both show the same pairing channel, and try again. A failed pairing changed nothing. |
| **Settings, channels or the pairing are forgotten at every restart** | The settings store is not armed ([installing](installing.md), step 6). Look for E-0403. |
| **Radio Check says `no reply` for a radio that is there** | The request is sent once; ask again. Close radios overload each other's receivers for data: move them apart. |
| **The screens use a blocky font** | The font tables are not loaded. Everything works; see [installing](installing.md), step 7. |
| **The radio transmits by itself** | Another radio asked for a range-test echo (**Range Replies**), or **Tx Power = Auto**, **Plan Advert**, time sync or pairing is sending a short data burst. All of these are normal; keep the radio on a dummy load. |
| **The flash did not seem to take** | Run `id`: the hash must be your build's. If not, flash again ([installing](installing.md)). |

## The console does not answer

The console is CICADA's USB serial port. A busy radio can take several seconds to answer a command. Before you decide it
is dead:

1. Open the console, press Enter, and wait at least half a minute, reading everything that arrives. A radio that has been
   printing to a computer that was not reading can be waiting for the computer to catch up.
2. If anything at all arrives, the firmware is running: try `id`.
3. If nothing arrives, switch the radio off and on. The radio keeps its own record of the last start-up (**About > Boot
   Errors**) and a watchdog restarts the firmware if it locks up.

## Recovering a radio through the bootloader

The bootloader (internal flash below `0x08004000`) is never written by CICADA or its tools, so a radio that will not start
properly can always be flashed again:

1. Switch the radio off.
2. Hold **PTT** and the **top key** and switch it on; let go when the LED flashes red.
3. Flash CICADA again, or the stock firmware, exactly as in [installing](installing.md):
   ```
   python3 firmware/tools/flash_serial.py firmware/monitor/monitor.bin /dev/ttyACM0 --model D878UV --hw V100
   ```

The codeplug and factory calibration are on the NAND chip and are not touched by a flash. Never use a programmer's
mass-erase: it would erase the bootloader, and with it this recovery path.

## Where next

- [FAQ](faq.md)
- [Installing](installing.md)
