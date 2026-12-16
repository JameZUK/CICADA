# D868/D878 interactive hardware monitor -> monitor.bin, flashed at 0x08004000 (SWD).
# Reuses the proven startup/clock/linker from ../blink (single source of truth).
# EVERY CORE, OUTPUT GROUPED PER TARGET (#133, measured 2026-12-04): the ~175 gates in front of the image are
# independent, and one at a time they took 43 min on an 8-core host. `make -j1` still runs them serially (to debug one
# gate's output in order); a parallel-safety audit found no two gates sharing a scratch path.
MAKEFLAGS += -j$(shell nproc 2>/dev/null || echo 2) --output-sync=target
CROSS  ?= arm-none-eabi-
CC      = $(CROSS)gcc
OBJCOPY = $(CROSS)objcopy
BLINK   = ../blink
CRYPTO  = ../../crypto-core
# the units live in src/<subsystem>/, the host tests in tests/; every compile (the image and each recipe) finds
# a header or unit BY NAME through these, so a #include never names a folder
SRCDIRS := $(patsubst %/,%,$(sort $(dir $(wildcard src/*/*))))
SRCINC  := $(addprefix -I,$(SRCDIRS))
_empty  :=
_sp     := $(_empty) $(_empty)
export CPATH := $(subst $(_sp),:,$(abspath $(SRCDIRS) tests))
# The bench harness's host self-tests (each recipe's --selftest, the gates that load benchlib) drive stubbed radios, so
# they read the PUBLIC example site file: the same values in every checkout, and no bench's own file needed to build.
# A bench's real site file is checked wherever it is by the gates that look for one (radioidcheck, notationcheck).
export BENCH_SITE ?= $(abspath ../../bench/site.example.json)

# -fno-tree-loop-distribute-patterns: stop gcc turning our freestanding memset/memcpy
# loops into self-referential calls. -I$(CRYPTO): pull in aesfh_hop_index for the hop loop.
#
# -Os, NOT -O2. The image had reached 99.9% of flash with 16 BYTES free — one small
# command handler (`hw encparts`) cost 512 B and nearly failed to link, so no further work could land.
# -Os is a 24.6% saving: 474608 -> 357996 B, i.e. 16 B free -> 117140 B free. Nothing is deleted and
# no functionality is lost, which beat every alternative costed: stripping help text could free a
# comparable ~120 KB (25.7% of the image is printable strings) but is the console's whole usability,
# and dropping dPMR frees only ~14 KB directly while touching 700+ sites across 8 files and removing
# the RF positive control in hrf_rxtest.py.
# VALIDATED on air before adopting, because this is a global codegen change on timing-sensitive
# firmware (both radios, oracle_prefill SWEEP): WR 58636 -> 59296 us/write against a 60000 target, so
# the write cadence moved CLOSER to nominal (2.3% fast -> 1.2%); TX head 586040 -> 585393-586026 us
# (~0.1%); relayed 139-140 -> 140-141; good-call muting 16-24% -> 9-29% with w 21-24 -> 19-24.
# No timing regression. -O2 was never a deliberate choice here — nothing documented it, and the
# comments that DO exist justify only the warning flags and the loop-distribute workaround.
# Host self-checks compile the same amalgamation units, so they inherit the same benign
# partial-initialiser noise (see the note above CFLAGS). ONE variable so the flag has one home.
HOSTW   = -Wall -Wextra -Wno-missing-field-initializers

CFLAGS  = -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
          -Os -ffreestanding -ffunction-sections -fdata-sections -Wall -Wextra \
          -Wunused-const-variable -Wno-missing-field-initializers -g \
          -fno-tree-loop-distribute-patterns -I$(CRYPTO) $(SRCINC) $(WCONFLICT)

# -Wno-missing-field-initializers, AND WHY IT IS SAFE TO SILENCE THIS ONE.
# menu_item gained a trailing optional `help` string, which every row that has no help legitimately
# omits — C guarantees an omitted field is zero, and "no help" IS the zero. That turned every row in
# the tree into a partial initialiser: 228 warnings in one build, from ONE deliberate design choice.
#
# Note: THE REASON THIS MATTERS IS NOT TIDINESS. This project has already paid for a filtered warning
# once — a `grep -E "error:|FAILED"` hid a real `'REG' redefined` because grep cannot match a
# warning. 228 lines of known-benign noise is the same failure by a different route: it buries the
# one warning that means something. Silencing the specific style check is honest; letting it drown
# the others is not.
#
# It cannot hide a defect: the warning fires ONLY on a field left out of a brace initialiser, and
# the standard already defines that case as zero-initialised. It says nothing about wrong values,
# wrong order, or too many fields — gcc still errors on excess elements.

# CONFLICTING-LOGIC WARNINGS. These three are NOT style checks — they detect the
# exact defect class that has repeatedly voided bench arms here: a branch that cannot be reached, or
# two branches that do the same thing, while the console reports otherwise.
#   -Wduplicated-branches caught `audio clean` claiming a 51-packet/405 B init on BOTH settings while
#     the walker sent all 91 records either way (SCT_INIT_CLEAN_LEN was sizeof(g_sct_init)).
#   -Wduplicated-cond is the `if(x) ... else if(x==2)` shape that made `voice dmr cryptlayout 2`
#     UNREACHABLE and collapsed two "independent" on-air arms into one.
#   -Wlogical-op caught `i < DPMR_FRAME && i < 36` (both 36) in engine.inc.c.
# -Wmisleading-indentation IS NOW FATAL. All 37 sites were fixed (braces only — every
# one of the 786 functions in the image was verified instruction-identical afterwards), so the tree is
# clean and can be held clean. This is the class where "looks guarded but isn't" hides: each site was
# READ before bracing, precisely because the warning flags code that LOOKS wrong and sometimes IS.
# Kept as a variable so a one-off build can widen or silence them without editing CFLAGS:
#     make WCONFLICT=            (off)      make WCONFLICT='...'   (custom)
WCONFLICT ?= -Wduplicated-cond -Wduplicated-branches -Wlogical-op \
             -Wmisleading-indentation -Werror=misleading-indentation \
             -Werror=unused-function
# -Werror=unused-function IS THE ORPHAN GATE. Every function that is
# defined but never referenced in the FINAL image now FAILS the firmware build unless it carries an
# explicit `__attribute__((unused))` + a `review A:` classification (DEAD-to-remove / KEEP-scaffolding /
# UNWIRED). So a NEW orphan — a finished-but-unwired subsystem, a call site deleted from under a helper —
# is caught at build time instead of hiding (the R-C6 blind spot the review found). The 13 known orphans
# are annotated at their definitions. Firmware-only: HOSTW (host self-checks) is a separate flag set, so
# a function used in the full image but unused in a host TU subset does not trip this.
LDFLAGS = -T $(BLINK)/gd32f303_app.ld -L$(BLINK) -nostdlib -Wl,--gc-sections -Wl,-Map=monitor.map   # -L: the ld INCLUDEs hot_path.ld

# Build-version stamp: git short-hash (+ '*' if the working tree is dirty) and a UTC build
# timestamp, reported by the `id` command. Lets us VERIFY a flash actually took (the DFU install
# is intermittent — testing a stale build wasted hours). Refreshed whenever the unit recompiles.
# Note: THE DIRTY CHECK WAS SCOPED `-- .` (this directory), so a build with modified
# crypto-core/ sources — which are COMPILED INTO this firmware (CRYPTO_SRC) — was stamped CLEAN.
# That silently defeats the commit every compile rule (R-D1) for every voice/session change. Whole-repo now.
BUILD_VER  := $(shell git rev-parse --short=8 HEAD 2>/dev/null || echo nogit)$(shell git diff --quiet HEAD 2>/dev/null || echo '*')
BUILD_DATE := $(shell date -u +%Y%m%d.%H%MZ)
# the build's own UTC second: an RTC reading earlier than this is a wiped clock (rtc_plausible, src/hopping/rtc_hop.inc.c)
BUILD_EPOCH := $(shell date -u +%s)
CFLAGS    += -DBUILD_VER='"$(BUILD_VER)"' -DBUILD_DATE='"$(BUILD_DATE)"' -DBUILD_EPOCH=$(BUILD_EPOCH)u

# THE STAMP MUST BE A BUILD INPUT, NOT JUST A MAKE VARIABLE.
# BUILD_VER above is computed by make, but until now NOTHING DEPENDED ON IT. Make decides whether to
# relink by looking at FILES, and a `git commit` changes no file in this directory — so the documented
# workflow (commit, then `make`, then flash) produced a NO-OP make and shipped a binary still carrying
# the PREVIOUS commit's stamp. Both radios then correctly reported the old hash and the flash recipe
# called it a STAMP MISMATCH, which reads as "the install failed" when the install was fine and the
# STAMP was stale. That inverts the one check we rely on to prove a flash took.
#
# It also quietly defeated commit every compile (R-D1) in the other direction: a dirty -> clean transition
# (the exact moment you commit before flashing) is invisible to make, so the '*' could persist on a
# binary built from a clean tree, and vice versa.
#
# .buildver carries BUILD_VER and is rewritten ONLY when it actually changes, so:
#   * commit (hash changes)          -> rebuild, correct hash, fresh date
#   * dirty <-> clean ('*' appears)   -> rebuild
#   * a source edit                  -> INCDEPS already forces a rebuild, so the date is fresh anyway
#   * nothing changed                -> no rebuild, and the existing stamp is still accurate
# The whole unit is one single-shot compile, so every rebuild is a full one and BUILD_DATE is always
# the real link time. That is what makes "verify by date" true rather than aspirational.

# EXTRA is for ad-hoc -D flags. (There is no -DREMAP0: no code reads it, and PB6/PB7 are the codec/RDA bit-bang
#   I2C bus.)
EXTRA  ?=
# A FAULT BUILD SAYS SO. An R-C3 fault define (-D<UNIT>_FAULT_<WHAT>) proves a host test, and now and then —
# deliberately — makes a FIRMWARE A/B arm (e.g. one `CFLAGS += -DAESFH_V3_FAULT_LAG_KEPT`). Such an arm passes every gate
# and, unmarked, its `id` would read like any release: a mutant could ship looking normal. Every such define in CFLAGS or EXTRA is NAMED in the image
# (BUILD_FAULTS: `id` prints it; the About page and the boot screen show "<hash> FAULT") and is a BUILD INPUT (.buildver below), so
# adding or dropping one relinks. Recursive (=), so it reads CFLAGS complete; FAULTFLAG is passed BESIDE CFLAGS (inside it, it would
# reference itself). check_build_stamp gates the wiring by asking make, and refuses a #define of a tested _FAULT_ macro in the image.
BUILD_FAULTS = $(strip $(foreach f,$(CFLAGS) $(EXTRA),$(if $(findstring _FAULT_,$(f)),$(patsubst -D%,%,$(f)))))
FAULTFLAG    = -DBUILD_FAULTS='"$(BUILD_FAULTS)"'
# kex.c is in the image for the join wrap (aesfh_join_wrap / aesfh_join_unwrap, the SIV wrap under it) and registry.c
# for the net's member registry. kex.c's X25519 pairing and group wrap are not called (the `pair pub` / `pair x`
# commands were retired); curve25519.c is listed only so they link, and --gc-sections drops all three.
CRYPTO_SRC = $(CRYPTO)/sha256.c $(CRYPTO)/aes256.c $(CRYPTO)/kdf.c $(CRYPTO)/derive.c \
             $(CRYPTO)/sha512.c $(CRYPTO)/ed25519.c $(CRYPTO)/spake2.c \
             $(CRYPTO)/control.c $(CRYPTO)/replay_window.c $(CRYPTO)/kex.c $(CRYPTO)/curve25519.c $(CRYPTO)/registry.c \
             $(CRYPTO)/golay24.c $(CRYPTO)/mi.c $(CRYPTO)/voice_session.c $(CRYPTO)/iv_lease.c \
             $(CRYPTO)/ambe_fec.c $(CRYPTO)/pqpair.c $(CRYPTO)/fec.c   # AESFH in-band session channel + voice TX/RX + AMBE channel coding + the hybrid pairing's root + the transport's Reed-Solomon rows (#146)
# usb_cdc BEFORE main.c: puts the USB CDC code LOW in .text (before main.o's amalgamated .text).
# Note: the ORIGINAL reason is obsolete — it was "out of the staging-overlap tail @0x08040000",
# but dfu staging moved to the upper bank @0x08080000 and no longer overlaps the app at
# all. Kept deliberately (same rationale as .text.dfu_crit in the linker script): the ordering is free,
# and it is only retired once a full `dfu recv`+`go` is confirmed without it.
# ML-KEM-1024 (#129), linked into the image for the hybrid pairing: the vendored pqm4 sources and crypto-core's wrapper
# (mlkem1024.c), compiled with the vendored flags (every global renamed into aesfh_mlkem_ by mlkem_port/ns.h, which must
# not reach main.c) into objects of their own, through the warning filter the mlkemkat gate proves. mlkemkat runs the
# NIST ACVP vectors on these same sources under these same CFLAGS.
MLKEM_DIR   = $(CRYPTO)/mlkem
MLKEM_SRC   = $(filter-out $(MLKEM_DIR)/kem.c,$(wildcard $(MLKEM_DIR)/*.c)) $(wildcard $(MLKEM_DIR)/*.S) $(CRYPTO)/mlkem1024.c
MLKEM_FLAGS = -I$(CRYPTO)/mlkem_port -I$(MLKEM_DIR) -include $(CRYPTO)/mlkem_port/ns.h
# the two known vendored warnings (matacc.h's deliberate redefinitions) pass; anything else is printed (and fails)
MLKEM_WARNS = grep -E "warning:" | grep -v -E "mlkem/matacc\.h:[0-9]+:[0-9]+: warning: 'matacc_asm(_acc)?' redefined"
MLKEM_OBJ_DIR = .mlkemobj
MLKEM_OBJ   = $(patsubst $(CRYPTO)/%,$(MLKEM_OBJ_DIR)/%.o,$(MLKEM_SRC))
SRC = $(BLINK)/startup_gd32f303.c $(BLINK)/system_gd32f303.c src/platform/usb_cdc.c main.c src/platform/st7735.c $(CRYPTO_SRC)
# main.c is a single amalgamation unit that #includes every *.inc.c + local *.h — list them so a
# change to any included fragment (src/platform/kernel.inc.c, src/radio/rf.inc.c, ...) correctly forces a rebuild.
INCDEPS = $(wildcard src/*/*.inc.c src/*/*.c src/*/*.h tests/*.h) $(wildcard *.h)

# THE CONSOLE TEXT IS STORED COMPRESSED (../../tools/ztext.py, src/platform/ztext.h). The image's main.c is compiled from
# $(ZT_DIR)/main.z.i: main.c preprocessed with -DMON_ZTEXT, then every puts_("literal") (or a ?: choosing between
# literals) rewritten to puts_z(<offset>) into a dictionary-coded copy of the text, with the tables prepended. The
# source keeps its plain literals. ~112 KB of literals become ~58 KB of codes + a 10 KB table, and each call loads a
# 4-byte constant instead of a pointer and its literal-pool word: ~49 KB of flash in all. Console output is byte for
# byte what the literals say: ztextcheck (post-link) decodes every rewritten call against its literal on the host,
# decodes the image's own tables, and proves the .i route itself changes nothing. The release build is laid out on the
# bench build's table and offsets (ztext.py --like), so the two images differ only where their code does.
ZT_DIR  := .ztext
ZTEXT   := python3 ../../tools/ztext.py
ZT_SRC   = $(patsubst main.c,$(ZT_DIR)/main.z.i,$(SRC))

all: monitor.bin

# Note: PLACEMENT MATTERS: this rule MUST sit BELOW `all:`. Defined above it, `FORCE:` becomes the
# FIRST target and therefore make's DEFAULT GOAL, so a bare `make` prints "Nothing to be done
# for 'FORCE'", builds NOTHING, and leaves the previous binary in place — which then reads as
# a stale stamp and gets blamed on the flash.
.PHONY: FORCE
FORCE:
.buildver: FORCE
	@echo '$(BUILD_VER) $(BUILD_FAULTS)' > $@.tmp
	@cmp -s $@.tmp $@ 2>/dev/null && rm -f $@.tmp || mv -f $@.tmp $@

# Embedded SCT boot-loader blob (see tools/gen_sct_blob.py). Regenerate: make src/radio/sct_blob.h
# STOCK=<image> picks one; the default is the maintainer's copy, found by the helper that names the private tree.
ifeq ($(origin STOCK),undefined)
STOCK := $(shell python3 ../../tools/private_ref.py --path re/868_app_v240.bin)
endif
# The header is committed. It is regenerated only when a stock image is present (and newer): a checkout without one
# builds from the committed copy, and the recipe writes to its target, never into the current directory.
src/radio/sct_blob.h: tools/gen_sct_blob.py $(wildcard $(STOCK))
	@if [ -f "$(STOCK)" ]; then python3 tools/gen_sct_blob.py $(STOCK) $@; \
	 else echo "sct_blob.h: no stock image at $(STOCK) — using the committed header"; touch $@; fi

# knobscheck is an ORDER-ONLY PREREQUISITE OF THE BUILD, not a target you must remember.
# A check nothing runs lets the checked-in table drift behind the source (R-C4). A knob missing from the table is
# invisible to `knobs`, and `knobs` is what enforces the standing bench rule "set EVERY relevant knob
# in EVERY arm": a forgotten knob silently voids an arm. Order-only (|) so it gates the build without
# making every object depend on the header's timestamp. Add a static, run `make knobs`, commit it.
GATES := toolchaincheck hostcmdcheck mlkemkat provmapcheck privrefcheck benchguardcheck knobscheck rfinitcheck ackcheck panelcheck notationcheck faultcheck controlcheck usbcheck bootordercheck tonecheck localtonecheck sctlatchcheck pllwdcheck helpretiredcheck vocodertonecheck tbstcheck gpiormwcheck panelthreadcheck termrxcheck bandplancheck fhreportcheck wiretypecheck fieldlencheck scttypecheck rawwritecheck txprecheck waitcheck capturecheck rxaudiocheck bandcheck routeordercheck armedcheck elapsedcheck gatefldcheck wdtrawcheck hplcheck dmrentrycheck enhsoundcheck txkeydowncheck rxpostsynccheck rxarmcheck keydowncheck pa7check noncecheck uiparitycheck ackbudgetcheck stampcheck mutantloopcheck fhtimingcheck painterlockcheck sqlevelcheck codecroutecheck usbspincheck macrocheck schedhost dtmfhost hopschedhost lcpi parse ambelayout frames modcal shadow wirehost knobconsumercheck recipecheck undefcheck cpsdisc evttool toolmanifestcheck cmdmanifestcheck identresetcheck danglingcheck gpshost rtcfinehost rtcwiringcheck unitwiringcheck slotgatecheck panelownercheck radioidcheck retiredcmdcheck callopencheck usbstringscheck recipearitycheck drainmaskcheck screenscheck recipeparsecheck recipecmdcheck gateselftests hopslotcheck bthost fhbandhost hopbandshost bindiffselftest cttypecheck tshost pairhost callhost callfsmhost menuhost settingshost menurenderhost uistatushost splashhost bootscreencheck callactioncheck encshadowcheck readmecheck rulescheck txpllcheck menusettercheck counterreadercheck flashmapcheck settingsstorehost bandplanhost planmenuhost radiocfghost mastershiphost bandplanwirehost bandplanwirecheck databurstcheck settingsapplyhost ctlbursthost ctlbursttxhost ctlburstrxhost ctlmsghost pairwirehost burstroutecheck ctlkeyerscheck xchhost pingtshost uptimeclockcheck tgatehost relaystashhost bfhtxclkhost bfhrvhost vberthost keyfunchost v3slothost beephost rxctxcheck rxunderruncheck cryptofwtests varianthost variantcheck analogstockcheck calhost bpwrxhost ctlseqhost literalcommentcheck nvstorehost nandwritecheck subaudiohost fonthost fontcheck aahost nidhost busybackoffhost nreghost
$(MLKEM_OBJ_DIR)/%.o: $(CRYPTO)/% $(CRYPTO)/mlkem_port/ns.h $(CRYPTO)/mlkem1024.h Makefile
	@mkdir -p $(dir $@) && $(CC) $(CFLAGS) $(MLKEM_FLAGS) -c $< -o $@ 2> $@.log || { cat $@.log; echo "ML-KEM object $@ FAILED"; exit 1; }
	@w=$$(cat $@.log | $(MLKEM_WARNS) || true); [ -z "$$w" ] || { echo "$$w"; echo "ML-KEM object $@: a warning beyond the two known matacc.h redefinitions"; rm -f $@; exit 1; }
monitor.elf: $(SRC) $(MLKEM_OBJ) $(INCDEPS) src/radio/sct_blob.h $(BLINK)/gd32f303_app.ld $(BLINK)/hot_path.ld Makefile .buildver ../../tools/ztext.py | $(GATES)
	mkdir -p $(ZT_DIR) && $(CC) $(CFLAGS) $(EXTRA) $(FAULTFLAG) -DMON_ZTEXT -E main.c -o $(ZT_DIR)/main.i   # FAULTFLAG: names a fault build
	$(ZTEXT) build $(ZT_DIR)/main.i $(ZT_DIR)/main.z.i --manifest $(ZT_DIR)/main.zt.json
	$(CC) $(CFLAGS) $(EXTRA) $(FAULTFLAG) $(LDFLAGS) $(ZT_SRC) $(MLKEM_OBJ) -o $@ -lgcc   # -lgcc: __aeabi_uldivmod (64-bit mod in hop)

# FLASH HEADROOM IS PRINTED ON EVERY BUILD. The app region is 476 KB (gd32f303_app.ld).
# The linker DOES hard-error on overflow, so this cannot fail silently — but "how much is left"
# should not require running `size` by hand, and one 10.4 KB regression already hid here: extracting
# the parsers into a shared header let GCC inline them at ~500 call sites (fixed with noinline in
# src/platform/io.inc.c). EXTRACTION IS NOT FREE — watch this line after any shared-header refactor.
# Note: the biggest lever, the ~112 KB of console literals, is already taken: they are stored compressed (ZT_DIR,
#   tools/ztext.py), ~49 KB smaller with the output unchanged. Text printed through a pointer (tables of names) is not
#   compressed; strings that are not printed (command words, UI labels) are plain too.
FLASH_REGION := 487424
# Note: novfp is a POST-LINK check (it objdumps monitor.elf), so it gates the .bin, not the .elf —
# as an order-only prereq of monitor.elf it would be circular and silently never run.
monitor.bin: monitor.elf | novfp paths ramfunccheck hotflashcheck ztextcheck
	$(OBJCOPY) -O binary $< $@
	@echo "size:" && $(CROSS)size monitor.elf
	@sz=$$(stat -c %s $@); free=$$(( $(FLASH_REGION) - sz )); \
	 pct=$$(( sz * 1000 / $(FLASH_REGION) )); \
	 echo "flash: $$sz / $(FLASH_REGION) B = $$((pct/10)).$$((pct%10))%   free $$free B"; \
	 if [ $$free -lt 8192 ]; then echo "  Note: under 8 KB of flash headroom (efficiency)"; fi

# Flash via SWD to the app base; bootloader at 0x08000000 untouched. Needs BENCH=1 (../bench_guard.mk).
flash: monitor.bin
	@$(BENCH_ONLY) openocd -f interface/stlink.cfg -f target/stm32f1x.cfg \
	  -c "program monitor.bin 0x08004000 verify reset exit"

# Package for SERIAL flashing via the USB bootloader (no ST-Link). Produces aesfh_monitor.{spi,CDI,CDD};
# flash with the external reald flash_firmware.py (radio in PF3+PTT update mode). Set MODEL/HW to YOUR radio.
MODEL ?= D878UV
HW    ?= V100
spi: monitor.bin
	python3 ../tools/make_spi.py monitor.bin aesfh_monitor --model $(MODEL) --hw $(HW)

# Flash over USB-serial bootloader with OUR flasher (no ST-Link). Radio in PF3+PTT update mode.
# Set PORT / MODEL / HW for your radio; needs BENCH=1.  Dry-run (no hardware, no BENCH=1): make flash-serial PORT=--dry-run
PORT ?= /dev/ttyACM0
flash-serial: monitor.bin
	@[ "$(PORT)" = --dry-run ] || $(BENCH_ONLY) python3 ../tools/flash_serial.py monitor.bin $(PORT) --model $(MODEL) --hw $(HW)

# THE TARGETS THAT REACH PAST THIS CHECKOUT (a radio, a programmer, the lab, a container) refuse without BENCH=1 — the
# rule and its two checks are ../bench_guard.mk. A flash-serial dry run opens no port, so it needs no opt-in.
BENCH_TARGETS := flash wirecheck wirerecord bootcheck $(if $(filter --dry-run,$(PORT)),,flash-serial)
include ../bench_guard.mk

# ...and a new such target cannot slip in unguarded. benchguardcheck (order-only, every build) finds every recipe line of
# the two firmware Makefiles that runs a program reaching past the checkout (a programmer, ssh, a container, a lab or
# radio tool; a host self-test is not one) and fails on any without $(BENCH_ONLY). It also fails if it finds fewer such
# lines than the seven guarded today (a scan that matches nothing proves nothing), and its proof runs with it: the
# guard dropped from an existing line, a new ssh line and a new lab-tool line must each be found.
# BENCH_SCAN,1 prints every such line, BENCH_SCAN,0 only the unguarded ones.
BENCH_SCAN = awk -v all=$(1) 'substr($$0,1,1) == "\t" && $$0 !~ /^\t@?\#/ && $$0 !~ /--selftest/ && \
  $$0 ~ /(^|[^A-Za-z0-9_.\/-])(openocd|ssh|scp|rsync|docker|podman|toolbox|st-flash)( |$$)|python3 [^ ]*(golden_wire|flash_serial|bootcheck|dfu_send|monitor_console|mon_client|nandtool|read_codeplug)\.py/ && \
  (all || index($$0, "$$(BENCH_ONLY)") == 0) { print FILENAME ":" FNR ": " $$0 }'
# THE COMPILER MUST BE GCC 16 OR NEWER, and this says so before any gate runs: the release was built and bench-tested
# with GCC 16.2, and a different compiler is a different image on timing-sensitive code. (GCC 14 code is about 2.2 KB
# larger; since the console text is compressed, Ubuntu 26.04's arm-none-eabi-gcc 14.2 links with ~51 KB free, but its
# image has not been qualified on hardware.) First in monitor.elf's order-only
# list. Its proof: TOOLCHAIN_MIN=99 must make it refuse (the fault injection, below), and the real compiler must pass.
TOOLCHAIN_MIN ?= 16
toolchaincheck:
	@v=$$($(CC) -dumpversion 2>/dev/null | cut -d. -f1); \
	 if [ -z "$$v" ]; then echo "toolchaincheck: $(CC) not found — install arm-none-eabi-gcc $(TOOLCHAIN_MIN) or newer (docs/developer/building.md)"; exit 1; fi; \
	 if [ "$$v" -lt $(TOOLCHAIN_MIN) ]; then echo "toolchaincheck: $(CC) is GCC $$v; CICADA needs $(TOOLCHAIN_MIN) or newer — the release was built and bench-tested with GCC 16.2; an older compiler's image is not qualified on hardware. See docs/developer/building.md (an Arch Linux container works)."; exit 1; fi; \
	 [ "$(TOOLCHAIN_MIN)" = 99 ] || { $(MAKE) -s --no-print-directory toolchaincheck TOOLCHAIN_MIN=99 >/dev/null 2>&1 && { echo "toolchaincheck BROKEN: it accepted GCC $$v against a minimum of 99"; exit 1; }; }; \
	 [ "$(TOOLCHAIN_MIN)" = 99 ] || echo "toolchaincheck: PASS — $(CC) is GCC $$v (needs $(TOOLCHAIN_MIN)+); a minimum of 99 is refused"

# THE HOST COMMANDS THE RECIPES CALL MUST EXIST, and this says so before any gate runs. A recipe that calls a missing
# command does not stop: `cmp -s a b || FAIL` fails a check that holds, and `if cmp -s orig mut; then FAIL` or `! cmp -s`
# passes a guard that never ran. archlinux:latest has no diffutils, so every CI run until 2026-12-04 ran without cmp
# (~300 "cmp: command not found" a run): ztextcheck failed on two identical images, and the "mutant did not apply"
# guards of 27 host tests never ran. Listed as command:package. Its proof: a planted missing command must be refused,
# and the real list must pass. Beside toolchaincheck, first in monitor.elf's order-only list.
HOST_CMDS ?= cmp:diffutils diff:diffutils python3:python git:git sha256sum:coreutils timeout:coreutils strings:binutils qemu-arm:qemu-user openssl:openssl
hostcmdcheck:
	@miss=; for p in $(HOST_CMDS); do command -v "$${p%%:*}" >/dev/null 2>&1 || miss="$$miss $${p%%:*} (package $${p#*:})"; done; \
	 [ -z "$$miss" ] || { echo "hostcmdcheck: missing host command(s):$$miss — the gates call them, and without them a check passes or fails without running (docs/developer/building.md)"; exit 1; }; \
	 case "$(HOST_CMDS)" in *cicada-no-such-command*) exit 0;; esac; \
	 $(MAKE) -s --no-print-directory hostcmdcheck HOST_CMDS="$(HOST_CMDS) cicada-no-such-command:none" >/dev/null 2>&1 && { echo "hostcmdcheck BROKEN: it accepted a missing command"; exit 1; }; \
	 echo "hostcmdcheck: PASS — $(words $(HOST_CMDS)) host commands present; a planted missing command is refused"

benchguardcheck:
	@n=$$($(call BENCH_SCAN,1) Makefile ../blink/Makefile | wc -l); bad=$$($(call BENCH_SCAN,0) Makefile ../blink/Makefile); \
	 [ -z "$$bad" ] || { echo "benchguardcheck FAILED — a recipe reaches past the checkout without \$$(BENCH_ONLY) (../bench_guard.mk):"; echo "$$bad"; exit 1; }; \
	 [ $$n -ge 7 ] || { echo "benchguardcheck BROKEN — it finds $$n such recipe lines; the two Makefiles have 7"; exit 1; }; \
	 t=golden_wire; sed "s|@\$$(BENCH_ONLY) \(python3 [^ ]*$$t\.py check\)|\1|" Makefile > /tmp/mon_bguard_mut1.mk; \
	 ! cmp -s Makefile /tmp/mon_bguard_mut1.mk || { echo "  benchguardcheck BROKEN: its mutant 1 did not remove the wirecheck guard"; exit 1; }; \
	 printf 'zz:\n\t%s somewhere true\n' "s""sh" > /tmp/mon_bguard_mut2.mk; printf 'zz:\n\t@python3 ../../tools/%s.py check x\n' $$t > /tmp/mon_bguard_mut3.mk; \
	 for m in 1 2 3; do [ -n "$$($(call BENCH_SCAN,0) /tmp/mon_bguard_mut$$m.mk)" ] || { echo "  FAULT-INJECT FAILED: benchguardcheck did not find planted fault $$m"; exit 1; }; done; \
	 echo "benchguardcheck: PASS — $$n recipe lines reach past the checkout, all behind \$$(BENCH_ONLY); 3 planted faults found"

# THE RELEASE IMAGE. `make release` builds the published firmware into release/ (git-ignored):
#   monitor.bin, CICADA_D878UV.{spi,CDI,CDD} (AT-D878UV), CICADA_D878UVII_Plus.{spi,CDI,CDD} (AT-D878UVII Plus), SHA256SUMS.
# It is the bench image's own compile plus -DCICADA_RELEASE, which compiles out every console print of seed or key
# material (the `dmr2 rxcap dump` session seed). Its prerequisite is monitor.bin, so every gate, host test and post-link
# check of the bench image runs first; the release ELF then gets the same four post-link checks itself.
# Refused on a dirty tree, a hand-set stamp, a fault build or EXTRA flags (a published image traces to one commit and is
# a plain build): at parse time when `release` is asked for, so nothing is built first, and again in the recipe.
# Two checks hold the flag to its purpose: the release image lacks the seed print and the bench image has it (a flag
# that did not take fails), and the two images define the same symbols, all the same size except RELEASE_CHANGES (a
# second release-only difference must be listed here on purpose; GCC's switch tables are compared by size, because
# their CSWTCH.<n> names carry a counter that any removed code renumbers). g_zt_txt is the compressed console text: it
# loses the seed print's strings (zeroed in place) and gains the release header's, appended; it is laid out on the bench
# image's offsets (ztext.py --like), so no other function's text constants move. Everything is made in release.tmp/ and
# becomes release/ only when every check has passed, so a failed run leaves no image that looks finished. The ELF and
# map stay beside monitor.elf (monitor-release.elf/.map): the ELF carries debug paths and is not a release file.
# The .spi model strings are the stock packages' (firmware/tools/make_spi.py). Both models' bootloaders report
# D878UV / V100; the UVII Plus package carries D878UV2, as the vendor's does.
RELEASE_ELF     := monitor-release.elf
RELEASE_CHANGES := cmd_dmr2 g_zt_txt
RELEASE_PKGS    := CICADA_D878UV:D878UV CICADA_D878UVII_Plus:D878UV2
comma := ,
RELEASE_LDFLAGS  = $(patsubst -Wl$(comma)-Map=monitor.map,-Wl$(comma)-Map=monitor-release.map,$(LDFLAGS))
RELEASE_REFUSED  = $(strip $(if $(findstring *,$(BUILD_VER)),the tree is dirty ($(BUILD_VER)): commit then make release,$(if \
                   $(filter-out file,$(origin BUILD_VER) $(origin BUILD_DATE) $(origin BUILD_EPOCH)),the build stamp was set by hand,$(if \
                   $(strip $(BUILD_FAULTS) $(EXTRA)),a fault build or EXTRA flags ($(strip $(BUILD_FAULTS) $(EXTRA))): a release is a plain build,))))
ifneq ($(filter release,$(MAKECMDGOALS)),)
ifneq ($(RELEASE_REFUSED),)
$(error make release: REFUSED — $(RELEASE_REFUSED))
endif
endif
# the defined symbols of an ELF as "name size", GCC's CSWTCH.<n> counter dropped, sorted (the symbol comparison below)
RELEASE_SYMS = $(CROSS)nm -S --defined-only $(1) | awk 'NF==4{n=$$4; sub(/^CSWTCH\.[0-9]+$$/,"CSWTCH",n); print n, $$2}' | sort
release: monitor.bin
	@[ -z "$(RELEASE_REFUSED)" ] || { echo "release: REFUSED — $(RELEASE_REFUSED)"; exit 1; }
	rm -rf release release.tmp monitor-release.elf monitor-release.map && mkdir -p release.tmp
	$(CC) $(CFLAGS) -DCICADA_RELEASE $(EXTRA) $(FAULTFLAG) -DMON_ZTEXT -E main.c -o $(ZT_DIR)/main-release.i   # = monitor.elf's lines + the flag
	$(ZTEXT) build $(ZT_DIR)/main-release.i $(ZT_DIR)/main-release.z.i --manifest $(ZT_DIR)/main-release.zt.json --like $(ZT_DIR)/main.zt.json
	$(CC) $(CFLAGS) -DCICADA_RELEASE $(EXTRA) $(FAULTFLAG) $(RELEASE_LDFLAGS) $(patsubst main.c,$(ZT_DIR)/main-release.z.i,$(SRC)) $(MLKEM_OBJ) -o $(RELEASE_ELF) -lgcc   # + ML-KEM's objects, as monitor.elf links them
	$(OBJCOPY) -O binary $(RELEASE_ELF) release.tmp/monitor.bin
	@elf=$(RELEASE_ELF); $(NOVFP_SH)
	@python3 ../../tools/txrx_census.py $(RELEASE_ELF)
	@python3 ../../tools/check_ramfunc_calls.py $(RELEASE_ELF)
	@python3 ../../tools/check_hot_flash.py $(RELEASE_ELF)
	@python3 ../../tools/check_ztext.py --release
	@# the console text is compressed: `ztext.py has` looks in the image's plain bytes and in its decoded text
	@$(ZTEXT) has monitor.elf monitor.bin 'RXCAP session seed=' || { echo "release: CHECK BROKEN — the bench image has no seed print to remove"; exit 1; }
	@! $(ZTEXT) has $(RELEASE_ELF) release.tmp/monitor.bin 'RXCAP session seed=' || { echo "release: FAILED — the release image still prints the rxcap seed"; exit 1; }
	@$(ZTEXT) has $(RELEASE_ELF) release.tmp/monitor.bin 'RXCAP session localslot=' || { echo "release: FAILED — the release image lost the rxcap header"; exit 1; }
	@$(call RELEASE_SYMS,monitor.elf) > release.tmp/.sym-bench && $(call RELEASE_SYMS,$(RELEASE_ELF)) > release.tmp/.sym-release || exit 1; \
	 b=$$(awk '{print $$1}' release.tmp/.sym-bench | sort -u); r=$$(awk '{print $$1}' release.tmp/.sym-release | sort -u); \
	 ch=$$(diff release.tmp/.sym-bench release.tmp/.sym-release | awk '/^[<>]/{print $$2}' | sort -u | tr '\n' ' '); \
	 rm -f release.tmp/.sym-bench release.tmp/.sym-release; \
	 [ -n "$$b" ] && [ "$$b" = "$$r" ] || { echo "release: FAILED — the release image does not define the same symbols as the bench image"; exit 1; }; \
	 [ "$$(echo $$ch)" = "$(RELEASE_CHANGES)" ] || { echo "release: FAILED — symbols that differ in size: [$$(echo $$ch)], want [$(RELEASE_CHANGES)]"; exit 1; }; \
	 echo "release: the same $$(echo "$$b" | wc -l) symbols as the bench image, only $(RELEASE_CHANGES) differs in size; the rxcap seed print is gone"
	@for p in $(RELEASE_PKGS); do python3 ../tools/make_spi.py release.tmp/monitor.bin release.tmp/$${p%%:*} --model $${p#*:} --hw V100 >/dev/null || exit 1; \
	   echo "release: $${p%%:*}.{spi,CDI,CDD}  model $${p#*:} / V100"; done
	@cd release.tmp && sha256sum monitor.bin *.spi *.CDI *.CDD > SHA256SUMS && sha256sum -c --quiet SHA256SUMS
	@# the gates find files BY NAME under this directory; the release's monitor.bin must stay invisible to them (fwsrc _SKIP_TOP)
	@python3 -c "import sys; sys.path.insert(0, '../../tools'); import fwsrc; fwsrc.names()" \
	  || { echo "release: FAILED — the gates' file index (tools/fwsrc.py) sees the release folder: every later build would fail"; exit 1; }
	@mv release.tmp release
	@sz=$$(stat -c %s release/monitor.bin); echo "release $(BUILD_VER) $(BUILD_DATE) -> release/: monitor.bin $$sz B (bench image $$(stat -c %s monitor.bin) B) = $$((sz * 1000 / $(FLASH_REGION) / 10)).$$((sz * 1000 / $(FLASH_REGION) % 10))% of $(FLASH_REGION) B"
	@cat release/SHA256SUMS

# Host self-check of the Stage-1 keying frame bytes (no hardware needed).
frames: tests/sct_frames_test.c
	gcc -O2 -Wall tests/sct_frames_test.c -o /tmp/sct_frames_test && /tmp/sct_frames_test

# Host self-check of the AMBE crypt LAYOUTS (no hardware needed). Exercises the SHIPPED
# dispatch in src/radio/ambe_layout.h, which src/radio/voice.inc.c also uses — not a copy. Exists because
# `voice dmr cryptlayout 2` shipped UNREACHABLE and two on-air arms turned out to be one arm.
# Run this after ANY edit to the crypt span; the bench cannot tell you a layout aliased.
ambelayout: tests/ambe_layout_test.c src/radio/ambe_layout.h
	gcc -O2 $(HOSTW) -I. tests/ambe_layout_test.c -o /tmp/ambe_layout_test && /tmp/ambe_layout_test
	@# R-C3: the clear-call voice-bits helper — each mutant must FAIL the test (nibble not reversed / byte 8's high nibble lost)
	@for m in AMBE_FAULT_NIB_NOT_REVERSED AMBE_FAULT_NIB_CLOBBERS_HIGH; do \
	  gcc -O2 -w -I. -D$$m tests/ambe_layout_test.c -o /tmp/ambe_layout_test_mut || { echo "  FAULT-INJECT BROKEN: $$m does not compile"; exit 1; }; \
	  if /tmp/ambe_layout_test_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$m passed ambe_layout_test"; exit 1; fi; \
	done

# Host self-check of the DMR LC-burst / PI decode (no hardware). The parser is INERT on the
# bench until the SCT emits the 0x77/TYPE-0x30 burst, so this is the ONLY thing that can catch a
# wrong byte offset before it becomes a wrong answer. Shares src/radio/lc_pi.h with the firmware.
lcpi: tests/lc_pi_test.c src/radio/lc_pi.h
	gcc -O2 $(HOSTW) -I. tests/lc_pi_test.c -o /tmp/lc_pi_test && /tmp/lc_pi_test

# Host self-check of the NUMBER PARSING + the TX key-down clamp (no hardware). Exercises the
# SHIPPED src/console/monparse.h that src/platform/io.inc.c aliases. Each case is a real hazard: a
# hex parse of `ptt freq 436325` arms a garbage frequency, a `rf rxwatch d60` that silently falls back
# to the 20 s default voids a live run, and the TX-safety ceiling.
parse: tests/monparse_test.c src/console/monparse.h
	gcc -O2 $(HOSTW) -I. tests/monparse_test.c -o /tmp/monparse_test && /tmp/monparse_test
	@gcc -O2 -w -I. -DMP_FAULT_NUM_WRAPS tests/monparse_test.c -o /tmp/monparse_test_mut || { echo "  FAULT-INJECT BROKEN: MP_FAULT_NUM_WRAPS does not compile"; exit 1; }; \
	  if /tmp/monparse_test_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: a wrapping parse_num passed"; exit 1; fi
	@gcc -O2 -w -I. -DMP_FAULT_OK_OVERWRITTEN tests/monparse_test.c -o /tmp/monparse_test_mut2 || { echo "  FAULT-INJECT BROKEN: MP_FAULT_OK_OVERWRITTEN does not compile"; exit 1; }; \
	  if /tmp/monparse_test_mut2 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: a parse that overwrites ok passed"; exit 1; fi

# Host self-check of the per-frequency 0x39 MODULATOR TAIL (no hardware). Exercises the SHIPPED
# modcal_tail.h. Two vectors validate against stock (@400 identity, @439 = 0x05be from the stock computation);
# the rest lock behaviour so a refactor cannot move a modulator gain unnoticed.
modcal: tests/modcal_tail_test.c src/radio/modcal_tail.h
	gcc -O2 $(HOSTW) -I. tests/modcal_tail_test.c -o /tmp/modcal_tail_test -lm && /tmp/modcal_tail_test

# FP-USE CENSUS. Two separate things, and conflating them was a mistake worth preventing:
#   (a) FP ARITHMETIC — must stay ZERO. dmr_modcal_tail now computes in DOUBLE, transcribed from
#       stock; on a single-precision-only Cortex-M4F that becomes __aeabi_ddiv/dmul/
#       dadd/dsub/d2iz/ui2d, the very routines stock itself calls. Reintroducing float MATH here
#       would silently change a modulator gain, so this half is a hard FAIL.
#   (b) FP REGISTER USE — currently NON-ZERO and reported, not failed. GCC emits `vldr/vstr d7` as an
#       8-byte block move (which functions get one depends on the compiler; ed25519's modL, for one). Those set CONTROL.FPCA exactly
#       as arithmetic does, so the FP context is NEVER confined to the modulator maths — which is
#       why PendSV_Handler now saves the FP context per thread rather than relying on "no floats".
# THE COMPRESSED CONSOLE TEXT PRINTS WHAT THE SOURCE SAYS (see ZT_DIR above). POST-LINK: it reads monitor.elf.
#   check_ztext.py: every rewritten call decoded on the host by the firmware's own decoder against its literal (read by
#   the host compiler), and every string decoded out of the image's tables by an independent decoder. Its --selftest
#   (run with the other gates' by gateselftests) plants a decoder fault, a flipped code, a wrong expected literal, a
#   changed image byte and a rewrite that found too few calls, on a synthetic unit, and each must FAIL.
#   Then the route itself: main.c compiled through its unmodified preprocessed text must be the same image, byte for
#   byte, as main.c compiled directly (and must differ from monitor.bin, or the comparison proves nothing).
#   The two identity images carry the console text UNCOMPRESSED, ~50 KB more than monitor.bin, so they link into an app
#   region 64 KB longer (ZT_ID_LD: the app script with that one length raised, and the two asserts that bound the real
#   region's length dropped). They are compared with each other and never flashed; monitor.elf links into the real
#   region with every assert, so the image that ships is bounded as before. Without it the check failed whenever the
#   plain image outgrew the flash, which says nothing about the rewrite.
ZT_ID_LD      = $(ZT_DIR)/ident_app.ld
ZT_ID_LDFLAGS = $(patsubst $(BLINK)/gd32f303_app.ld,$(ZT_ID_LD),$(patsubst -Wl$(comma)-Map=monitor.map,-Wl$(comma)-Map=$(ZT_DIR)/ident.map,$(LDFLAGS)))
ztextcheck: monitor.elf
	@python3 ../../tools/check_ztext.py
	@sed -e 's/^\(  FLASH (rx)  : ORIGIN = 0x[0-9A-Fa-f]*, LENGTH = [0-9]*K\)/\1 + 64K/' \
	     -e '/^ASSERT(ORIGIN(FLASH) + LENGTH(FLASH) <= _cfg_pages_base,/,+1d' -e '/^ASSERT(_dfu_stage_base + LENGTH(FLASH) <= _font_base,/,+1d' \
	     $(BLINK)/gd32f303_app.ld > $(ZT_ID_LD)
	@[ "$$(grep -c 'LENGTH = [0-9]*K + 64K' $(ZT_ID_LD))" = 1 ] && ! grep -q '^ASSERT(.*LENGTH(FLASH)' $(ZT_ID_LD) \
	 || { echo "ztextcheck BROKEN: the identity link script was not made (the app script's FLASH line or its two length asserts moved)"; exit 1; }
	@$(CC) $(CFLAGS) $(EXTRA) $(FAULTFLAG) -E main.c -o $(ZT_DIR)/ident.i \
	 && $(CC) $(CFLAGS) $(EXTRA) $(FAULTFLAG) $(ZT_ID_LDFLAGS) $(SRC) $(MLKEM_OBJ) -o $(ZT_DIR)/ident-c.elf -lgcc > $(ZT_DIR)/ident.log 2>&1 \
	 && $(CC) $(CFLAGS) $(EXTRA) $(FAULTFLAG) $(ZT_ID_LDFLAGS) $(patsubst main.c,$(ZT_DIR)/ident.i,$(SRC)) $(MLKEM_OBJ) -o $(ZT_DIR)/ident-i.elf -lgcc >> $(ZT_DIR)/ident.log 2>&1 \
	 || { tail -20 $(ZT_DIR)/ident.log; echo "ztextcheck FAILED: the identity build does not compile"; exit 1; }
	@$(OBJCOPY) -O binary $(ZT_DIR)/ident-c.elf $(ZT_DIR)/ident-c.bin && $(OBJCOPY) -O binary $(ZT_DIR)/ident-i.elf $(ZT_DIR)/ident-i.bin
	@cmp -s $(ZT_DIR)/ident-c.bin $(ZT_DIR)/ident-i.bin || { echo "ztextcheck FAILED: main.c compiled through its preprocessed text is a different image — the rewrite would not be the only change"; exit 1; }
	@$(OBJCOPY) -O binary monitor.elf $(ZT_DIR)/ident-z.bin && ! cmp -s $(ZT_DIR)/ident-c.bin $(ZT_DIR)/ident-z.bin \
	 || { echo "ztextcheck BROKEN: the compressed image equals the plain one — the comparison above proves nothing"; exit 1; }
	@rm -f $(ZT_DIR)/ident*.elf $(ZT_DIR)/ident*.bin $(ZT_DIR)/ident.map $(ZT_DIR)/ident.i $(ZT_ID_LD)
	@echo "ztextcheck: PASS — main.c compiled through its preprocessed text is main.c compiled directly, byte for byte (so the rewrite is the only change)"

# A RAM FUNCTION MUST NEVER BRANCH INTO FLASH. ramfunc_dfu_install rewrites the
#   app while running; a `static inline` wdt_kick_now compiled as a veneer call into the page it had just
#   overwritten, and bricked radios whenever old/new images differed there. POST-LINK (reads the .elf),
#   so it gates the .bin. Prove it: `--selftest`, or remove always_inline from wdt_kick_now.
ramfunccheck: monitor.elf
	@python3 ../../tools/check_ramfunc_calls.py monitor.elf

# the HOT PATH runs from the first 256 KB (GD32F30x: no fetch wait only there; measured AES 6.7x, HMAC
# 1.5x slower past 0x08040000). gd32f303_app.ld pins the ONE named list; this post-link check fails an image that lets any of
# it land past the line, or whose list lost an anchor. A POST-LINK check, so it gates the .bin (as novfp).
hotflashcheck: monitor.elf
	@python3 ../../tools/check_hot_flash.py monitor.elf
# regenerate the real-time pin list from the built image's call-graph closure (check_hot_flash.py ROOTS /
# EXCLUDE / CUT decide what is real-time); then relink and commit firmware/blink/hot_path.ld with the change.
# hotpath-update reads only the linked image, so it links one WITHOUT the gates (GATES=): it used to wait ~40 min of
# gates for a 2-min link (#133). The gates still run in front of the next `make` (they are phony order-only prerequisites).
hotpath-update:
	@$(MAKE) --no-print-directory monitor.elf GATES=
	@python3 ../../tools/check_hot_flash.py monitor.elf --update
# The test is one shell command on the ELF named by $$elf, so the bench image (`novfp`) and the release image (`make
# release`) run the same one.
NOVFP_SH = m=$$($(CROSS)objdump -d $$elf | grep -cE '\sv(add|sub|mul|div|cvt|sqrt|neg|abs|cmp|fma|fms|nmla|nmls)\.(f32|f64)' || true); \
	 r=$$($(CROSS)objdump -d $$elf | grep -cE '\svldr|\svstr|\svmov|\svpush|\svpop' || true); \
	 echo "novfp: FP arithmetic = $$m (must be 0)   FP register moves = $$r (informational)"; \
	 if [ "$$r" != "0" ]; then echo "  note: $$r vldr/vstr block-moves set CONTROL.FPCA -> the PendSV FP-context save is REQUIRED (P0-1)"; fi; \
	 if [ "$$m" = "0" ]; then echo "novfp: PASS"; else \
	   echo "novfp: FAIL - floating-point MATH reintroduced; dmr_modcal_tail must stay double/soft:"; \
	   $(CROSS)objdump -d $$elf | grep -E '\sv(add|sub|mul|div|cvt)\.(f32|f64)' | head; exit 1; fi
novfp: monitor.elf
	@elf=monitor.elf; $(NOVFP_SH)

# TIER 2 — HOST-SIDE SCT WIRE CHECK. `make wirecheck` is the strongest guard in this tree but
# needs BOTH RADIOS FLASHED, so it cannot gate a commit. This runs the BYTE-AND-ORDER half on the
# host in milliseconds by #including the real src/radio/sct.inc.c (walker + trunk + arbiter + framing + the HPI
# strobes) over a fake MCU, and capturing through the firmware's OWN g_hpicap instrumentation — the
# same point `sct tape` dumps and golden_wire.py parses, so host and bench output are comparable by
# construction. Every emitted line is additionally cross-checked against golden/dmr_tx.json.
# Note: TIMING IS NOT COVERED: a change can regress the transmitter (carrier-on 17% -> 26%, measured) while
#   changing ZERO bytes. `make wirecheck` on hardware remains the only guard for that half.
wirehost:
	python3 ../../tools/wirehost_check.py

# schedhost: run the SHIPPED burst scheduler (src/radio/tx_sched.inc.c) on the host and check the
# properties the architecture port is supposed to have — PI once per superframe as a prologue, ONE
# burst per slot, bounded ring, PI bytes the real RX parser accepts, converge without PROCESS_MODE.
# wirehost only covers the TX arm's 7 frames, so it cannot see any of that.
# the ready-for-next counted for any TYPE; the CHAN_D walker's head over-read (src/radio/sct.inc.c)
# the message-complete report counted for a 0x40 reply too (sct_17_is_txdone, src/radio/sct.inc.c)
SCHED_MUTS = RDY43_FAULT_TYPE_BLIND HPI_HEAD_FAULT_TWO TXDONE_FAULT_ANY_TYPE RXT_FAULT_OWED_ARM_NOT_AT_HEADER
schedhost:
	@gcc -std=gnu11 -w -DMON_HOST_BUILD -I. -I../../crypto-core tests/schedhost.c -o /tmp/schedhost && /tmp/schedhost > /tmp/schedhost.out; rc=$$?; tail -1 /tmp/schedhost.out; \
	  [ $$rc -eq 0 ] || { grep -E "FAIL" /tmp/schedhost.out; exit 1; }   # the test's own exit code (`| tail -1` would take tail's)
	@for d in $(SCHED_MUTS); do \
	  gcc -std=gnu11 -w -DMON_HOST_BUILD -D$$d -I. -I../../crypto-core tests/schedhost.c -o /tmp/schedhost_mut \
	    || { echo "  FAULT-INJECT BROKEN: -D$$d does not COMPILE"; exit 1; }; \
	  if /tmp/schedhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -D$$d passed schedhost"; exit 1; fi; done

# dtmfhost: the digit map and every way OUT of a digit. No host can tell you whether a far end
# hears the tone; what it CAN tell you is that the bytes are right and that the tone is always gated
# off — a tone left on is a radio transmitting continuously, which is the one failure here with a
# cost beyond "it did not work".
dtmfhost:
	@gcc -O2 $(HOSTW) -std=gnu11 -DMON_HOST_BUILD -I. tests/dtmfhost.c -o /tmp/mon_dtmfhost && /tmp/mon_dtmfhost | tail -1

# the FH dwell schedule decides which channel two radios meet on and which AES key slot they
# use, and it had NO host test at all. Pure integer maths over the shared clock, so it is provable
# exhaustively — including the load-bearing one: at the SHIPPED constants it must be arithmetically
# identical to the uniform schedule it replaces, over a full day of seconds.
hopschedhost:
	@gcc -O2 $(HOSTW) -std=gnu11 tests/hopschedhost.c -o /tmp/mon_hopschedhost && /tmp/mon_hopschedhost | tail -1

# src/peripherals/gps_nmea.inc.c is NOT #included by main.c — nothing calls it, so the firmware image
# is byte-identical with it present. THIS harness is what compiles and tests it on every build, so it
# cannot rot while it waits for the USART1 wiring. A parser that will one day set the clock
# from bytes off a wire is tested on REJECTION hardest: 275 single-byte mutations must all be refused.
# Prove the gate: break gps_rmc_epoch and `make gpshost` must fail.
gpshost:
	@gcc -O2 $(HOSTW) -std=c11 tests/gpshost.c -o /tmp/mon_gpshost && /tmp/mon_gpshost > /dev/null

# the sub-second RTC arithmetic. Prove the gate: reverse the divider direction in
# src/hopping/rtc_fine.inc.c (use `div` where `psc - div` stands) and `make rtcfinehost` must fail.
rtcfinehost:
	@gcc -O2 $(HOSTW) -std=c11 tests/rtcfinehost.c -o /tmp/mon_rtcfinehost && /tmp/mon_rtcfinehost > /dev/null

# the CLOCK IS ACTUALLY WIRED. Guards a failure that is silent by construction.
rtcwiringcheck:
	@python3 ../../tools/check_rtc_wiring.py

# SCREENSHOTS OF THE REAL SCREENS. tests/uirender.c runs the firmware's OWN src/platform/st7735.c + src/ui/ui.inc.c +
# src/ui/splash.inc.c + menu stack against a framebuffer and consumes the ST7735 command stream, so the
# README's pictures cannot drift from the code that draws them. `make screens` regenerates them.
SCREENS = ../../assets/screens
screens:
	@gcc -DLCD_HOST -I. -O2 $(HOSTW) -std=c11 tests/uirender.c -o /tmp/mon_uirender
	@mkdir -p $(SCREENS) /tmp/mon_screens
	@OUTDIR=/tmp/mon_screens /tmp/mon_uirender
# Note: EVERY ppm the renderer emitted, never a hand-kept list. This was a fixed list of ten names, so a
# new scene rendered its ppm and then silently had no png produced — the renderer, this loop and
# check_screens_fresh.py each carried their own copy of the same list. tests/uirender.c's emit calls are
# the one source now; the other two follow it.
	@rm -f /tmp/mon_screens/*.stale
	@for f in /tmp/mon_screens/*.ppm; do \
	   s=`basename $$f .ppm`; \
	   python3 ../../tools/ppm2png.py $$f $(SCREENS)/$$s.png 3 >/dev/null; \
	 done
	@echo "  screens -> $(SCREENS)/*.png"

# The renders are committed, so they can go stale exactly like a comment. This regenerates them into
# a scratch directory and byte-compares; it is an order-only prerequisite of `make`.
screenscheck:
	@python3 ../../tools/check_screens_fresh.py
	@# the flicker gate's burst scene, proven (R-C3): a strip cache that survives ui_invalidate must FAIL it
	@mkdir -p /tmp/mon_screens_mut; gcc -DLCD_HOST -DUI_FAULT_HOME_NOT_INVALIDATED -I. -O2 -std=c11 -w tests/uirender.c -o /tmp/mon_uirender_mut \
	  || { echo "  FAULT-INJECT BROKEN: UI_FAULT_HOME_NOT_INVALIDATED does not compile"; exit 1; }
	@if OUTDIR=/tmp/mon_screens_mut /tmp/mon_uirender_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: UI_FAULT_HOME_NOT_INVALIDATED passed the flicker gate"; exit 1; fi
	@gcc -DLCD_HOST -DUI_FAULT_TOAST_STICKY -I. -O2 -std=c11 -w tests/uirender.c -o /tmp/mon_uirender_mut \
	  || { echo "  FAULT-INJECT BROKEN: UI_FAULT_TOAST_STICKY does not compile"; exit 1; }
	@if OUTDIR=/tmp/mon_screens_mut /tmp/mon_uirender_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: UI_FAULT_TOAST_STICKY passed the toast check"; exit 1; fi
	@# the Radio Check screen's text of record follows the glass (the Tools page's rows must not stay in it)
	@gcc -DLCD_HOST -DUI_FAULT_RC_RECORD_STALE -I. -O2 -std=c11 -w tests/uirender.c -o /tmp/mon_uirender_mut \
	  || { echo "  FAULT-INJECT BROKEN: UI_FAULT_RC_RECORD_STALE does not compile"; exit 1; }
	@if OUTDIR=/tmp/mon_screens_mut /tmp/mon_uirender_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: UI_FAULT_RC_RECORD_STALE passed the Radio Check record check"; exit 1; fi

# A RECIPE'S PARSER AND THE FIRMWARE'S OUTPUT ARE A CONTRACT, in BOTH directions. changed
# what `rtc` prints and silently broke rtcskew — the one recipe whose whole job is that clock.
# Table-driven, so a new recipe is a row rather than another gate.
recipeparsecheck:
	@python3 ../../tools/check_recipe_parsers.py

# A RECIPE THAT SENDS A COMMAND THE FIRMWARE DOES NOT HAVE gets "unknown command" back and carries
# on — the run completes and the probe answers nothing. No runtime symptom, so it needs a machine.
recipecmdcheck:
	@python3 ../../tools/check_recipe_commands.py

# THE GATES' OWN PROOFS RUN ON EVERY BUILD (R-C3, R-C4). A selftest nobody runs rots while its gate keeps
# printing PASS (an injection anchor lost in a reformat, a proof reporting MISSED). Seconds per build is a
# cheap price for the difference between a check and a comment that looks like one.
# THE GATES READ SOURCE AS TEXT, SO THEY PASS ON SOURCE THAT DOES NOT COMPILE. Every gate run starts with a syntax-only
# compile of every translation unit, and proves the check can fail (a broken snippet must be refused) before trusting it.
# the COMPILER'S EXIT CODE decides, not its text: grepping for 'error' would pass a missing cross compiler
# ("not found") and a translated message, and fail a warning that quotes `tone_error`. The proof runs
# the SAME command shape on a broken snippet (it must fail) and refuses up front when the compiler is absent.
compilecheck:
	@command -v $(firstword $(CC)) >/dev/null || { echo "compilecheck FAILED: $(firstword $(CC)) not found"; exit 1; }
	@printf 'int zz_compilecheck = ;\n' > .compilecheck_bad.c; if LC_ALL=C $(CC) $(CFLAGS) -fsyntax-only .compilecheck_bad.c >/dev/null 2>&1; then rm -f .compilecheck_bad.c; echo "compilecheck BROKEN: a syntax error compiled"; exit 1; fi; rm -f .compilecheck_bad.c
	@# EVERY translation unit of the image ($(SRC)), not main.c alone: a broken src/platform/st7735.c / src/platform/usb_cdc.c /
	@# startup / crypto file passed. Link errors are still the full build's (this is the fast front-of-line check).
	@for f in $(SRC); do LC_ALL=C $(CC) $(CFLAGS) -fsyntax-only $$f >/dev/null 2>.compilecheck.log || { grep -m8 -E 'error' .compilecheck.log; rm -f .compilecheck.log; echo "compilecheck FAILED: $$f does not compile"; exit 1; }; done; rm -f .compilecheck.log
	@# ...and the release variant of the amalgamation (-DCICADA_RELEASE, `make release`), so its branch cannot rot between releases
	@LC_ALL=C $(CC) $(CFLAGS) -DCICADA_RELEASE -fsyntax-only main.c >/dev/null 2>.compilecheck.log || { grep -m8 -E 'error' .compilecheck.log; rm -f .compilecheck.log; echo "compilecheck FAILED: main.c does not compile with -DCICADA_RELEASE"; exit 1; }; rm -f .compilecheck.log

gateselftests: compilecheck
	@python3 ../../tools/gateproof.py --selftest   # the mirror every gate proof runs in: a scratch file a parallel target deletes mid-copy is skipped, a real copy error is not
	@python3 ../../tools/audit_gates.py --selftests
	@python3 ../../tools/check_variant.py --selftest >/dev/null || { echo "check_variant --selftest FAILED (factory variant)"; exit 1; }
	@python3 ../../tools/check_callopen.py --selftest
	@python3 ../../tools/check_ramfunc_calls.py --selftest
	@python3 ../../tools/check_retired_cmds.py --selftest
	@python3 ../../tools/ztext.py --selftest >/dev/null || { echo "ztext --selftest FAILED (the console-text compressor: tokens, rewrite invariance, codec)"; exit 1; }
	@# ML-KEM-1024 (#129): the ACVP vector selector, and the OpenSSL cross-check (a wrong secret must be reported FAIL)
	@python3 ../../tools/gen_mlkem_kat.py --selftest >/dev/null || { echo "gen_mlkem_kat --selftest FAILED (ACVP vector selection)"; exit 1; }
	@python3 ../../tools/mlkem_xcheck.py --selftest >/dev/null || { echo "mlkem_xcheck --selftest FAILED (a wrong ML-KEM secret passed the OpenSSL cross-check)"; exit 1; }
	@python3 ../../tools/check_nand_write.py --selftest
	@python3 ../tools/mon_client.py --selftest >/dev/null || { echo "mon_client --selftest FAILED (reply framing)"; exit 1; }
	@# the NAND backup / arm / verify + font-load protocol (nandlib: CRC, chunk parser, image loader, arm control, fonts on
	@# a simulated radio), the user tool over it (nandtool: every action through the real Mon, each planted fault must FAIL it)
	@# and the bench recipe that runs that tool (nandcli)
	@python3 ../tools/nandlib.py --selftest >/dev/null || { echo "nandlib --selftest FAILED (NAND backup/arm/verify + font protocol)"; exit 1; }
	@python3 ../tools/nandtool.py --selftest >/dev/null || { echo "nandtool --selftest FAILED (user tool: backup/arm/fonts on a simulated radio)"; exit 1; }
	@# the bootloader packages `make release` ships: both models' headers = the stock layout, a truncated model must FAIL
	@python3 ../tools/make_spi.py --selftest >/dev/null || { echo "make_spi --selftest FAILED (.spi/.CDI headers vs the stock layout of both models)"; exit 1; }
	@python3 ../../bench/recipes/nandcli.py --selftest >/dev/null || { echo "nandcli --selftest FAILED (the bench recipe that runs the user NAND tool)"; exit 1; }
	@python3 ../../tools/tinysa.py --selftest >/dev/null || { echo "tinysa --selftest FAILED (command layer blocks on read(n))"; exit 1; }
	@python3 ../../tools/sct_flashdrv.py --selftest >/dev/null || { echo "sct_flashdrv --selftest FAILED (SCT baseband flash driver: erase/contract/ACK gates)"; exit 1; }
	@python3 ../../tools/iocap_stream.py --selftest >/dev/null || { echo "iocap_stream --selftest FAILED (unchecked stream start)"; exit 1; }
	@python3 ../../tools/iqpower.py --selftest >/dev/null || { echo "iqpower --selftest FAILED (HackRF power meter)"; exit 1; }
	@python3 ../../tools/check_hot_flash.py --selftest >/dev/null || { echo "check_hot_flash --selftest FAILED (the real-time pin closure)"; exit 1; }
	@python3 ../../tools/gr_demod.py --selftest >/dev/null || { echo "gr_demod --selftest FAILED (per-over carrier/deviation, over_stats)"; exit 1; }
	@python3 ../../tools/fmtone.py --selftest >/dev/null || { echo "fmtone --selftest FAILED (TBST on-air tone witness)"; exit 1; }
	@python3 ../../tools/fontgen.py --selftest >/dev/null || { echo "fontgen --selftest FAILED (font blob + stale-blob gate)"; exit 1; }
	@python3 ../../bench/recipes/rfarrive.py --selftest >/dev/null || { echo "rfarrive --selftest FAILED (sub-audio line parser)"; exit 1; }
	@python3 ../../bench/recipes/fhrejoin.py --selftest >/dev/null || { echo "fhrejoin --selftest FAILED (FH follow verdict: burst-FH counters vs the slow-FH dwell rule; the burst-FH skew control)"; exit 1; }
	@python3 ../../bench/recipes/flash.py --selftest >/dev/null || { echo "flash --selftest FAILED (flash-boot evidence capture)"; exit 1; }
	@python3 ../../bench/recipes/hrfsens.py --selftest >/dev/null || { echo "hrfsens --selftest FAILED (PI scorer / on-air sub-audio verdict)"; exit 1; }
	@python3 ../../bench/recipes/txtransport.py --selftest >/dev/null || { echo "txtransport --selftest FAILED (HackRF-vs-RX per-channel comparison / air burst labels / sustained window)"; exit 1; }
	@python3 ../../tools/burst_timing.py --selftest >/dev/null || { echo "burst_timing --selftest FAILED (burst/excursion timing, per-burst channels, de-hop)"; exit 1; }
	@python3 ../../tools/dmrgen.py --selftest >/dev/null || { echo "dmrgen --selftest FAILED (DMR burst generator: CRCs and Reed-Solomon parity vs an independent reference computation)"; exit 1; }
	@python3 ../../tools/refber.py --selftest >/dev/null || { echo "refber --selftest FAILED (payload-independent voice BER vs the HackRF reference)"; exit 1; }
	@# the PI-header parser alone (bench.py's full selftest needs GNU Radio + dsd-fme; this part is pure Python)
	@python3 -c "import sys; sys.path.insert(0, '../../tools'); import bench; sys.exit(0 if bench.pi_selftest() else 1)" || { echo "bench.pi_selftest FAILED (PI parser: CRC-damaged headers must be refused)"; exit 1; }
	@# two tool selftests nothing ran (R-C4): the stock menu-tree scanner (pure Python), and the mbelib-neo
	@# frame-label layout chancap writes into run.log as a verdict — that one needs libmbe-neo, so it says so LOUDLY where it is absent.
	@python3 ../../tools/stock_menu_tree.py --selftest >/dev/null || { echo "stock_menu_tree --selftest FAILED"; exit 1; }
	@if python3 -c "import sys; sys.path.insert(0, '../../tools'); import os, ambe_resynth as a; sys.exit(0 if all(os.path.exists(v) for v in a.LIBS.values()) else 1)" 2>/dev/null; then \
	   python3 ../../tools/ambe_resynth.py frames --selftest >/dev/null || { echo "ambe_resynth frames --selftest FAILED (NeoResult layout)"; exit 1; }; \
	 else echo "  Note: ambe_resynth frames --selftest NOT RUN on this host (no libmbe-neo) — run it in the lab toolbox before trusting chancap's frame labels"; fi
	@# iqreplay's in-channel envelope (anti-alias before decimating). It needs scipy, which not every build host
	@# has: there it says so LOUDLY (it is never a silent pass) — the lab toolbox runs it (`toolbox run python3 ... --selftest`).
	@if python3 -c "import scipy" 2>/dev/null; then python3 ../../tools/iqreplay.py --selftest >/dev/null || { echo "iqreplay --selftest FAILED (envelope: DC spike / alias floor)"; exit 1; }; \
	 else echo "  Note: iqreplay --selftest NOT RUN on this host (no scipy) — run it in the lab toolbox before trusting a +250 kHz envelope"; fi
	@# every RECIPE that declares a --selftest runs it here (R-C4): a recipe's parser can silently stop matching
	@# the firmware's output (ctlrx's reasm parser and seen=, for one).
	@for r in $$(grep -l -- '--selftest' ../../bench/recipes/*.py | grep -v '/selftest.py$$'); do \
	   out=$$(python3 $$r --selftest 2>&1) || { echo "$$out" | tail -40; echo "recipe selftest FAILED: $$r"; exit 1; }; done
	@# the bench selftest's HOST suites (T16-T28, radios stubbed) guard every teardown restore: run here too
	@python3 ../../bench/recipes/selftest.py --host >/dev/null || { echo "selftest.py --host FAILED (T16-T28 teardown restores + recipe arg checks, stubbed)"; exit 1; }
	@# the site file's members (the bench's monitor radios), the tx/rx aliases and every site refusal, each proven by a mutant
	@python3 ../../tools/benchlib.py --selftest >/dev/null || { echo "benchlib --selftest FAILED (site members, aliases, refusals)"; exit 1; }

# NO ORPHANED UNITS. Six finished, host-tested subsystems were sitting outside the image because
# nothing #included them; an orphan compiles clean, passes its host tests and shows no symptom.
unitwiringcheck:
	@python3 ../../tools/check_unit_wiring.py

# EVERY DMR TX KEY PATH ARMS THE TDMA SLOT GATE. One armed path out of three reads exactly
#   like a dead gate: 0 gated edges, TX unaffected, and the obvious conclusion points at the device.
slotgatecheck:
	@python3 ../../tools/check_slotgate_wiring.py

# THE MENU OWNS THE PANEL WHILE IT IS UP. ui_tick is the ONE renderer, so one guard covers every
#   painter — and without it the dashboard repaints over an open menu at ~33 Hz.
panelownercheck:
	@python3 ../../tools/check_panel_owner.py

# No radio NAME or SERIAL is hardcoded in executable code (R-S3).
#   A radio was swapped for a spare and the retired serial was still written as a literal in 22 live
#   files, incl. the call primitive every keyed recipe runs through — and it fails as "radio not
#   connected", which reads as a bench fault, not a stale literal. Comments may name radios freely:
#   that is provenance. Identity is resolved by benchlib.tx_id/rx_id/ref_id.
callopencheck:
	@python3 ../../tools/check_callopen.py

retiredcmdcheck:
	@python3 ../../tools/check_retired_cmds.py

radioidcheck:
	@python3 ../../tools/check_radio_ids.py

# USB STRING DESCRIPTORS ARE HAND-LENGTHED. A USB string is {len, 0x03, UTF-16LE...} and the length
#   is a BYTE COUNT the author maintains by hand — rename AESFH (5) -> CICADA (6) and leave the length
#   at 12 and the host reads a truncated name, or worse enumerates oddly. The by-id path every bench
#   tool resolves through is built from these strings, so a wrong one moves every radio's device path
#   at once. Checks length/type/UTF-16LE-ness and that the by-id name stays consistent.
usbstringscheck:
	@python3 ../../tools/check_usb_strings.py

# A HELPER'S RETURN ARITY AND ITS CALL SITES. rtcskew's `set=1` path died with "too many values to
#   unpack" on its FIRST run — after it had already written `rtc set` to both radios, so the clocks
#   were corrected while the recipe reported a traceback. `_read` gained a 3rd value with the
#   sub-second RTC  and the two call sites in that never-taken branch were missed. Python only
#   finds this by EXECUTING it, which is exactly what a rare branch on a keying bench does not get.
recipearitycheck:
	@python3 ../../tools/check_recipe_arity.py

# sct_wait_drain RETURNS A BITMASK (bit0=replied, bit1=real NAK) and must not be tested as a
#   boolean. sct_send_burst_43 tested `== 0`, so success required the SCT to stay SILENT — the
#   healthy case (answered, no NAK, mask==1) scored as failure, every control burst was judged
#   rejected, and `plan push` could never work. MEASURED: ctlb naks +1 while the SCT's own
#   sct-naks stayed 0 with last-ec=0x00.
drainmaskcheck:
	@python3 ../../tools/check_drain_mask.py

# An AT reply has no terminator: SILENCE frames it. Get that wrong and "no module fitted" and "we
# closed the frame too early" produce the same output — the exact ambiguity this check exists to remove.
FHB_MUTS = \
  's/    if (held == FHB_NONE || !sub_khz || fhb_band(sched_khz) == held) return sched_khz;/    return sched_khz;/' \
  's/fhb_band(sched_khz) == held) return sched_khz;/fhb_band(sched_khz) != held) return sched_khz;/' \
  's/    if (activity) {/    if (0) {/' \
  's/        if ((int32_t)(s->until - (now + FHB_DWELL_MS)) > 0) s->until = now + FHB_DWELL_MS;/        (void)0;/' \
  's/    if ((int32_t)(now - s->until) < 0) return 0;/    (void)0;/' \
  's/    return ctl_tk \&\& (uint32_t)(now - ctl_tk) < FHB_CTL_HOLD_MS;/    return 0;/' \
  's/    return ctl_tk \&\& (uint32_t)(now - ctl_tk) < FHB_CTL_HOLD_MS;/    return (uint32_t)(now - ctl_tk) < FHB_CTL_HOLD_MS;/'
# the channel's Hop Bands (Own band / Both): src/hopping/hopbands.h's rule, every setting x band x plan, + 3 mutants that must FAIL
HB_MUTS = HB_FAULT_BOTH_DROPS_A_BAND HB_FAULT_OWN_IGNORES_BAND HB_FAULT_NO_FALLBACK
hopbandshost:
	@gcc -O2 $(HOSTW) -std=c11 tests/hopbandshost.c -o /tmp/mon_hopbandshost && /tmp/mon_hopbandshost > /dev/null
	@n=0; for m in $(HB_MUTS); do n=$$((n+1)); \
	  gcc -O2 -w -std=c11 -D$$m tests/hopbandshost.c -o /tmp/mon_hopbandshost_mut || { echo "  FAULT-INJECT BROKEN: $$m does not compile"; exit 1; }; \
	  if /tmp/mon_hopbandshost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$m passed hopbandshost"; exit 1; fi; done; \
	  echo "hopbandshost: OK — $$n mutants (Both drops a band, Own ignores the band, no fallback) all FAIL"
# the main screen's font tables: src/ui/fontblob.h (the reader) decoded against fontgen's pre-packing reference, every
# refusal fb_check promises, tabular digits. Each mutant (sed on a copy of src/ui/fontblob.h) must make fonthost FAIL.
FONT_MUTS = \
  's/    if(fb_crc32(b, n - 4u) != fb_u32(b + n - 4u)) return FB_CRC;/    (void)0;/' \
  's/    return (i \& 1u) ? (v \& 0x0Fu) : (v >> 4);/    return (i \& 1u) ? (v >> 4) : (v \& 0x0Fu);/' \
  's/static inline unsigned fb_gadv(const uint8_t \*g){ return g\[6\]; }/static inline unsigned fb_gadv(const uint8_t *g){ return g[6] + 1u; }/' \
  "s/    if((flags \& FB_TABULAR) \&\& ch >= '0' \&\& ch <= '9' \&\& fc\[3\]) return fc\[3\];/    (void)0;/" \
  's/            if(bo < io || bo + (px + 1u) \/ 2u > n - 4u) return FB_BITMAP;/            (void)bo;/'
fonthost:
	@gcc -O2 $(HOSTW) -std=c11 tests/fonthost.c -o /tmp/mon_fonthost && /tmp/mon_fonthost > /dev/null || { /tmp/mon_fonthost; exit 1; }
	@n=0; for m in $(FONT_MUTS); do n=$$((n+1)); sed "$$m" src/ui/fontblob.h > /tmp/fontblob_mut.h; \
	  if cmp -s src/ui/fontblob.h /tmp/fontblob_mut.h; then echo "  FAULT-INJECT FAILED: fontblob mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -DFB_SRC='"/tmp/fontblob_mut.h"' tests/fonthost.c -o /tmp/mon_fonthost_mut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_fonthost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: fontblob mutant $$n passed fonthost"; exit 1; fi; done; \
	  echo "fonthost: OK — $$n mutants (CRC skipped, nibble order swapped, advance off by one, tabular ignored, bitmap bounds skipped) all FAIL"
# THE SMOOTHED-TEXT RENDERER (src/platform/st7735.c lcd_aa_box) == fontgen's own compositor, every pixel of every fixture box
# (cicada_a_boxes.txt), one window per box, exactly w*h pixels; no tables = lcd_text / lcd_text2x exactly. Each AA_MUTS line
# (sed on a copy of src/platform/st7735.c) must make aahost FAIL: blend rounding, overlap = last-writer, tabular centring dropped,
# glyph rows upside down, hero fallback at 1x, no panel clip, the 0x7F code drawn as a space in the fallback.
AA_MUTS = \
  's|    const unsigned r = ((f >> 11) \* a + (b >> 11) \* (15u - a) + 7u) / 15u;|    const unsigned r = ((f >> 11) * a + (b >> 11) * (15u - a)) / 15u;|' \
  's|                    if(a > (cov\[X\] \& 15u)) cov\[X\] = (uint8_t)(a \| (k << 4));|                    if(a) cov[X] = (uint8_t)(a \| (k << 4));|' \
  's|x0 = pen + fb_xoff(fc, g, ch, r->flags);|x0 = pen + fb_gox(g);|' \
  's|            const int gy = ry - fb_goy(g),|            const int gy = ry + fb_goy(g),|' \
  's|static unsigned aa_scale(uint8_t face){ return face == FB_HERO ? 2u : 1u; }|static unsigned aa_scale(uint8_t face){ (void)face; return 1u; }|' \
  's|    if(x + w > LCD_W) w = (uint16_t)(LCD_W - x);|    (void)0;|' \
  's|    if(c == FB_CH_DOT) c = .-.;|    if(0) c = 0;|' \
  's|? pn->col : bg;|? bg : bg;|' \
  's|return dx \* dx + dy \* dy <= r \* r + 1;|return 1;|'
aahost:
	@gcc -DLCD_HOST -I. -O2 $(HOSTW) -std=c11 tests/aahost.c -o /tmp/mon_aahost && /tmp/mon_aahost > /dev/null || { /tmp/mon_aahost; exit 1; }
	@n=0; for m in $(AA_MUTS); do n=$$((n+1)); sed "$$m" src/platform/st7735.c > /tmp/st7735_mut.c; \
	  if cmp -s src/platform/st7735.c /tmp/st7735_mut.c; then echo "  FAULT-INJECT FAILED: st7735 AA mutant $$n did not apply"; exit 1; fi; \
	  gcc -DLCD_HOST -O2 -w -std=c11 -I. -DST_SRC='"/tmp/st7735_mut.c"' tests/aahost.c -o /tmp/mon_aahost_mut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_aahost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: st7735 AA mutant $$n passed aahost"; exit 1; fi; done; \
	  echo "aahost: OK — $$n mutants (blend rounding, overlap last-writer, tabular centring, rows flipped, hero fallback 1x, no panel clip, fallback 0x7F, panel never drawn, square corners) all FAIL"
# the committed font blob was generated from the committed TTFs + fontgen's spec (source digest; no re-rasterising)
fontcheck:
	@python3 ../../tools/fontgen.py --check
fhbandhost:
	@gcc -O2 $(HOSTW) -std=c11 tests/fhbandhost.c -o /tmp/mon_fhbandhost && /tmp/mon_fhbandhost > /dev/null
	@n=0; for m in $(FHB_MUTS); do n=$$((n+1)); sed "$$m" src/hopping/fhband.h > /tmp/fhband_mut.h; \
	  if cmp -s src/hopping/fhband.h /tmp/fhband_mut.h; then echo "  FAULT-INJECT FAILED: fhband mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -DFHB_SRC='"/tmp/fhband_mut.h"' tests/fhbandhost.c -o /tmp/mon_fhbandhost_mut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_fhbandhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: fhband mutant $$n passed fhbandhost"; exit 1; fi; done; \
	  echo "fhbandhost: OK — $$n mutants (never substitutes, wrong band test, no hold on activity, no cut, flips every step, control rx ignored, never-stamped counts) all FAIL"
BT_MUTS = \
  's/if (st->op == BT_OP_PROBE \&\& !q->got) { q->s = 0; return BT_A_ABSENT; }/if (0) { }/' \
  's/if (!st->rep) { bt_seq_next(q, now); return BT_A_NONE; }/if (1) { bt_seq_next(q, now); return BT_A_NONE; }/' \
  "s/b\[21\] == 'S' \&\& b\[22\] == 'T') return -1;/b[21] == 'S' \&\& b[22] == 'T') return 1;/" \
  's/2000u, "AGHF=0" },/2000u, "AGHF=1" },/' \
  's/300u, "SPKEN=1" },/300u, "SPKEN=0" },/' \
  's/(st->op == BT_OP_AT_CONN \&\& !conn)/(st->op == BT_OP_AT_CONN \&\& 0)/' \
  "s/if (b != '+' \&\& b != 'O' \&\& b != 'E') { r->dropped++; return 0; }/if (0) { }/" \
  "s/if (b != '\\\\n') return 0;/if (b != '\\\\r') return 0;/"
bthost:
	@gcc -O2 $(HOSTW) -std=c11 tests/bthost.c -o /tmp/mon_bthost && /tmp/mon_bthost > /dev/null
	@n=0; for m in $(BT_MUTS); do n=$$((n+1)); sed "$$m" src/peripherals/bt.inc.c > /tmp/bt_mut.inc.c; \
	  if cmp -s src/peripherals/bt.inc.c /tmp/bt_mut.inc.c; then echo "  FAULT-INJECT FAILED: bt mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -DBT_SRC='"/tmp/bt_mut.inc.c"' tests/bthost.c -o /tmp/mon_bthost_mut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_bthost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: bt mutant $$n passed bthost"; exit 1; fi; done; \
	  echo "bthost: OK — $$n mutants (no ABSENT, boot x4 dropped, HOST as headset, ON in special mode AGHF=1, ON SPKEN=0, AUDIO=0 with nobody, leading noise kept, CR ends a line) all FAIL"

# The time-sync ESTIMATOR is trivially accurate (tolerance ~0.8 s, round trip tens of ms). What can be
# wrong is WHEN a correction is applied, from WHOM, and on how much evidence — so the POLICY is tested.
# the coarse set's rules, each removed in turn, must fail tshost
# no deadband: the deadband put back, a trim applied under a call, a correction of any size applied
# from one estimate — each must fail tshost too
TS_MUTS = \
  's/    else if (s->stratum != TS_STRATUM_NONE)                      a = TS_REJ_BOUND;/    else if (0) a = TS_REJ_BOUND;/' \
  's/    else if (in_call)                                            a = TS_DEFER;         \/\* never move/    else if (0) a = TS_DEFER; \/\* never move/' \
  's/    if (off_s <= TS_COARSE_MIN_S \&\& off_s >= -TS_COARSE_MIN_S) return TS__N;/    return TS__N;/' \
  's/    else if (peer_rank >= s->stratum)                            a = TS_REJ_STRATUM;/    else if (0) a = TS_REJ_STRATUM;/' \
  's/    if (clock_bad \&\& !we_master)                                 { s->synced = 0; s->stratum = TS_STRATUM_NONE; }/    (void)clock_bad;/' \
  's/a = (off_ms == 0 || in_call) ? TS_INSTEP : TS_TRIM; goto out; }/a = TS_INSTEP; goto out; }/' \
  's/a = (off_ms == 0 || in_call) ? TS_INSTEP : TS_TRIM; goto out; }/a = (off_ms == 0) ? TS_INSTEP : TS_TRIM; goto out; }/' \
  's/    if (ts_abs(off_ms) < TS_TRIM_MS)         { s->agree = 0;/    if (ts_abs(off_ms) < TS_STEP_MAX_MS)     { s->agree = 0;/'
tshost:
	@gcc -O2 $(HOSTW) -std=c11 tests/tshost.c -o /tmp/mon_tshost && /tmp/mon_tshost > /dev/null
	@n=0; for m in $(TS_MUTS); do n=$$((n+1)); sed "$$m" src/network/timesync_policy.inc.c > /tmp/ts_mut.inc.c; \
	  if cmp -s src/network/timesync_policy.inc.c /tmp/ts_mut.inc.c; then echo "  FAULT-INJECT FAILED: timesync mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -DTS_SRC='"/tmp/ts_mut.inc.c"' tests/tshost.c -o /tmp/mon_tshost_mut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_tshost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: timesync mutant $$n passed tshost"; exit 1; fi; done; \
	  echo "tshost: OK — $$n mutants (synced radio jumps, mid-call set, never coarse, from a timeless peer, bad own clock ignored; the deadband back, a trim under a call, any size from one estimate) all FAIL"; [ $$n -ge 8 ] || { echo "  FAULT-INJECT FAILED: only $$n timesync mutants ran (8 expected)"; exit 1; }

# SPAKE2 allows ONE guess per active interaction, so a 6-digit code is safe only while the radio
# stops answering. The attempt limit is the security control — so it is the thing under test.
pairhost:
	@gcc -O2 $(HOSTW) -std=c11 -I../../crypto-core tests/pairhost.c ../../crypto-core/sha256.c -o /tmp/mon_pairhost && /tmp/mon_pairhost > /dev/null
	@for d in PAIR_PEND_FAULT_PERSIST_NEW PAIR_PEND_FAULT_RESNAP; do \
	  gcc -O2 -w -std=c11 -D$$d -I../../crypto-core tests/pairhost.c ../../crypto-core/sha256.c -o /tmp/mon_pairhost_mut \
	    || { echo "  FAULT-INJECT BROKEN: -D$$d does not COMPILE"; exit 1; }; \
	  if /tmp/mon_pairhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -D$$d passed pairhost"; exit 1; fi; done

# TX already emits a proper addressed LC; RX ignores DEST entirely, so the radio opens for anyone's
# call. This tests the receive-side rule that makes it addressable.
callhost:
	@gcc -O2 $(HOSTW) -std=c11 tests/callhost.c -o /tmp/mon_callhost && /tmp/mon_callhost > /dev/null
	@# R-C3: the LC offset (parse at b+1) must FAIL on the captured lc77 bursts
	@gcc -O2 $(HOSTW) -std=c11 -DCALL_FAULT_LC_AT_B1 tests/callhost.c -o /tmp/mon_callhost_mut \
	    || { echo "  FAULT-INJECT BROKEN: -DCALL_FAULT_LC_AT_B1 does not COMPILE"; exit 1; }
	@if /tmp/mon_callhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -DCALL_FAULT_LC_AT_B1 passed callhost"; exit 1; fi

# R-C3: (1) hang-up END addressed from the zeroed peer, (2) BUSY to an intruder addressed to the live peer
CALLFSM_MUTS = 's/    s->reply_nonce = s->call_nonce; s->reply_to = s->peer_idx;$$/    s->reply_nonce = s->call_nonce;/' \
               's/s->reply_to = from_idx;/s->reply_to = s->peer_idx;/g'
callfsmhost:
	@gcc -O2 $(HOSTW) -std=c11 -I../../crypto-core tests/callfsmhost.c -o /tmp/mon_callfsmhost && /tmp/mon_callfsmhost > /dev/null
	@n=0; for m in $(CALLFSM_MUTS); do n=$$((n+1)); sed "$$m" src/network/call_fsm.inc.c > /tmp/callfsm_mut.inc.c; \
	  if cmp -s src/network/call_fsm.inc.c /tmp/callfsm_mut.inc.c; then echo "  FAULT-INJECT FAILED: call_fsm mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -I../../crypto-core -DCALLFSM_SRC='"/tmp/callfsm_mut.inc.c"' tests/callfsmhost.c -o /tmp/mon_callfsmhost_mut \
	    || { echo "  FAULT-INJECT BROKEN: call_fsm mutant $$n does not COMPILE"; exit 1; }; \
	  if /tmp/mon_callfsmhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: call_fsm mutant $$n passed callfsmhost"; exit 1; fi; done

menuhost:
	@gcc -O2 $(HOSTW) -std=c11 tests/menuhost.c -o /tmp/mon_menuhost && /tmp/mon_menuhost > /dev/null
	@gcc -O2 $(HOSTW) -std=c11 -DMENU_FAULT_DIGIT_KEEPS_ARM tests/menuhost.c -o /tmp/mon_menuhost_mut \
	  || { echo "  FAULT-INJECT BROKEN: MENU_FAULT_DIGIT_KEEPS_ARM does not COMPILE"; exit 1; }
	@if /tmp/mon_menuhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: MENU_FAULT_DIGIT_KEEPS_ARM passed menuhost"; exit 1; fi
	@for M in MENU_FAULT_NO_MODE_SKIP MENU_FAULT_EDIT_DEAD_ROW MENU_FAULT_SHOW_OTHER_MODE MENU_FAULT_CURSOR_ON_INFO MENU_FAULT_EDIT_KEEPS_STALE; do \
	  gcc -O2 $(HOSTW) -std=c11 -D$$M tests/menuhost.c -o /tmp/mon_menuhost_mut || { echo "  FAULT-INJECT BROKEN: $$M does not COMPILE"; exit 1; }; \
	  if /tmp/mon_menuhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$M passed menuhost (mode-aware rows; hidden rows, info rows, an edit's channel)"; exit 1; fi; done

# R-C3 (#70): Hopping > Carrier Park's row, back in MI_HOPADV — a retired id must have no control
SETTINGS_RETIRED_MUT = '/^static const menu_item MI_HOPADV\[\] = {$$/a\  { "Carrier Park", MI_BOOL, SET_BFH_CLPARK, 0, 2, OPT_OFFON, "x", 0, MR_DMR },'
settingshost:
	@gcc -O2 $(HOSTW) -std=c11 tests/settingshost.c -o /tmp/mon_settingshost && /tmp/mon_settingshost > /dev/null
	@for M in SET_FAULT_TEXT_DIRECT SET_FAULT_TEXT_NO_BUSY MENU_FAULT_BOUNDS_NEXT; do \
	  gcc -O2 -w -std=c11 -D$$M tests/settingshost.c -o /tmp/mon_settingshost_mut || { echo "  FAULT-INJECT BROKEN: $$M does not COMPILE"; exit 1; }; \
	  if /tmp/mon_settingshost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$M passed settingshost (the name edit is handed to the console's drain; each setting's own bounds)"; exit 1; fi; done
	@# R-C3 (#70): the retired Carrier Park row put back, in a COPY of menu.inc.c (the shipped source carries no fake row
	@#   for the text gates to read) — t_ids_covered must FAIL. -I puts the copy ahead of CPATH's src/ui.
	@rm -rf /tmp/mon_settingshost_mutsrc && mkdir -p /tmp/mon_settingshost_mutsrc && \
	  sed $(SETTINGS_RETIRED_MUT) src/ui/menu.inc.c > /tmp/mon_settingshost_mutsrc/menu.inc.c && \
	  if cmp -s src/ui/menu.inc.c /tmp/mon_settingshost_mutsrc/menu.inc.c; then echo "  FAULT-INJECT FAILED: the retired-row mutant did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I/tmp/mon_settingshost_mutsrc tests/settingshost.c -o /tmp/mon_settingshost_mut \
	    || { echo "  FAULT-INJECT BROKEN: the retired-row mutant does not COMPILE"; exit 1; }; \
	  if /tmp/mon_settingshost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: the retired Carrier Park row passed settingshost (#70)"; exit 1; fi

# the status bar's decisions (src/ui/ui_status.h) against the approved legend, + 3 mutants that must FAIL it.
# the tone-gate record (src/console/tgate.inc.c) + one sed mutant per way it can fail; every mutant must FAIL.
# the beep synth (src/sound/beep_synth.inc.c): each mutant is one way a UI tone can go wrong, and beephost must FAIL it.
BEEP_MUTS = \
  's/    if (s->rest) return 0;/    if (0) return 0;/' \
  's/return (uint8_t)(((uint32_t)v \* s->amp) >> 8);/return v;/' \
  's/if (++s->ai >= s->an) s->ai = 0;/s->ai = 0;/' \
  's/s->left = (uint32_t)st->ms \* (BEEP_FS \/ 1000u);/s->left = (uint32_t)st->ms * (BEEP_FS \/ 500u);/' \
  's/default:           v = (uint8_t)(ph < s->pw ? 255u : 0u); break;/default:           v = (uint8_t)(ph < 128u ? 255u : 0u); break;/' \
  's/((180u >> 1) \* (level + 1u)) >> 4/((180u) * (level + 1u)) >> 4/' \
  's/if (!s->seq || s->i >= s->n) { s->done = 1; return 0; }/if (!s->seq) { s->done = 1; return 0; }/' \
  's/    if (s->lead) { s->lead--; return 0; }/    if (0) { }/' \
  's/if (s->tail) { s->tail--; s->done = 0; }/if (0) { }/' \
  's/    if (v->detune) base = /    if (0) base = /' \
  's/        if (s->glide) s->inc\[0\] +=/        if (0) s->inc[0] +=/' \
  's/case BEEP_W_SINE:  v = (uint8_t)(((uint32_t)g_beep_sine\[ph >> 3\] \* 17u) \/ 12u); break;/case BEEP_W_SINE:  v = 0; break;/'
beephost:
	@gcc -O2 $(HOSTW) -std=c11 tests/beephost.c -o /tmp/mon_beephost && /tmp/mon_beephost > /dev/null
	@n=0; for m in $(BEEP_MUTS); do n=$$((n+1)); sed "$$m" src/sound/beep_synth.inc.c > /tmp/beep_mut.inc.c; \
	  if cmp -s src/sound/beep_synth.inc.c /tmp/beep_mut.inc.c; then echo "  FAULT-INJECT FAILED: beep mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -DBEEP_SRC='"/tmp/beep_mut.inc.c"' tests/beephost.c -o /tmp/mon_beephost_mut \
	    || { echo "  FAULT-INJECT BROKEN: beep mutant $$n does not COMPILE — a mutant must fail the TEST, not the build"; exit 1; }; \
	  if timeout 10 /tmp/mon_beephost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: beep mutant $$n passed beephost"; exit 1; fi; done; \
	  echo "beephost: OK — $$n mutants (rest not silent, no volume law, arp stuck, wrong length, pulse width ignored, wrong peak law, tune never ends, no lead-in, no tail, no detune, no glide, no sine) all FAIL"
TGATE_MUTS = \
  's/    g->open |= bit; g->want_off |= bit; g->fails++;/    g->open \&= (uint8_t)~bit; g->fails++;/' \
  's/if (g->gen != gen) { g->open = 0; g->want_off = 0; return 0; }/if (0) { }/' \
  's/(TGATE_RETRY_MS << g->streak)/(TGATE_RETRY_MS)/' \
  's/if (g->streak < TGATE_BACKOFF) g->streak++;/g->streak++;/' \
  's/else if (!tune_playing \&\& /else if (/' \
  's/if ((g->want_off \& TGATE_VOC) || !keyed) d |= TGATE_VOC;/if (!keyed) d |= TGATE_VOC;/' \
  's/if (accepted) { g->open \&= (uint8_t)~bit; g->want_off \&= (uint8_t)~bit; g->streak = 0; return; }/if (accepted) { g->open \&= (uint8_t)~bit; g->want_off \&= (uint8_t)~bit; return; }/'
tgatehost:
	@gcc -O2 $(HOSTW) -std=c11 tests/tgatehost.c -o /tmp/mon_tgatehost && /tmp/mon_tgatehost > /dev/null
	@n=0; for m in $(TGATE_MUTS); do n=$$((n+1)); sed "$$m" src/console/tgate.inc.c > /tmp/tgate_mut.inc.c; \
	  if cmp -s src/console/tgate.inc.c /tmp/tgate_mut.inc.c; then echo "  FAULT-INJECT FAILED: tgate mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -DTGATE_SRC='"/tmp/tgate_mut.inc.c"' tests/tgatehost.c -o /tmp/mon_tgatehost_mut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_tgatehost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: tgate mutant $$n passed tgatehost"; exit 1; fi; done; \
	  echo "tgatehost: OK — $$n mutants (off unrecorded, reset ignored, no back-off, unbounded back-off, tune cut, VOC retry dropped, streak not reset) all FAIL"
# the key-up stale head (src/radio/relay_stash.h): each mutant must FAIL relaystashhost
RELAYSTASH_MUTS = \
  's/    while (k < n \&\& relay_is_delivery/    while (0 \&\& relay_is_delivery/' \
  's/    if (k == n) return 0; /    (void)0; /' \
  's/return p0 == 0x1Bu || p0 == 0x24u;/return p0 == 0x1Bu;/' \
  's/(uint8_t)((r + k) % ring_n)/(uint8_t)(r + k)/'
relaystashhost:
	@gcc -O2 $(HOSTW) -std=c11 -DRELAY_STASH_SRC='"relay_stash.h"' tests/relaystashhost.c -o /tmp/mon_relaystashhost && /tmp/mon_relaystashhost > /dev/null
	@n=0; for m in $(RELAYSTASH_MUTS); do n=$$((n+1)); sed "$$m" src/radio/relay_stash.h > /tmp/relay_stash_mut.h; \
	  if cmp -s src/radio/relay_stash.h /tmp/relay_stash_mut.h; then echo "  FAULT-INJECT FAILED: relaystash mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -DRELAY_STASH_SRC='"/tmp/relay_stash_mut.h"' tests/relaystashhost.c -o /tmp/mon_relaystashhost_mut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_relaystashhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: relaystash mutant $$n passed relaystashhost"; exit 1; fi; done; \
	  echo "relaystashhost: OK — $$n mutants (no drop, drop unfollowed, 0x24 not a delivery, no ring wrap) all FAIL"
	@grep -q '^    g_rl_stale_drop = relay_stale_head(g_cdstash_p0, g_cdstash_r, g_cdstash_n, CDSTASH_N);' src/radio/mode_dmr.inc.c && \
	  grep -q '^    g_cdstash_n = (uint8_t)(g_cdstash_n - g_rl_stale_drop);' src/radio/mode_dmr.inc.c || \
	  { echo "relaystashhost: FAIL — the TX key-up no longer applies relay_stale_head to the CHAN_D queue (R-C6 wiring)"; exit 1; }
# the TX burst clock (src/hopping/bfh_txclk.h): each mutant must FAIL bfhtxclkhost (the measured terminator edge sequences)
BFHTXCLK_MUTS = \
  's/    return !(ph > BFH_TX_CADENCE_TOL_MS \&\& ph < BFH_SLOT_MS - BFH_TX_CADENCE_TOL_MS);/    return 1;/' \
  's/\#define BFH_TX_CADENCE_TOL_MS 8u/\#define BFH_TX_CADENCE_TOL_MS 22u/' \
  's/    return into <= BFH_TX_WHEEL_LATE_MS ? m : 0u;/    return 0u;/' \
  's/    return into <= BFH_TX_WHEEL_LATE_MS ? m : 0u;/    return m;/' \
  's/    if (m <= \*done || into \* 1000u < BFH_TX_HOP_US) return 0u;/    if (m <= *done) return 0u;/' \
  's/    \*done = m;/    (void)done;/' \
  's/    if (el_ms > BFH_FREEWHEEL_MS) return 0u;//' \
  's/    const uint32_t ph = since_ms % BFH_SLOT_MS;/    const uint32_t ph = since_ms;/' \
  's/    if (!anchored) return 1;/    (void)anchored;/' \
  's/    return xband || since_us >= BFH_TX_HOP_US;/    return since_us >= BFH_TX_HOP_US;/' \
  's/    return xband || since_us >= BFH_TX_HOP_US;/    return 1;/' \
  's/    return xband || since_us >= BFH_TX_HOP_US;/    return xband \&\& since_us >= BFH_TX_HOP_US;/' \
  's/    return BFH_FW_FOLLOW;/    return BFH_FW_EXPIRED;/' \
  's/    if (el_ms > BFH_RX_FOLLOW_MS) return BFH_FW_EXPIRED;//' \
  's/    if (term) return BFH_FW_TERM;//' \
  's/\#define BFH_RX_FOLLOW_MS 2000u/\#define BFH_RX_FOLLOW_MS 1000u/' \
  's/\#define BFH_RX_FOLLOW_MS 2000u/\#define BFH_RX_FOLLOW_MS 6000u/' \
  's/    if ((cand ^ kept_iv) \& 0xFFFFF000u) return 0; .*//' \
  's/    return d >= -1 \&\& d <= 1;/    return d == 0;/' \
  's/    return d >= -1 \&\& d <= 1;/    return d >= -2 \&\& d <= 2;/' \
  's/ \/ AESFH_SUBFRAMES) - 1;/ \/ AESFH_SUBFRAMES);/' \
  's/ + 9u) \/ AESFH_SUBFRAMES)/) \/ AESFH_SUBFRAMES)/' \
  's/    const int32_t d = (int32_t)(cand \& 0xFFFu) - pred;/    const int32_t d = (int32_t)(cand \& 0xFFFu) - (pred \& 0xFFF);/' \
  's/        if (s >= 0 \&\& (uint32_t)s % AESFH_BFH_RV_EVERY < AESFH_BFH_RV_LEN) return 1;/        (void)s;/' \
  's/    if (p > 0xFFF) return 0;/    return 1;/' \
  's/    for (int32_t s = p - 1; s <= p + 1; s++)/    for (int32_t s = p; s <= p; s++)/' \
  's/(uint32_t)s % AESFH_BFH_RV_EVERY < AESFH_BFH_RV_LEN/(uint32_t)s < AESFH_BFH_RV_LEN/' \
  's/    if (p > 0xFFF) return 0;//' \
  's/ + 5u) \/ AESFH_SUBFRAMES);/ + 9u) \/ AESFH_SUBFRAMES) - 1;/'
bfhtxclkhost:
	@gcc -O2 $(HOSTW) -std=c11 -I$(CRYPTO) -DBFH_TXCLK_SRC='"bfh_txclk.h"' tests/bfhtxclkhost.c -o /tmp/mon_bfhtxclkhost && /tmp/mon_bfhtxclkhost > /dev/null
	@n=0; for m in $(BFHTXCLK_MUTS); do n=$$((n+1)); sed "$$m" src/hopping/bfh_txclk.h > /tmp/bfh_txclk_mut.h; \
	  if cmp -s src/hopping/bfh_txclk.h /tmp/bfh_txclk_mut.h; then echo "  FAULT-INJECT FAILED: bfhtxclk mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I$(CRYPTO) -DBFH_TXCLK_SRC='"/tmp/bfh_txclk_mut.h"' tests/bfhtxclkhost.c -o /tmp/mon_bfhtxclkhost_mut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_bfhtxclkhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: bfhtxclk mutant $$n passed bfhtxclkhost"; exit 1; fi; done; \
	  echo "bfhtxclkhost: OK — $$n mutants (any edge hops, loose tolerance, no slot clock, no late cut-off, no hop delay, a slot hopped twice, no horizon, no modulo, no first-edge anchor; a band change waits for the pass, every hop at the edge, only band changes hop; #70 a loss is never followed, the follow never ends, a terminator does not park, the old 1 s window, a window that outlasts a re-key's first visit; #189 another over kept, an exact superframe only, +-2 superframes, the prediction a superframe late, not centred, a prediction that wraps; #200 a return never seen, every onset a return, no +-1 superframe, the first visit only, a prediction that wraps, the delivery's prediction for the onset's) all FAIL"
	@grep -q 'if(!bfh_txclk_on_cadence(g_bfh_tx_anch, (now - g_bfh_tx_anc_t) / CYCLES_PER_MS)){ g_bfh_tx_offcad++; bfh_stray_note(now); }$$' src/radio/mode_dmr.inc.c && \
	  grep -q 'const uint32_t m = bfh_txclk_wheel((now - g_bfh_tx_anc_t) / CYCLES_PER_MS, &g_bfh_tx_wheel);' src/radio/mode_dmr.inc.c && \
	  grep -q '    if(!bfh_txclk_hop_now(k && fh_xband_needed(k), since_us)) return;' src/radio/mode_dmr.inc.c || \
	  { echo "bfhtxclkhost: FAIL — bfh_tx_tick no longer applies the burst clock's three decisions (R-C6 wiring)"; exit 1; }
	@grep -q '^    switch(bfh_rx_follow(radio_call_ended(), el)){$$' src/radio/mode_dmr.inc.c || \
	  { echo "bfhtxclkhost: FAIL — bfh_rx_freewheel no longer decides by bfh_rx_follow (#70, R-C6 wiring)"; exit 1; }
	@grep -q '^    g_vrx.iv_expect = bfh_rx_kept_expect; ' src/radio/mode_dmr.inc.c && \
	  grep -q '^    if(!bfh_rx_kept_iv(g_bfh_kept.iv, g_bfh_kept.sub, el, iv)) return 0;$$' src/radio/mode_dmr.inc.c || \
	  { echo "bfhtxclkhost: FAIL — the receiver no longer asks the kept clock at every arm (iv_expect) or no longer decides by bfh_rx_kept_iv (#189, R-C6 wiring)"; exit 1; }
	@grep -q '^    return el <= MP_PA_INTERLOCK_S \* 1000u && bfh_rx_kept_visit(g_bfh_kept.iv, g_bfh_kept.sub, el);$$' src/radio/mode_dmr.inc.c || \
	  { echo "bfhtxclkhost: FAIL — the onset no longer asks bfh_rx_kept_visit whether it is the kept call coming back (#200, R-C6 wiring; check_fh_timing rule 19 holds the rest)"; exit 1; }
# a call's start does not move at a dwell edge (src/hopping/bfh_rv.h): each mutant must FAIL bfhrvhost
BFHRV_MUTS = \
  's/    return (home \&\& burst < BFH_RV_FIRST_BURSTS) ? home : sched;/    return sched;/' \
  's/    return first_dlv_ms == 0u || (uint32_t)(now_ms - first_dlv_ms) < BFH_RV_FIRST_MS;/    return 1;/' \
  's/    if (tx_active) return rl_sent < BFH_RV_FIRST_BURSTS;/    if (tx_active) return 0;/' \
  's/    if (tx_active) return rl_sent < BFH_RV_FIRST_BURSTS;/    if (tx_active) return 1;/' \
  's/    if (tx_active) return rl_sent < BFH_RV_FIRST_BURSTS;/    if (tx_active) return rl_sent == 0u;/' \
  's/    return (int32_t)(now_ms - edge_ms) >= (int32_t)FH_EDGE_DEFER_MS;/    return 1;/' \
  's/    while (i + 1u < BFH_GAP_NB \&\& lost > BFH_GAP_HI\[i\]) i++;/    while (i + 1u < BFH_GAP_NB \&\& lost >= BFH_GAP_HI[i]) i++;/' \
  's/    return (int32_t)(now_ms - edge_ms) >= (int32_t)FH_EDGE_DEFER_MS;/    return now_ms - edge_ms >= FH_EDGE_DEFER_MS \&\& now_ms > edge_ms;/' \
  's/\#define FH_EDGE_DEFER_MS (2u \* BFH_RV_FIRST_MS)/\#define FH_EDGE_DEFER_MS (BFH_RV_FIRST_MS \/ 2u)/' \
  's/    if (rx_busy \&\& !rx_call_active) return 1;/    if (0) return 1;/' \
  's/    return rx_home;/    return 0;/' \
  's/\#define BFH_RV_FIRST_BURSTS (AESFH_BFH_RV_LEN \* AESFH_BFH_BURSTS_PER_SF)/\#define BFH_RV_FIRST_BURSTS (2u * AESFH_BFH_RV_LEN * AESFH_BFH_BURSTS_PER_SF)/' \
  's/    return waits_now || (deferred \&\& call_up);/    return waits_now || deferred;/' \
  's/    return waits_now || (deferred \&\& call_up);/    return waits_now;/' \
  's/    return waits_now || (deferred \&\& call_up);/    return deferred \&\& call_up;/' \
  's/    return tx_active || (rx_call_active \&\& !rx_kept);/    return tx_active || rx_call_active;/' \
  's/    return tx_active || (rx_call_active \&\& !rx_kept);/    return tx_active;/' \
  's/    return burst >= BFH_RV_FIRST_BURSTS \&\& aesfh_bfh_is_rendezvous(burst);/    return aesfh_bfh_is_rendezvous(burst);/' \
  's/    return burst >= BFH_RV_FIRST_BURSTS \&\& aesfh_bfh_is_rendezvous(burst);/    return burst >= BFH_RV_FIRST_BURSTS;/' \
  's/    return (ahead != 0u \&\& ahead <= FH_KEY_EDGE_GUARD_MS) ? ahead : 0u;/    return 0u;/' \
  's/\#define FH_KEY_EDGE_GUARD_MS 150u/\#define FH_KEY_EDGE_GUARD_MS 50u/' \
  's/    return (ahead != 0u \&\& ahead <= FH_KEY_EDGE_GUARD_MS) ? ahead : 0u;/    return ahead;/' \
  's/ahead <= FH_KEY_EDGE_GUARD_MS) ? ahead : 0u;/ahead < FH_KEY_EDGE_GUARD_MS) ? ahead : 0u;/' \
  's/    return (ahead != 0u \&\& ahead <= FH_KEY_EDGE_GUARD_MS) ? ahead : 0u;/    return (now_ms < edge_ms \&\& ahead <= FH_KEY_EDGE_GUARD_MS) ? ahead : 0u;/'
# bfhrvhost links the ONE rendezvous predicate (aesfh_bfh_is_rendezvous, derive.c) and what derive.c needs
BFHRV_LINK = $(CRYPTO)/derive.c $(CRYPTO)/kdf.c $(CRYPTO)/sha256.c $(CRYPTO)/aes256.c
# THE BUSY HOLD'S RANDOM BACKOFF (src/ui/busy_backoff.h): two radios held by one call key together about 1 in BB_SLOTS
# times when it ends, not every time. busybackoffhost simulates them; the fixed guard alone (BB_FAULT_FIXED_GUARD) must
# FAIL it; and the front panel's busy hold must be the code that draws it (main.c ptt_busy_gate).
busybackoffhost:
	@gcc -O2 $(HOSTW) -std=c11 -DBB_SRC='"busy_backoff.h"' tests/busybackoffhost.c -o /tmp/mon_busybackoffhost && /tmp/mon_busybackoffhost > /dev/null
	@gcc -O2 -w -std=c11 -DBB_FAULT_FIXED_GUARD -DBB_SRC='"busy_backoff.h"' tests/busybackoffhost.c -o /tmp/mon_busybackoffhost_mut || { echo "  FAULT-INJECT BROKEN: BB_FAULT_FIXED_GUARD does not compile"; exit 1; }; \
	  if /tmp/mon_busybackoffhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: the fixed guard alone passed busybackoffhost"; exit 1; fi
	@grep -q 'if(!bb_clear(&g_ptt_bb, k_ticks, rid_dmr_id() ^ DWT_CYCCNT)) return 0;' main.c && grep -q '        bb_busy(&g_ptt_bb);' main.c \
	  || { echo "busybackoffhost: main.c ptt_busy_gate no longer draws the backoff (bb_clear / bb_busy) — a held press keys the instant the channel clears"; exit 1; }
	@echo "busybackoffhost: OK — two held radios no longer key together every time (the fixed guard alone FAILS); main.c's busy hold draws the backoff"

bfhrvhost:
	@gcc -O2 $(HOSTW) -std=c11 -I$(CRYPTO) -DBFH_RV_SRC='"bfh_rv.h"' tests/bfhrvhost.c $(BFHRV_LINK) -o /tmp/mon_bfhrvhost && /tmp/mon_bfhrvhost > /dev/null
	@n=0; for m in $(BFHRV_MUTS); do n=$$((n+1)); sed "$$m" src/hopping/bfh_rv.h > /tmp/bfh_rv_mut.h; \
	  if cmp -s src/hopping/bfh_rv.h /tmp/bfh_rv_mut.h; then echo "  FAULT-INJECT FAILED: bfhrv mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I$(CRYPTO) -DBFH_RV_SRC='"/tmp/bfh_rv_mut.h"' tests/bfhrvhost.c $(BFHRV_LINK) -o /tmp/mon_bfhrvhost_mut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_bfhrvhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: bfhrv mutant $$n passed bfhrvhost"; exit 1; fi; done; \
	  echo "bfhrvhost: OK — $$n mutants (home ignored, window never closes, our header never waits / always waits, no onset wait, no first-visit wait, the visit doubled, the header-only sender wait, the deferral never waits / not wrap-safe / shorter than a window, the gap buckets off by one, a deferral with no call up waits out the instant / one with a call up does not / an edge never waits now, #200 the kept call's return holds a deferred edge like a new call / a received new call holds none, the first visit counted as a later one, every burst after it counted, #203 a key just before the edge never waits / the guard shorter than the key's latency / a key anywhere waits / the guard's last ms keys at once / not wrap-safe) all FAIL"
	@grep -q '    uint32_t rv = bfh_rv_khz(burst, bfh_home_now(), fh_net_khz_at(rtc_read(), 0, 0));' src/radio/mode_dmr.inc.c && \
	  grep -q '            if(!fh_deferred_due(esec \* 1000u + ems, edw.t0 \* 1000u)){ g_fh_dwell_waited++; return; }' src/radio/mode_dmr.inc.c && \
	  grep -q '    if(g_enc_on && fh_edge_waits(g_fh_edge_deferred == ctr, _up, _fw)){' src/radio/mode_dmr.inc.c && \
	  grep -q '        for(uint32_t i = 0; i < nd; i++) if(bfh_rv_later(nb + i)) g_bfh_rv_later++;' src/radio/mode_dmr.inc.c && \
	  grep -q '    puts_(" rv-later="); putdec(g_bfh_rv_later);' src/radio/mode_dmr.inc.c || \
	  { echo "bfhrvhost: FAIL — bfh_khz / fh_hop_tick / bfh_rx_on_delivery no longer apply src/hopping/bfh_rv.h, or rv-later is not printed (R-C6 wiring; check_fh_timing rule 19 holds the rest)"; exit 1; }
VBERT_MUTS = \
  's/        st->dup++;/        st->ok++;/' \
  's/\#define VB_ACCEPT_EXP  11u/\#define VB_ACCEPT_EXP  16u/' \
  's/    st->pexp = 0u;/    (void)0;/' \
  's/        st->muted++; st->muted_run++;/        st->muted++; st->muted_run++; st->biterr++;/' \
  's/        st->lost += lost;/        (void)lost;/' \
  's/uint32_t lost = gap > st->muted_run ? gap - st->muted_run : 0u;/uint32_t lost = gap;/' \
  's/    if (st->started \&\& (uint32_t)(ms - st->last_ms) > VB_GAP_MS) { st->tracking = 0;/    if (0) {/' \
  's/        if (d > VB_ACCEPT) {/        if (d > VB_ACCEPT \&\& st->pexp > VB_WIN_START) {/' \
  's/            if (st->ok) { uint32_t pt = st->last_p + 1u + (uint32_t)(ms - st->last_ok_ms) \/ VB_SF_MS;/            if (st->ok) { uint32_t pt = st->pexp;/' \
  's/        if (d > VB_ACCEPT) {/        if (d > VB_ACCEPT \&\& st->ok) {/' \
  's/    if (audible \&\& unmatched) { st->garble++;/    if (unmatched) { st->garble++;/' \
  's/    else st->garble_run = 0u;/    else (void)0;/' \
  's/    uint16_t \*c = \&st->slot\[p % 3u\]\[k\];/    uint16_t *c = \&st->slot[0][k];/' \
  's/if (st->ok) vb_slot(st, st->pexp + st->muted_run - 1u, 3u);/if (st->ok) vb_slot(st, st->pexp + st->muted_run, 3u);/'
V3SLOT_MUTS = \
  's/    uint64_t back = (uint64_t)(iv \& 0xFFFu)/    uint64_t back = (uint64_t)(iv)/' \
  's/    uint64_t kd   = now > back ? now - back : 0u;/    uint64_t kd   = now;/' \
  's/    if (lo == hi) { \*amb = 0; return lo; }/    { *amb = 0; return lo; }/' \
  's/((lo \& 1u) == par) ? lo : hi/((lo \& 1u) != par) ? lo : hi/' \
  's/    if (((lo ^ hi) \& 1u) != 0u) { \*amb = 2;/    if (0) { *amb = 2;/' \
  's/return ((over ^ slot) \& 1u) == 0u;/return 1;/'
# the sender's key-down slot from the v3 IV: masked, measured back from now, boundary flagged. Each mutant must FAIL.
v3slothost:
	@gcc -O2 $(HOSTW) -std=c11 tests/v3slothost.c -o /tmp/mon_v3slothost && /tmp/mon_v3slothost > /dev/null
	@n=0; for m in $(V3SLOT_MUTS); do n=$$((n+1)); sed "$$m" src/hopping/v3slot.h > /tmp/v3slot_mut.h; \
	  if cmp -s src/hopping/v3slot.h /tmp/v3slot_mut.h; then echo "  FAULT-INJECT FAILED: v3slot mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -DV3SLOT_SRC='"/tmp/v3slot_mut.h"' tests/v3slothost.c -o /tmp/mon_v3slothost_mut \
	    || { echo "  FAULT-INJECT BROKEN: v3slot mutant $$n does not COMPILE"; exit 1; }; \
	  if /tmp/mon_v3slothost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: v3slot mutant $$n passed v3slothost"; exit 1; fi; done; \
	  echo "v3slothost: OK — $$n mutants (IV high bits kept, no look-back, boundary never flagged, parity flipped, parity ignored, TX draw ignores the slot) all FAIL"
	@grep -q '^    if(!v3slot_over_ok(over, (uint32_t)g_voice_key_slot)) over = v3lease_take();' src/radio/voice.inc.c && \
	  grep -B6 -A0 'g_v3_tx_iv0 = v3_next_iv0();' src/radio/voice.inc.c | grep -q 'g_voice_key_slot = voice_key_slot(rtc_read());' && \
	  grep -q '^    if(amb == 1){ g_rx_kdslot_amb++; return 0; }' src/radio/mode_dmr.inc.c || \
	  { echo "v3slothost: FAIL — wiring: the TX draw must apply v3slot_over_ok with the key slot, and the slot follower must adopt amb 2"; exit 1; }
# the streaming voice-channel BERT's counter: drops/dups/reorders/bit errors/muted counted exactly, noise rarely
# accepted (measured). Each mutant is one way the count could lie, and must FAIL vberthost.
# the radio's FACTORY VARIANT (src/platform/variant.h): decode + stock's TX/RX gates, host-proven on every variant (the bench
# radios are both variant 0, so this is the only place the other 17 run). Each mutant must make varianthost FAIL.
VARIANT_MUTS = 's/if (i == 16u || i == 17u) return 0;/if (i == 16u) return 0;/' \
	's/if (idx > 0x11u) idx = 0u;/if (idx > 0x12u) idx = 0u;/' \
	's/v.turbo_ok = 1u;/v.turbo_ok = rec15[10] ? 1u : 0u;/' \
	's/rec15\[3\], rec15\[10\] };/rec15[3], 1u };/' \
	's/if (bad) { v.reformat = 1u; return v; }/(void)bad;/' \
	"s/(c >= 'A' \&\& c <= 'Z')/(c >= 'A' \&\& c <= 'z')/" \
	's/if (!v.code878 \&\& idx == 0x0Eu) idx = 0u;//' \
	's/if (khz > VAR_SPLIT_KHZ) return khz >= VAR_RXU_KHZ/if (khz > VAR_SPLIT_KHZ) return khz >= VAR_TXU_KHZ/'
varianthost:
	@gcc -O2 $(HOSTW) -std=c11 tests/varianthost.c -o /tmp/mon_varianthost && /tmp/mon_varianthost > /dev/null
	@n=0; for m in $(VARIANT_MUTS); do n=$$((n+1)); sed "$$m" src/platform/variant.h > /tmp/variant_mut.h; \
	  if cmp -s src/platform/variant.h /tmp/variant_mut.h; then echo "  FAULT-INJECT FAILED: variant mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -DVARIANT_SRC='"/tmp/variant_mut.h"' tests/varianthost.c -o /tmp/mon_varianthost_mut \
	    || { echo "  FAULT-INJECT BROKEN: variant mutant $$n does not COMPILE"; exit 1; }; \
	  if /tmp/mon_varianthost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: variant mutant $$n passed varianthost"; exit 1; fi; done; \
	  echo "varianthost: OK — $$n mutants (17 transmits UHF, clamp widened, Turbo from stored byte 10 [], stored byte lost, no reformat, lower-case serial, 14 without code, RX uses TX table) all FAIL"
variantcheck:
	@python3 ../../tools/check_variant.py
# stock's CTCSS / DCS (src/radio/subaudio.h): the DCS word against two independent oracles (the AT1846S
# guide's worked example + Golay(23,12) divisibility for all 512 codes), the value encoding and labels, and every stock
# detector rules (CTCSS, DCS, the tail and the speaker decision) on both sides. Each mutant must make it FAIL.
# The tables' BYTES are the image's — check_analog_stock.py compares them (a table mutant is its selftest's, not this).
SUBAUDIO_MUTS = 's/0xa4fu, 0xf68u/0xa4eu, 0xf68u/' \
	's/for(unsigned i = 0; i < 23u; i++){ r = (r << 1) | (w \& 1u); w >>= 1; }/r = w;/' \
	's/uint32_t par = 0u, data = (uint32_t)(code \& 0x1FFu) | 0x800u;/uint32_t par = 0u, data = (uint32_t)(code \& 0x1FFu);/' \
	'/static inline void sa_step_ctc/,/^}/ s/> 4u/> 3u/' \
	's/if(++d->n > 14u)/if(++d->n > 13u)/' \
	's/if(++d->n > 89u)/if(++d->n > 88u)/' \
	's/(inv ? 0x0040u : 0x0080u)/(inv ? 0x0080u : 0x0040u)/' \
	's/if(++d->sn > 6u)/if(++d->sn > 5u)/' \
	's/if(ctc_ste < 2u){ d->ste = 0u; return; }//' \
	's/    if(!sq_tone) return;//' \
	's/if(!d->ste) sa_step_dcs(d, r, inv); else d->match = 0u;/sa_step_dcs(d, r, inv);/' \
	's/if(!armed \&\& rx_type != SA_T_CTC){ d->ste = 0u; d->sn = 0u; return; }//' \
	"s/sa_dcs_inv(v) ? 'I' : 'N'/sa_dcs_inv(v) ? 'N' : 'I'/" \
	's/return sq_tone ? (d->match != 0u) : (d->ste == 0u);/return sq_tone ? 1 : (d->ste == 0u);/'
subaudiohost:
	@gcc -O2 $(HOSTW) -std=c11 tests/subaudiohost.c -o /tmp/mon_subaudiohost && /tmp/mon_subaudiohost > /dev/null
	@n=0; for m in $(SUBAUDIO_MUTS); do n=$$((n+1)); sed "$$m" src/radio/subaudio.h > /tmp/subaudio_mut.h; \
	  if cmp -s src/radio/subaudio.h /tmp/subaudio_mut.h; then echo "  FAULT-INJECT FAILED: subaudio mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -DSUBAUDIO_SRC='"/tmp/subaudio_mut.h"' tests/subaudiohost.c -o /tmp/mon_subaudiohost_mut \
	    || { echo "  FAULT-INJECT BROKEN: subaudio mutant $$n does not COMPILE"; exit 1; }; \
	  if /tmp/mon_subaudiohost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: subaudio mutant $$n passed subaudiohost"; exit 1; fi; done; \
	  echo "subaudiohost: OK — $$n mutants (Golay row, no reversal, no 0x800 marker, CTC 4/5 + 14/15 counts, DCS 89/90, DCS polarity bit, STE 6/7, CTCSS STE forced off, carrier squelch runs the tone, DCS tail keeps the match, unarmed STE reads, N/I label, tone audio ignores the match) all FAIL"
# the analog FM over / receive entry / STE / SCT 0x3c+0x7a and the DMR TX slot follow stock D878 (24 mutants).
analogstockcheck:
	@python3 ../../tools/check_analog_stock.py
# THE CAL FORMULAS = STOCK'S. src/radio/calfmt.h (what the firmware runs) against a literal transcription of the D878's own
# cal loader + its consumers on the five real cal banks in
# testdata/cal and 400 synthetic images: equal wherever stock is defined, and every disagreement inside src/radio/calfmt.h's
# documented D1..D5 list. Each mutant is a real or plausible defect (several were ours until today) and must FAIL.
CAL_MUTS = 's/^            uint32_t frac = (uint32_t)(uint8_t)(d\/10000u) % 10u;/            uint32_t frac = (d\/10000u) % 10u;/' \
	's/idx=120u; mid=0x3Cu;/idx=120u; mid=0x28u;/' \
	's/idx=38u; mid=0x13u;/idx=38u; mid=0x12u;/' \
	's/cf_sql_row(c, 32u)/cf_sql_row(c, 28u)/' \
	's/return (c\[0x520\] > 200u) ? 0x3Cu : c\[0x520u + (i - 20u)\];/return c[0x520u + (i - 20u)];/' \
	"s/if(c\[0x108\] != (uint8_t)'f'){ out8\[0\] = 0x00u; out8\[1\] = 0x6Eu; }//" \
	's/if(stock_pl <= 1) out8/if(stock_pl <= 2) out8/' \
	's/} else if(khz < CF_UHF_SEL_KHZ){ /} else if(0){ /' \
	's/| (uint8_t)(t - 3u));/| ((t - 3u) \& 0x7Fu));/' \
	's/uint8_t lv  = (analog \&\& sql > 1)/uint8_t lv  = (sql > 1)/' \
	's/if(khz < CF_TRIM_220_KHZ) return/if(1) return/' \
	's/uint32_t idx = (uint32_t)dd \/ 2000u; /uint32_t idx = (uint32_t)dd \/ 2000u; if(idx > 19u) idx = 19u; /' \
	's/return c\[bo\] != 0xFFu \&\& c\[fo+idx\] != 0xFFu \&\& c\[fo+mid\] != 0xFFu;/return c[bo] != 0xFFu;/' \
	's/if(idx > 24u) idx = 24u;   \/\* D5 \*\//if(idx > 16u) idx = 16u;/' \
	's/u\[0\]!=0 \&\& u\[0\]<0x1000u \&\& u\[1\]<0x1000u \&\& /u[0]!=0 \&\& u[0]<0x1000u \&\& /' \
	's/return u\[0\]!=0 \&\& u\[0\]<0x1000u \&\& /return u[0]!=0xFFFFu \&\& u[0]!=0 \&\& /' \
	's/return khz < CF_UHF_SEL_KHZ ? cf_trim_valid_v(v) : cf_trim_valid_u(u);/return cf_trim_valid_v(v) \&\& cf_trim_valid_u(u);/'
calhost:
	@gcc -O2 $(HOSTW) -std=c11 tests/calhost.c -o /tmp/mon_calhost && /tmp/mon_calhost tests/testdata/cal | tail -1
	@n=0; for m in $(CAL_MUTS); do n=$$((n+1)); sed "$$m" src/radio/calfmt.h > /tmp/calfmt_mut.h; \
	  if cmp -s src/radio/calfmt.h /tmp/calfmt_mut.h; then echo "  FAULT-INJECT FAILED: cal mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -DCALFMT_SRC='"/tmp/calfmt_mut.h"' tests/calhost.c -o /tmp/mon_calhost_mut \
	    || { echo "  FAULT-INJECT BROKEN: cal mutant $$n does not COMPILE"; exit 1; }; \
	  if /tmp/mon_calhost_mut tests/testdata/cal > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: cal mutant $$n passed calhost"; exit 1; fi; done; \
	  echo "calhost: OK — $$n mutants (8-bit trim fraction, both APC anchors, squelch reference, default row, 'f' rule, +0x14 level, 200-310 flat squelch, 0x49 close byte, analog-only level, 220 MHz trim, VHF row overrun, erased curve, UHF squelch index capped at 16, mid trim anchor unchecked, RF2-4 UHF low anchor unbounded, RF3-2 the bands' trim validity coupled) all FAIL"
vberthost:
	@gcc -O2 $(HOSTW) -std=c11 tests/vberthost.c -o /tmp/mon_vberthost && /tmp/mon_vberthost > /dev/null
	@n=0; for m in $(VBERT_MUTS); do n=$$((n+1)); sed "$$m" src/console/vbert.inc.c > /tmp/vbert_mut.inc.c; \
	  if cmp -s src/console/vbert.inc.c /tmp/vbert_mut.inc.c; then echo "  FAULT-INJECT FAILED: vbert mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -DVBERT_SRC='"/tmp/vbert_mut.inc.c"' tests/vberthost.c -o /tmp/mon_vberthost_mut \
	    || { echo "  FAULT-INJECT BROKEN: vbert mutant $$n does not COMPILE"; exit 1; }; \
	  if /tmp/mon_vberthost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: vbert mutant $$n passed vberthost"; exit 1; fi; done; \
	  echo "vberthost: OK — $$n mutants (dup as ok, accept widened, no over reset, muted as bit errors, no loss count, muted gap as loss, no over-by-gap, wide search gated on pexp, wide search anchored on pexp, no late-join search) all FAIL"
# Key Func (src/ui/keyfunc.h): each mutant is one way the key timing / lists could drift from stock and must FAIL
# keyfunchost — long threshold, long-suppresses-short, momentary set, PF1 default, a momentary on a Long row, Long=Off fires.
KEYFUNC_MUTS = 's/KF_LONG_MS 2000u/KF_LONG_MS 1000u/' \
               's/return s->long_fired ? KF_EV_NONE : KF_EV_SHORT;/return KF_EV_SHORT;/' \
               's/return fn == KF_MONITOR || fn == KF_TBST;/return fn == KF_MONITOR;/' \
               's/if(k == KFK_PF1) return 1u;/if(k == KFK_PF1) return 0u;/' \
               's/static const uint8_t KF_LIST_LONG\[\]         = { KF_OFF,/static const uint8_t KF_LIST_LONG[]         = { KF_OFF, KF_TBST,/' \
               's/return fn_l != KF_OFF ? KF_EV_LONG : KF_EV_NONE;/return KF_EV_LONG;/'
keyfunchost:
	@gcc -O2 $(HOSTW) -std=c11 tests/keyfunchost.c -o /tmp/mon_keyfunchost && /tmp/mon_keyfunchost > /dev/null
	@n=0; for m in $(KEYFUNC_MUTS); do n=$$((n+1)); sed "$$m" src/ui/keyfunc.h > /tmp/keyfunc_mut.h; \
	  if cmp -s src/ui/keyfunc.h /tmp/keyfunc_mut.h; then echo "  FAULT-INJECT FAILED: keyfunc mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -DKEYFUNC_SRC='"/tmp/keyfunc_mut.h"' tests/keyfunchost.c -o /tmp/mon_keyfunchost_mut \
	    || { echo "  FAULT-INJECT BROKEN: keyfunc mutant $$n does not COMPILE"; exit 1; }; \
	  if /tmp/mon_keyfunchost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: keyfunc mutant $$n passed keyfunchost"; exit 1; fi; done; \
	  echo "keyfunchost: OK — $$n mutants (1 s long, long no longer suppresses short, TBST not momentary, PF1 default Off, TBST on a Long row, Long=Off fires) all FAIL"
# RETIRED: chanstorehost + chanstore.h (the channels' internal-flash A/B log). The channels are
# objects of the NAND settings store now: nvstorehost proves the store at every chip operation; settingsstorehost proves the
# channel model on top of it (the record format moved to src/ui/chanrec.h). Retired in the same change that removed its only user.
# the NAND SETTINGS STORE (src/platform/nvstore.h + src/platform/nvregion.h; chip model tests/nandsim.h): nvstorehost cuts power at every chip
# operation of workloads that cross compactions, on erased / foreign / bad-block / populated regions, then runs the real-image
# corpus (testdata/nvcorpus.bin.zst, 41 blocks of both bench images), a fuzz, and the flagged / hostile / rotted-page cases —
# under ASan + UBSan. Each mutant is one way the store could lose a committed object, reprogram a page, erase a bad block or
# leave its region; built in a fresh directory each time (no stale header), it must FAIL (fail-fast, no sanitizers).
NVSTORE_MUTS = 's@        for(uint32_t id = 0; ok && st->active >= 0 && id < NV_NOBJ; id++){@        { const uint32_t g0 = st->active >= 0 ? st->gen + 1u : 1u; uint8_t *h0 = st->buf; nv_put32(h0, NV_BANK_MAGIC); nv_put32(h0 + 4, ~NV_BANK_MAGIC); nv_put32(h0 + 8, g0); nv_put32(h0 + 12, ~g0); nv_put32(h0 + 16, nv_crc32(h0, 16u)); if(!io->program(io->ctx, d, 0, h0, NV_HDR_BYTES)){ st->dead |= (uint8_t)(1u << d); continue; } }\n        for(uint32_t id = 0; ok \&\& st->active >= 0 \&\& id < NV_NOBJ; id++){@;s@if(!io->program(io->ctx, d, 0, h, NV_HDR_BYTES) || !nv_hdr_ok@if(!nv_hdr_ok@' \
               's@nv_gen_newer(g, st->gen)@nv_gen_newer(st->gen, g)@' \
               's@    if(nv_crc32(e, 8u + NV_MAX) != nv_get32(e + 8u + NV_MAX)) return -1;@@' \
               's@if(id >= 0){ st->pg\[id\] = (uint8_t)p; continue; }@if(id >= 0){ if(!st->pg[id]) st->pg[id] = (uint8_t)p; continue; }@' \
               's@if(io->erased(io->ctx, a, p)){@if(1){@' \
               's@    st->next = (uint8_t)(p + 1u);@    (void)0;@' \
               's@NV_ENT_BYTES)){ st->next = (uint8_t)NV_PPB; return 0; }@NV_ENT_BYTES)){ st->next = (uint8_t)p; return 0; }@' \
               's@    if(io->read(io->ctx, b, p, 0, e, NV_ENT_BYTES)) return -1;@    (void)io->read(io->ctx, b, p, 0, e, NV_ENT_BYTES);@' \
               's@if(id >= NV_NOBJ || len > NV_MAX) return -1;@if(id >= NV_NOBJ) return -1;@' \
               's@if(nv_ent_load(io, st, (uint32_t)st->active, st->pg\[id\]) != (int)id) continue;@(void)nv_ent_load(io, st, (uint32_t)st->active, st->pg[id]);@' \
               's@        if(io->isbad(io->ctx, b)){ st->dead |= (uint8_t)(1u << b); continue; }@@;s@        if(io->isbad(io->ctx, d)){ st->dead |= (uint8_t)(1u << d); continue; }@@' \
               's@        for(uint32_t i = 0; same && i < len; i++) same = st->buf\[8u + i\] == src\[i\];@@' \
               's@? st->gen + 1u : 1u;@? st->gen : 1u;@' \
               's@if(len == 0u || len > max) return -1;@if(len > max) return -1;@' \
               's@ || !nv_hdr_ok(io, st, d, &gb) || gb != g){@){@' \
               's@    if(nv_ent_load(io, st, (uint32_t)st->active, p) != (int)id){ st->next = (uint8_t)NV_PPB; return 0; }@@'
NVSTORE_MUT_NAMES = header-before-copies older-bank-wins entry-crc-unchecked first-entry-wins torn-page-taken-as-free page-not-advanced \
                    failed-page-reused ecc-status-ignored length-unbounded compaction-source-unchecked bad-block-not-skipped \
                    unchanged-compares-length-only generation-not-incremented deletion-reads-present header-not-read-back entry-not-read-back
NVREGION_MUTS = 's@{ 0x98u, 0xC2u, 1024u, 1020u, 4u }@{ 0x98u, 0xC2u, 1024u, 1019u, 4u }@' \
                's@block < (uint32_t)r->first + r->n@block <= (uint32_t)r->first + r->n@' \
                's@{ 0x98u, 0xEBu, 2048u, 1788u, 4u }@{ 0x98u, 0xEBu, 2048u, 1788u, 5u }@'
NVSEAL_SRC = -I$(CRYPTO) $(CRYPTO)/aes256.c $(CRYPTO)/kdf.c $(CRYPTO)/sha256.c   # T11: the seal's crypto, crypto-core's own
nvstorehost:
	@gcc -O2 $(HOSTW) -std=c11 -fsanitize=address,undefined -fno-sanitize-recover=all tests/nvstorehost.c $(NVSEAL_SRC) -o /tmp/mon_nvstorehost \
	  && /tmp/mon_nvstorehost > /tmp/mon_nvstorehost.out || { grep FAIL /tmp/mon_nvstorehost.out | head; echo "nvstorehost: FAILED"; exit 1; }
	@n=0; f=src/platform/nvstore.h; for m in $(NVSTORE_MUTS) - $(NVREGION_MUTS); do \
	  if [ "$$m" = "-" ]; then f=src/platform/nvregion.h; continue; fi; n=$$((n+1)); D=/tmp/mon_nvmut_$$n; \
	  rm -rf $$D; mkdir -p $$D; cp src/platform/nvstore.h src/platform/nvregion.h tests/nandsim.h src/platform/nvseal.h tests/nvstorehost.c $$D/; sed "$$m" $$f > $$D/$$(basename $$f); echo $$f > $$D/file; \
	  if cmp -s $$f $$D/$$(basename $$f); then echo "  FAULT-INJECT FAILED: nvstore mutant $$n ($$f) did not apply"; exit 1; fi; \
	  ( if ! gcc -O2 -w -std=c11 $$D/nvstorehost.c $(NVSEAL_SRC) -o $$D/t; then echo broken > $$D/r; \
	    elif NV_FAILFAST=1 $$D/t > /dev/null 2>&1; then echo passed > $$D/r; else echo failed > $$D/r; fi ) & done; wait; \
	  for i in $$(seq 1 $$n); do r=$$(cat /tmp/mon_nvmut_$$i/r); \
	    if [ "$$r" != failed ]; then echo "  FAULT-INJECT FAILED: nvstore mutant $$i ($$(cat /tmp/mon_nvmut_$$i/file)) $$r nvstorehost"; exit 1; fi; done; \
	  for m in NVSEAL_FAULT_TAG_UNCHECKED NVSEAL_FAULT_TAG_SKIPS_HEADER; do \
	    gcc -O2 -w -std=c11 -D$$m tests/nvstorehost.c $(NVSEAL_SRC) -o /tmp/mon_nvseal_mut || { echo "  FAULT-INJECT BROKEN: $$m does not COMPILE"; exit 1; }; \
	    if NV_FAILFAST=1 /tmp/mon_nvseal_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$m passed nvstorehost"; exit 1; fi; done; \
	  echo "nvstorehost: OK — power cuts at every operation, worn/bad/foreign blocks, real-image corpus, fuzz, silent mis-programs, the seal; $$n mutants ($(NVSTORE_MUT_NAMES) + region table x3) + 2 seal mutants all FAIL"
uistatushost:
	@gcc -O2 $(HOSTW) -std=c11 tests/uistatushost.c -o /tmp/mon_uistatushost && /tmp/mon_uistatushost > /dev/null
	@for m in 1 2 3 4 5 6 7 8 9 10 11 12 13 14; do gcc -O2 -w -std=c11 -DUI_SB_MUTANT=$$m tests/uistatushost.c -o /tmp/mon_uistatushost_mut || { echo "  FAULT-INJECT BROKEN: $$m does not compile"; exit 1; }; \
	  if /tmp/mon_uistatushost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: status-bar mutant $$m passed uistatushost"; exit 1; fi; done; \
	  echo "uistatushost: OK — legend proven; mutants 1 (CLEAR as lock) 2 (pulse hides) 3 (idle drawn) 4 (thin evidence judged clean) 5 (low batt steady) 6 (no batt hysteresis) 7 (no low-batt band) 8 (BT connected grey) 9 (BT displaces GPS) 10 (rate kept between calls) 11 (no frequency hold) 12 (strip off its edge) 13 (Auto in the level colour) 14 (badge dropped) all FAIL"
# R-C3: each mutant of the Pair Radios wizard's routing must FAIL t_pairwiz — (1) it no longer holds the 15 s
# exit, (2) it no longer owns the keys, (3) a radio-side pairing no longer raises it, (6) JOIN fires before six digits;
# (4) a drain-set view is never drawn, (5) the clock counts passes not ms.
# a menu TREE mutant (src/ui/menu.inc.c, via -DMENU_SRC): the label that ran into its value on the first render of the new tree
MENU_TREE_MUTS = 's/{ "Channel",     MI_ACTION, ACT_CHAN_LIST/{ "Channel List", MI_ACTION, ACT_CHAN_LIST/'
MENURENDER_MUTS = 's/|| g_menu_view == MV_PAIR) g_menu.t_key_ms/) g_menu.t_key_ms/' \
                  's/    if (menu_is_open(\&g_menu) \&\& g_menu_view == MV_PAIR) {/    if (0) {/' \
                  's/          if (v.step != PWZ_IDLE) {/          if (0) {/' \
                  's/else if (green \&\& g_pwui.n == 6u) {/else if (green) {/' \
                  's/if ((uint8_t)g_menu_view != g_mr_view_drawn) menu_paint_now();/;/' \
                  's/g_menu_ms += d ? d : 1u;/g_menu_ms += 1u; (void)d;/' \
                  's/    if (g_menu.confirming \&\& g_menu_view == MV_TREE \&\& !streq(name, "GREEN")) {/    if (0) {/' \
                  's/    if (g_menu_view == MV_CHANLIST \&\& streq(name, "GREEN")) {/    if (0) {/' \
                  's/        else if (g_menu_view == MV_CHANLIST) chanlist_step(d);/        else if (0) (void)0;/'
# R-C3: each src/ui/keyfunc_run.inc.c mutant must FAIL t_keyfunc — (1) a dark press acts, (2) a press the menu
# consumed also runs its function, (3) a step reads the menu's stale shadow instead of the radio, (4) FM Radio / Radio Check
# no longer open the menu their view lives in, (5) Monitor opens the gate in DMR, (6) a LONG press runs the SHORT function,
# (7) the pending mode ignored, (8) the Monitor release asks the binding at the release (a rebound key sticks).
# MENURENDER_MUTS's last: a side key / `*` falls through an ARMED action without cancelling it.
KFRUN_MUTS = 's/if (!lit || menu_key_route(nm)) g_kf_swallow/if (menu_key_route(nm)) g_kf_swallow/' \
             's/if (!lit || menu_key_route(nm)) g_kf_swallow/if (!lit) g_kf_swallow/' \
             's/return settings_read_one(id, \&v) ? v : menu_get(id);/(void)v; return menu_get(id);/' \
             's/^        menu_open_for_key();$$/        ;/' \
             's/if (!radio_mode_is_fm()) { kf_say(k, "MONITOR", "FM ONLY"); return; }//' \
             's/kf_run(k, fl, ev);/kf_run(k, fs, ev);/' \
             's/    if (settings_pending(id, \&v)) return v;/    (void)0;/' \
             's/if (g_kf_monitor \& (1u << k)) { g_kf_monitor \&= (uint8_t)~(1u << k);/if (fn == KF_MONITOR \&\& g_kf_monitor) { g_kf_monitor = 0u;/'
menurenderhost:
	@gcc -O2 $(HOSTW) -std=c11 tests/menurenderhost.c -o /tmp/mon_menurenderhost && /tmp/mon_menurenderhost > /dev/null
	@gcc -O2 -w -std=c11 -DMR_FAULT_FM_HOPS tests/menurenderhost.c -o /tmp/mon_menurenderhost_fm || { echo "  FAULT-INJECT BROKEN: MR_FAULT_FM_HOPS does not COMPILE"; exit 1; }; \
	  if /tmp/mon_menurenderhost_fm > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: MR_FAULT_FM_HOPS passed menurenderhost (: an FM channel reads hopping)"; exit 1; fi
	@n=0; for m in $(KFRUN_MUTS); do n=$$((n+1)); sed "$$m" src/ui/keyfunc_run.inc.c > /tmp/keyfunc_run_mut.inc.c; \
	  if cmp -s src/ui/keyfunc_run.inc.c /tmp/keyfunc_run_mut.inc.c; then echo "  FAULT-INJECT FAILED: keyfunc_run mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -DKEYFUNC_RUN_SRC='"/tmp/keyfunc_run_mut.inc.c"' tests/menurenderhost.c -o /tmp/mon_menurenderhost_kmut \
	    || { echo "  FAULT-INJECT BROKEN: keyfunc_run mutant $$n does not COMPILE"; exit 1; }; \
	  if /tmp/mon_menurenderhost_kmut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: keyfunc_run mutant $$n passed menurenderhost"; exit 1; fi; done
	@for M in MR_FAULT_KNOB_DIR_ONE_WAY MR_FAULT_RED_HOLD_REPEATS; do \
	  gcc -O2 -w -std=c11 -D$$M tests/menurenderhost.c -o /tmp/mon_menurenderhost_dmut || { echo "  FAULT-INJECT BROKEN: $$M does not COMPILE"; exit 1; }; \
	  if /tmp/mon_menurenderhost_dmut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$M passed menurenderhost (knob / hold RED)"; exit 1; fi; done
	@n=0; for m in $(MENU_TREE_MUTS); do n=$$((n+1)); sed "$$m" src/ui/menu.inc.c > /tmp/menu_tree_mut.inc.c; \
	  if cmp -s src/ui/menu.inc.c /tmp/menu_tree_mut.inc.c; then echo "  FAULT-INJECT FAILED: menu tree mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -DMENU_SRC='"/tmp/menu_tree_mut.inc.c"' tests/menurenderhost.c -o /tmp/mon_menurenderhost_tmut \
	    || { echo "  FAULT-INJECT BROKEN: menu tree mutant $$n does not COMPILE"; exit 1; }; \
	  if /tmp/mon_menurenderhost_tmut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: menu tree mutant $$n passed menurenderhost (t_value_gap)"; exit 1; fi; done
	@n=0; for m in $(MENURENDER_MUTS); do n=$$((n+1)); sed "$$m" src/ui/menu_render.inc.c > /tmp/menu_render_mut.inc.c; \
	  if cmp -s src/ui/menu_render.inc.c /tmp/menu_render_mut.inc.c; then echo "  FAULT-INJECT FAILED: menu_render mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -DMENU_RENDER_SRC='"/tmp/menu_render_mut.inc.c"' tests/menurenderhost.c -o /tmp/mon_menurenderhost_mut \
	    || { echo "  FAULT-INJECT BROKEN: menu_render mutant $$n does not COMPILE"; exit 1; }; \
	  if /tmp/mon_menurenderhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: menu_render mutant $$n passed menurenderhost"; exit 1; fi; done

menusettercheck:
	@python3 ../../tools/check_menu_setters.py

# every counter the firmware increments must have a firmware READER — src/peripherals/bt.inc.c's own
# comment says why: a write-only counter hides the deciding evidence. A host test reading it does not count: at a bench, an unreported counter is
# indistinguishable from one that is zero.
counterreadercheck:
	@python3 ../../tools/check_counter_readers.py

# The internal-flash page map: every store's pages inside the linker's reserve, none colliding. Pages are DISCOVERED from the #defines, so a new store at a colliding address is caught
# even though the tool has never heard of it. Proven by 5 injected faults.
flashmapcheck:
	@python3 ../../tools/check_flash_map.py
# the NAND writer is the ONE chokepoint: write opcodes only there, 0x2A nowhere, feature A0 only, region + arm
# checked before the bus is touched, one region table (tools/check_nand_write.py; --selftest in gateselftests)
nandwritecheck:
	@python3 ../../tools/check_nand_write.py

# The CICADA splash: renders to a framebuffer and asserts zero out-of-bounds draws, the 0x0CE5
# payload, the rails-under-hex draw order, one-and-only-one amber block drawn LAST, and the
# wordmark pixel count. Also dumps the wordmark as ASCII so the letterforms are read, not assumed.
splashhost:
	@gcc -O2 $(HOSTW) -std=c11 tests/splashhost.c -o /tmp/mon_splashhost && /tmp/mon_splashhost > /dev/null

# The MENU-held boot-log escape hatch. Not host-testable (src/ui/ui.inc.c cannot compile standalone), so
# these are source invariants — chiefly that the splash branch RETURNS before lcd_fill/ui_flush,
# which is the exact bug to prevent. 5/5 injected faults caught.
bootscreencheck:
	@python3 ../../tools/check_boot_screen.py

# The root README is updated WITH the progress (R-D4).
# Keys on the newest firmware-src/ commit rather than wall-clock, so a dormant repo never nags.
# Proven by 5 injected cases, both boundaries.
readmecheck:
	@python3 ../../tools/check_readme_fresh.py

# The documentation is split across many pages that link to each other, to screenshots and to headings: every relative
# link, image and #anchor in the published pages must resolve (tools/check_doc_links.py; --selftest plants each fault).
doclinkcheck:
	@python3 ../../tools/check_doc_links.py

# THE STANDING RULES ARE ONE INDEXED SET: an index of every rule ID and a full text of every rule. A split only
# stays honest if something checks it (no dangling ID, no gate named that does not exist). 4/4 injected faults caught.
# Prove it: check_standing_rules.py --selftest
rulescheck:
	@python3 ../../tools/check_standing_rules.py

# EVERY LIVE KEYED TX LOOP POLLS THE PLL. pll_watchdog_tx_tick existed and was correct
# and had ONE caller: the `hw txsct` DIAGNOSTIC. The loops `dmr2 tx` and the PTT run never called it,
# and the service watchdog cannot (dispatch holds g_bus through the key). MEASURED: `rf pllwd` read
# "polls from the TX loop = 0" on BOTH radios after hundreds of keys, while the TinySA caught a key
# radiating NOTHING (7.6 dB vs 68-70) that the firmware reported as relayed=54 with no fault.
# 4/4 injected faults caught. Prove it: check_tx_pllpoll.py --selftest
txpllcheck:
	@python3 ../../tools/check_tx_pllpoll.py


# The commit map translates the recorded pre-rewrite commit hashes to today's; it is the only bridge back, and an
# artefact nothing depends on gets deleted, so this gate depends on it. It lives with the private history it reads:
# required in the maintainer's tree, SKIPPED in a public one (private_ref.py --run). 6/6 injected faults caught.
provmapcheck:
	@python3 ../../tools/private_ref.py --run provenance/check_provenance_map.py "the private repository's history"

# A gate whose reference is not distributed (the stock image, a stock capture, the private history) asks private_ref.py:
# the maintainer's tree must run it (a missing file FAILS), a public tree SKIPS it loudly. This proves both outcomes for
# the helper and for every gate that calls it, in scratch trees, and that four broken helpers each fail the proof.
privrefcheck:
	@python3 ../../tools/private_ref.py --selftest > /dev/null || (python3 ../../tools/private_ref.py --selftest | grep -v " ok$$"; exit 1)
	@echo "private references: every gate that reads one runs in the maintainer's tree and SKIPS loudly in a public one"

# Every CALL_DO_* bit the FSM can return must actually be performed by call_do, and the FSM must
# stay a PURE decision function. The FSM being right proves nothing about the call working — the
# glue is what emits. 4/4 injected faults caught.
callactioncheck:
	@python3 ../../tools/check_call_actions.py

# AES voice has TWO shadows: g_enc_on and (for the walkie PTT path) g_pttp_enc. Writing one and not
# the other means the screen says ENCRYPTED while PTT transmits IN THE CLEAR. check_menu_setters
# covers only the MENU apply case; this covers every writer. 2/2 injected, incl. the adjacency case
# that a mere-presence check missed.
encshadowcheck:
	@python3 ../../tools/check_enc_shadows.py

# The persistence of the menu shadow + the memory channels over the REAL NAND store (src/platform/nvstore.h on the tests/nandsim.h chip
# model): store pick, a save cut mid-program, boot replay, the load-time range clamp, the wipe's verdict, and the save
# chokepoint reaching every store. (The A/B bank pick and seq wraparound retired with the internal pages, .)
# settingsstorehost also runs the REAL src/network/phonebook.inc.c (the roster store, NVO_PB) and the REAL one keyer (its NAME_ADVERT,
# decoded with the real crypto) — so it links the crypto core.
SSH_LINK = -I$(CRYPTO) $(CRYPTO)/control.c $(CRYPTO)/sha256.c $(CRYPTO)/aes256.c $(CRYPTO)/kdf.c
settingsstorehost:
	@gcc -O2 $(HOSTW) -std=c11 tests/settingsstorehost.c $(SSH_LINK) -o /tmp/mon_settingsstorehost && /tmp/mon_settingsstorehost > /dev/null
	@gcc -O2 -w -std=c11 -DPREFS_FAULT_WIPE_NO_VERDICT tests/settingsstorehost.c $(SSH_LINK) -o /tmp/mon_settingsstorehost_mut2 || { echo "  FAULT-INJECT BROKEN: PREFS_FAULT_WIPE_NO_VERDICT does not compile"; exit 1; }; \
	  if /tmp/mon_settingsstorehost_mut2 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: a wipe with no verdict passed settingsstorehost"; exit 1; fi
	@gcc -O2 -w -std=c11 -DPREFS_FAULT_NO_CRC tests/settingsstorehost.c $(SSH_LINK) -o /tmp/mon_settingsstorehost_mut4 || { echo "  FAULT-INJECT BROKEN: PREFS_FAULT_NO_CRC does not compile"; exit 1; }; \
	  if /tmp/mon_settingsstorehost_mut4 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: a bank with a bad CRC passed settingsstorehost"; exit 1; fi
	@gcc -O2 -w -std=c11 -DPREFS_FAULT_ROWLESS_REJECTED tests/settingsstorehost.c $(SSH_LINK) -o /tmp/mon_settingsstorehost_mut3 || { echo "  FAULT-INJECT BROKEN: PREFS_FAULT_ROWLESS_REJECTED does not compile"; exit 1; }; \
	  if /tmp/mon_settingsstorehost_mut3 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: a row-less read counted out-of-range passed settingsstorehost"; exit 1; fi
	@# the memory channels (src/ui/channels.inc.c, included REAL by settingsstorehost): each mutant is a way the channel model
	@# could silently lose or misplace an operator's setting — every one must FAIL the test.
	@for m in CHAN_FAULT_NET_PREFER_ONLY PREFS_FAULT_CHAN_FIELDS_IN_PREFS CHAN_FAULT_NO_LEAVE_WRITEBACK CHAN_FAULT_MIGRATE_ZERO CHAN_FAULT_NO_SAVE_WRITEBACK \
	          CHAN_FAULT_BOOT_KEEPS_LOADS CHAN_FAULT_WRITEBACK_ALL SETAP_FAULT_CHAN_EDIT_UNMARKED \
          PREFS_FAULT_TONES_IN_PREFS CHAN_FAULT_TONES_NOT_WRITTEN CHAN_FAULT_TONES_NOT_APPLIED CHAN_FAULT_BOOT_NO_TONES \
	          CHAN_FAULT_TXF_NOT_WRITTEN CHAN_FAULT_TXOFF_NOT_APPLIED CHAN_FAULT_BOOT_NO_TXOFF \
	          CHAN_FAULT_BOOT_PTTP_MIRROR \
	          CHAN_FAULT_BFH_NOT_WRITTEN CHAN_FAULT_BFH_NOT_APPLIED CHAN_FAULT_BOOT_NO_BFH PREFS_FAULT_BFH_READS_OVERRIDE \
	          CHAN_FAULT_USED_STALE CHAN_FAULT_SET_IGNORES_VALUE CHAN_FAULT_GET_TS_IS_CALL SETAP_FAULT_TXF_STALE_RX \
	          CHAN_FAULT_SAVE_NO_SLOT CHAN_FAULT_GET_TX_ZERO CHAN_FAULT_DEBOUNCE_COUNTS_PASSES \
	          CHAN_FAULT_PLAN_NOT_SELECTED CHAN_FAULT_PLAN_EDIT_CARRIED CHAN_FAULT_BOOT_NO_PLAN CHAN_FAULT_NEW_NO_PLAN BPC_FAULT_V1_MS_ZERO BPC_FAULT_ON_DROPPED BPC_FAULT_FLAG_DROPPED \
	          BPC_FAULT_BASE_UNFILTERED BPC_FAULT_WIPE_KEEPS CHAN_FAULT_FH_NOT_WRITTEN CHAN_FAULT_FH_NOT_APPLIED CHAN_FAULT_BOOT_NO_FH CHAN_FAULT_FH_NO_MIGRATE \
	          CHAN_FAULT_GET_FH_IS_BFH \
	          PB_FAULT_NO_LOAD PB_FAULT_HOURS_NO_LOAD PB_FAULT_HOURS_NOT_STORED PB_FAULT_DIRTY_ON_HEARD PB_FAULT_PAIR_KEEPS_ROSTER PB_FAULT_LABEL_NO_ID PB_FAULT_PAIR_SAME_TIME PB_FAULT_JOIN_IGNORES_HEARD \
	          CHAN_FAULT_ENC_DIR_FLIPPED CHAN_FAULT_ENC_PC9_STEPS CHAN_FAULT_ENC_RISING_ONLY CHAN_FAULT_KNOB_IGNORES_MENU \
	          PREFS_FAULT_CONCEAL_READS_LIVE PREFS_FAULT_CONCEAL_NOT_STORED CHAN_FAULT_CONSOLE_0BASED \
	          PREFS_FAULT_SWITCH_READS_LIVE PREFS_FAULT_SWITCH_NOT_STORED PREFS_FAULT_RETIRED_STORED \
	          PREFS_FAULT_ENH_NOT_STORED PREFS_FAULT_MICGATE_READS_OVERRIDE PREFS_FAULT_VOC_NOT_STORED PREFS_FAULT_ECHO_NOT_STORED \
	          TXLEAD_FAULT_OVR_IGNORED TXLEAD_FAULT_FIXED_TOO; do \
	  gcc -O2 -w -std=c11 -D$$m tests/settingsstorehost.c $(SSH_LINK) -o /tmp/mon_settingsstorehost_chm || { echo "  FAULT-INJECT BROKEN: $$m does not COMPILE"; exit 1; }; \
	  if /tmp/mon_settingsstorehost_chm > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$m passed settingsstorehost"; exit 1; fi; \
	done

# the FH band plan's validation — pure arithmetic, so it is provable on host, and it
# must be: the faults it prevents (out-of-band or uint32-wrapping hopsets) are SILENT on hardware.
bandplanhost:
	@gcc -O2 $(HOSTW) -std=c11 tests/bandplanhost.c -o /tmp/mon_bandplanhost && /tmp/mon_bandplanhost > /dev/null
	@for m in BP_FAULT_MASK_IGNORED BP_FAULT_FREQ_WALKS_ALL BP_FAULT_INDEX_NO_OFFSET BP_FAULT_EDGE_EVERY_RANGE \
	         BP_FAULT_ADD_NOT_APPENDED BP_FAULT_SET_UNCHECKED BP_FAULT_FLAGS_ALWAYS; do \
	  gcc -O2 -w -std=c11 -D$$m tests/bandplanhost.c -o /tmp/mon_bandplanhost_mut || { echo "  FAULT-INJECT BROKEN: $$m does not compile"; exit 1; }; \
	  if /tmp/mon_bandplanhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$m passed bandplanhost"; exit 1; fi; done

# the menu's Hop Plan page (src/ui/plan_menu.inc.c) against the REAL plan edit + save (src/ui/plan_edit.inc.c, the console's too):
# master-only, refusals said + rows restored, the selected range, one debounced save, never under a call, Send saves first,
# and no resync through the menu queue (it would re-queue itself for ever). Each mutant must FAIL it.
planmenuhost:
	@gcc -O2 $(HOSTW) -std=c11 tests/planmenuhost.c -o /tmp/mon_planmenuhost && /tmp/mon_planmenuhost > /dev/null
	@for m in PLANM_FAULT_SLAVE_EDITS PLANM_FAULT_EDIT_UNSAVED PLANM_FAULT_RESYNC_QUEUES PLANM_FAULT_PUSH_DIRECT PLANM_FAULT_LEAVE_NO_SAVE PLANE_FAULT_EDIT_UNDER_OLD_TERM PLANE_FAULT_EDIT_NO_RELAND PLANM_FAULT_BAND_ONE_BAND PLANE_FAULT_NO_DRAFT PLANE_FAULT_DRAFT_OUTLIVES_PLAN PLANM_FAULT_LEAVE_KEEPS_DRAFT PLANM_FAULT_STALE_SILENT PLANE_FAULT_LOCAL_NO_RELAND; do \
	  gcc -O2 -w -std=c11 -D$$m tests/planmenuhost.c -o /tmp/mon_planmenuhost_mut || { echo "  FAULT-INJECT BROKEN: $$m does not compile"; exit 1; }; \
	  if /tmp/mon_planmenuhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$m passed planmenuhost"; exit 1; fi; done

# src/ui/radio_cfg.inc.c's rewrites of the stored radio record against the REAL NAND store on the chip model (the
# shared seam tests/nvhost_seam.h): the settings save keeps the STORED seed; a record the store holds but cannot read is NOT rewritten
# by the settings save or the partial rewrite (one NAND read error + a menu edit lost the pairing key); another version is
# replaced. The mutant must FAIL it.
# nidhost (R-C4): the net identity (net_ident.inc.c) and the DMR ID freeze on the chip model, with the REAL radio record
# (radio_cfg.inc.c), the one DMR ID setter and the LC builder (radio_id.inc.c) and the receiver's LC parse
# (call_accept.inc.c): migration (index = the stored role, frozen ID = the one in use), the freeze and its lifting by
# `cfg wipe`, a new key / a new role, another key's record, the voice key's sender = the LC's SRC. Then the DOWNGRADE,
# across two builds sharing one chip image: this build provisions; nidhost_old is the previous release's store (36
# objects: NVO_NID unknown) running the radio record's load and saves — it must find the seed and keep it through its
# saves and two compactions (which drop NVO_NID), or re-pair; this build boots again and must hold the identity of the
# key it finds (a DMR ID changed meanwhile: the frozen one stays and encrypted TX is refused, never silent).
# R-C3: each fault below must FAIL, in the check that guards it: fault|check text.
NIDHOST_SRC  = -I$(CRYPTO) tests/nidhost.c $(CRYPTO)/sha256.c $(CRYPTO)/kdf.c $(CRYPTO)/aes256.c
NIDHOST_CC   = gcc -O2 $(HOSTW) -Wno-unused-function -std=c11
NIDHOST_MUTS = "NID_FAULT_IN_RC|the previous release finds the stored seed" "NID_FAULT_NO_KCV|an identity for THAT key" \
               "NID_FAULT_FREEZE_BYPASSED|freeze:" "RID_FAULT_TX_SRC_IS_DST|txkey:" "NID_FAULT_GRANT_ANY_KEY|grant:"
nidhost:
	@$(NIDHOST_CC) $(NIDHOST_SRC) -o /tmp/mon_nidhost && $(NIDHOST_CC) -DNIDHOST_OLD -DNV_NOBJ=36 $(NIDHOST_SRC) -o /tmp/mon_nidhost_old
	@/tmp/mon_nidhost unit > /tmp/mon_nidhost.out || { grep FAIL /tmp/mon_nidhost.out; echo "nidhost: FAILED"; exit 1; }
	@for c in "compact 2310101" "repair 2310999" "none 2310101" "none 2310999"; do set -- $$c; \
	  /tmp/mon_nidhost down1 /tmp/mon_nidhost.img > /tmp/mon_nidhost.out && /tmp/mon_nidhost_old down2 /tmp/mon_nidhost.img $$1 >> /tmp/mon_nidhost.out \
	    && /tmp/mon_nidhost down3 /tmp/mon_nidhost.img $$1 $$2 >> /tmp/mon_nidhost.out \
	    || { grep FAIL /tmp/mon_nidhost.out; echo "nidhost: the downgrade round trip ($$c) FAILED"; exit 1; }; done
	@for f in $(NIDHOST_MUTS); do d=$${f%%|*}; want=$${f#*|}; \
	  $(NIDHOST_CC) -w -D$$d $(NIDHOST_SRC) -o /tmp/mon_nidhost_fi || { echo "  FAULT-INJECT BROKEN: $$d does not compile"; exit 1; }; \
	  { /tmp/mon_nidhost_fi unit; /tmp/mon_nidhost_fi down1 /tmp/mon_nidhost_fi.img; /tmp/mon_nidhost_old down2 /tmp/mon_nidhost_fi.img repair; \
	    /tmp/mon_nidhost_fi down3 /tmp/mon_nidhost_fi.img repair 2310999; } > /tmp/mon_nidhost_fi.out 2>&1; \
	  grep -q "FAIL .*$$want" /tmp/mon_nidhost_fi.out || { echo "  FAULT-INJECT FAILED: -D$$d did not fail '$$want'"; exit 1; }; \
	done
	@echo "nidhost: OK — migration, the freeze, key/role follow, a granted index (kept with its key, used only under it), the sender = the LC's SRC; the downgrade keeps the seed (saves, compaction, re-pair); 5 mutants FAIL"

# nreghost (R-C4): the net's member registry (src/hopping/net_reg.inc.c) and a join's commit (net_ident.inc.c
# nid_join_commit) on the chip model, with the REAL radio record, DMR ID setter and identity and crypto-core's registry:
# a pair's migration (and the invite refused while a member's ID is unknown), admission rules, the write-ahead grant
# across a power cut, a takeover's and a lost registry's skip, only the master invites, the roster's members (indices
# given by hand) taken in before a grant, the commit's identity-before-key across a cut, the granted index in force for
# a join's root before it is stored, a new net's registry, the wipe. R-C3: each fault below must FAIL, in the check that
# guards it.
NREGHOST_SRC  = -I$(CRYPTO) tests/nreghost.c $(CRYPTO)/sha256.c $(CRYPTO)/kdf.c $(CRYPTO)/aes256.c $(CRYPTO)/registry.c
NREGHOST_CC   = gcc -O2 $(HOSTW) -Wno-unused-function -std=c11
NREGHOST_MUTS = "NREG_FAULT_GRANT_UNSAVED|writeahead:" "NREG_FAULT_FORCE_NO_SKIP|a forced takeover skips" \
                "NREG_FAULT_LOST_NO_SKIP|a LOST registry" "NREG_FAULT_INVITE_ANY|not the net's master" \
                "NID_FAULT_JOIN_KEY_FIRST|a cut inside the commit" "NID_FAULT_GRANT_LOST|its GRANTED index" \
                "NREG_FAULT_ROSTER_IGNORED|past every index the roster" "NID_FAULT_JOIN_ROLE_IDX|the joined root in use"
nreghost:
	@$(NREGHOST_CC) $(NREGHOST_SRC) -o /tmp/mon_nreghost && /tmp/mon_nreghost > /tmp/mon_nreghost.out || { grep FAIL /tmp/mon_nreghost.out; echo "nreghost: FAILED"; exit 1; }
	@for f in $(NREGHOST_MUTS); do d=$${f%%|*}; want=$${f#*|}; \
	  $(NREGHOST_CC) -w -D$$d $(NREGHOST_SRC) -o /tmp/mon_nreghost_fi || { echo "  FAULT-INJECT BROKEN: $$d does not compile"; exit 1; }; \
	  /tmp/mon_nreghost_fi > /tmp/mon_nreghost_fi.out 2>&1; \
	  grep -q "FAIL .*$$want" /tmp/mon_nreghost_fi.out || { echo "  FAULT-INJECT FAILED: -D$$d did not fail '$$want'"; exit 1; }; \
	done
	@echo "nreghost: OK — migration, admission, the write-ahead grant across a cut, takeover / lost skips, master-only invite, the roster's members, the join's commit across a cut, the joined root's index; 8 mutants FAIL"

radiocfghost:
	@gcc -O2 $(HOSTW) -Wno-unused-function -std=c11 -I$(CRYPTO) tests/radiocfghost.c $(CRYPTO)/sha256.c -o /tmp/mon_radiocfghost && /tmp/mon_radiocfghost > /dev/null
	@for m in RC_FAULT_OVERWRITE_UNREADABLE RC_FAULT_PREHYBRID_LOADED RC_FAULT_PREHYBRID_STILL_SEALED; do \
	  gcc -O2 -w -std=c11 -D$$m -I$(CRYPTO) tests/radiocfghost.c $(CRYPTO)/sha256.c -o /tmp/mon_radiocfghost_mut || { echo "  FAULT-INJECT BROKEN: $$m does not compile"; exit 1; }; \
	  if /tmp/mon_radiocfghost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$m passed radiocfghost"; exit 1; fi; done

# the mastership FSM. Pure logic and host-proven because its failures are INVISIBLE on
# hardware: a net with two masters, or none, behaves exactly like a healthy one until the plan
# changes — and by then both radios are hopping different sets.
mastershiphost:
	@gcc -O2 $(HOSTW) -std=c11 tests/mastershiphost.c -o /tmp/mon_mastershiphost && /tmp/mon_mastershiphost > /dev/null
	@gcc -O2 $(HOSTW) -std=c11 -DMS_FAULT_SELF_KEEPS_OLD tests/mastershiphost.c -o /tmp/mon_mastershiphost_mut \
	  || { echo "  FAULT-INJECT BROKEN: MS_FAULT_SELF_KEEPS_OLD does not COMPILE"; exit 1; }
	@if /tmp/mon_mastershiphost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: MS_FAULT_SELF_KEEPS_OLD passed mastershiphost"; exit 1; fi
	@for m in MS_FAULT_STALE_VS_HELD_TERM MS_FAULT_FORCE_FROM_HELD_TERM MS_FAULT_GRANT_VS_HELD_TERM MS_FAULT_NOBODY_DEMOTES MS_FAULT_SELF_ADVERT_TAKEN MS_FAULT_RECLAIM_FROM_HELD MS_FAULT_GRANT_SAT_HELD MS_FAULT_DUP_GRANT_REFUSED; do \
	  gcc -O2 $(HOSTW) -std=c11 -D$$m tests/mastershiphost.c -o /tmp/mon_mastershiphost_mut \
	    || { echo "  FAULT-INJECT BROKEN: $$m does not COMPILE"; exit 1; }; \
	  if /tmp/mon_mastershiphost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$m passed mastershiphost"; exit 1; fi; \
	done

# the band-plan WIRE FORMAT. Host-proven because every way it can go wrong is silent on a
# radio: a blob that reassembles one byte short gives a hopset that is subtly not the sender's, and
# the only symptom is that the two radios stop hearing each other.
bandplanwirehost:
	@gcc -O2 $(HOSTW) -std=c11 tests/bandplanwirehost.c -o /tmp/mon_bandplanwirehost && /tmp/mon_bandplanwirehost > /dev/null

# and the gate that makes bandplanwirehost's COPY of the deserialiser safe to have: a copy
# that drifts is worse than no test, because both halves keep passing while describing different
# formats. Also pins that header+chunk fits the 64 B control payload.
bandplanwirecheck:
	@python3 ../../tools/check_bandplan_wire.py

databurstcheck:
	@python3 ../../tools/check_data_burst.py

# R-C3: each must FAIL settingsapplyhost — (1) Save no longer held during a call, (2) the held save never runs.
# the last two: the menu Squelch no longer deferred to the service / the service no longer applies it (next retune only).
# Enhance Sound sent under a call / applied by the drain (not deferred) / never applied by the service / a 5th value taken;
#        Mic Gate's variable not written.
# Audio > Vocoder: its variable not written / a value past the list taken.
SETAP_MUTS = 's/    if (!SETAP_MENU_OPEN()) { g_setap_view_dropped++; return 0; }/    if (0) { g_setap_view_dropped++; return 0; }/' \
             's/if (SETAP_RADIO_BUSY()) { g_setap_save_held = 1u;/if (0) { g_setap_save_held = 1u;/' \
  's/        if (!bp_band_of(c->val)) { g_set.val\[SET_TX_FREQ\]/        if (0) { g_set.val[SET_TX_FREQ]/' \
  's/        g_chan_txoff_khz = (int32_t)c->val - (int32_t)rx;/        g_chan_txoff_khz = 0;/' \
  's/            if (r == -4) g_cur_khz = was_khz; }/            (void)was_khz; }/' \
  's/        int live_key = g_setap_save_held_key;/        int live_key = 0;/' \
  's/            { int r = settings_save_request(0); /            { int r = settings_save_request(1); /' \
             's/                g_setap_autosave = 1u; g_setap_autosave_ms = SETAP_NOW_MS(); }/                g_setap_autosave = 0u; }/' \
             's/if (!bp_band_of(c->val)) {/if (0) {/' \
             's/        if ((i == SET_MODE || i == SET_FREQ || i == SET_BANDWIDTH || i == SET_RX_TONE || i == SET_ENH_SOUND) \&\& SETAP_RADIO_BUSY()) continue;/        (void)0;/' \
             's/        \&\& !g_setap_defer_pend\[SET_MODE\] \&\& !g_setap_defer_pend\[SET_FREQ\] \&\& !g_setap_inflight) {/        ) {/' \
             's/ \&\& !g_setap_inflight) {/) {/' \
             's/            if (v \&\& g_chan_khz) g_cur_khz = g_chan_khz;/            (void)0;/' \
             's/>= SETAP_AUTOSAVE_MS$$/>= 0u/' \
             's/if (g_setap_save_held \&\& !SETAP_RADIO_BUSY()) {/if (0) {/' \
             's/    case SET_FH_EN: return 1; /    case SET_FH_EN: return 0; /' \
             's/ || i == SET_RX_TONE || i == SET_ENH_SOUND) \&\& SETAP_RADIO_BUSY()) continue;/ || i == SET_ENH_SOUND) \&\& SETAP_RADIO_BUSY()) continue;/' \
             's/ || i == SET_ENH_SOUND) \&\& SETAP_RADIO_BUSY()) continue;/) \&\& SETAP_RADIO_BUSY()) continue;/' \
             's/                        settings_defer(SET_ENH_SOUND, c->val);   return SETAP_OK;/                        enh_sound_set((uint8_t)c->val);          return SETAP_OK;/' \
             's/        case SET_ENH_SOUND: enh_sound_set((uint8_t)v); break;  /        /' \
             's/    case SET_ENH_SOUND: if (c->val >= ENH_SOUND_N) return SETAP_BAD;/    case SET_ENH_SOUND:/' \
             's/                        g_micgate_on = (uint8_t)c->val;          return SETAP_OK;/                        return SETAP_OK;/' \
             's/                        g_voc_opt = (uint8_t)c->val;            return SETAP_OK;/                        return SETAP_OK;/' \
             's/    case SET_VOCODER:  if (c->val >= VOC_OPT_N) return SETAP_BAD;/    case SET_VOCODER:/' \
             's/                          settings_defer(SET_RX_TONE, c->val);//' \
             's/    case SET_RADIO_ID: { const int r = rid_set_dmr_id(c->val);/    case SET_RADIO_ID: { const int r = 1; g_dmr_id = c->val \& 0x00FFFFFFu;/' \
             's/            g_bp_save_pending = 1u;//' \
             's/g_sql_lvl       = (uint8_t)c->val; settings_defer(SET_SQUELCH, c->val);/g_sql_lvl       = (uint8_t)c->val;/' \
             's/        case SET_SQUELCH:  rf_squelch_live(); break;//' \
             's/g_ana_mic = (uint8_t)(c->val - 1u);/g_ana_mic = (uint8_t)c->val;/' \
             's/g_hw_tot_ms = c->val \* 30000u;/g_hw_tot_ms = c->val * 3000u;/' \
             's/g_ana_wide = (uint8_t)(c->val == 0u); settings_defer(SET_BANDWIDTH, c->val);/g_ana_wide = (uint8_t)(c->val == 0u);/' \
             's/g_ana_wide = (uint8_t)(c->val == 0u);/g_ana_wide = (uint8_t)c->val;/' \
             's/        case SET_BANDWIDTH: rf_bandwidth_live(); break; /        /' \
             's/if (!menu_kf_of(c->id, \&k, \&sl) || c->val >= kf_nopt(k, sl)) return SETAP_BAD;/if (!menu_kf_of(c->id, \&k, \&sl)) return SETAP_BAD;/' \
             's/if (!(keys ? radio_cfg_wipe() : prefs_wipe()))/if (!(keys ? radio_cfg_wipe() : radio_cfg_wipe()))/' \
             's/            if (SETAP_RADIO_BUSY()) { ui_notify(UI_WARN, "BUSY - AFTER THE CALL"); return SETAP_BAD; }//' \
             's/ui_notify(UI_WARN, keys ? "WIPE FAILED" : "RESET FAILED"); return SETAP_BAD; }/ui_notify(UI_WARN, keys ? "WIPE FAILED" : "RESET FAILED"); }/' \
             's/            if ((v ? MODE_ANALOG : MODE_DMR) == g_mode) break;/            (void)0;/' \
             's/(settings_persistable(c.id) || set_is_chan_field(c.id))/(settings_persistable(c.id))/' \
             's/        case ACT_CHAN_SELECT: return chan_select((int)c->val) ? SETAP_OK : SETAP_BAD;/        case ACT_CHAN_SELECT: return SETAP_OK;/' \
             's/        case ACT_CHAN_DEL:    return chan_del(chan_cur_slot()) ? SETAP_OK : SETAP_BAD;/        case ACT_CHAN_DEL:    return chan_del(0) ? SETAP_OK : SETAP_BAD;/'
settingsapplyhost:
	@gcc -O2 $(HOSTW) -std=c11 tests/settingsapplyhost.c -o /tmp/mon_settingsapplyhost && /tmp/mon_settingsapplyhost > /dev/null
	@n=0; for m in $(SETAP_MUTS); do n=$$((n+1)); sed "$$m" src/ui/settings_apply.inc.c > /tmp/settings_apply_mut.inc.c; \
	  if cmp -s src/ui/settings_apply.inc.c /tmp/settings_apply_mut.inc.c; then echo "  FAULT-INJECT FAILED: settings_apply mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -DSETAP_SRC='"/tmp/settings_apply_mut.inc.c"' tests/settingsapplyhost.c -o /tmp/mon_settingsapplyhost_mut \
	    || { echo "  FAULT-INJECT BROKEN: settings_apply mutant $$n does not COMPILE"; exit 1; }; \
	  if /tmp/mon_settingsapplyhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: settings_apply mutant $$n passed settingsapplyhost"; exit 1; fi; done
	@# Audio > Vocoder's bit function (src/radio/voc_opt.h): each mutant must FAIL (noise suppression takes the relay bit with it / AGC sets the wrong bit)
	@for m in VOC_FAULT_NS_TAKES_RELAY VOC_FAULT_AGC_WRONG_BIT SETAP_FAULT_ECHO_REPLIES_INVERTED; do \
	  gcc -O2 -w -std=c11 -I. -D$$m tests/settingsapplyhost.c -o /tmp/mon_settingsapplyhost_mut || { echo "  FAULT-INJECT BROKEN: $$m does not COMPILE"; exit 1; }; \
	  if /tmp/mon_settingsapplyhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$m passed settingsapplyhost"; exit 1; fi; done

# R-C3 (#129): the bulk router keeps a block whose CRC fails / a CRC that ignores the segment (a header-less block lands
# in the wrong segment) / an armed router that does not try a block outside a train (a lost first header loses a segment)
CTLB_MUTS = CTLB_FAULT_BULK_NO_PAR_UNITS CTLB_FAULT_BULK_REBUILD_NOP CTLB_FAULT_BULK_PARBAD_BLIND CTLB_FAULT_MISS_COUNTS_SEEN CTLB_FAULT_BULK_NO_CRC CTLB_FAULT_BULK_CRC_NO_SEG CTLB_FAULT_BULK_NO_LONE CTLB_FAULT_BULK_NO_INFLIGHT CTLB_FAULT_V2_RETRY_REPEATS CTLB_FAULT_V2_CRC_NO_ID CTLB_FAULT_V2_KEEPS_ROWS \
            CTLB_FAULT_V2_NO_SHELF CTLB_FAULT_V2_PAIR_SHARES_ID CTLB_FAULT_V2_NO_RANK CTLB_FAULT_V2_NO_PEER CTLB_FAULT_V2_PEER_GROUP \
            CTLB_FAULT_V2_PEER_NEVER_AGES CTLB_FAULT_V2_NO_AGAIN CTLB_FAULT_V2_AGAIN_ANY_AIRING \
            CTLB_FAULT_V2_NO_PREAMBLE CTLB_FAULT_V2_PRE_NEWEST CTLB_FAULT_V2_PRE_ANY_AGE CTLB_FAULT_V2_PRE_ANY_K \
            CTLB_FAULT_V2_PRE_INDIVIDUAL CTLB_FAULT_V2_PRE_NO_MERGE
ctlbursthost:
	@gcc -O2 $(HOSTW) -std=c11 -I$(CRYPTO) tests/ctlbursthost.c $(CRYPTO)/fec.c -o /tmp/mon_ctlbursthost && /tmp/mon_ctlbursthost > /dev/null
	@for d in $(CTLB_MUTS); do gcc -O2 -w -std=c11 -D$$d -I$(CRYPTO) tests/ctlbursthost.c $(CRYPTO)/fec.c -o /tmp/mon_ctlbursthost_mut \
	    || { echo "  FAULT-INJECT BROKEN: -D$$d does not COMPILE"; exit 1; }; \
	  if /tmp/mon_ctlbursthost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -D$$d passed ctlbursthost"; exit 1; fi; done

# R-C3: during a pairing the ARQ and its ACKs ride the pairing ladder (never a level) — each mutant must FAIL ctlbursttxhost
CTLBTX_MUTS = CTLB_FAULT_BULK_NO_PAR_UNITS CTLB_FAULT_BULK_REBUILD_NOP CTLB_FAULT_KEYS_OVER_BURSTS CTLB_FAULT_KEYS_OVER_ACK CTLB_FAULT_BULK_UNSTAMPED CTLB_FAULT_HOLD_OUTLIVES_TRANS CTLB_FAULT_KEYS_OVER_PTT CTLB_FAULT_KEYS_OVER_DATA CTLB_FAULT_HIST_NO_TYPE CTLB_FAULT_BRACKET_KEYS_IN_ANALOG CTLB_FAULT_MODE_UNDER_LOCK CTLB_FAULT_KEYS_IN_ANALOG CTLB_FAULT_FIRST_FAIL_REFUSES CTLB_FAULT_GIVEUP_PROMOTES CTLB_FAULT_EXCL_GIVEUP_PROMOTES CTLB_FAULT_RESP_OVERWRITE CTLB_FAULT_KEYS_OVER_RX_CALL CTLB_FAULT_DUE_FROM_SERVICE CTLB_FAULT_DUE_BASELINE_STALE CTLB_FAULT_DUE_NEVER_EXPIRES CTLB_FAULT_ARQ_NO_CAP CTLB_FAULT_PAIR_ACK_CLIMBS CTLB_FAULT_PAIR_ACK_NO_HOLD CTLB_FAULT_PAIR_FROM_ZERO PWR_FAULT_PAIR_TRY_RUNG_ONLY CTLB_FAULT_PAIR_ARQ_LEVEL PWR_FAULT_VLOW_DERIVED CTLB_FAULT_TWICE_NEW_NS CTLB_FAULT_TWICE_SAME_ROWS
ctlbursttxhost:
	@gcc -O2 $(HOSTW) -std=c11 -I$(CRYPTO) tests/ctlbursttxhost.c $(CRYPTO)/fec.c -o /tmp/mon_ctlbursttxhost && /tmp/mon_ctlbursttxhost > /dev/null
	@for d in $(CTLBTX_MUTS); do gcc -O2 -w -std=c11 -D$$d -I$(CRYPTO) tests/ctlbursttxhost.c $(CRYPTO)/fec.c -o /tmp/mon_ctlbursttxhost_mut \
	    || { echo "  FAULT-INJECT BROKEN: -D$$d does not COMPILE"; exit 1; }; \
	  if /tmp/mon_ctlbursttxhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -D$$d passed ctlbursttxhost"; exit 1; fi; done

# R-C3: the pump keeps draining past a completed message (a parked header then resets it before delivery); the receive log
# (#145) merges two overs, drops the LOST entry, names the slot's message when the one lost was the shelf's (S3), never holds;
# #172: route77 never notes a preamble — a header-lost message is then never named
CTLBRX_MUTS = 's/^                    return done;$$//' \
              's/g_ctlb_rx_msg_0d = g_cbstash_pop_0d;/g_ctlb_rx_msg_0d = g_cd_0d_n;/' \
              's/^    if (g_rxo_cur.open && (uint32_t)(now - g_rxo_cur.last) > RXO_GAP_MS) rxo_close_();//' \
              's/if (r->n_lost != lost0) {/if (0) {/' \
              's/if (r->n_shelved != put0) rxo_lost(sheld0, sk0, ssrc0, 0u);/if (0) ;/' \
              's/{ return !g_rxo_stop || (int32_t)(k_ticks - g_rxo_stop) < 0; }/{ return 1; }/' \
              's/^    if (!rxo_on()) return;                                    \/\* R-C3: CTLBRX_MUTS 6 \*\///' \
              's/^    if (g_rxo_cur.c\[RXO_T_LC\] >= 3u && !g_rxo_cur.c\[RXO_T_HDR\]) tape_note_rxbad();//' \
              's/^        ctlb_pre_note(b + 3, (unsigned)(n - 3), k_ticks);   \/\* R-C3: CTLBRX_MUTS 9 \*\///'
ctlburstrxhost:
	@gcc -O2 $(HOSTW) -std=c11 -I$(CRYPTO) tests/ctlburstrxhost.c $(CRYPTO)/fec.c -o /tmp/mon_ctlburstrxhost && /tmp/mon_ctlburstrxhost > /dev/null
	@n=0; for m in $(CTLBRX_MUTS); do n=$$((n+1)); sed "$$m" src/network/ctl_burst_rx.inc.c > /tmp/ctlbrx_mut.inc.c; \
	  if cmp -s src/network/ctl_burst_rx.inc.c /tmp/ctlbrx_mut.inc.c; then echo "  FAULT-INJECT FAILED: ctl_burst_rx mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -DCTLBRX_SRC='"/tmp/ctlbrx_mut.inc.c"' -I$(CRYPTO) tests/ctlburstrxhost.c $(CRYPTO)/fec.c -o /tmp/mon_ctlburstrxhost_mut \
	    || { echo "  FAULT-INJECT BROKEN: ctl_burst_rx mutant $$n does not COMPILE"; exit 1; }; \
	  if /tmp/mon_ctlburstrxhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: ctl_burst_rx mutant $$n passed ctlburstrxhost"; exit 1; fi; done

# bpwrxhost: the REAL bpw_rx_ctl (src/hopping/bandplan_wire.inc.c) + mastership + control crypto — the plan handover's
# receive decisions in BOTH version orders. A refused pairing plan must not be ACKed whichever side is newer.
BPWRX_MUTS = BPW_FAULT_GRANT_WITHOUT_PLAN BPW_FAULT_STEPDOWN_UNSAVED BPW_FAULT_ADOPT_KEEPS_MASTER BPW_FAULT_NET_TAKE_CC BPW_FAULT_FILE_IN_USE BPW_FAULT_JOIN_SEIZES BPW_FAULT_GRANT_WITHOUT_REG NREG_FAULT_CONFLICT_SILENT BPW_FAULT_FLAGS_DROPPED BPW_FAULT_UNDO_ROLLS_ID BPW_FAULT_ADOPT_KEEPS_HEARD BPW_FAULT_ADOPT_NO_RELAND BPW_FAULT_COMPLETE_STALE_VERSION BPW_FAULT_ADVERT_RAISES_TERM BPW_FAULT_PUSH_ONE_CHECK BPW_FAULT_HO_STARTS_OCCUPIED BPW_FAULT_ADOPT_PER_ADVERT BPW_FAULT_HO_NO_EXCL BPW_FAULT_ABORT_RUNNING_ONLY BPW_FAULT_UNDO_NO_RESTORE BPW_FAULT_PAIR_VERSION_GATED BPW_FAULT_REFUSAL_ACKED BPW_FAULT_REFUSAL_NOT_STICKY BPW_FAULT_REPLAY_ACKED BPW_FAULT_NET_UNCHECKED BPW_FAULT_JOINER_GROUP_ONLY BPW_FAULT_DRAFT_NOT_INSTALLED BPW_FAULT_FIRST_DRAFT_STUCK BPW_FAULT_CHUNK_UNNAMED BPW_FAULT_NAMED_ON_ARQ BPW_FAULT_NAMED_AFTER_ADVERT BPW_FAULT_SEEN_BEFORE_NET BPW_FAULT_CHUNK_ONCE
BPWRX_SRC = tests/bpwrxhost.c $(CRYPTO)/control.c $(CRYPTO)/aes256.c $(CRYPTO)/sha256.c $(CRYPTO)/kdf.c $(CRYPTO)/registry.c
bpwrxhost:
	@gcc -O2 -w -std=c11 -I. -I$(CRYPTO) $(BPWRX_SRC) -o /tmp/mon_bpwrxhost && /tmp/mon_bpwrxhost > /dev/null
	@for d in $(BPWRX_MUTS); do \
	  gcc -O2 -w -std=c11 -D$$d -I. -I$(CRYPTO) $(BPWRX_SRC) -o /tmp/mon_bpwrxhost_mut \
	    || { echo "  FAULT-INJECT BROKEN: -D$$d does not COMPILE"; exit 1; }; \
	  if /tmp/mon_bpwrxhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -D$$d passed bpwrxhost"; exit 1; fi; done

# ctlseqhost: THE control counter (src/network/ctl_seq.inc.c, real code, BKP + clock stubbed) — monotonic across a pairing,
# an exhausted counter restarts at pair_hold, the floor holds until the key save verified. K3-2's placement must FAIL.
CTLSEQ_SRC = tests/ctlseqhost.c $(CRYPTO)/control.c $(CRYPTO)/aes256.c $(CRYPTO)/sha256.c $(CRYPTO)/kdf.c
ctlseqhost:
	@gcc -O2 -w -std=c11 -I. -I$(CRYPTO) $(CTLSEQ_SRC) -o /tmp/mon_ctlseqhost && /tmp/mon_ctlseqhost > /dev/null
	@gcc -O2 -w -std=c11 -DCTLSEQ_FAULT_RESET_AT_CONFIRM -I. -I$(CRYPTO) $(CTLSEQ_SRC) -o /tmp/mon_ctlseqhost_mut \
	  || { echo "  FAULT-INJECT BROKEN: CTLSEQ_FAULT_RESET_AT_CONFIRM does not COMPILE"; exit 1; }
	@if /tmp/mon_ctlseqhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: CTLSEQ_FAULT_RESET_AT_CONFIRM passed ctlseqhost"; exit 1; fi
	@for d in CTLSEQ_FAULT_REPLACE_KEEPS_RESTART CTLSEQ_FAULT_SAVE_KEEPS_HOLD CTLSEQ_FAULT_ONE_SLOT CTLSEQ_FAULT_WILD_CLOCK; do \
	  gcc -O2 -w -std=c11 -D$$d -I. -I$(CRYPTO) $(CTLSEQ_SRC) -o /tmp/mon_ctlseqhost_mut \
	    || { echo "  FAULT-INJECT BROKEN: -D$$d does not COMPILE"; exit 1; }; \
	  if /tmp/mon_ctlseqhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -D$$d passed ctlseqhost"; exit 1; fi; done

# R-C3: accepting any proof, or saving before the plan is delivered, must FAIL pairwirehost
PAIRW_MUTS = PAIRW_FAULT_NO_EXPECT PAIRW_FAULT_NO_PEER_EXPECT PAIRW_FAULT_LOST_AT_UNKEY PAIRW_FAULT_KEEPS_OLD_FRAME XCH_FAULT_PAIR_NEW_IDENTITY PAIRW_FAULT_ARMS_OUTSIDE_DMR PAIR_FAULT_KC_NO_FLAGS PAIR_FAULT_TAG_ANY PAIR_FAULT_COMMIT_EARLY PAIR_FAULT_NOPLAN_NO_QUIET PAIRW_FAULT_PARK_RESAVE PAIR_FAULT_NO_HO_ABORT PAIRW_FAULT_RUNG_RESTARTS PAIRW_FAULT_CONFIRM_RESTARTS PAIRW_FAULT_ANSWER_KEEPS_CLIMBING PAIRW_FAULT_LINGER_NOT_LOW PAIR_FAULT_REFUSAL_IGNORED PAIRW_FAULT_REFUSAL_OUTLIVES PAIR_FAULT_RESTORE_KEYED PAIR_FAULT_RESTORE_NO_BANDMAP PAIR_FAULT_ARM_NO_BANDMAP PAIRW_FAULT_WIZ_SURVIVES_MODE PAIRW_FAULT_UNDECIDED_SILENT PAIRW_FAULT_UNDECIDED_SILENT_JOIN PAIRW_FAULT_MODE_UNDOES_DECIDED PAIRW_FAULT_OFFER_WAITS_QUIET PAIR_FAULT_PARK_RETUNES_OFF_DMR PAIRW_FAULT_REFUSE_ENDS_LINGER PAIRW_FAULT_LINGER_OFF_DMR PAIRW_FAULT_HO_FAIL_AS_MODE PAIRW_FAULT_NOCLOCK_AS_PLAN PAIRW_FAULT_MODE_CHANGE_ALLOWED PAIRW_FAULT_RETUNE_ALLOWED \
  PAIR_FAULT_TAKE_KEEPS_CC PAIR_FAULT_TAKE_KEEPS_TS PAIR_FAULT_GIVEBACK_KEEPS_TAKE PAIR_FAULT_GIVEBACK_STAYS_DMR PAIR_FAULT_TAKE_NO_REARM \
  PAIR_FAULT_PARK_NO_GIVEBACK PAIR_FAULT_SWITCH_NEVER_FAILS PAIR_FAULT_CANCEL_MISSES_SWITCH PAIR_FAULT_CHAN_ANY_BAND \
  PAIRW_FAULT_CORRUPT_UNSEEN
# the take-over (Cc 1 / Slot 1, the receive follows it, the give-back on every exit, the FM->DMR start and its
# failure/cancel) and the operator-set pairing channel: each guard above must FAIL pairwirehost when removed.
# The join (PAIR_VER 3): both DMR IDs bound in the proofs, a v2 radio said, the inviter re-rooting, a registry refusal
# ignored, the invite's checks skipped, the registry not sent to the net after a join, the joined root used under the
# role's index, the inviter "proved" by a message under the joiner's previous key — each must FAIL pairwirehost.
PAIRW_MUTS += PAIR_FAULT_KC_NO_IDS PAIRW_FAULT_OLDVER_SILENT PAIR_FAULT_JOIN_REROOTS PAIRW_FAULT_REFUSAL_IGNORED \
  PAIRW_FAULT_INVITE_UNCHECKED PAIRW_FAULT_JOIN_NO_BCAST PAIRW_FAULT_JOIN_BCAST_NO_JOINER PAIRW_FAULT_JOIN_IDX_NOT_LIVE PAIRW_FAULT_JOIN_PROVED_BY_MSG
PAIRW_SRC = tests/pairwirehost.c $(CRYPTO)/sha256.c $(CRYPTO)/kdf.c $(CRYPTO)/aes256.c $(CRYPTO)/kex.c $(CRYPTO)/curve25519.c $(CRYPTO)/pqpair.c $(CRYPTO)/fec.c
# #129 v4: the hybrid half — each mutant must FAIL pairwirehost (t_pq / t_oldver)
PAIRW_MUTS += PAIRP_FAULT_V3_NOT_OLD PAIRW_FAULT_PQ_NO_TRAILER PAIRW_FAULT_PQ_REPLY_NO_CT PAIRW_FAULT_PQ_PARTIAL PAIRW_FAULT_PQ_NO_PAR CTLB_FAULT_BULK_REBUILD_NOP \
              PAIRW_FAULT_PQ_ROOT_IGNORES_KEM PAIRW_FAULT_PQ_OUTLIVES PAIRW_FAULT_REREPLY_FROM_START PAIRW_FAULT_CONFQUIET_FROM_REQUEST \
              PAIRW_FAULT_REPLY_AFTER_CONFIRM PAIRW_FAULT_PQT_AIR_END PAIRW_FAULT_PAKE_AFTER_BLOB PAIRW_FAULT_HO_STALE \
              PAIRW_FAULT_HO_RUNS_ON PAIRW_FAULT_PAIRING_HO_RUNS_ON PAIRW_FAULT_HEARD_NOT_HELD PAIRW_FAULT_CTL_OLDVER_SILENT
pairwirehost:
	@gcc -O2 $(HOSTW) -std=c11 -I$(CRYPTO) $(PAIRW_SRC) -o /tmp/mon_pairwirehost && /tmp/mon_pairwirehost > /dev/null
	@for d in $(PAIRW_MUTS); do \
	  gcc -O2 -w -std=c11 -D$$d -I$(CRYPTO) $(PAIRW_SRC) -o /tmp/mon_pairwirehost_mut \
	    || { echo "  FAULT-INJECT BROKEN: -D$$d does not COMPILE"; exit 1; }; \
	  if /tmp/mon_pairwirehost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -D$$d passed pairwirehost"; exit 1; fi; done
	@# the ASKERS (pairwirehost proves the predicate; these are the doors it guards — R-C6, a check armed on one path)
	@grep -q 'if(pair_retune_refused(khz)) return -1;' src/ui/channels.inc.c && grep -q '    if(pair_retune_refused(r.rx_khz)) return 0;' src/ui/channels.inc.c \
	  && grep -q 'if(want_fm && !cur_fm && pair_mode_change_refused(MODE_ANALOG)) return 0;' src/ui/channels.inc.c \
	  && grep -q 'g_pttp_khz && pair_retune_refused(g_pttp_khz)' main.c && grep -q 'if(pair_mode_change_refused(MODE_ANALOG)) return 0;' src/radio/engine.inc.c \
	  || { echo "pairwirehost: a asker is gone (src/ui/channels.inc.c setter + chan_select retune + mode, main.c ptt arm, src/radio/engine.inc.c hw_enter_analog_rx)"; exit 1; }

# the time-sync exemption: widened to every type, or removed, must fail ctlmsghost
CTLM_MUTS = \
  's/n = delivered < CTLB_RX_BUF ? delivered : CTLB_RX_BUF;/n = mlen < CTLB_RX_BUF ? mlen : CTLB_RX_BUF;/' \
  's/const unsigned delivered = (msg == g_ctlb_rx.buf .*/const unsigned delivered = mlen;/' \
  's/^\#ifndef CTLM_FAULT_REPLAY_KEYLESS .*/\#if 0/' \
  's/^\#ifndef CTLM_FAULT_LEN_UNCOUNTED .*/\#if 0/' \
  's/^\#ifndef CTLM_FAULT_SELF_INDEX_ACCEPTED .*/\#if 0/' \
  's/^\#ifndef CTLM_FAULT_TWIN_SILENT .*/\#if 0/' \
  's/        if (t == AESFH_CT_TIMEREQ || t == AESFH_CT_TIMERESP) {/        if (1) {/' \
  's/        if (t == AESFH_CT_TIMEREQ || t == AESFH_CT_TIMERESP) {/        if (0) {/' \
  's/g_ctlm_reject++; g_ctlm_rej_stale++; ctlm_note_skew();/g_ctlm_reject++; g_ctlm_rej_stale++;/' \
  's/g_ctlm_last_oow = 1; ctlm_note_skew();/g_ctlm_last_oow = 1;/' \
  's/(uint32_t)(xch_now() - g_ctlm_skew_tk) < within_ms/1/' \
  's/      if (v == AESFH_RW_DUP) { g_ctlm_dup++; g_ctlm_rej_type = t; return 0; }/      if (v == AESFH_RW_DUP) { g_ctlm_dup++; g_ctlm_rej_type = t; g_ctlm_last_authentic = 0; return 0; }/' \
  's/      if (v == AESFH_RW_DUP) { g_ctlm_dup++; g_ctlm_rej_type = t; return 0; }/      if (v == AESFH_RW_DUP) { g_ctlm_dup++; return 0; }/' \
  's/          g_ctlm_last_authentic = 0;                           \/\* no ACK \*\//          (void)0;/' \
  's/if (idx != nid_my_idx(v3lease_role())) return CTLM_ENC_IDX;/if (idx != (uint16_t)v3lease_role()) return CTLM_ENC_IDX;/' \
  's/g_ctlm_rejpar = ctlb_rx_rebuilt(\&g_ctlb_rx); }/g_ctlm_rejpar = 0u; }/' \
  's/^    g_ctlm_last_authentic = 0;$$/    (void)0;/' \
  's/g_ctlm_nospace++; g_ctlm_last_authentic = 0; return 0;/g_ctlm_nospace++; return 0;/' \
  's/^        g_ctlm_last_authentic = 0;                             \/\*/        (void)0; \/\*/' \
  's/if (g_ctlm_last_authentic \&\& bpw_pair_withholds(g_ctlm_rej_type)) ctlb_resp_refuse();/(void)0;/' \
  's/    if (!v3lease_assigned())  return CTLM_ENC_NOROLE;/    (void)v3lease_assigned;/' \
  's/    if (ctl_seq_exhausted())  return CTLM_ENC_CTR_OUT;/    (void)ctl_seq_exhausted;/' \
  's/    else if (w == CTLM_ENC_NOROLE) g_ctlm_enc_norole++;/    else if (w == CTLM_ENC_NOROLE) g_ctlm_enc_norole += 2;/' \
  's/if (xch_busy(XCH_PAIR_REPLY) \&\& pair_msg_proves())/if (xch_busy(XCH_PAIR_REPLY))/' \
  's/    if (g_ctlm_oldver_tk \&\& (uint32_t)(now - g_ctlm_oldver_tk) < CTLM_OLDVER_NOTE_MS) return;/    (void)0;/' \
  's/    ui_notify(UI_WARN, "OLD RADIO: NEEDS UPDATE");/    (void)0;/'
ctlmsghost:
	@gcc -O2 $(HOSTW) -std=c11 -I$(CRYPTO) tests/ctlmsghost.c $(CRYPTO)/control.c $(CRYPTO)/sha256.c $(CRYPTO)/aes256.c $(CRYPTO)/kdf.c $(CRYPTO)/replay_window.c -o /tmp/mon_ctlmsghost && /tmp/mon_ctlmsghost > /dev/null
	@n=0; for m in $(CTLM_MUTS); do n=$$((n+1)); sed "$$m" src/network/ctl_msg.inc.c > /tmp/ctlm_mut.inc.c; \
	  if cmp -s src/network/ctl_msg.inc.c /tmp/ctlm_mut.inc.c; then echo "  FAULT-INJECT FAILED: ctl_msg mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -I$(CRYPTO) -DCTLM_SRC='"/tmp/ctlm_mut.inc.c"' tests/ctlmsghost.c $(CRYPTO)/control.c $(CRYPTO)/sha256.c $(CRYPTO)/aes256.c $(CRYPTO)/kdf.c $(CRYPTO)/replay_window.c -o /tmp/mon_ctlmsghost_mut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_ctlmsghost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: ctl_msg mutant $$n passed ctlmsghost"; exit 1; fi; done; \
	  gcc -O2 -w -std=c11 -I. -I$(CRYPTO) -DCTLB_FAULT_REFUSE_NOOP tests/ctlmsghost.c $(CRYPTO)/control.c $(CRYPTO)/sha256.c $(CRYPTO)/aes256.c $(CRYPTO)/kdf.c $(CRYPTO)/replay_window.c -o /tmp/mon_ctlmsghost_mut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_ctlmsghost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: CTLB_FAULT_REFUSE_NOOP passed ctlmsghost"; exit 1; fi; n=$$((n+1)); \
	  for d in AESFH_RW_FAULT_NO_WINDOW AESFH_RW_FAULT_EVICT AESFH_RW_FAULT_DUP_NEW; do \
	    gcc -O2 -w -std=c11 -I. -I$(CRYPTO) -D$$d tests/ctlmsghost.c $(CRYPTO)/control.c $(CRYPTO)/sha256.c $(CRYPTO)/aes256.c $(CRYPTO)/kdf.c $(CRYPTO)/replay_window.c -o /tmp/mon_ctlmsghost_mut || { echo "  FAULT-INJECT BROKEN: $$d does not compile"; exit 1; }; \
	    if /tmp/mon_ctlmsghost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -D$$d (the replay window) passed ctlmsghost"; exit 1; fi; n=$$((n+1)); done; \
	  echo "ctlmsghost: OK — $$n mutants (the per-sender replay window: no window, a current sender evicted, a duplicate processed; a duplicate not ACKed, a duplicate's type not kept for the withhold, a below-window counter ACKed; encrypted control gated on the role, not the granted index; a refused handover chunk still ACKed; exemption for every type, no exemption, stale/oow not marked as clock skew, mark never ages; air damage counted as auth, wrong block judged; a length reject in no category, the reject snapshot cut to the derived length; stale authentic verdict, nospace ACKed; stale ACKed, C4 refused resend ACKed, K2-3 encrypted send with no v3 role, K17-2 own index accepted (supersedes K16-4), K17-1 replay table keyless, C18-5 a peer sharing our index unsaid; a join's reply beacon ended by another net's message; #146 S4 an old radio said at every airing, an old radio unsaid) all FAIL"

burstroutecheck:
	@python3 ../../tools/check_burst_route.py

# WHO may key a control burst: a ratchet on the units calling the send entry points; pairing and the RX
# service key nothing, and ctl_xch keys inside ctlb_key_begin/end. --selftest runs under gateselftests.
ctlkeyerscheck:
	@python3 ../../tools/check_ctl_keyers.py

# the ONE uptime clock (g_boot_ms, SysTick): no lossy second clock, never stopped outside the console transfers.
uptimeclockcheck:
	@python3 ../../tools/check_uptime_clock.py

# ctl_xch — the one control-exchange keyer. Fault-injected, each must fail: delete the key
# bracket, the stop check, the delay, the tries bound or the one-over-per-tick return; size the gap from the
# airing's START; drop the policy ramp; call sent after the gap; let a cancel (tries 0) stay active.
# Stage 3 (background jobs), each must fail too: no quiet gate; a waiting background job `return`ing (blocks
# the foreground job behind it); ignoring the un-key sequence / a received call / a keyed PA / the delivery
# stamp; no clamp on a stamp ahead of now; "quiet" before the kernel runs.
xchhost:
	@gcc -O2 $(HOSTW) -std=c11 tests/xchhost.c -o /tmp/mon_xchhost && /tmp/mon_xchhost > /dev/null
	@sed 's/        if (j->s.after_eoc \&\& g_cd_0d_n == j->eoc_0d) {/        if (0) {/' src/network/ctl_xch.inc.c > /tmp/xch_mut.inc.c; \
	  if cmp -s src/network/ctl_xch.inc.c /tmp/xch_mut.inc.c; then echo "  FAULT-INJECT FAILED: xch after_eoc mutant did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -DXCH_SRC='"/tmp/xch_mut.inc.c"' tests/xchhost.c -o /tmp/mon_xchhost_mut || { echo "  FAULT-INJECT BROKEN: xch mutant does not COMPILE"; exit 1; }; \
	  if /tmp/mon_xchhost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: the reply's end-of-call wait removed, xchhost still passed"; exit 1; fi; \
	  echo "xchhost: OK — mutant (reply answers before the asker's end of call) FAILS"
	@sed 's/            if ((uint32_t)(now - j->due) > XCH_EOC_MAX_MS) { j->active = 0; st->eoc_expired++; continue; }//' src/network/ctl_xch.inc.c > /tmp/xch_mut3.inc.c; \
	  if cmp -s src/network/ctl_xch.inc.c /tmp/xch_mut3.inc.c; then echo "  FAULT-INJECT FAILED: xch C9 mutant did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -DXCH_SRC='"/tmp/xch_mut3.inc.c"' tests/xchhost.c -o /tmp/mon_xchhost_mut3 || { echo "  FAULT-INJECT BROKEN: xch C9 mutant does not COMPILE"; exit 1; }; \
	  if /tmp/mon_xchhost_mut3 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: the reply's end-of-call bound removed, xchhost still passed"; exit 1; fi; \
	  echo "xchhost: OK — mutant (a reply waits for any later 0x0d, forever) FAILS"
	@gcc -O2 -w -std=c11 -DXCH_FAULT_CLOSE_LATE tests/xchhost.c -o /tmp/mon_xchhost_mut5 || { echo "  FAULT-INJECT BROKEN: XCH_FAULT_CLOSE_LATE does not compile"; exit 1; }; \
	  if /tmp/mon_xchhost_mut5 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: the FM closure behind the quiet wait, xchhost still passed"; exit 1; fi; \
	  echo "xchhost: OK — mutant (a background job in FM waits for quiet before closing) FAILS"
	@gcc -O2 -w -std=c11 -DXCH_FAULT_BULK_IGNORED tests/xchhost.c -o /tmp/mon_xchhost_mut9 || { echo "  FAULT-INJECT BROKEN: XCH_FAULT_BULK_IGNORED does not compile"; exit 1; }; \
	  if /tmp/mon_xchhost_mut9 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: a job's bulk tail never aired, xchhost still passed"; exit 1; fi; \
	  echo "xchhost: OK — mutant (#129: a job's bulk tail never airs) FAILS"
	@gcc -O2 -w -std=c11 -DXCH_FAULT_DEFERS_OUTSIDE_DMR tests/xchhost.c -o /tmp/mon_xchhost_mut4 || { echo "  FAULT-INJECT BROKEN: XCH_FAULT_DEFERS_OUTSIDE_DMR does not compile"; exit 1; }; \
	  if /tmp/mon_xchhost_mut4 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: a job asked for outside DMR defers (keys on the return), xchhost still passed"; exit 1; fi; \
	  echo "xchhost: OK — mutant (a job asked for outside DMR waits and keys on the return to DMR) FAILS"
	@gcc -O2 -w -std=c11 -DXCH_FAULT_PAIR_AS_LEVEL tests/xchhost.c -o /tmp/mon_xchhost_mut2 || { echo "  FAULT-INJECT BROKEN: XCH_FAULT_PAIR_AS_LEVEL does not compile"; exit 1; }; \
	  if /tmp/mon_xchhost_mut2 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -DXCH_FAULT_PAIR_AS_LEVEL passed xchhost"; exit 1; fi; \
	  echo "xchhost: OK — mutant (pairing keyed at a level, not the ladder) FAILS"
	@gcc -O2 -w -std=c11 -DPWR_FAULT_PAIR_NO_CLIMB tests/xchhost.c -o /tmp/mon_xchhost_mut6 || { echo "  FAULT-INJECT BROKEN: PWR_FAULT_PAIR_NO_CLIMB does not compile"; exit 1; }; \
	  if /tmp/mon_xchhost_mut6 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -DPWR_FAULT_PAIR_NO_CLIMB passed xchhost"; exit 1; fi; \
	  echo "xchhost: OK — mutant (the pairing ladder never climbs past Very Low) FAILS"
	@gcc -O2 -w -std=c11 -DXCH_FAULT_PAIRING_NO_HOLD tests/xchhost.c -o /tmp/mon_xchhost_mut7 || { echo "  FAULT-INJECT BROKEN: XCH_FAULT_PAIRING_NO_HOLD does not compile"; exit 1; }; \
	  if /tmp/mon_xchhost_mut7 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -DXCH_FAULT_PAIRING_NO_HOLD passed xchhost"; exit 1; fi; \
	  echo "xchhost: OK — mutant (time sync / Radio Check key through a pairing) FAILS"

# — Radio Check + time sync on the REAL engine and the REAL crypto (their service logic had no
# host test before). Fault-injected, each must fail: PING gap from the airing's end; all-heard not
# closing at once; PONG at the policy level; a stale PING nonce; a reply not stopping the TIMEREQ; no give-up;
# the hold not stamped at RX; a PONG keyed inline from the RX fork.
# (net authority + scheduler), each must fail too: ts_decide instead of ts_decide_net; answering with the stored
# stratum instead of the live rank; no flags sent; GPS always allowed; background asks sent in the foreground; the
# master asking; ignoring Time Sync Off; no pacing after a decision; CONFIRMING paced at the period; Auto Sync Off
# ignored; no back-off after no reply.
# the wire: our own hour for the pseudonym, no out-of-window hold-off, no coarse set — each must fail pingtshost
# the bench pause: pause clears the SAVED setting (the leak), the gate ignores the pause (all sites / the
# background ask alone), console on|off writes g_ts_on instead of the menu's setter — each must fail pingtshost
# no deadband: a trim moves the clock with Time Sync Off / under a bench pause, a trim is never
# applied (the deadband back), a trim re-asks in 2 min instead of a period later — each must fail pingtshost
TSW_MUTS = \
  's/        if (!g_ctlm_last_oow) pb_learn(/        if (1) pb_learn(/' \
  's/g_ts.agree = pre.agree;/g_ts = pre;/' \
  's/g_ts_giveups = giveups_pre; tsw_bg_after(TS__N);/(void)giveups_pre;/' \
  's/static uint32_t tsw_msg_epoch(void) { return tsw_epoch_of(g_ctlm_last_ctr); }/static uint32_t tsw_msg_epoch(void) { return ctrl_epoch(); }/' \
  's/            if (g_ts_oow_tk_set \&\& (uint32_t)(xch_now() - g_ts_oow_tk) < TS_OOW_SERVE_MS \&\& lvl <= g_ts_oow_lvl)/            if (0)/' \
  's/ \&\& lvl <= g_ts_oow_lvl) { g_ts_oow_ratelim++;/) { g_ts_oow_ratelim++;/' \
  's/                  if (tsw_enabled() \&\& rtc_set(epoch_s + lead_ms \/ 1000u)) {/                  (void)lead_ms; if (1) {/' \
  's/      return (unsigned)aesfh_time_req(m, ckey(), g_my_idx, ctr, tsw_epoch_of(ctr), g_ts_req_nonce,/      return (unsigned)aesfh_time_req(m, ckey(), g_my_idx, ctr, ctrl_epoch(), g_ts_req_nonce,/' \
  's/    if (g_ts_bg_armed \&\& !g_ts_bg_periodic) return; /    return; /' \
  's/    if (g_ts_bg_armed \&\& !g_ts_bg_periodic) return; /    if (!g_ts_bg_periodic) return; /' \
  's/    if (g_ts_bg_armed \&\& !g_ts_bg_periodic) return; /    if (0) return; /' \
  's/tsw_chain_master((uint16_t)peer)/bp_master_idx()/g' \
  's/    if (!d) return 0xFFFFu;/    if (!d) return m;/' \
  's/        tsw_bg_in(tsw_noreply_backoff(g_ts_giveups));/        tsw_bg_in(TS_BG_BACKOFF_MS);/' \
  's/^    g_ts_giveups = 0;  /    /' \
  's/    while (n > 1u \&\& ms < TS_BG_BACKOFF_MAX_MS)/    while (n > 1u)/' \
  's/static void tsw_sync_soon(void) { g_ts_giveups = 0; tsw_bg_in(0u); }/static void tsw_sync_soon(void) { tsw_bg_in(0u); }/' \
  's/xch_cancel(XCH_TIMEREQ); tsw_bg_after(TS__N); return; }/xch_cancel(XCH_TIMEREQ); return; }/' \
  's/            if (g_ts_oow_ctr_set \&\& g_ctlm_last_ctr <= g_ts_oow_ctr \&\& /            if (0 \&\& /' \
  's/            if (g_ts_oow_ctr_set \&\& g_ctlm_last_ctr <= g_ts_oow_ctr \&\& /            if (g_ts_oow_ctr_set \&\& g_ctlm_last_ctr == g_ts_oow_ctr \&\& /' \
  's/ \&\& (uint32_t)(xch_now() - g_ts_oow_ctr_tk) < TS_OOW_HW_AGE_MS) { g_ts_oow_replay++;/) { g_ts_oow_replay++;/' \
  's/static int tsw_in_call(void){ return g_call.phase != CALL_ST_IDLE || g_tx_active || radio_rx_call_active(); }/static int tsw_in_call(void){ return g_call.phase != CALL_ST_IDLE; }/' \
  's/    if (g_ts_awaiting \&\& xch_busy(XCH_TIMEREQ) \&\& g_ts_job_aired) { g_ts_fg_joined++; return 1; }/    (void)0;/' \
  's/    if (g_ts_awaiting \&\& xch_busy(XCH_TIMEREQ) \&\& g_ts_job_aired) {/    if (g_ts_awaiting \&\& xch_busy(XCH_TIMEREQ)) {/' \
  's/ g_ts.have_set = pre.have_set;//' \
  's/        if (!tsw_enabled() || !rtc_adjust_ms(off)) {/        if (!tsw_enabled() || !rtc_adjust_ms(off)) { if (1) { g_ts_subsec += tsw_enabled() ? 1u : 0u; return 1; }/' \
  's/            g_ts.stratum = fpre.stratum; g_ts.synced = fpre.synced; g_ts.synced_ms = fpre.synced_ms;//' \
  's/                  if (tsw_enabled() \&\& rtc_set(epoch_s + lead_ms \/ 1000u)) {/                  if (!tsw_enabled() || rtc_set(epoch_s + lead_ms \/ 1000u)) {/' \
  's/    } else if (streq(s, "pause"))  { g_ts_paused = 1u;/    } else if (streq(s, "pause"))  { g_ts_on = 0; g_ts_paused = 1u;/' \
  's/static int tsw_enabled(void) { return g_ts_on \&\& !g_ts_paused; }/static int tsw_enabled(void) { return g_ts_on; }/' \
  's/    if (g_ts_bg_armed \&\& tsw_enabled() \&\& k_started/    if (g_ts_bg_armed \&\& g_ts_on \&\& k_started/' \
  's/        puts_(menu_set(SET_TIME_SYNC, on ? 1u : 0u)/        g_ts_on = (uint8_t)on; puts_((1)/' \
  's/            if (tsw_enabled() \&\& rtc_adjust_ms(off)) g_ts_trimmed++;/            if (rtc_adjust_ms(off)) g_ts_trimmed++;/' \
  's/        if (a == TS_TRIM) {/        if (0) {/' \
  's/    case TS_ACCEPT: case TS_TRIM: case TS_INSTEP:/    case TS_ACCEPT: case TS_INSTEP:/'
# Auto Power's clock hold: no skew hold, no own-clock gate, hold even a REAL reply, hold with no evidence — each must fail
AP_MUTS = \
  's/    if (o == AESFH_PC_NONE && ctlm_clock_skew_recent(AP_SKEW_HOLD_MS)) {/    if (0) {/' \
  's/    if (!rtc_plausible()) { g_ap_held_clock++;/    if (0) { g_ap_held_clock++;/' \
  's/    if (o == AESFH_PC_NONE && ctlm_clock_skew_recent(AP_SKEW_HOLD_MS)) {/    if (ctlm_clock_skew_recent(AP_SKEW_HOLD_MS)) {/' \
  's/    if (o == AESFH_PC_NONE && ctlm_clock_skew_recent(AP_SKEW_HOLD_MS)) {/    if (o == AESFH_PC_NONE) {/' \
  's/    else if (!xch_busy(XCH_PING) \&\& g_png_pings_tx == g_png_pings_at_req) {/    else if (0) {/' \
  's/      else if (g_pc.down_run || g_tx_pl != was) d = AP_RETRY_MS;/      (void)was;/' \
  's/      if (o != AESFH_PC_OK) { unsigned k = g_pc.none_run > 1u ? g_pc.none_run - 1u : 0u; d = AP_RETRY_MS << (k > 2u ? 2u : k); }/      if (o != AESFH_PC_OK) d = AP_RETRY_MS;/' \
  's/they : 0), pb_heard_rel());/they : 0), AESFH_PC_HEARD_NONE);/'
pingtshost:
	@gcc -O2 $(HOSTW) -std=c11 -I$(CRYPTO) tests/pingtshost.c $(CRYPTO)/control.c $(CRYPTO)/sha256.c $(CRYPTO)/aes256.c $(CRYPTO)/kdf.c -o /tmp/mon_pingtshost && /tmp/mon_pingtshost > /dev/null
	@n=0; for m in $(TSW_MUTS); do n=$$((n+1)); sed "$$m" src/network/timesync_wire.inc.c > /tmp/tsw_mut.inc.c; \
	  if cmp -s src/network/timesync_wire.inc.c /tmp/tsw_mut.inc.c; then echo "  FAULT-INJECT FAILED: timesync_wire mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -I$(CRYPTO) -DTSW_SRC='"/tmp/tsw_mut.inc.c"' tests/pingtshost.c $(CRYPTO)/control.c $(CRYPTO)/sha256.c $(CRYPTO)/aes256.c $(CRYPTO)/kdf.c -o /tmp/mon_pingtshost_mut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_pingtshost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: timesync_wire mutant $$n passed pingtshost"; exit 1; fi; done; \
	  echo "pingtshost: OK — $$n mutants (our hour for the pseudonym, replays answered, no coarse set, sender mints in its clock's hour, Auto Sync change ignored / cancels non-periodic asks, master compared across identity spaces / unmappable replier refused, flat no-reply backoff / not reset by a reply / uncapped / not reset by pairing, a refused key ends background sync, an out-of-window replay answered again, one-entry memory (A,B,A), C2-2 in-call = FSM only, C2-3 foreground ask restarts the ramp, C3-1 the mark never ages, C3-2 Sync Now joins an un-aired background ask, C3-5 the hold-off blocks the ramp, the pause clears the saved setting / the gate or the background ask ignores the pause / console on|off bypasses the setter, a trim ignores Off or the pause / is never applied / is paced as a refusal) all FAIL"
	@n=0; for m in $(AP_MUTS); do n=$$((n+1)); sed "$$m" src/network/ping_wire.inc.c > /tmp/pw_mut.inc.c; \
	  if cmp -s src/network/ping_wire.inc.c /tmp/pw_mut.inc.c; then echo "  FAULT-INJECT FAILED: ping_wire mutant $$n did not apply"; exit 1; fi; \
	  gcc -O2 -w -std=c11 -I. -I$(CRYPTO) -DPW_SRC='"/tmp/pw_mut.inc.c"' tests/pingtshost.c $(CRYPTO)/control.c $(CRYPTO)/sha256.c $(CRYPTO)/aes256.c $(CRYPTO)/kdf.c -o /tmp/mon_pingtshost_pwmut || { echo "  FAULT-INJECT BROKEN: mutant $$n does not compile"; exit 1; }; \
	  if /tmp/mon_pingtshost_pwmut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: ping_wire mutant $$n passed pingtshost"; exit 1; fi; done; \
	  echo "pingtshost: OK — $$n Auto Power mutants (no skew hold, no own-clock gate, real reply held, held without evidence, closed-check stall; no fast settle, no no-reply backoff, heard ignored) all FAIL"
	@for d in TSW_FAULT_QUEUES_OUTSIDE_DMR PNG_FAULT_QUEUES_OUTSIDE_DMR TSW_FAULT_NO_LEARN TSW_FAULT_IDENT_UNREADY AP_FAULT_STARTS_AT_CURRENT \
	          PNG_FAULT_TURN_MOD4 PNG_FAULT_STEP_FIXED PNG_FAULT_FOUR_ROWS PNG_FAULT_CLOSE_AT_TARGET PNG_FAULT_COUNT_TARGET TSW_FAULT_FIXED_WAIT TSW_FAULT_NOAUTH_ANSWERS TSW_FAULT_ONE_TURN TSW_FAULT_NO_QUIET; do \
	  gcc -O2 -w -std=c11 -I. -I$(CRYPTO) -D$$d tests/pingtshost.c $(CRYPTO)/control.c $(CRYPTO)/sha256.c $(CRYPTO)/aes256.c $(CRYPTO)/kdf.c -o /tmp/mon_pingtshost_dmut \
	    || { echo "  FAULT-INJECT BROKEN: -D$$d does not COMPILE"; exit 1; }; \
	  if /tmp/mon_pingtshost_dmut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: -D$$d passed pingtshost"; exit 1; fi; done; \
	  echo "pingtshost: OK — 2 mutants (a time ask / a Radio Check + Auto Power probe queued outside DMR) + 2 (an identity not learned / sent while encryption is not ready) + 1 (Auto inherits the fixed level) + 9 N-radio (Radio Check: four turns, a fixed window, four rows, closed before the last turn, #116 replies counted instead of the members it waits for; time sync: a fixed wait, an unsynced radio answers, one turn for all, no quieting) FAIL"
# the range test (src/network/echo_rec.h, src/network/echo_wire.inc.c): EVERY ECHO_FAULT_ macro in the two sources is planted in turn (-D) and
# must fail pingtshost — the list is READ FROM THE SOURCES, so a fault added there cannot be left unproven; fewer than 16 fails.
	@n=0; for m in $$(grep -ohE 'ECHO_FAULT_[A-Z_]+' src/network/echo_rec.h src/network/echo_wire.inc.c | sort -u); do n=$$((n+1)); \
	  gcc -O2 -w -std=c11 -I. -I$(CRYPTO) -D$$m tests/pingtshost.c $(CRYPTO)/control.c $(CRYPTO)/sha256.c $(CRYPTO)/aes256.c $(CRYPTO)/kdf.c -o /tmp/mon_pingtshost_mut || { echo "  FAULT-INJECT BROKEN: range-test mutant $$m does not compile"; exit 1; }; \
	  if /tmp/mon_pingtshost_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: range-test mutant $$m passed pingtshost"; exit 1; fi; done; \
	  [ $$n -ge 21 ] || { echo "  FAULT-INJECT BROKEN: only $$n ECHO_FAULT_ macros found in src/network/echo_rec.h / src/network/echo_wire.inc.c (21 expected)"; exit 1; }; \
	  echo "pingtshost: OK — $$n range-test mutants (replies off still answers, a refusal is echoed, keys over the operator / over traffic, no gap between echoes, a stale or another radio's call echoed, answers for another radio, a second request replaces the first, the asker counted in the turns, a request queued outside DMR, the ring never restarts / restarts on silence, silence counted as heard, the microphone after the recording, trailing silence spoken; the report aired once, the echo scheduled after the first copy, another radio's echo scoring the oldest report, an echo with no report row ignored) all FAIL"

wirehost-record:
	gcc -std=gnu11 -w -DMON_HOST_BUILD -I. tests/wirehost.c -o /tmp/wirehost && /tmp/wirehost > tests/wirehost_expected.txt
	@echo "tests/wirehost_expected.txt re-recorded — CHECK THE DIFF before committing."

# KNOB REGISTRY. `knobs` prints operator state that DIFFERS from power-on — the standing
# bench rule "set EVERY relevant knob in EVERY arm" was enforced by memory alone, and a forgotten
# knob silently voids an arm. The table is GENERATED because a 300-entry hand list drifts (this
# session produced two such drifts already). knobscheck fails if the checked-in header is stale.
knobs:
	python3 ../../tools/gen_knobs.py

knobscheck:
	python3 ../../tools/gen_knobs.py --check

# THE RADIOS ARE 878s. g_rf_init was transcribed from the 868 image and the two DISAGREE:
# registers 0x67-0x76 are a non-zero coefficient bank on the 868 and ZERO on the D878. This extracts
# stock's init sequence from the D878 BINARY (objdump + a register walk over the two functions that
# make up the init) and diffs it against the shipped table, so neither side is a remembered list.
# Order-only prerequisite of the build for the same reason as knobscheck: a check nobody runs is not
# a check. Skips cleanly if the reference image is absent.
rfinitcheck:
	@python3 ../../tools/check_rf_init.py

# a blocking wait must not defeat the watchdog, and the arm must be bounded. Added
# after a wdt_kick inside sct_wait_field_echo made the boot arm unkillable and cost a hand
# power-cycle of both radios. See check_wait_budgets.py for the full reasoning.
waitcheck:
	@python3 ../../tools/check_wait_budgets.py

# every verbatim capture-replay table must ANNOUNCE itself (source, device, decoded
# status, band/unit dependence, gate). Not a decode check — "DECODED: NONE" passes; the point is
# that the honest status is written down and a new table cannot be added silently.
capturecheck:
	@python3 ../../tools/check_capture_tables.py

rxaudiocheck:
	@python3 ../../tools/check_rxaudio_table.py

bandcheck:
	@python3 ../../tools/check_band_class.py

routeordercheck:
	@python3 ../../tools/check_audio_route_order.py

armedcheck:
	@python3 ../../tools/check_armed_honest.py

elapsedcheck:
	@python3 ../../tools/check_elapsed_ms.py

#  A gate_slot on a field the engine shadow cannot model is INERT, and
# silently so. 0x2D CODEC_SELECT costs 142 ms of every 264 ms DMR entry and was ungateable no
# matter what gate_slot said, because hw_gate_redundant matched `kind == HW_SCT` while
# CODEC_SELECT is HW_SCT_OBS. Two tables that must agree, with nothing saying when they do not.
gatefldcheck:
	@python3 ../../tools/check_gate_fields.py

#  NOTHING RELOADS THE IWDG BY HAND except the wdt_* helpers and the tick.
# usb_cdc_putc's ring-full spin carried a raw poke, so a LIVELOCK fed the watchdog and a radio
# froze for minutes with a dead panel while the dog — proven that morning to bite — never fired.
# The gate PREPROCESSES rather than greps: a text scan flagged 33 sites, 28 of them inside
# #ifdef HYBRID_* stock-patch code the monitor never compiles.
wdtrawcheck:
	@python3 ../../tools/check_wdt_raw.py

#  THE AUDIO-GATE SHADOW MUST FOLLOW THE REGISTER. We ported stock's shadowed
# sct_audio_out_gate, which skips the wire when HPL is already in the asked-for state. Stock's shadow
# cannot desync because that function is the ONLY writer of codec P1/R0x10; ours can, because the RX
# entry, RX leave and TX arm TABLES write it directly. A mute applied by a table while the shadow still
# says "unmuted" makes the next call skip its unmute — a SILENT radio with every counter healthy, which
# is the exact failure spent a session chasing. Frozen writer set + shadow-clear check.
# Proven by reintroducing the fault: deleting the clear in dmr_drv_rx_leave makes it fail by name.
hplcheck:
	@python3 ../../tools/check_hpl_shadow.py

#  PA7 — the audio-active enable — may only be forced high from a declared site.
# rf_tx_off and usb_audio_route both forced it, overriding the carrier gate and leaving the audio
# path open at idle; usb_audio_route(0) is the EAR-TEST configuration, so this is what made 's
# sidetone audible and what the HPL entry mute was masking. Invisible to counters and to the SCT wire
# (it is an MCU GPIO), so only a reader finds it — hence a gate.
pa7check:
	@python3 ../../tools/check_pa7_gate.py

#  OUR RX ENTRY vs STOCK'S OWN CAPTURED DMR CHANNEL ENTRY. Three fields were
# deleted from the entry — 0x70 EQUALIZER_FILTER x6, 0x1c DEMOD_GAIN, 0x10=0x04 — each justified as
# "stock never sends it during an encrypted RX", which is true of the CALL window and false of the
# ENTRY. A demod equalizer and the demod gain were removed from a receiver and nothing noticed.
# Derives the reference from stock itself (check_rf_init.py is the named pattern). Deviations must be
# DECLARED WITH A REASON. Proven by reintroducing all four faults, including the two original ones.
txkeydowncheck:
	@python3 ../../tools/check_tx_keydown.py

dmrentrycheck:
	@python3 ../../tools/check_dmr_entry.py

# the four "Enhance Sound" equaliser profiles (Normal / Mic Enhance / Indoor / Outdoor) must equal what
# a real D878 sends. Three of the four are in no capture, so the reference is DERIVED FROM THE STOCK IMAGE: the gate
# interprets stock's loader (flash 0x080896a0) once per setting value and compares its six 0x70 blocks with our tables,
# the boot image of the blocks, the 50 ms pacing and the one sender. check_rf_init.py is the named pattern.
enhsoundcheck:
	@python3 ../../tools/check_enh_sound.py

rxpostsynccheck:
	@python3 ../../tools/check_rx_postsync.py

# every return to receive decrypts per the config (dmr_rx_ctx) — a data over re-armed RX plain
# every DMR-RX re-inject request is answered; an empty ring answers with SILENCE (an unanswered request = mic howl)
rxunderruncheck:
	@python3 ../../tools/check_rx_underrun.py

rxctxcheck:
	@python3 ../../tools/check_rx_ctx.py

rxarmcheck:
	@python3 ../../tools/check_rx_arm.py

keydowncheck:
	@python3 ../../tools/check_keydown_caps.py

# SHARED-TABLE GATE. capture_legend.json is the single source of truth and its own _doc says "Do
# NOT hardcode lookups in any tool" — but the firmware cannot read JSON at runtime, so sct_wait_drain_f
# necessarily carries the benign-ACK set as literals. This gate makes that copy a CHECKED MIRROR rather
# than an independent table. An errcode list missing
# 0x01 (reset-ready) and 0x0a (send-complete) counts every nonzero code as a NAK, so every `sct boot 0`
# would produce a phantom NAK in g_sct_naks, the metric read as "commands accepted".
# Proven by reintroducing the fault: restoring `if(ec!=0)` makes it fail, naming both codes.
ackcheck:
	@python3 ../../tools/check_ack_codes.py

# PANEL-OWNER CHECK. src/ui/ui.inc.c owns the LCD as a 26x16 cell grid and pushes only the
# cells whose CONTENT changed, so any raw lcd_* write from elsewhere both lands on top of the boot log
# AND stays invisible to the cell shadow — its pixels survive under the live screen indefinitely. That
# is how the boot screen gets overwritten by a serial console status message. Boot-time messages now go to the boot log, runtime status through ui_notify, and the
# few commands that legitimately take the whole panel declare it with ui_foreign. This gate keeps it
# that way. Proven BOTH directions against the pre-fix tree, which exposed two holes in the gate
# itself (main.c never flushed, and #else inverted the HYBRID exclusion) — both are now regression
# cases in `check_panel_owner.py --selftest`.
panelcheck:
	@python3 ../../tools/check_panel_owner.py

# HEX vs DECIMAL (R-M5). The monitor parses arguments as HEX BY DEFAULT
# (mp_parse_num) while some slots use mp_parse_dec, so the same literal means different things
# depending where it lands. sidetone.py wrote `audio crd %d %d` and read every codec register from the
# wrong address; it was only invisible because a SECOND fault meant nothing read at all. This gate
# maps every (command, subcommand, argpos) -> parser straight out of the monitor source and refuses a
# host-side literal that would read differently than written. Its selftest reproduces that exact fault.
notationcheck:
	@python3 ../../tools/check_arg_notation.py

# TRACEABLE FAULT CODES. A code is only traceable if every E_* has a row in g_fault_defs, no two codes share a number
# (a duplicate makes an old bench log permanently ambiguous), and every raise site names the constant
# rather than a literal. The table lives in src/console/devcheck.inc.c while the raise sites are spread across
# audio/sct/rf/main, so adding one and forgetting the other is the natural mistake — this catches it.
faultcheck:
	@python3 ../../tools/check_fault_codes.py

# CONTROL MAP vs STOCK. src/ui/panel.inc.c's hand-written pin annotations were WRONG on two
# pins: cmd_btns claimed PB2 was the top-red button and "NOT" a matrix row, so row 2 was disabled and
# front P1/P2 did nothing; and PE1 was labelled "P1" when it is SIDE 1. keymon also had the two ADC
# channels backwards. Every front-panel pin is now RE-derived from the D878 image, cited to the
# function that proves it, and stored ONCE in capture_legend.json's control_map — this gate fails the
# build if the firmware stops agreeing with it. An annotation is not evidence.
controlcheck:
	@python3 ../../tools/check_control_map.py

# USB MUST BE PUMPED WHENEVER IT IS UP. SysTick polled USB only `if(g_io_usb)` —
# "the console is on USB" — but the callback that SETS g_io_usb runs from usb_cdc_poll, so USB could
# only be adopted if it already had been. A radio rebooted with the cable out (which is REQUIRED to key
# by hand) could never enumerate again, while the host logged error -71 against an asserted PE2. This
# gate holds both halves: usb_cdc_init only via usb_cdc_bringup, and the polls gated on
# g_usb_ready, never on g_io_usb.
usbcheck:
	@python3 ../../tools/check_usb_bringup.py

# NOTHING THAT CAN WAIT ON A DEVICE MAY RUN BEFORE USB COMES UP. cal_boot_load (NAND)
# and audio_boot_seq (which calls sct_reset_stock/sct_boot_stream/hpi_ensure — the SCT operations
# documented to HANG) used to run first. If one hung, usb_cdc_bringup was never reached, PE2 never went
# high, and the radio presented NOTHING to USB — which also removes `dfu` recovery, leaving only the
# bootloader and a hand on the buttons. This keeps the order fixed, because the
# regression is SILENT: one innocent init line above USB re-creates a brick no healthy-radio test sees.
bootordercheck:
	@python3 ../../tools/check_boot_order.py

# The beep-generator note table is GENERATED (Q15 sin/cos at 48 kHz) because the firmware
# is -nostdlib and cannot compute them, and hand-typing 96 coefficients is exactly the silent
# transcription error this project keeps paying for. Gate the committed copy against its generator.
tonecheck:
	@python3 ../../tools/gen_tone_notes.py --check

localtonecheck:
	@python3 ../../tools/check_local_tone.py

sctlatchcheck:
	@python3 ../../tools/check_sct_loaded_latch.py

# — the PLL watchdog must be backed off after every retune, as stock does (measured 100 ms
# cadence, 328 ms end-to-end post-retune gap). Without it E-0302 chases E-0303 by 5-10 ms and the
# watchdog re-reports the retune's own failure as a second fault.
pllwdcheck:
	@python3 ../../tools/check_pllwd_backoff.py

# — cmd_help must not advertise the RETIRED voice dmr/dpmr families (moved to `dmr2` in).
helpretiredcheck:
	@python3 ../../tools/check_help_retired.py

# the TRANSMITTED half. Gates sct_vocoder_tone's three payload bytes against stock's own
# builder, and the wire type against stock's own sender. It carries more weight than most gates
# because nothing else can check this: the beep has never been heard on a radio, so "the bytes are
# stock's bytes" IS the evidence. In particular the FAR-END direction bit (config bit 1) is what
# makes the tone leave the radio at all — drop it and everything still ACKs.
# TBST = stock's table (from the image) + start/stop sequence; the analog over reads PF1 and stops before un-key
# no GPIO ODR read-modify-write (PE5/PE6 share GPIOE with the panel); PE5 never an audio pin
panelthreadcheck:
	@python3 ../../tools/check_panel_thread.py
	@python3 ../../tools/check_panel_thread.py --selftest > /dev/null || (echo "  FAULT-INJECT FAILED: check_panel_thread selftest"; exit 1)

gpiormwcheck:
	@python3 ../../tools/check_gpio_rmw.py
	@python3 ../../tools/check_gpio_rmw.py --selftest > /dev/null || (echo "  FAULT-INJECT FAILED: check_gpio_rmw selftest"; exit 1)

tbstcheck:
	@python3 ../../tools/check_tbst.py
	@python3 ../../tools/check_tbst.py --selftest > /dev/null || (echo "  FAULT-INJECT FAILED: check_tbst selftest"; exit 1)

vocodertonecheck:
	@python3 ../../tools/check_vocoder_tone.py

# the inbound TERMINATOR. The op is spelled 0x02 at the RX chokepoint and HW_OP_TERM at the TX
# one, in that order in the amalgamation, so the compiler cannot tie them together — this gate and
# schedhost's round trip are what do. It also pins that the terminator is an EARLY EDGE beside the
# 400 ms fallback and never a replacement for it, and that the flag cannot latch.
termrxcheck:
	@python3 ../../tools/check_terminator_rx.py

# the band plan's constants ARE cal_apc's, and a KEYED mid-call hop cannot cross the VHF/UHF
# divide blind. Without it, src/hopping/bandplan.inc.c's calibration edges would be hand copies with nothing
# holding them to their source.
bandplancheck:
	@python3 ../../tools/check_bandplan.py

# the firmware prints the FH summary; dmr2rx.py SELECTS which of its lines a human ever sees.
# Without this gate a new firmware line (a nolock event, a band rejection) is captured to rx.txt and never surfaced.
fhreportcheck:
	@python3 ../../tools/check_fh_report.py

# wiretype_census is an ANALYSIS INSTRUMENT, not a gate on firmware content — it reads fixed
# captures, so running it every build would recompute a constant. Its SELFTEST is wired, because that
# selftest parses hw_wire_type out of src/radio/engine.inc.c: restructure that function and the tool silently
# mis-reads it, and the next person's census is wrong with nothing to say so. Named `check` only in
# the target; the tool keeps its own name because it is not a check_*.py gate.
wiretypecheck:
	@python3 ../../tools/wiretype_census.py --selftest >/dev/null
# Note: : the line above was the WHOLE gate. It exercised the tool's parse traps and
# threw away the comparison the tool exists to make, so nothing in the build ever checked
# hw_wire_type against stock's own bus — a wrong entry (what 0x79 would have been) had no
# gate behind it. --check fails on a CONTRADICTION with an observed field; NOT-OBSERVED
# fields pass, because unproven is not the same as wrong. On failure the whole census is
# printed (never filtered — a filtered gate is how a firing check reads as a clean build).
	@out=$$(python3 ../../tools/wiretype_census.py --check) || { echo "$$out"; exit 1; }; echo "$$out" | tail -1

fieldlencheck:
	@python3 ../../tools/check_field_len.py

scttypecheck:
	@python3 ../../tools/check_sct_types.py

rawwritecheck:
	@python3 ../../tools/check_raw_writes.py

txprecheck:
	@python3 ../../tools/check_tx_precondition.py

# NONCE FRESHNESS. A TX key-down must never draw a PREDICTABLE voice-session nonce. This
# defect was fixed once at the call sites and came straight back when two NEW key-down
# paths were written, each re-hardcoding the same constant. The gate freezes the call-site inventory,
# so a third path fails the build instead of inheriting the bug silently.
# Prove it: check_nonce_freshness.py --selftest
uiparitycheck:
	@python3 ../../tools/check_ui_console_parity.py

noncecheck:
	@python3 ../../tools/check_nonce_freshness.py

# ONE SCT ACK BUDGET, AND IT IS STOCK'S (sct_hpi_dispatch(<n>,200)). We had SIX guessed
# budgets across 55 call sites -- 200 only for the codec relay (re-derived), and
# 120/45/40/8 elsewhere. That asymmetry is how the same defect kept resurfacing somewhere new:
# (codec pair), (boot init), (tone sequence). Prove it: check_ack_budget.py --selftest
ackbudgetcheck:
	@python3 ../../tools/check_ack_budget.py

# The build stamp must be a BUILD INPUT and `all` must stay the default goal — a commit that
# does not force a rebuild ships the previous commit's stamp, which reads as a failed flash.
stampcheck:
	@python3 ../../tools/check_build_stamp.py

# every mutant loop above must FAIL on a mutant that does not COMPILE: 14 loops scored one "caught" (a missing
# or stale binary fails its test) and printed OK — a broken R-C3 proof read exactly like a working one.
mutantloopcheck:
	@python3 ../../tools/check_mutant_loops.py

# A forward declaration with no definition is dead source GCC CANNOT see: an unused DECLARATION is
# silent, so when a function is deleted its proto — and the comment block above it, still describing
# live wiring — survives indefinitely. Found 9, incl. protos for dPMR (removed
# ). Prove it: check_dangling_decls.py --selftest
danglingcheck:
	@python3 ../../tools/check_dangling_decls.py

# The radio NAME and the DMR IDENTITY share ONE flash record, so a per-field `default` that erases
# the page silently resets the other field -- and each command prints only its own, concealing it.
# Prove it: reintroduce a `ramfunc_flash_wrblock(RID_CFG_ADDR, x, 0)` and this must fail.
identresetcheck:
	@python3 ../../tools/check_identity_reset.py

# The FH key slot must come from the dwell COUNTER, not the observed clock. The model test
# (crypto-core/test_hop_skew.c) proves the RULE; only this gate stops the FIRMWARE drifting back.
hopslotcheck:
	@python3 ../../tools/check_hop_slot.py

# The AMBE personality-load sequence exists TWICE (src/radio/engine.inc.c entry, src/radio/audio.inc.c bring-up). Its
# delays are bench-validated entry timing, so this pins the two copies EQUAL rather than merging them.

# bindiff is the basis of every "provably inert" claim in this repo. It CRASHED on the
# first size-changing diff — the exact case it exists for. Its selftest runs with the build now.
bindiffselftest:
	@python3 ../../tools/bindiff.py --selftest > /dev/null

# control-message TYPEs select the per-type subkey. They are declared in MORE THAN ONE enum in
# control.h, and 0x30/0x31 were duplicated once because the first enum reads as the whole list.
cttypecheck:
	@python3 ../../tools/check_ct_types.py

# The PA runaway interlock fails SILENTLY: delete one SysTick call and everything still builds.
painterlockcheck:
	@python3 ../../tools/check_pa_interlock.py

# SQ_LEVEL OOBE_HI must be stock's PER-MODE values, and OOBE_LO must stay flagged uncalibrated.
sqlevelcheck:
	@python3 ../../tools/check_sq_level.py

# g_codec_route drives SCT-PRIVATE codec registers — no capture exists to diff against, so the
# only ground truth is that every register is one the datasheet defines and we have named.
codecroutecheck:
	@python3 ../../tools/check_codec_route.py

# THE loop that cost us remote access to a radio: usb_cdc_putc's back-pressure spin must be
# bounded IN TIME, not by an iteration count.
usbspincheck:
	@python3 ../../tools/check_usb_spin.py

# A file must not include a header that redefines its OWN macros — that is what took both radios
# off the bus, silently, with every other gate green.
macrocheck:
	@python3 ../../tools/check_macro_collisions.py

# no firmware string literal may hold a comment token: the regex comment strippers in ~40 gates
# would open a comment there and every rule pinned on the code after it would check nothing (the `"0-9/*/#"` case).
literalcommentcheck:
	@python3 ../../tools/check_literal_comments.py
	@python3 ../../tools/check_literal_comments.py --selftest >/dev/null || { echo "check_literal_comments --selftest FAILED"; exit 1; }

# The cal-free hop's PLL-lock wait must be a DEADLINE inside the DMR guard, not a poll count.
fhtimingcheck:
	@python3 ../../tools/check_fh_timing.py

# SUBCOMMAND SHADOW CHECK. An `else if` arm whose condition is IDENTICAL to an earlier arm
# in the same chain can never run. -Wduplicated-cond catches the numeric form (that is how
# `cryptlayout 2` was found) but NOT the string form, because streq is a call and GCC will not
# assume two calls agree. Source-level, needs no build.
shadow:
	python3 ../../tools/cmd_shadow.py

# TX/RX PATH CENSUS. The monitor grew from 3 DMR-TX paths (audit) to 7
# (review) with nothing counting them. Worse, the project's notes record THREE separate
# occasions where a correct fix landed in one path while the path actually being exercised never
# called it ("the faithful form existed only in `hw dmrfsm`, which the encrypted router never calls.
# 3rd time"). This walks the LINKED IMAGE's call graph and fails if a path appears undeclared,
# disappears, or LOSES a safety interlock it used to reach. Baseline: tools/txrx_paths.json
# Update it deliberately with:  make paths-update
paths: monitor.elf
	python3 ../../tools/txrx_census.py monitor.elf

paths-update: monitor.elf
	python3 ../../tools/txrx_census.py monitor.elf --update

# GOLDEN-WIRE CHECK — run this before trusting ANY change to the SCT write path.
# Compares what the radios actually put on the bus against the recorded golden capture $(GOLDEN).json:
# frame bytes, per-unit cal values, AND inter-command timing. The timing half is not optional --
# a change can regress the transmitter (carrier-on 17% -> 26%, measured) while changing ZERO bytes.
# NEEDS HARDWARE: both radios flashed with the build under test. Verify the stamp first. Needs BENCH=1 (as wirerecord).
GOLDEN ?= dmr_tx
wirecheck:
	@$(BENCH_ONLY) python3 ../../tools/golden_wire.py check $(GOLDEN)

# Re-record the golden. Only do this when a wire change is INTENDED and has been justified --
# re-recording to make a failing check pass is how a regression gets blessed into the baseline.
wirerecord:
	@$(BENCH_ONLY) python3 ../../tools/golden_wire.py record $(GOLDEN) --runs 3

clean:
	rm -f *.elf *.bin *.map
	rm -rf release release.tmp $(ZT_DIR)

# Every settable knob must actually DO something. A knob whose implementation was deleted still
# echoes success from the console — the lying-knob class the TX/RX retirement left behind (49 of
# 176 at the time of writing). RATCHET: the baseline may shrink, never grow.
knobconsumercheck:
	python3 ../../tools/check_knob_consumers.py

# BOOT-LIVENESS: run the built image in Renode and assert it reaches the console idle loop.
# Deliberately NOT an order-only build gate — it needs docker + the antmicro/renode image, and a
# gate that silently skips when its resource is missing reads as coverage it is not providing
# (same reason `wirecheck` is standalone). Run it explicitly before flashing: make bootcheck BENCH=1.
#   Note: It does NOT catch the USB brick: that build passes. See the tool docstring.
bootcheck:
	@$(BENCH_ONLY) python3 ../../tools/bootcheck.py

# A documented procedure must not point at a recipe deploy.sh will never copy to the lab.
recipecheck:
	python3 ../../tools/check_recipe_refs.py

# Three host checks that existed but were wired to NOTHING — the rot class again.
# Note: check_undefined takes FILE ARGUMENTS: run bare it checks nothing and exits 0, a gate that
#   cannot fail. It is given the live recipes + benchctl + benchlib explicitly.
undefcheck:
	python3 ../../tools/check_undefined.py ../../bench/recipes/*.py ../../bench/benchctl.py ../../tools/benchlib.py ../tools/nandlib.py ../tools/nandtool.py
cpsdisc:
	python3 ../../tools/test_cps_discipline.py
evttool:
	python3 ../../tools/test_evt_tooling.py

# Every new tool and test is documented in the manifest (R-D3).
# Generated from each file's own docstring, so it cannot drift; `toolmanifestcheck` refuses a
# tool with no docstring AND a stale manifest.
toolmanifest:
	python3 ../../tools/gen_tool_manifest.py
toolmanifestcheck:
	python3 ../../tools/gen_tool_manifest.py --check

# Every console command appears in `help`, every knob carries a purpose
# comment. COMMANDS.md is generated from both, so the manifest cannot drift.
cmdmanifest:
	python3 ../../tools/gen_cmd_manifest.py
cmdmanifestcheck:
	python3 ../../tools/gen_cmd_manifest.py --check

.PHONY: busybackoffhost nidhost nreghost ztextcheck toolchaincheck hostcmdcheck mlkemkat privrefcheck benchguardcheck doclinkcheck hotflashcheck hotpath-update planmenuhost radiocfghost mutantloopcheck aahost fonthost fontcheck hopbandshost bfhtxclkhost bfhrvhost nandwritecheck nvstorehost subaudiohost literalcommentcheck relaystashhost compilecheck ctlseqhost bpwrxhost varianthost variantcheck analogstockcheck tbstcheck gpiormwcheck panelthreadcheck fhbandhost v3slothost beephost rxunderruncheck rxctxcheck tgatehost uptimeclockcheck pingtshost xchhost ctlkeyerscheck txkeydowncheck callopencheck retiredcmdcheck all flash spi flash-serial release clean frames provmapcheck cmdmanifest cmdmanifestcheck toolmanifest toolmanifestcheck undefcheck cpsdisc evttool recipecheck bootcheck knobconsumercheck hplcheck dmrentrycheck enhsoundcheck txkeydowncheck pa7check schedhost dtmfhost hopschedhost gpshost rtcfinehost rtcwiringcheck unitwiringcheck slotgatecheck panelownercheck radioidcheck usbstringscheck recipearitycheck drainmaskcheck screens screenscheck gateselftests recipeparsecheck recipecmdcheck bthost tshost pairhost callhost callfsmhost menuhost settingshost menurenderhost splashhost bootscreencheck callactioncheck encshadowcheck readmecheck rulescheck txpllcheck menusettercheck flashmapcheck settingsstorehost bandplanhost mastershiphost bandplanwirehost bandplanwirecheck databurstcheck settingsapplyhost ctlbursthost ctlbursttxhost ctlburstrxhost ctlmsghost pairwirehost burstroutecheck stampcheck fhtimingcheck painterlockcheck sqlevelcheck codecroutecheck usbspincheck macrocheck ackbudgetcheck noncecheck uiparitycheck keydowncheck rxarmcheck rxpostsynccheck gatefldcheck wdtrawcheck waitcheck capturecheck rxaudiocheck bandcheck routeordercheck armedcheck elapsedcheck usbcheck bootordercheck tonecheck localtonecheck sctlatchcheck pllwdcheck helpretiredcheck vocodertonecheck termrxcheck bandplancheck fhreportcheck wiretypecheck fieldlencheck scttypecheck rawwritecheck txprecheck rfinitcheck ackcheck panelcheck notationcheck faultcheck controlcheck ambelayout lcpi parse modcal novfp paths paths-update shadow knobs knobscheck wirehost wirehost-record wirecheck wirerecord

# cryptofwtests (R-C4): the crypto-core tests that exercise code THIS IMAGE ships — control.c
# (auto-power law + its 3 fault-injection mutants), and the firmware units crypto-core #includes
# (src/network/timesync_policy.inc.c, the AMBE layout). They lived only under `make -C crypto-core`, which the firmware
# build never ran, so a change to ts_decide's arguments could turn test_timesync red unnoticed. The whole crypto-core suite is ~97 s; these three run in milliseconds.
# and the SHIPPED VOICE CRYPTO: until now none of the v3 code this image runs (voice_session.c, mi.c,
# iv_lease.c, the KDF + primitives) was exercised by the firmware build — only by `make -C crypto-core`, which nothing here
# runs. Added: the primitive KATs (test_prims), the KDF (test_kdf), the v3 end-to-end session, multi-candidate lock,
# re-acquire, PI anchor, slot adoption, SFC wrap and the IV lease — plus the three v3 fault-inject proofs (R-C3), so a v3
# change that breaks the gate's discrimination fails HERE. ~0.3 s of tests + ~2 s of mutant builds.
# The voice key v2 (the sender's DMR ID): test_kdf_v2 (derive.c) and test_voice_talker (the session), each with its fault
# injections. The control plane's per-sender replay window (replay_window.c) and the header-bound pseudonym check
# (control.c, test_ping); the SIV wrap with associated data (test_siv: the join wrap, kex.c) and the member registry
# (test_registry, registry.c), shipped with the join: each with its fault injections.
CRYPTOFW_TESTS = test_control test_timesync test_ambe49 test_prims test_kdf test_voice_v3_e2e test_v3_multicand \
                 test_v3_reacq test_v3_pianchor test_voice_slot test_sfc_wrap test_iv_lease test_kdf_v2 test_voice_talker \
                 test_replay_window test_ping test_siv test_registry
.PHONY: cryptofwtests
cryptofwtests:
	@$(MAKE) -s -C $(CRYPTO) $(CRYPTOFW_TESTS) >/dev/null
	@# the v3 fixtures those tests replay are generated (crypto-core/tools/gen_v3_fixtures.c): each must be what its profile gives
	@$(MAKE) -s --no-print-directory -C $(CRYPTO) v3fixturecheck >/dev/null \
	  || { echo "cryptofwtests: a v3 fixture header is not what its damage profile gives (make -C crypto-core v3fixturecheck)"; exit 1; }
	@cd $(CRYPTO) && for t in $(CRYPTOFW_TESTS); do ./$$t >/dev/null || { echo "cryptofwtests: $$t FAILED"; exit 1; }; done
	@$(MAKE) -s --no-print-directory -C $(CRYPTO) test_v3_multicand_faultinject test_v3_reacq_faultinject test_voice_slot_faultinject >/dev/null \
	  || { echo "cryptofwtests: a v3 fault-inject proof FAILED"; exit 1; }
	@$(MAKE) -s --no-print-directory -C $(CRYPTO) test_kdf_v2_faultinject test_voice_talker_faultinject >/dev/null \
	  || { echo "cryptofwtests: a voice key v2 fault-inject proof FAILED"; exit 1; }
	@# the join wrap and the member registry ship in this image (kex.c, registry.c): their fault injections FAIL
	@$(MAKE) -s --no-print-directory -C $(CRYPTO) test_siv_faultinject test_registry_faultinject >/dev/null \
	  || { echo "cryptofwtests: a join wrap / member registry fault-inject proof FAILED"; exit 1; }
	@# the time-sync identity tail ships in this image (control.c): its 3 mutants (plain tail / tail ignored / any mix) FAIL
	@$(MAKE) -s --no-print-directory -C $(CRYPTO) test_timesync_faultinject >/dev/null \
	  || { echo "cryptofwtests: the time-sync identity fault-inject proof FAILED"; exit 1; }
	@# the control plane's per-sender replay window and the header-bound pseudonym ship in this image: their faults FAIL
	@$(MAKE) -s --no-print-directory -C $(CRYPTO) test_replay_window_faultinject test_ping_faultinject >/dev/null \
	  || { echo "cryptofwtests: a replay-window or pseudonym fault-inject proof FAILED"; exit 1; }
	@echo "cryptofwtests: v3 fixtures = their profiles; $(CRYPTOFW_TESTS) + 3 v3 + 7 voice key v2 + the join wrap / registry + 3 time-sync + 3 replay-window + 1 pseudonym fault-inject proofs PASS"

# ML-KEM-1024 (FIPS 203), the post-quantum half of the hybrid pairing (#129): crypto-core/mlkem1024.c over the vendored
# pqm4 code in crypto-core/mlkem/ (PROVENANCE.md). It is Cortex-M4 assembly and C, so it cannot run on the host as
# crypto-core's tests do. This gate compiles it with this image's own CFLAGS and runs it under user-mode qemu-arm
# (tests/mlkem_qemu.c, no libc) against NIST's ACVP vectors (crypto-core/kat/mlkem1024_acvp.txt, written by
# tools/gen_mlkem_kat.py): key generation, encapsulation, decapsulation of valid AND modified ciphertexts (implicit
# rejection), and the two FIPS 203 input checks. It also fails if a linked global symbol of these objects escapes the
# aesfh_mlkem_ namespace (crypto-core/mlkem_port/ns.h), or if they compile with any warning other than the two known
# ones: matacc.h deliberately redefines matacc_asm / matacc_asm_acc as inline wrappers that tell the compiler which FP
# registers the assembly clobbers, and a vendored header cannot be shadowed. Its proof: four fault injections, each of
# which must fail its own ACVP group.
# (MLKEM_DIR / MLKEM_SRC / MLKEM_FLAGS / MLKEM_WARNS: with the image's sources, near the top — the image links them too)
MLKEM_KAT   = $(CRYPTO)/kat/mlkem1024_acvp.txt
MLKEM_OUT   = .mlkemkat
MLKEM_LINK  = -nostdlib -nostartfiles -static -Wl,-e,_start -Wl,--gc-sections -lgcc
# mutant:the ACVP group it must fail in
MLKEM_MUTS  = NO_REJECT:decaps-reject SWAP_DZ:keygen NO_EKCHECK:ekcheck NO_DKCHECK:dkcheck
# the two other checks, as filters on stdin (a compile log; `nm -g --defined-only` of the ELF) that print what offends, so
# the gate's own proofs below run exactly these
MLKEM_ESC   = awk '{print $$3}' | grep -v -E '^(aesfh_|__|_end|_edata|_stack|_bss_end__|_start$$|sha256|memcpy$$|memmove$$|memset$$|memcmp$$|c_main$$|quit$$)'
mlkemkat:
	@mkdir -p $(MLKEM_OUT) && $(CC) $(CFLAGS) -Werror=unused-function -Werror=misleading-indentation $(MLKEM_FLAGS) \
	  $(MLKEM_SRC) $(CRYPTO)/sha256.c tests/mlkem_qemu.c $(MLKEM_LINK) -o $(MLKEM_OUT)/kat.elf 2> $(MLKEM_OUT)/cc.log \
	  || { cat $(MLKEM_OUT)/cc.log; echo "mlkemkat: the ML-KEM build FAILED"; exit 1; }
	@w=$$(cat $(MLKEM_OUT)/cc.log | $(MLKEM_WARNS) || true); \
	 [ -z "$$w" ] || { echo "$$w"; echo "mlkemkat: FAILED — ML-KEM compiles with a warning beyond the two known matacc.h redefinitions"; exit 1; }
	@w=$$(printf "../../crypto-core/mlkem/poly.c:1:1: warning: probe\n" | $(MLKEM_WARNS) || true); \
	 [ -n "$$w" ] || { echo "mlkemkat: BROKEN — the warning filter let a planted vendored warning through"; exit 1; }
	@esc=$$($(CROSS)nm -g --defined-only $(MLKEM_OUT)/kat.elf | $(MLKEM_ESC) || true); \
	 [ -z "$$esc" ] || { echo "$$esc"; echo "mlkemkat: FAILED — a vendored ML-KEM global escaped the aesfh_mlkem_ namespace (add it to crypto-core/mlkem_port/ns.h)"; exit 1; }
	@sed '/ aesfh_mlkem_ntt_fast$$/d' $(CRYPTO)/mlkem_port/ns.h > $(MLKEM_OUT)/ns_mut.h && ! cmp -s $(CRYPTO)/mlkem_port/ns.h $(MLKEM_OUT)/ns_mut.h \
	  || { echo "mlkemkat: BROKEN — the namespace mutant did not remove ntt_fast's mapping"; exit 1; }
	@$(CC) $(CFLAGS) -w $(subst $(CRYPTO)/mlkem_port/ns.h,$(MLKEM_OUT)/ns_mut.h,$(MLKEM_FLAGS)) $(MLKEM_SRC) $(CRYPTO)/sha256.c \
	  tests/mlkem_qemu.c $(MLKEM_LINK) -o $(MLKEM_OUT)/ns_mut.elf || { echo "  FAULT-INJECT BROKEN: the namespace mutant does not link"; exit 1; }
	@esc=$$($(CROSS)nm -g --defined-only $(MLKEM_OUT)/ns_mut.elf | $(MLKEM_ESC) || true); \
	 [ "$$esc" = "ntt_fast" ] || { echo "mlkemkat: BROKEN — with ntt_fast's mapping removed the escape check found '$$esc'"; exit 1; }
	@qemu-arm -cpu cortex-a15 $(MLKEM_OUT)/kat.elf kat $(MLKEM_KAT) > $(MLKEM_OUT)/kat.log 2>&1 \
	  || { cat $(MLKEM_OUT)/kat.log; echo "mlkemkat: FAILED — the ACVP vectors"; exit 1; }
	@grep -q "^mlkemkat: 21 ACVP ML-KEM-1024 vectors passed, 0 failed$$" $(MLKEM_OUT)/kat.log \
	  || { cat $(MLKEM_OUT)/kat.log; echo "mlkemkat: BROKEN — the harness did not report 21 passing vectors"; exit 1; }
	@# an independent implementation, both directions (OpenSSL 3.5+): its selftest runs in gateselftests
	@python3 ../../tools/mlkem_xcheck.py $(MLKEM_OUT)/kat.elf $(MLKEM_OUT)/xcheck > $(MLKEM_OUT)/xcheck.log 2>&1 \
	  || { cat $(MLKEM_OUT)/xcheck.log; echo "mlkemkat: FAILED — the OpenSSL cross-check"; exit 1; }
	@n=0; for mt in $(MLKEM_MUTS); do m=$${mt%%:*}; g=$${mt#*:}; n=$$((n+1)); \
	  $(CC) $(CFLAGS) -w -DMLKEM_FAULT_$$m $(MLKEM_FLAGS) $(MLKEM_SRC) $(CRYPTO)/sha256.c tests/mlkem_qemu.c $(MLKEM_LINK) \
	    -o $(MLKEM_OUT)/mut.elf || { echo "  FAULT-INJECT BROKEN: MLKEM_FAULT_$$m does not compile"; exit 1; }; \
	  if qemu-arm -cpu cortex-a15 $(MLKEM_OUT)/mut.elf kat $(MLKEM_KAT) > $(MLKEM_OUT)/mut.log 2>&1; then \
	    echo "  FAULT-INJECT FAILED: MLKEM_FAULT_$$m passed the ACVP vectors"; exit 1; fi; \
	  grep -q "FAIL  $$g:" $(MLKEM_OUT)/mut.log || { echo "  FAULT-INJECT FAILED: MLKEM_FAULT_$$m failed, but not in its own check ($$g)"; exit 1; }; \
	  done; \
	 echo "mlkemkat: PASS — 21 ACVP ML-KEM-1024 vectors on this image's objects under qemu-arm (keygen, encaps, valid and modified decaps, ek/dk checks); namespace closed (a removed mapping is caught); $$n mutants (no implicit rejection, d/z swapped, no ek check, no dk check) each FAIL their own group; a planted warning is caught"
