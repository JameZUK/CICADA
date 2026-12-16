# Tool & test manifest — every live tool, generated from its own docstring

⚠ **GENERATED — do not hand-edit.** `make toolmanifest` regenerates; `toolmanifestcheck`
gates freshness on every build. The source of truth is each file's docstring.

**Every new tool and test is documented here.**
In practice that means: give it a docstring whose first line says what it is for. The
manifest then writes itself, and the gate refuses a tool that has none.

## Build gates (94)

| file | purpose |
|---|---|
| `check_ack_budget.py` | check_ack_budget — ONE SCT ack-wait budget, and it must be stock's. |
| `check_ack_codes.py` | check_ack_codes — gate: the FIRMWARE's benign-ACK set must match the SHARED legend. |
| `check_analog_stock.py` | check_analog_stock — the analog FM over and the analog receive state follow stock D878, and so does the DMR TX slot. |
| `check_arg_notation.py` | check_arg_notation — HEX vs DECIMAL: every monitor argument must be unambiguous (R-M5). |
| `check_armed_honest.py` | check_armed_honest — g_mode_armed must never outlive the SCT state it claims. |
| `check_audio_route_order.py` | check_audio_route_order.py — SELECT THE SPEAKER'S SOURCE BEFORE UN-GATING THE AMP. |
| `check_band_class.py` | check_band_class.py — do our AT1846S sub-band spur tables match the D878's? |
| `check_bandplan.py` | check_bandplan — the band plan matches the PA calibration, no hop crosses bands blind, the hop set changes under g_bus. |
| `check_bandplan_wire.py` | check_bandplan_wire — pin the band-plan wire constants and deserialiser against their test copy. |
| `check_boot_order.py` | check_boot_order — nothing that can WAIT ON A DEVICE may run before USB comes up. |
| `check_boot_screen.py` | check_boot_screen — the MENU-held boot-log escape hatch must keep working. |
| `check_build_stamp.py` | check_build_stamp — the build stamp must be a BUILD INPUT, and `all` must be the default goal. |
| `check_burst_route.py` | check_burst_route — every CHAN_D-parking reader counts the SCT ready-for-next (0x43); the control stash is fed ONLY from lc77_note (0x77), n |
| `check_call_actions.py` | check_call_actions — every action bit the call FSM can return must actually be performed. |
| `check_callopen.py` | Fail the build if the DMR call-open burst group drifts from STOCK's documented sequence. |
| `check_capture_tables.py` | check_capture_tables.py — EVERY VERBATIM-REPLAY TABLE MUST ANNOUNCE ITSELF. |
| `check_codec_route.py` | check_codec_route — every g_codec_route entry must be a KNOWN AIC3204 register, and it stays OFF. |
| `check_control_map.py` | check_control_map — the front-panel pins we USE must match the ones STOCK uses. |
| `check_counter_readers.py` | check_counter_readers — every counter the firmware increments must have a firmware READER. |
| `check_ct_types.py` | Gate that every AESFH_CT_* control-message type is distinct — they select the per-type subkey. |
| `check_ctl_keyers.py` | check_ctl_keyers — WHO may key a control burst: a ratchet on the units that call the send entry points. |
| `check_dangling_decls.py` | check_dangling_decls — a forward declaration with no definition is dead source the compiler cannot see. |
| `check_data_burst.py` | check_data_burst — gate the DMR burst table against the D878 image itself (FrameProperty + DataLength + the preamble). |
| `check_dmr_entry.py` | check_dmr_entry — the dmr_rx_enter table vs STOCK'S OWN CAPTURED DMR CHANNEL ENTRY. |
| `check_doc_links.py` | check_doc_links — every relative link, image and #anchor in the published documentation resolves. |
| `check_drain_mask.py` | check_drain_mask — sct_wait_drain() returns a BITMASK; it may not be tested as a boolean. |
| `check_elapsed_ms.py` | check_elapsed_ms — the over-duration accumulator must not drop sub-millisecond time. |
| `check_enc_shadows.py` | check_enc_shadows — AES voice encryption has TWO shadows; writing one and not the other transmits in the clear. |
| `check_enh_sound.py` | check_enh_sound.py — do the monitor's four "Enhance Sound" equaliser profiles match what a REAL D878 sends? |
| `check_fault_codes.py` | check_fault_codes — the traceable fault codes must stay traceable. |
| `check_fh_report.py` | check_fh_report — every line the firmware's FH summary prints must reach the bench run log. |
| `check_fh_timing.py` | check_fh_timing — the cal-free hop's PLL-lock wait must be a DEADLINE, and must fit the guard. |
| `check_field_len.py` | check_field_len — gate SCT field on-wire lengths against the D878 stock table. |
| `check_flash_map.py` | check_flash_map — the persistent-config flash pages must not overlap each other, the app, or DFU staging. |
| `check_gate_fields.py` | check_gate_fields — a gate_slot on a field the shadow cannot model is INERT, and silently so. |
| `check_gpio_rmw.py` | check_gpio_rmw — no read-modify-write of a GPIO output register, and PE5 (the external-PA enable) never in an audio mask. |
| `check_help_retired.py` | Fail the build if cmd_help() advertises a RETIRED command family (`voice dmr`/`voice dpmr`). |
| `check_hop_slot.py` | Gate the FH key-slot derivation: the slot must come from the dwell COUNTER, never the observed clock. |
| `check_hot_flash.py` | check_hot_flash — every REAL-TIME function must run from the first 256 KB of flash, where the GD32F30x fetches with no wait. |
| `check_hpl_shadow.py` | check_hpl_shadow — the codec P1/R0x10 (HPL mute/unmute) writers are a FROZEN set, and every |
| `check_identity_reset.py` | check_identity_reset — a per-field `default` must never erase the SHARED identity page. |
| `check_keydown_caps.py` | check_keydown_caps — ONE duration constant, and the 5-min interlock is the ONLY hard limit (R-B2). |
| `check_knob_consumers.py` | check_knob_consumers — every settable knob must actually DO something. |
| `check_literal_comments.py` | check_literal_comments — no firmware string literal may contain a C comment token (`/*`, `*/`, `//`). |
| `check_local_tone.py` | check_local_tone — gate our LOCAL_TONE descriptor against the D878 stock builder. |
| `check_macro_collisions.py` | check_macro_collisions — a file must not include a header that redefines ITS OWN macros. |
| `check_menu_setters.py` | check_menu_setters — every menu control must have an apply case, and the dual-shadow ones must write BOTH. |
| `check_mutant_loops.py` | check_mutant_loops — every Makefile mutant loop must FAIL when a mutant does not compile, never count it as "caught". |
| `check_nand_write.py` | Fail the build if anything but the ONE NAND writer chokepoint can program, erase or unlock the SPI-NAND. |
| `check_nonce_freshness.py` | check_nonce_freshness — a TX key-down must never draw a PREDICTABLE voice-session nonce. |
| `check_pa7_gate.py` | check_pa7_gate — PA7 (the audio-active enable) may only be FORCED HIGH from a declared site. |
| `check_pa_interlock.py` | check_pa_interlock — the PA runaway interlock must stay wired, raw, and derived. |
| `check_panel_owner.py` | check_panel_owner — the dashboard renderer must YIELD the panel to an open menu view. |
| `check_panel_thread.py` | check_panel_thread — the panel never does radio work, and the radio loops never do panel work (R-U2, R-U3). |
| `check_pllwd_backoff.py` | check_pllwd_backoff — the PLL watchdog must be backed off after every retune, as stock does. |
| `check_radio_ids.py` | check_radio_ids — no bench's radio identity, seed or host in the public tree, and no radio id hardcoded in code. |
| `check_ramfunc_calls.py` | check_ramfunc_calls — a RAM-resident function must never branch into flash. |
| `check_raw_writes.py` | check_raw_writes — a RATCHET on direct device access. It may go down; it may never go up. |
| `check_readme_fresh.py` | check_readme_fresh — the root README must not fall behind the firmware it describes. |
| `check_recipe_arity.py` | check_recipe_arity — a helper's return arity and its unpacking call sites must agree. |
| `check_recipe_commands.py` | check_recipe_commands — every console command a bench recipe sends must actually exist. |
| `check_recipe_parsers.py` | check_recipe_parsers — a recipe's regexes and the firmware's console output are a CONTRACT. |
| `check_recipe_refs.py` | check_recipe_refs — nothing LIVE may depend on something ARCHIVED. |
| `check_retired_cmds.py` | Fail the build if a HOST TOOL or BENCH RECIPE sends a RETIRED monitor command family. |
| `check_rf_init.py` | check_rf_init.py — does the monitor's AT1846S init table match what a REAL D878 writes? |
| `check_rtc_wiring.py` | check_rtc_wiring — the RTC must be STARTED at boot, and only ONE writer may bypass the residue. |
| `check_rx_arm.py` | check_rx_arm — gate the RX ARM (the tail of dmr_rx_enter) against stock's CHANNEL-ENTRY arm. |
| `check_rx_ctx.py` | check_rx_ctx — gate: every return to RECEIVE builds its context with dmr_rx_ctx(), which decrypts per the config. |
| `check_rx_postsync.py` | check_rx_postsync — gate the RX POST-SYNC (SLOT_FOUND -> deliver) sequence against stock's capture. |
| `check_rx_underrun.py` | check_rx_underrun — gate: the DMR-RX relay re-inject follows stock's REQUEST LATCH, and the SCT is never left without |
| `check_rxaudio_table.py` | check_rxaudio_table.py — is g_stock_rxaudio's CONTENT what a real D878 writes? |
| `check_screens_fresh.py` | check_screens_fresh — the documentation's screenshots must match the code that draws them, and each must be shown. |
| `check_sct_loaded_latch.py` | check_sct_loaded_latch — sct_boot()'s load-once guard must VALIDATE the SCT, not just trust a latch. |
| `check_sct_types.py` | check_sct_types — refuse SCT packet TYPE bytes never actually observed. |
| `check_slotgate_wiring.py` | check_slotgate_wiring — every DMR TX key-down path must ARM the TDMA slot gate, not just one. |
| `check_sq_level.py` | check_sq_level — the DMR SQ_LEVEL (0x6c) record is ONE record, and it is stock's OPERATING record. |
| `check_standing_rules.py` | check_standing_rules — the standing rules are ONE indexed set, and every rule keeps its full text. |
| `check_tbst.py` | check_tbst — gate the #117 repeater tone burst (TBST) against the D878 stock image and stock's decompiled sequence. |
| `check_terminator_rx.py` | check_terminator_rx — pin the inbound-TERMINATOR path: one predicate, two inputs, no latch. |
| `check_tx_keydown.py` | check_tx_keydown — the DMR keydown's AT1846S writes vs STOCK'S OWN CAPTURED KEY-DOWN. |
| `check_tx_pllpoll.py` | check_tx_pllpoll — EVERY live keyed TX loop polls the PLL, so a carrier-less over cannot be silent. |
| `check_tx_precondition.py` | check_tx_precondition — every DMR TX key must be preceded by an SCT state establishment. |
| `check_ui_console_parity.py` | Gate the UI/front-panel RX path against the console RX path so setup cannot land on only one. |
| `check_undefined.py` | check_undefined.py — catch names a module uses but may not have bound, WITHOUT running it. |
| `check_unit_wiring.py` | check_unit_wiring — no orphaned units, no armed vector without a caller, no ring without a drain. |
| `check_uptime_clock.py` | check_uptime_clock — the ONE uptime clock (g_boot_ms) must keep running: every timestamp quoted rests on it. |
| `check_usb_bringup.py` | check_usb_bringup — USB must be SERVICED whenever it is up, not only when the console is on it. |
| `check_usb_spin.py` | check_usb_spin — usb_cdc_putc's back-pressure spin must be bounded IN TIME, and small. |
| `check_usb_strings.py` | check_usb_strings — the USB string descriptors are well-formed, and the by-id name agrees everywhere. |
| `check_variant.py` | check_variant — the radio's FACTORY VARIANT is decoded and obeyed as stock D878 does. |
| `check_vocoder_tone.py` | check_vocoder_tone — gate our VOCODER_TONE (0x08) descriptor against the D878 stock builder. |
| `check_wait_budgets.py` | check_wait_budgets.py — a BLOCKING WAIT MUST NOT DEFEAT THE WATCHDOG, AND MUST BE BOUNDED. |
| `check_wdt_raw.py` | check_wdt_raw — nothing may reload the watchdog by hand except the wdt_* helpers and the tick. |
| `check_ztext.py` | check_ztext — prove the compressed console text prints exactly what the source literals say, call by call. |

## Bench recipes (78)

| file | purpose |
|---|---|
| `accept.py` | accept — is a radio we have never run fit to use? Per-unit acceptance of a NEW unit, against the bench's reference radio. |
| `audiotest.py` | audiotest — GROUND-TRUTH ear test of the monitor RX: start a listen, unplug the RX, key the TX, judge by ear. |
| `bootarm.py` | bootarm — reboot bench radios n times, in parallel, and classify every boot's DMR arm from its HPI ring (idle? restart?). |
| `bootrx.py` | bootrx — after a BOOT and nothing else, does the radio actually receive? |
| `bootstate.py` | bootstate — READ-ONLY: what state did a radio come up in? Build, clock, links, faults, last TX. |
| `caldump.py` | caldump — READ-ONLY dump of the per-unit NAND calibration blob from BOTH radios, and a DIFF. |
| `calspan.py` | calspan — how wide is ONE AT1846S VCO calibration valid? Non-keying, RX only. |
| `chancap.py` | chancap — comprehensive STREAMING capture of stock channel changes (analog<->DMR) + key-ups. |
| `chanfast.py` | chanfast — reproduce "switch channels too quickly -> an error on screen": rapid `chan` changes, then the fault ring. |
| `codecack.py` | codecack — WHY does P1/R0x11 (HPR) fail its relay ACK when P1/R0x10 (HPL) does not? |
| `con.py` | con — run ONE console command and save the COMPLETE reply to a run artifact. |
| `ctldump.py` | ctldump — read the control-transport counters off both radios (NO keying, no lock contention). |
| `ctlqual.py` | ctlqual — does the AUTHENTICATED CONTROL PLANE work radio-to-radio? Calls, phone book, time sync. |
| `ctlrx.py` | ctlrx — measure control/data-burst RECEPTION on an ACTIVELY-listening RX (the instrument ctlqual lacks). |
| `dmr2rx.py` | dmr2rx — the CLEAN DMR driver end-to-end: one radio keys with `dmr2 tx`, the other decrypts with |
| `e2e_aesfh.py` | e2e_aesfh — THE FULL CHARTER CHAIN, one command, scored: OTA pair -> encrypted+FH voice -> decrypt. |
| `e2evoice.py` | e2evoice — SCIENTIFIC end-to-end AES-FH voice test: enc TX (hopping) → RX self-sync DECRYPT. |
| `eardebrief.py` | eardebrief — after a MANUAL ear test, read BOTH radios and say WHERE it failed. Non-keying. |
| `earsetup.py` | earsetup — stage BOTH radios for a MANUAL AESFH ear test, then stop without keying. |
| `eyesweep.py` | eyesweep — reference-leg (VAR6/DIGI_R_GAIN) sweep vs the 4FSK EYE, to localize the 2-pt-mod imbalance. |
| `fhreboot.py` | fhreboot — prove an FH-armed RX RE-JOINS an in-progress hop net ACROSS A LITERAL REBOOT. |
| `fhrejoin.py` | fhrejoin — prove an FH-armed RX FOLLOWS an FH-armed TX from COLD, with NO hopclear. |
| `flash.py` | flash — put a build on a radio and PROVE it took, under the bench lock. |
| `fsmstuck.py` | fsmstuck — is the SCT left in ACTIVE-DECODE (PM=0x02) instead of HUNT (0x82) once the |
| `hopauto.py` | hopauto — DIAGNOSTIC: run `hop auto` on one radio and capture whether the RTC-derived schedule |
| `hopclear.py` | hopclear — read + clear the frequency-hop plan on both radios (diagnose/fix intermittent RX decode). |
| `hopidle.py` | hopidle — is IDLE FH HOPPING what makes retunes fail to lock (E-0303)? Intervention test, non-keying. |
| `hrfsens.py` | hrfsens — compare the two radios' RECEIVERS against ONE common source: the HackRF replaying a real DMR call. |
| `ivlease.py` | ivlease — prove the v3 over counter never re-issues an IV_0 across a REBOOT. |
| `joinota.py` | joinota — a radio JOINS an existing net over the air: the net's master invites, the joiner takes the net's key and the next member index. |
| `ksprobe.py` | ksprobe — prove on the radios that two members with equal (key slot, IV_0) are keyed apart by their sender DMR ID. |
| `lcwire.py` | lcwire — capture the HPI WIRE across a key-down and show the 0x43 LC bursts byte-for-byte. |
| `montx.py` | montx — capture OUR key-down in the same record format as stock's, for a like-for-like diff. |
| `nandbackup.py` | nandbackup — READ-ONLY whole-chip backup of a radio's SPI-NAND (codeplug, settings, identity, factory cal), verified twice. |
| `nandcli.py` | nandcli — run the public user tool (firmware/tools/nandtool.py) on a bench radio, exactly as a user runs it, under benchctl. |
| `oraclecap.py` | oraclecap — capture what OUR TX AIRS on the stock oracle (STREAMED), to localise the block loss TX-vs-RX. |
| `oracleeye.py` | oracleeye — direct, apples-to-apples 4FSK EYE comparison: the STOCK ORACLE's TX vs OUR `dmr2 tx`, |
| `painterlock.py` | painterlock — FIRE the PA runaway interlock on purpose and prove it works. |
| `paircap.py` | paircap — HackRF + dsd-fme: is the over REAL DECODABLE DMR, or is the receiver deaf? Paired, per key. |
| `pairota.py` | pairota — OTA SPAKE2 pairing over the air: two radios derive the SAME root seed from a code. |
| `poison.py` | poison — A/B: does a NO-CARRIER listen poison the NEXT console listen on the same SCT lifetime? |
| `provision.py` | provision — set BOTH radios to DMR + AES on 440.000 MHz and make it survive a reboot. |
| `pttdisable.py` | pttdisable — turn front-panel PTT keying OFF on both radios. SAFETY MITIGATION, non-keying. |
| `qualify.py` | qualify — does the CURRENTLY FLASHED build produce working calls? Run this BEFORE measuring anything. |
| `rearmrx.py` | rearmrx — does A DECODE an INCOMING call AFTER its OWN over + re-arm? The test the trace cannot do. |
| `rescue.py` | rescue — bring a bench radio back without the operator, from off USB (port, hub, host) or from a silent console. |
| `retuneband.py` | retuneband — does a CROSS-BAND retune (VHF<->UHF) fail to lock where a same-band one does not? Non-keying. |
| `rfarrive.py` | rfarrive — does RF actually REACH the receiver while the BACKGROUND SERVICE drives it? |
| `rtcskew.py` | rtcskew — measure (and optionally correct) the RTC difference between the two radios. Non-keying. |
| `sctensure.py` | sctensure — INVALID AS WRITTEN. Kept only to record why, so it is not rebuilt this way. |
| `sctflash.py` | sctflash — upgrade a radio's SCT3258 baseband image through benchctl: probe=1 proves the radio is quiet; yes_erase=1 ERASES + writes + verif |
| `sctinit.py` | sctinit — are the 91 boot SCT-init packets actually ACCEPTED? Non-keying: no PA, no RF, no TX. |
| `sctquery.py` | sctquery — exercise stock's TYPE-0x23 READ path (`sct query`) and LOCAL_TONE, on BOTH radios. |
| `sctrecover.py` | sctrecover — revive a radio whose SCT bank has stopped answering. NON-KEYING, NO_PREFLIGHT. |
| `sctverify.py` | sctverify — name the type-0x05 DMR field the SCT rejects with 0x06 on a walkie PTT press. |
| `selftest.py` | selftest — prove benchctl's invariants WITHOUT keying the PA. |
| `slotgateproof.py` | slotgateproof — prove the TDMA slot gate's EXTI0 vector in SOFTWARE, PA OFF. Non-keying. |
| `smscap.py` | smscap — capture STOCK's OWN data-call wire (an SMS) on the oracle, to ground the data-transport rebuild. |
| `sqbisect.py` | sqbisect — WHICH step of dmr_rx_enter makes the 0x6c SQ_LEVEL reading move? Non-keying. |
| `sqcal.py` | sqcal — MEASURE the SCT's SQ inputs on OUR bench, so SQ detection can be turned back ON. |
| `sqlive.py` | sqlive — squelch under a REAL signal: the AT1846S inputs (0x1c/0x1b/0x21) AND the gate's output (PA7). |
| `sqmeasure.py` | sqmeasure — stock's squelch noise-floor sampling on BOTH radios. Non-keying, applies nothing. |
| `stockflash.py` | stockflash — flash a RAW (un-magic-tagged) image to whichever radio is HELD IN THE USB BOOTLOADER. |
| `stocktx.py` | stocktx — read stock's OWN key-down window, so a synthetic key is built to what it actually does. |
| `svcwire.py` | svcwire — what is on the RX radio's HPI WIRE while the background SERVICE drives, versus |
| `turnaround.py` | turnaround — does a radio that just finished an over HEAR the very next over? |
| `txburst.py` | txburst — MANY SHORT KEYS, each scored on its own: is the link INTERMITTENT, and does it fail SILENTLY? |
| `txcarrier.py` | txcarrier — measure the CURRENT TX radio's carrier centre-frequency offset with the TinySA. |
| `txqual.py` | txqual — is OUR TX's BITSTREAM as clean as a STOCK TX's, judged by the SAME receiver? |
| `txtransport.py` | txtransport — L3/L4 TRANSPORT INTEGRITY test: is the MCU->SCT->air->SCT->MCU path 1:1? |
| `txwatch.py` | txwatch — PROVE the PLL is actually polled through a key on the SHIPPED path. |
| `uirx.py` | uirx — does the FRONT-PANEL (background-service) RX path DECRYPT? |
| `usbrepresent.py` | usbrepresent — PROVE the USB re-present mechanism, the load-bearing half of the cable-out fix. |
| `vbert.py` | vbert — STREAMING voice-channel BERT soak: known data end to end, both directions, encrypted and clear, FH off and on. |
| `walkie.py` | walkie — put BOTH radios into hold-to-talk so a person can key them BY HAND, and score it. |
| `walktrace.py` | walktrace — the per-over audio-gate INSTRUMENT. Judge the walkie post-over re-arm by a |
| `wdgrx.py` | wdgrx — is the PLL WATCHDOG re-calibrating the VCO out from under the receiver? |
| `wdtproof.py` | wdtproof — PROVE THE INDEPENDENT WATCHDOG ACTUALLY BITES. |

## Tools (79)

| file | purpose |
|---|---|
| `ack_budget_census.py` | Compare the firmware's per-field SCT ACK budgets against stock's MEASURED reply latencies. |
| `ambe_resynth.py` | ambe_resynth.py — re-synthesise the AMBE+2 frames dsd-fme logged (`-Z`) through a CHOSEN vocoder library, one WAV per call. |
| `armrun.py` | armrun.py <port> <scenario> — run a receive-arm sequence and report whether it actually armed. |
| `audit_gates.py` | audit_gates — which build gates are actually PROVEN, and which merely pass? |
| `bench.py` | bench.py — the RF test framework. Validated tools only, positive control first, VOID is not FAIL. |
| `benchlib.py` | benchlib.py — THE single source of truth for bench device resolution, gains and measurement guards. |
| `bindiff.py` | bindiff — prove a source change is INERT by comparing the built binary before and after. |
| `bootcheck.py` | bootcheck — does the built image actually BOOT? Runs monitor.elf in Renode and asserts it |
| `burst_timing.py` | burst_timing — WHEN is a transmitter on air, and WHERE in its burst does a retune land? (HackRF IQ) |
| `bursts.py` | bursts.py — locate key-downs in a long IQ capture and slice them out. |
| `canon_extract.py` | canon_extract.py — extract a phase-anchored CANONICAL SEQUENCE from an iocap capture. |
| `captime.py` | captime.py — timestamp and index EVERY captured artefact so sources can be compared. |
| `cmd_inventory.py` | cmd_inventory — map the monitor's ENTIRE serial command surface, and find the overlaps. |
| `cmd_shadow.py` | cmd_shadow.py — find SUBCOMMANDS THAT CAN NEVER RUN: an `else if` arm whose condition is identical |
| `cut_function.py` | cut_function — delete a C function DEFINITION by brace-matching, safely. |
| `cut_knob.py` | cut_knob — remove an INERT knob (its console arm + its declaration), compile-verified. |
| `cut_unused_vars.py` | cut_unused_vars — delete whole-line unused variable declarations, from a build log, safely. |
| `devblocks.py` | devblocks.py — per-block deviation, to separate "weak modulation" from "unmodulated carrier". |
| `devcal.py` | devcal.py — THE FOUNDATIONAL CALIBRATION of the deviation-measurement chain. Frozen, re-assertable. |
| `devdiag.py` | devdiag.py — is the 4FSK deviation constellation of a captured DMR burst actually resolvable? |
| `devref.py` | devref.py — a POSITIVE CONTROL for the deviation detector: synthesise 4FSK at a KNOWN deviation, |
| `dmrgen.py` | dmrgen.py — generate standards-correct DMR DATA bursts from chosen bits, as int8 IQ for the HackRF. |
| `entry_timeline.py` | Build a mode-entry timeline from a stock stream capture: is each step EVENT-GATED or FIXED-PACED? |
| `enum3.py` | enum3 — enumerate a .NET CPS assembly's types and methods, highlighting keying-related names. |
| `evt_decode.py` | evt_decode.py — decode the monitor's streamed event trace and read the PHASE. |
| `fmtone.py` | fmtone.py — which audio TONE an analog FM transmission carries, over time: the TBST witness. |
| `fontgen.py` | fontgen.py — build the main screen's smoothed (4-bit anti-aliased) font tables, cicada_a.fnt, from the OFL TTFs. |
| `frame_diff.py` | frame_diff.py — WHICH frames are the extra ones? Diff a live run against the golden's 145-frame block. |
| `fwsrc.py` | fwsrc.py — find a firmware file BY NAME, wherever the folder layout puts it. The one place that knows the firmware tree's |
| `gateproof.py` | gateproof — one harness that proves a build gate by fault injection, for every gate. |
| `gen_cmd_manifest.py` | gen_cmd_manifest — generate the firmware COMMANDS.md from help text and knob comments. |
| `gen_knobs.py` | gen_knobs.py — generate firmware/monitor/src/console/knobs_gen.h: the registry behind `knobs`. |
| `gen_mlkem_kat.py` | gen_mlkem_kat — write crypto-core/kat/mlkem1024_acvp.txt, the NIST ACVP ML-KEM-1024 vectors the `mlkemkat` gate runs. |
| `gen_tone_notes.py` | gen_tone_notes — generate the musical note table (tone_notes.h) for the UI tone framework. |
| `gen_tool_manifest.py` | gen_tool_manifest — generate tools/MANIFEST.md from every live tool's own docstring. |
| `golden_wire.py` | golden_wire.py — freeze what the firmware puts on the SCT bus, BYTES *AND* TIMING, and diff it. |
| `gr_demod.py` | gr_demod.py — IQ -> 48 kHz NBFM WAV for dsd-fme, using GNU RADIO blocks instead of our own DSP. |
| `hpi_tapediff.py` | hpi_tapediff.py — capture the OUTBOUND HPI stream on a PASS and a FAIL key-down, and diff them. |
| `hrf_couple.py` | hrf_couple.py — does HackRF TX reach the receiver, and at what TX gain? |
| `ildis.py` | ildis — disassemble a single .NET CIL method body from a CPS assembly. |
| `iocap_decode.py` | iocap_decode.py — decode a multi-bus I/O capture ring into ONE timeline. |
| `iocap_names.py` | iocap_names.py — the SINGLE ACCESSOR for iocap capture semantics. |
| `iocap_stream.py` | iocap_stream.py — live capture from the radio: "Wireshark, but for all peripherals". |
| `iodiff.py` | iodiff.py — compare two multi-bus captures (stock vs ours, or healthy vs VOID). |
| `iq2wav_eye.py` | iq2wav_eye.py — int8 IQ -> 48 kHz discriminator WAV for dsd-fme, scaled from the MEASURED EYE. |
| `iq2wav_gated.py` | iq2wav_gated — int8 IQ -> narrowband FM discriminator -> 48 kHz mono WAV, GATED-CARRIER AWARE. |
| `iqpower.py` | iqpower.py — in-band channel power of a HackRF capture, over TIME: a relative TX power meter and on-air witness. |
| `iqreplay.py` | iqreplay.py — turn a captured OTA key-down into a LOOPABLE HackRF TX file. |
| `mlkem_xcheck.py` | mlkem_xcheck — cross-check CICADA's ML-KEM-1024 against OpenSSL's, both directions, on the firmware's own objects. |
| `ota_segment.py` | ota_segment.py — split an IQ capture into INDIVIDUAL key-downs, then demod + decode each one. |
| `periph_census.py` | periph_census.py — enumerate EVERY peripheral the stock firmware can touch, and say |
| `ppm2png.py` | ppm2png — convert uirender's PPM screen dumps to PNG, with optional nearest-neighbour scaling. |
| `private_ref.py` | private_ref.py — the one rule for a gate whose reference is a file that is not distributed: the stock firmware image, a |
| `re_harness.py` | Reusable capstone harness for D868/D878 (GD32F303, Cortex-M4 Thumb) firmware RE. |
| `refber.py` | refber.py — payload-independent voice BER: receiver sub-frames scored against an independent decode of the SAME over. |
| `replay_rx.py` | replay_rx.py — transmit an EXTERNALLY-VALIDATED DMR signal from the HackRF at one of our radios. |
| `rftape_fetch.py` | rftape_fetch.py — pull our monitor's `rf tape` ring and write it as a binary iocap_decode.py reads. |
| `rxcap_damage.py` | rxcap_damage — WHICH bits does a receiver restart damage? Byte/bit error map of `dmr2 rxcap dump` captures. |
| `sct_doflash.py` | sct_doflash.py — BUILD and STAGE an SCT3258 baseband image for `benchctl run sctflash` (it no longer touches a radio). |
| `sct_flash.py` | sct_flash.py — SCT3258 baseband flash-update protocol: build and VALIDATE the byte stream. |
| `sct_flashdrv.py` | sct_flashdrv — the ONE SCT3258 baseband flash driver (System boot, contract probe, erase, WritFlash stream, verify). |
| `sctlisten.py` | sctlisten.py — LISTEN to the oracle's live SCT->MCU stream. No PC mode, no CPS, no polling. |
| `stock_menu_tree.py` | stock_menu_tree — list every menu page table in the stock D878 image (names + option lists). |
| `stock_rx_detect.py` | stock_rx_detect.py — count DMR detections by a STOCK radio, from its SCTcap inbound ring. |
| `tail_diff.py` | tail_diff.py — do the TAIL-OF-ENTRY wire bytes differ between the two ACK regimes? |
| `tape_ack_audit.py` | tape_ack_audit — did the SCT ACCEPT what we sent? Audit an `sct tape dump` for 0x17 ACK_MESSAGE. |
| `tapediff.py` | tapediff.py — full-depth diff of a decodable vs an undecodable transmission. |
| `tapefields.py` | tapefields.py — turn an `sct tape dump` into the sequence of OUTBOUND field writes. |
| `test_cps_discipline.py` | test_cps_discipline.py — HOST tests for the CPS/port rules. No hardware, no radio, no bench lock. |
| `test_evt_tooling.py` | test_evt_tooling.py — HOST test of the event-trace TOOLING. No radio, seconds to run. |
| `tinysa.py` | tinysa.py — TinySA Ultra driver: occupied-bandwidth measurement of a keyed burst. |
| `tsacarrier.py` | tsacarrier.py — measure the TX carrier with the TINYSA, the project's designated frequency authority. |
| `tu_coupling.py` | tu_coupling.py — measure what splitting the monitor's amalgamation TU would actually cost. |
| `txrx_census.py` | txrx_census.py — enumerate the monitor's TX/RX paths and their SAFETY INTERLOCKS, |
| `vlc_pair.py` | vlc_pair.py — capture one PASS burst and one FAIL burst of the SAME build on the SAME radio. |
| `vlc_rate.py` | vlc_rate.py — measure the Voice LC Header PASS RATE, with enough n to mean something. |
| `wirehost_check.py` | wirehost_check.py — Tier 2 gate: run the host SCT wire harness and assert two things. |
| `wiretype_census.py` | wiretype_census.py — what wire TYPE does stock actually send each SCT field with, per the captures. |
| `ztext.py` | ztext — compress the console text the firmware prints through puts_(), at build time, with byte-identical output. |

