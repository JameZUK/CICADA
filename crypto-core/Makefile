# AESFH crypto/derivation core — host build + tests. Pure C, no deps.
# The same .c files cross-compile into the radio firmware later (no libc used).
CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
CORE     = sha256.c aes256.c kdf.c derive.c
MI       = golay24.c mi.c                     # in-band session/nonce channel
VOICE    = $(MI) voice_session.c              # + the TX/RX voice state machines
KEX      = $(CORE) curve25519.c kex.c
ASYM     = sha512.c ed25519.c                 # signatures / PAKE / certs

all: test

test: test_golay24 test_prims test_kdf test_pqpair test_curve test_ed25519 demo demo_kex demo_spake2 demo_voice test_ambe49 test_ambe_fec test_identity test_interop test_control test_ctrl_bounds test_mi test_mi_v2 test_voice_v3_e2e test_v3_multicand test_v3_reacq test_v3_pianchor test_hop_skew test_wipe test_sfc_wrap test_iv_reuse test_iv_advance test_iv_lease test_replay test_rx_resync test_timesync test_ping test_echo test_voice_slot test_burst_fh test_siv test_replay_window test_registry test_kdf_v2 test_voice_talker test_fec tools/gen_v3_fixtures
	@echo "── Golay(24,12) decoder == exhaustive search, all 2^24 (#187) ──" && ./test_golay24
	@echo "── Golay decoder fault-inject (#187) ──" && $(MAKE) --no-print-directory test_golay24_faultinject
	@echo "── primitives ──"            && ./test_prims
	@echo "── rx resync / loss ──"      && ./test_rx_resync
	@echo "── replay / freshness ──"    && ./test_replay
	@echo "── KDF stack residue (#337 K3) ──" && ./test_wipe && $(MAKE) --no-print-directory test_wipe_faultinject
	@echo "── v3 IV space end (#337 K2) ──" && ./test_sfc_wrap
	@echo "── v3 IV carry fault-inject (#337 K2) ──" && $(MAKE) --no-print-directory test_sfc_wrap_faultinject
	@echo "── #133 advancing-IV reuse (Phase 0) ──" && ./test_iv_reuse
	@echo "── #133 IV reuse fault-inject ──"        && $(MAKE) --no-print-directory test_iv_reuse_faultinject
	@echo "── #193 persistent v3 over counter (reboot/power-loss unique) ──" && ./test_iv_lease
	@echo "── #193 over-counter fault-inject ──"  && $(MAKE) --no-print-directory test_iv_lease_faultinject
	@echo "── #133 IV codec + advance (Phase 0) ──" && ./test_iv_advance
	@echo "── #133 IV advance fault-inject ──"      && $(MAKE) --no-print-directory test_iv_advance_faultinject
	@echo "── FH hop skew ──"          && ./test_hop_skew
	@echo "── kdf / cmac ──"            && ./test_kdf
	@echo "── voice key v2: the sender in the derivation ──" && ./test_kdf_v2 && $(MAKE) --no-print-directory test_kdf_v2_faultinject
	@echo "── hybrid pairing root v4: SPAKE2 AND ML-KEM-1024 (#129) ──" && ./test_pqpair && $(MAKE) --no-print-directory test_pqpair_faultinject
	@echo "── x25519 (RFC7748) ──"      && ./test_curve
	@echo "── ed25519 (RFC8032) ──"     && ./test_ed25519
	@echo "── derivation demo ──"       && ./demo
	@echo "── kex/pairing/ratchet ──"   && ./demo_kex
	@echo "── SIV wrap with AD: group + join ──" && ./test_siv && $(MAKE) --no-print-directory test_siv_faultinject
	@echo "── spake2 PAKE demo ──"      && ./demo_spake2
	@echo "── AES voice bridge ──"      && ./demo_voice
	@echo "── DMR AMBE-49 round-trip ──" && ./test_ambe49
	@echo "── AMBE channel coding ──"   && ./test_ambe_fec
	@echo "── fleet cert ──"            && ./test_identity
	@echo "── two-radio interop ──"    && ./test_interop
	@$(CC) $(CFLAGS) -DSPAKE2_FAULT_NO_COFACTOR $(CORE) $(ASYM) curve25519.c spake2.c kex.c test_interop.c -o test_interop_mut || { echo "  FAULT-INJECT BROKEN: SPAKE2_FAULT_NO_COFACTOR does not compile (#38 G1)"; exit 1; }; \
	  if ./test_interop_mut >/dev/null 2>&1; then echo "  FAULT-INJECT FAILED: SPAKE2 without the cofactor/identity abort passed test_interop (#316 K9)"; rm -f test_interop_mut; exit 1; fi; \
	  rm -f test_interop_mut; echo "  ok: #316 K9 mutant (no cofactor, no identity abort) FAILS test_interop"
	@$(CC) $(CFLAGS) -DHOP_FAULT_NET_IGNORED $(CORE) $(ASYM) curve25519.c spake2.c kex.c test_interop.c -o test_interop_mut || { echo "  FAULT-INJECT BROKEN: HOP_FAULT_NET_IGNORED does not compile (#38 G1)"; exit 1; }; \
	  if ./test_interop_mut >/dev/null 2>&1; then echo "  FAULT-INJECT FAILED: a hop PRF that ignores the net passed test_interop (2026-11-18)"; rm -f test_interop_mut; exit 1; fi; \
	  rm -f test_interop_mut; echo "  ok: 2026-11-18 mutant (the hop PRF ignores the net) FAILS test_interop"
	@$(CC) $(CFLAGS) -DCHAN_FAULT_NET_IGNORED $(CORE) $(ASYM) curve25519.c spake2.c kex.c test_interop.c -o test_interop_mut || { echo "  FAULT-INJECT BROKEN: CHAN_FAULT_NET_IGNORED does not compile (#38 G1)"; exit 1; }; \
	  if ./test_interop_mut >/dev/null 2>&1; then echo "  FAULT-INJECT FAILED: a channel key that ignores the net passed test_interop (Stage 4)"; rm -f test_interop_mut; exit 1; fi; \
	  rm -f test_interop_mut; echo "  ok: Stage 4 mutant (every channel the same key) FAILS test_interop"
	@echo "── control channel ──"      && ./test_control
	@echo "── control replay window per sender ──" && ./test_replay_window && $(MAKE) --no-print-directory test_replay_window_faultinject
	@echo "── net member registry ──" && ./test_registry && $(MAKE) --no-print-directory test_registry_faultinject
	@echo "── control LEN bound (#301) ──" && ./test_ctrl_bounds
	@echo "── time sync wire ──"       && ./test_timesync
	@echo "── #454 time-sync identity fault-inject (plain / tail ignored) ──" && $(MAKE) --no-print-directory test_timesync_faultinject
	@echo "── radio check PING/PONG ──" && ./test_ping && $(MAKE) --no-print-directory test_ping_faultinject
	@echo "── range test ECHO_REQ/ECHO_RPT (#78) ──" && ./test_echo
	@for d in ECHO_FAULT_FLAGS_UNCHECKED ECHO_FAULT_TARGET_UNCHECKED ECHO_FAULT_NONCE_UNCHECKED; do \
	  $(CC) $(CFLAGS) -D$$d $(CORE) control.c test_echo.c -o test_echo_fi || { echo "  FAULT-INJECT BROKEN: $$d does not compile"; exit 1; }; \
	  if ./test_echo_fi > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$d still passed test_echo"; rm -f test_echo_fi; exit 1; fi; \
	  echo "  ok: $$d FAILS test_echo"; \
	done; rm -f test_echo_fi
	@echo "── Reed-Solomon erasure coding vs reedsolo (#146) ──" && ./test_fec && $(MAKE) --no-print-directory test_fec_faultinject
	@echo "── in-band MI/session ──"  && ./test_mi
	@echo "── MI v2 codec (Build A) ──" && ./test_mi_v2
	@echo "── voice v3 e2e (#133 advancing-IV) ──" && ./test_voice_v3_e2e
	@echo "── voice v3 2-of-2 fault-inject ──"      && $(MAKE) --no-print-directory test_voice_v3_e2e_faultinject
	@echo "── voice v3 PI-anchor fault-inject (#191) ──" && $(MAKE) --no-print-directory test_voice_v3_pianchor_faultinject
	@echo "── v3 synthetic fixtures are what their damage profiles give ──" && $(MAKE) --no-print-directory v3fixturecheck v3fixturecheck_faultinject
	@echo "── v3 PI anchor on captured heads (#191) ──" && ./test_v3_pianchor
	@echo "── v3 PI anchor captured-head fault-inject ──" && $(MAKE) --no-print-directory test_v3_pianchor_faultinject
	@echo "── v3 PI anchor partial-alignment rival fault-inject (#195) ──" && $(MAKE) --no-print-directory test_v3_pianchor_rival_faultinject
	@echo "── v3 head hold-then-decrypt fault-inject (#207) ──" && $(MAKE) --no-print-directory test_v3_pianchor_hold_faultinject
	@echo "── v3 PI-lost head held to the blind lock fault-inject (#336 K-LE4) ──" && $(MAKE) --no-print-directory test_v3_pianchor_kle4_faultinject
	@echo "── v3 multi-candidate (captured damage) ──" && ./test_v3_multicand
	@echo "── v3 multi-candidate fault-inject ──"   && $(MAKE) --no-print-directory test_v3_multicand_faultinject
	@echo "── v3 re-acquire new-over (#181) ──" && ./test_v3_reacq
	@echo "── v3 re-acquire fault-inject ──"    && $(MAKE) --no-print-directory test_v3_reacq_faultinject
	@echo "── voice key v2 through the session: the talker ──" && ./test_voice_talker && $(MAKE) --no-print-directory test_voice_talker_faultinject
	@echo "── v3 time-rotating key: slot from PI key-ID (#179) ──" && ./test_voice_slot
	@echo "── v3 slot adoption fault-inject (#179) ──" && $(MAKE) --no-print-directory test_voice_slot_faultinject
	@echo "── #258 burst FH: shared clock + schedule + conceal ──" && ./test_burst_fh
	@echo "── #258 burst FH fault-inject (label / rendezvous / conceal) ──" && $(MAKE) --no-print-directory test_burst_fh_faultinject

# R-C3 fault injection: rebuild the #133 gate with the OLD tight span; it MUST fail (re-seat forever).
# The two constants share one #ifndef guard in voice_session.h, so overriding ACQ_SPAN needs REACQ_STALL too.


# The v3 receive fixtures (v3_pianchor_fixture*.h, v3_reacq_fixture.h, v3_multicand_fixture.h) are GENERATED: each is a real
# capture's damage (testdata/v3_*.damage) rebuilt by tools/gen_v3_fixtures.c under the published test seed in
# v3_fixture_seed.h. `make v3fixtures` rewrites them; v3fixturecheck proves the committed ones are exactly what the profiles
# give, and its fault injection (R-C3) proves the check fails on one changed header byte and on one moved profile record.
# The injection works in the fixed scratch directory v3fx_fi/ (gitignored), emptied and removed after each step.
V3FX_HDRS = v3_pianchor_fixture.h v3_pianchor_fixture2.h v3_pianchor_fixture3.h v3_reacq_fixture.h v3_multicand_fixture.h
tools/gen_v3_fixtures: $(CORE) $(VOICE) voice_session.h mi.h v3_fixture_seed.h tools/gen_v3_fixtures.c
	$(CC) $(CFLAGS) -I. $(CORE) $(VOICE) tools/gen_v3_fixtures.c -o $@
.PHONY: v3fixtures v3fixturecheck v3fixturecheck_faultinject
v3fixtures: tools/gen_v3_fixtures
	./tools/gen_v3_fixtures testdata .
v3fixturecheck: tools/gen_v3_fixtures
	@./tools/gen_v3_fixtures --check testdata . || { echo "  v3fixturecheck: regenerate with 'make v3fixtures', or fix the profile"; exit 1; }
v3fixturecheck_faultinject: tools/gen_v3_fixtures
	@mkdir -p v3fx_fi && rm -f v3fx_fi/* && cp $(V3FX_HDRS) v3fx_fi/ && sed -i '0,/{0x/s/{0x/{0X/' v3fx_fi/v3_reacq_fixture.h; \
	  if ./tools/gen_v3_fixtures --check testdata v3fx_fi > v3fx_fi/log; then echo "  FAULT-INJECT FAILED: a changed header byte passed v3fixturecheck"; exit 1; fi; \
	  if ! grep -q "v3_reacq_fixture.h .*DIFFERS" v3fx_fi/log; then echo "  FAULT-INJECT FAILED: failed, but not on the changed header:"; cat v3fx_fi/log; exit 1; fi; \
	  rm -f v3fx_fi/* && rmdir v3fx_fi && echo "  ok: one changed header byte FAILS v3fixturecheck"
	@mkdir -p v3fx_fi && rm -f v3fx_fi/* && cp testdata/v3_*.damage v3fx_fi/ \
	  && awk '!x && $$1=="V" {$$3=$$3+1; x=1} {print}' testdata/v3_pianchor2.damage > v3fx_fi/v3_pianchor2.damage; \
	  if ./tools/gen_v3_fixtures --check v3fx_fi . > v3fx_fi/log; then echo "  FAULT-INJECT FAILED: a moved profile record passed v3fixturecheck"; exit 1; fi; \
	  if ! grep -q "v3_pianchor_fixture2.h .*DIFFERS" v3fx_fi/log; then echo "  FAULT-INJECT FAILED: failed, but not on the changed profile:"; cat v3fx_fi/log; exit 1; fi; \
	  rm -f v3fx_fi/* && rmdir v3fx_fi && echo "  ok: one moved profile record FAILS v3fixturecheck"

test_v3_multicand: $(CORE) $(VOICE) voice_session.h mi.h v3_multicand_fixture.h v3_fixture_seed.h test_v3_multicand.c
	$(CC) $(CFLAGS) $(CORE) $(VOICE) test_v3_multicand.c -o $@

# R-C3 fault injection: rebuild with -DAESFH_V3_SINGLECAND (the OLD one-slot behaviour); the captured clobbered
# over MUST NOT lock — proving the multi-candidate RING is what recovers it.
.PHONY: test_v3_multicand_faultinject
test_v3_multicand_faultinject: $(CORE) $(VOICE) voice_session.h mi.h v3_multicand_fixture.h v3_fixture_seed.h test_v3_multicand.c
	@$(CC) $(CFLAGS) -DAESFH_V3_SINGLECAND $(CORE) $(VOICE) test_v3_multicand.c -o test_v3_multicand_single
	@if ./test_v3_multicand_single >/dev/null 2>&1; then \
		echo "  FAULT-INJECT FAILED: single candidate still locked — gate does not separate"; rm -f test_v3_multicand_single; exit 1; \
	else \
		echo "  ok: single candidate slot correctly fails to lock (the ring is load-bearing)"; rm -f test_v3_multicand_single; \
	fi

test_v3_reacq: $(CORE) $(VOICE) voice_session.h mi.h v3_reacq_fixture.h v3_fixture_seed.h test_v3_reacq.c
	$(CC) $(CFLAGS) $(CORE) $(VOICE) test_v3_reacq.c -o $@

# R-C3 fault injection: rebuild with -DAESFH_V3_NO_REACQ (removes the parallel re-acquire); the new over
# MUST NOT recover — proving the parallel re-acquire is what re-locks over4, not the boundary desync.
.PHONY: test_v3_reacq_faultinject
test_v3_reacq_faultinject: $(CORE) $(VOICE) voice_session.h mi.h v3_reacq_fixture.h v3_fixture_seed.h test_v3_reacq.c
	@$(CC) $(CFLAGS) -DAESFH_V3_NO_REACQ $(CORE) $(VOICE) test_v3_reacq.c -o test_v3_reacq_noreacq
	@if ./test_v3_reacq_noreacq >/dev/null 2>&1; then \
		echo "  FAULT-INJECT FAILED: new over still recovered without re-acquire — gate does not separate"; rm -f test_v3_reacq_noreacq; exit 1; \
	else \
		echo "  ok: without parallel re-acquire the new over stays free-wheeled (re-acquire is load-bearing)"; rm -f test_v3_reacq_noreacq; \
	fi
	@# ★ #33 (2026-11-19) the nibble guard's three mutants: no mute, a trip on one damaged burst, a guard that never clears
	@for d in '-DAESFH_V3_FAULT_NIB_NOGUARD' '-DAESFH_V3_NIB_MUTE=3u' '-DAESFH_V3_NIB_CLEAR=255u'; do \
		$(CC) $(CFLAGS) $$d $(CORE) $(VOICE) test_v3_reacq.c -o test_v3_reacq_nibmut || exit 1; \
		if ./test_v3_reacq_nibmut >/dev/null 2>&1; then echo "  FAULT-INJECT FAILED: $$d passed test_v3_reacq (#33 nibble guard)"; rm -f test_v3_reacq_nibmut; exit 1; fi; \
		rm -f test_v3_reacq_nibmut; echo "  ok: #33 mutant $$d FAILS test_v3_reacq"; \
	done

# R-C3 fault injection: rebuild with the OLD refuse-±9/±12 policy; the captured real stuck over MUST NOT recover.



test_golay24: golay24.c golay24.h test_golay24.c
	$(CC) $(CFLAGS) golay24.c test_golay24.c -o $@
.PHONY: test_golay24_faultinject
# R-C3 (#187): drop the overall-parity correction; ★ #61 (2026-11-24, the table gave way to error trapping) drop one of the
# two covering positions, or leave the trapped pattern un-rotated. Each time the exhaustive equality proof MUST fail, and
# fail in the EXHAUSTIVE check specifically (R-C5) — not merely somewhere.
test_golay24_faultinject: golay24.c golay24.h test_golay24.c
	@$(CC) $(CFLAGS) -DGOLAY24_FAULT_NOPARITY golay24.c test_golay24.c -o test_golay24_noparity
	@if ./test_golay24_noparity > test_golay24_noparity.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: no-parity decoder still passed — the proof does not guard"; rm -f test_golay24_noparity test_golay24_noparity.log; exit 1; \
	elif ! grep -q "FAIL exhaustive" test_golay24_noparity.log; then \
		echo "  FAULT-INJECT FAILED: failed, but not in the exhaustive check (wrong check):"; cat test_golay24_noparity.log; rm -f test_golay24_noparity test_golay24_noparity.log; exit 1; \
	else \
		echo "  ok: without the parity-bit correction the exhaustive equality proof fails (it guards the decoder)"; rm -f test_golay24_noparity test_golay24_noparity.log; \
	fi
	@$(CC) $(CFLAGS) -DGOLAY24_FAULT_NO_X17 golay24.c test_golay24.c -o test_golay24_nox17
	@if ./test_golay24_nox17 > test_golay24_nox17.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: a decoder without the second covering position still passed — the trap is unguarded"; rm -f test_golay24_nox17 test_golay24_nox17.log; exit 1; \
	elif ! grep -q "FAIL exhaustive" test_golay24_nox17.log; then \
		echo "  FAULT-INJECT FAILED: failed, but not in the exhaustive check (wrong check):"; cat test_golay24_nox17.log; rm -f test_golay24_nox17 test_golay24_nox17.log; exit 1; \
	else \
		echo "  ok: without the bit-17 covering test the exhaustive equality proof fails (it guards the trap)"; rm -f test_golay24_nox17 test_golay24_nox17.log; \
	fi
	@$(CC) $(CFLAGS) -DGOLAY24_FAULT_UNROT golay24.c test_golay24.c -o test_golay24_unrot
	@if ./test_golay24_unrot > test_golay24_unrot.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: a decoder that does not rotate the trapped pattern back still passed — the rotation is unguarded"; rm -f test_golay24_unrot test_golay24_unrot.log; exit 1; \
	elif ! grep -q "FAIL exhaustive" test_golay24_unrot.log; then \
		echo "  FAULT-INJECT FAILED: failed, but not in the exhaustive check (wrong check):"; cat test_golay24_unrot.log; rm -f test_golay24_unrot test_golay24_unrot.log; exit 1; \
	else \
		echo "  ok: leaving the trapped pattern un-rotated fails the exhaustive equality proof (it guards the rotation)"; rm -f test_golay24_unrot test_golay24_unrot.log; \
	fi
test_prims: $(CORE) test_prims.c
	$(CC) $(CFLAGS) sha256.c aes256.c test_prims.c -o $@
# FH channel agreement vs inter-radio RTC skew and tick latency (#77 follow-on). Host-only, uses the
# SAME aesfh_hop_index that compiles into the monitor. Prove it: break EXPERIMENT 4's derived rule
# and it must report SELFTEST FAILED.
# The 12-bit SFC wraps at 4096 superframes (1474.6 s) and the session key is fixed for the over, so
# the keystream REPEATS. Demonstrates it (c1^c2 == p1^p2); check_keydown_caps.py enforces the margin.
# What AESFH voice does and does NOT guarantee about freshness. Exists because the entry document
# claimed a per-frame CMAC that voice_session.c never calls. Keeps the threat model executable.
# What SFC_ADJACENT costs in seconds, session survival vs burst loss, and the non-modular wrap.
test_rx_resync: $(CORE) golay24.c mi.c test_rx_resync.c
	$(CC) $(CFLAGS) $(CORE) golay24.c mi.c test_rx_resync.c -o $@
test_replay: $(CORE) golay24.c mi.c test_replay.c
	$(CC) $(CFLAGS) $(CORE) golay24.c mi.c test_replay.c -o $@
# ★ #337 K3 the KDF primitives leave no PRK in dead stack; -DKDF_FAULT_NO_WIPE must be FOUND by the same scan
WIPE_SRC = $(CORE) spake2.c ed25519.c sha512.c curve25519.c kex.c control.c pqpair.c test_wipe.c
test_wipe: $(WIPE_SRC)
	$(CC) $(CFLAGS) -Wno-uninitialized -Wno-maybe-uninitialized $(WIPE_SRC) -o $@
test_wipe_faultinject:
	@$(CC) $(CFLAGS) -Wno-uninitialized -Wno-maybe-uninitialized -DKDF_FAULT_NO_WIPE $(WIPE_SRC) -o /tmp/aesfh_wipe_mut
	@if /tmp/aesfh_wipe_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: an unwiped PRK passed test_wipe (the scan sees nothing)"; exit 1; \
	 else echo "  fault-inject OK: an unwiped PRK is found in dead stack"; fi
	@$(CC) $(CFLAGS) -Wno-uninitialized -Wno-maybe-uninitialized -DSHA_FAULT_NO_WIPE $(WIPE_SRC) -o /tmp/aesfh_wipe_mut2
	@if /tmp/aesfh_wipe_mut2 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: an unwiped SHA-256 schedule passed test_wipe (#337 K2-1)"; exit 1; \
	 else echo "  fault-inject OK: an unwiped SHA-256 schedule (the last HMAC inner hash) is found in dead stack"; fi
	@$(CC) $(CFLAGS) -Wno-uninitialized -Wno-maybe-uninitialized -DSPAKE2_FAULT_NO_WIPE $(WIPE_SRC) -o /tmp/aesfh_wipe_mut3
	@if /tmp/aesfh_wipe_mut3 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: an unwiped SPAKE2 refusal passed test_wipe (#337 K2-2)"; exit 1; \
	 else echo "  fault-inject OK: an unwiped SPAKE2 refusal (w*N) is found in dead stack"; fi
	@$(CC) $(CFLAGS) -Wno-uninitialized -Wno-maybe-uninitialized -DKEX_FAULT_NO_WIPE $(WIPE_SRC) -o /tmp/aesfh_wipe_mut4
	@if /tmp/aesfh_wipe_mut4 > /tmp/aesfh_wipe_mut4.log 2>&1; then echo "  FAULT-INJECT FAILED: an unwiped group-unwrap schedule passed test_wipe (#337 K3-3)"; exit 1; \
	 elif ! grep -q "group unwrap: opens; .*FOUND" /tmp/aesfh_wipe_mut4.log || ! grep -q "join unwrap: opens; .*FOUND" /tmp/aesfh_wipe_mut4.log; then \
	   echo "  FAULT-INJECT FAILED: failed, but not in both the group- and the join-unwrap checks:"; cat /tmp/aesfh_wipe_mut4.log; exit 1; \
	 else echo "  fault-inject OK: an unwiped group-unwrap AES schedule and an unwiped join-unwrap plaintext are each found in dead stack"; fi
	@$(CC) $(CFLAGS) -Wno-uninitialized -Wno-maybe-uninitialized -DCTRL_FAULT_NO_WIPE $(WIPE_SRC) -o /tmp/aesfh_wipe_mut5
	@if /tmp/aesfh_wipe_mut5 > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: unwiped control subkeys passed test_wipe (#337 K4-2)"; exit 1; \
	 else echo "  fault-inject OK: unwiped control subkeys (CTRL_WIPE) are found in dead stack"; fi
	@$(CC) $(CFLAGS) -Wno-uninitialized -Wno-maybe-uninitialized -DPQPAIR_FAULT_NO_WIPE $(WIPE_SRC) -o /tmp/aesfh_wipe_mut6 \
	  || { echo "  FAULT-INJECT BROKEN: PQPAIR_FAULT_NO_WIPE does not compile"; exit 1; }
	@if /tmp/aesfh_wipe_mut6 > /tmp/aesfh_wipe_mut6.log 2>&1; then echo "  FAULT-INJECT FAILED: an unwiped hybrid-root ikm passed test_wipe (#129)"; exit 1; \
	 elif ! grep -q "hybrid pairing root: .*FOUND" /tmp/aesfh_wipe_mut6.log; then \
	   echo "  FAULT-INJECT FAILED: failed, but not in the hybrid-root check:"; cat /tmp/aesfh_wipe_mut6.log; exit 1; \
	 else echo "  fault-inject OK: an unwiped hybrid-root ikm (the ML-KEM secret) is found in dead stack"; fi
test_sfc_wrap: $(CORE) $(VOICE) test_sfc_wrap.c voice_session.h
	$(CC) $(CFLAGS) $(CORE) $(VOICE) test_sfc_wrap.c -o $@
# ★ #337 K2 R-C3: without the stop the low-12 IV carry reaches the next over's IV_0 — test_sfc_wrap must FAIL
test_sfc_wrap_faultinject:
	@$(CC) $(CFLAGS) -DAESFH_V3_FAULT_IV_CARRY $(CORE) $(VOICE) test_sfc_wrap.c -o /tmp/aesfh_sfcwrap_mut
	@if /tmp/aesfh_sfcwrap_mut > /dev/null 2>&1; then echo "  FAULT-INJECT FAILED: the IV carry passed test_sfc_wrap"; exit 1; \
	 else echo "  fault-inject OK: the IV carry into the next over is caught"; fi

# ADR #133 Phase-0: the advancing-IV keystream-reuse proof (uses only derive.c primitives).
test_iv_reuse: $(CORE) derive.h test_iv_reuse.c
	$(CC) $(CFLAGS) $(CORE) test_iv_reuse.c -o $@

# R-C3 fault injection, TWO independent guards, each MUST be detected and fail the KAT:
#   (1) AESFH_IV_SPAN=512  -> span < max superframes/over -> per-over ranges overlap (intra-radio reuse).
#   (2) AESFH_IV_NOROLE    -> drop the role bit -> the two radios share IV_0 at the same over (inter-radio reuse).
.PHONY: test_iv_reuse_faultinject
test_iv_reuse_faultinject: $(CORE) derive.h test_iv_reuse.c
	@$(CC) $(CFLAGS) -DAESFH_IV_SPAN=512u $(CORE) test_iv_reuse.c -o test_iv_reuse_span512
	@if ./test_iv_reuse_span512 >/dev/null 2>&1; then \
		echo "  FAULT-INJECT FAILED: IV_SPAN=512 still passed — reuse KAT does not separate"; rm -f test_iv_reuse_span512; exit 1; \
	else \
		echo "  ok: IV_SPAN<MAX_SF correctly detected as intra-radio keystream reuse (span 4096 is load-bearing)"; rm -f test_iv_reuse_span512; \
	fi
	@$(CC) $(CFLAGS) -DAESFH_IV_NOROLE $(CORE) test_iv_reuse.c -o test_iv_reuse_norole
	@if ./test_iv_reuse_norole >/dev/null 2>&1; then \
		echo "  FAULT-INJECT FAILED: NOROLE still passed — the two radios would share keystream"; rm -f test_iv_reuse_norole; exit 1; \
	else \
		echo "  ok: dropping the role bit correctly detected as two-radio keystream reuse (role partition is load-bearing)"; rm -f test_iv_reuse_norole; \
	fi

# ADR #133 Phase-0: the v3 word codec (32-bit IV + CRC4 into the Golay bearer) + advance + 2-of-2 lock.
test_iv_advance: golay24.c mi.c mi.h test_iv_advance.c
	$(CC) $(CFLAGS) golay24.c mi.c test_iv_advance.c -o $@

# R-C3 fault injection: strip the CRC (AESFH_IV_NOCRC) -> Golay mis-corrections pass -> the single-window
# false-accept rate spikes (~1% -> ~19%) past the KAT's bound. It MUST fail.
.PHONY: test_iv_advance_faultinject
test_iv_advance_faultinject: golay24.c mi.c mi.h test_iv_advance.c
	@$(CC) $(CFLAGS) -DAESFH_IV_NOCRC golay24.c mi.c test_iv_advance.c -o test_iv_advance_nocrc
	@if ./test_iv_advance_nocrc >/dev/null 2>&1; then \
		echo "  FAULT-INJECT FAILED: no-CRC build still passed — CRC not filtering mis-corrections"; rm -f test_iv_advance_nocrc; exit 1; \
	else \
		echo "  ok: no-CRC false-accept spikes past bound (the CRC4 is load-bearing)"; rm -f test_iv_advance_nocrc; \
	fi
# #258 burst FH: the v3-derived burst clock both radios share, the hop schedule, the at-risk concealment check.
test_burst_fh: $(CORE) $(VOICE) voice_session.h mi.h derive.h test_burst_fh.c
	$(CC) $(CFLAGS) $(CORE) $(VOICE) test_burst_fh.c -o $@

# R-C3 fault injection, three ways — each MUST fail: (1) the burst PRF under the SLOW-FH label (golden + domain
# separation), (2) a rendezvous off-by-one (RV_LEN=3) and the old 2-superframe rendezvous (RV_LEN=2: no rejoin, #462),
# (3) a concealment that marks without checking the nibble.
.PHONY: test_burst_fh_faultinject
test_burst_fh_faultinject: $(CORE) $(VOICE) voice_session.h mi.h derive.h test_burst_fh.c
	@for d in '-DLBL_BFH="AESFH/hop/v1"' '-DAESFH_BFH_RV_LEN=3u' '-DAESFH_BFH_RV_LEN=2u' '-DAESFH_CONCEAL_NOCHECK' '-DAESFH_SKIP_NOOP' '-DAESFH_CONCEAL_ONE_SLOT' '-DAESFH_V3_NIB_TRUST_ALL' '-DAESFH_V3_NIB_TRUST_NONE' '-DAESFH_V3_FAULT_EXPECT_IGNORED' '-DAESFH_V3_FAULT_EXPECT_TRUSTS_ANY'; do \
		$(CC) $(CFLAGS) "$$d" $(CORE) $(VOICE) test_burst_fh.c -o test_burst_fh_fi || { echo "  FAULT-INJECT BROKEN: $$d does not compile (#38 G1)"; exit 1; }; \
		if ./test_burst_fh_fi >/dev/null 2>&1; then \
			echo "  FAULT-INJECT FAILED: $$d still passed — that check is not load-bearing"; rm -f test_burst_fh_fi; exit 1; \
		else echo "  ok: $$d correctly fails"; fi; \
	done; rm -f test_burst_fh_fi
test_hop_skew: $(CORE) test_hop_skew.c
	$(CC) $(CFLAGS) $(CORE) test_hop_skew.c -o $@
test_kdf: $(CORE) test_kdf.c
	$(CC) $(CFLAGS) $(CORE) test_kdf.c -o $@
# The voice key v2 (derive.c aesfh_session_init_v2): pinned vectors, two senders on one IV, v1 != v2. R-C3: with the
# sender left out of the info (KDF2_FAULT_NO_SENDER) two senders on one IV share keystream, so test_kdf_v2 must FAIL,
# and in the two-senders check specifically (R-C5).
# The hybrid pairing root (pqpair.c, #129). R-C3: with the ML-KEM secret left out (PQPAIR_FAULT_NO_SS) the SPAKE2 key
# alone decides the root, and with the ML-KEM messages left out of the salt (PQPAIR_FAULT_NO_TRANSCRIPT) a substituted
# ek gives the same root: test_pqpair must FAIL each, in its own check (R-C5).
PQPAIR_SRC = $(CORE) pqpair.c test_pqpair.c
test_pqpair: $(PQPAIR_SRC) pqpair.h
	$(CC) $(CFLAGS) $(PQPAIR_SRC) -o $@
.PHONY: test_pqpair_faultinject
test_pqpair_faultinject: $(PQPAIR_SRC) pqpair.h
	@for mt in NO_SS:ss NO_TRANSCRIPT:transcript; do m=$${mt%%:*}; g=$${mt#*:}; \
	  $(CC) $(CFLAGS) -DPQPAIR_FAULT_$$m $(PQPAIR_SRC) -o test_pqpair_fi || { echo "  FAULT-INJECT BROKEN: PQPAIR_FAULT_$$m does not compile"; exit 1; }; \
	  if ./test_pqpair_fi > test_pqpair_fi.log 2>&1; then echo "  FAULT-INJECT FAILED: PQPAIR_FAULT_$$m passed test_pqpair"; rm -f test_pqpair_fi test_pqpair_fi.log; exit 1; fi; \
	  if ! grep -q "FAIL  $$g:" test_pqpair_fi.log; then echo "  FAULT-INJECT FAILED: PQPAIR_FAULT_$$m failed, but not in its '$$g' check:"; grep FAIL test_pqpair_fi.log; rm -f test_pqpair_fi test_pqpair_fi.log; exit 1; fi; \
	  echo "  ok: PQPAIR_FAULT_$$m FAILS test_pqpair in its '$$g' check"; done; rm -f test_pqpair_fi test_pqpair_fi.log
test_kdf_v2: $(CORE) derive.h test_kdf_v2.c
	$(CC) $(CFLAGS) $(CORE) test_kdf_v2.c -o $@
.PHONY: test_kdf_v2_faultinject
test_kdf_v2_faultinject: $(CORE) derive.h test_kdf_v2.c
	@$(CC) $(CFLAGS) -DKDF2_FAULT_NO_SENDER $(CORE) test_kdf_v2.c -o test_kdf_v2_fi || { echo "  FAULT-INJECT BROKEN: KDF2_FAULT_NO_SENDER does not compile"; exit 1; }; \
	  if ./test_kdf_v2_fi > test_kdf_v2_fi.log 2>&1; then echo "  FAULT-INJECT FAILED: a v2 key without the sender passed test_kdf_v2"; rm -f test_kdf_v2_fi test_kdf_v2_fi.log; exit 1; fi; \
	  if ! grep -q "FAIL  sender: no keystream block" test_kdf_v2_fi.log; then echo "  FAULT-INJECT FAILED: failed, but not in the two-senders check:"; grep FAIL test_kdf_v2_fi.log; rm -f test_kdf_v2_fi test_kdf_v2_fi.log; exit 1; fi; \
	  rm -f test_kdf_v2_fi test_kdf_v2_fi.log; echo "  ok: KDF2_FAULT_NO_SENDER FAILS test_kdf_v2 (two senders on one IV share keystream)"
test_curve: curve25519.c test_curve.c
	$(CC) $(CFLAGS) curve25519.c test_curve.c -o $@
test_ed25519: $(ASYM) test_ed25519.c
	$(CC) $(CFLAGS) $(ASYM) test_ed25519.c -o $@
demo: $(CORE) demo.c
	$(CC) $(CFLAGS) $(CORE) demo.c -o $@
demo_kex: $(KEX) demo_kex.c
	$(CC) $(CFLAGS) $(KEX) demo_kex.c -o $@
# The SIV wrap with associated data (kex.c): the group wrap's pinned bytes, the join handover's vector, and what the
# join is bound to. R-C3: with the AD left out of the tag (KEX_FAULT_AD_UNBOUND) a wrap opens for another joiner, so
# test_siv must FAIL, and in the joiner-ID check specifically (R-C5).
SIV_SRC = $(KEX) $(ASYM) spake2.c test_siv.c
test_siv: $(SIV_SRC) kex.h spake2.h
	$(CC) $(CFLAGS) $(SIV_SRC) -o $@
.PHONY: test_siv_faultinject
test_siv_faultinject: $(SIV_SRC) kex.h spake2.h
	@$(CC) $(CFLAGS) -DKEX_FAULT_AD_UNBOUND $(SIV_SRC) -o test_siv_fi || { echo "  FAULT-INJECT BROKEN: KEX_FAULT_AD_UNBOUND does not compile"; exit 1; }; \
	  if ./test_siv_fi > test_siv_fi.log 2>&1; then echo "  FAULT-INJECT FAILED: a tag without the AD passed test_siv"; rm -f test_siv_fi test_siv_fi.log; exit 1; fi; \
	  if ! grep -q "FAIL  another joiner's DMR ID" test_siv_fi.log; then echo "  FAULT-INJECT FAILED: failed, but not in the joiner-ID check:"; cat test_siv_fi.log; rm -f test_siv_fi test_siv_fi.log; exit 1; fi; \
	  rm -f test_siv_fi test_siv_fi.log; echo "  ok: KEX_FAULT_AD_UNBOUND FAILS test_siv (a wrap opens for another joiner)"
	@# join v2 (#129): with the ML-KEM secret left out of the KEK, K_pake alone opens the wrap — the 'ss:' check must FAIL
	@$(CC) $(CFLAGS) -DKEX_FAULT_JOIN2_NO_SS $(SIV_SRC) -o test_siv_fi || { echo "  FAULT-INJECT BROKEN: KEX_FAULT_JOIN2_NO_SS does not compile"; exit 1; }; \
	  if ./test_siv_fi > test_siv_fi.log 2>&1; then echo "  FAULT-INJECT FAILED: a v2 KEK without the ML-KEM secret passed test_siv"; rm -f test_siv_fi test_siv_fi.log; exit 1; fi; \
	  if ! grep -q "FAIL  ss: a different ML-KEM secret" test_siv_fi.log; then echo "  FAULT-INJECT FAILED: failed, but not in the ss check:"; cat test_siv_fi.log; rm -f test_siv_fi test_siv_fi.log; exit 1; fi; \
	  rm -f test_siv_fi test_siv_fi.log; echo "  ok: KEX_FAULT_JOIN2_NO_SS FAILS test_siv (K_pake alone opens a v2 join)"
demo_spake2: $(CORE) $(ASYM) curve25519.c spake2.c demo_spake2.c
	$(CC) $(CFLAGS) $(CORE) $(ASYM) curve25519.c spake2.c demo_spake2.c -o $@
demo_voice: $(CORE) demo_voice.c
	$(CC) $(CFLAGS) $(CORE) demo_voice.c -o $@
test_ambe49: $(CORE) test_ambe49.c
	$(CC) $(CFLAGS) $(CORE) test_ambe49.c -o $@
test_ambe_fec: golay24.c ambe_fec.c test_ambe_fec.c
	$(CC) $(CFLAGS) golay24.c ambe_fec.c test_ambe_fec.c -o $@

# The full acceptance: re-encode all 288 frames of a stock radio's own encrypted transmission,
# captured off the air, and require every one back bit-exact. The 12 vectors compiled into the
# unit test are a sample of these; this is the whole corpus.
corpus: test_ambe_fec
	./test_ambe_fec ../tools/ORACLE_stock_info_2026-08-07.hex ../tools/raw_ORACLE_stock_2026-08-07.hex
test_identity: $(KEX) $(ASYM) identity.c test_identity.c
	$(CC) $(CFLAGS) $(KEX) $(ASYM) identity.c test_identity.c -o $@

test_interop: $(CORE) $(ASYM) curve25519.c spake2.c kex.c test_interop.c
	$(CC) $(CFLAGS) $(CORE) $(ASYM) curve25519.c spake2.c kex.c test_interop.c -o $@
test_control: $(CORE) control.c test_control.c
	$(CC) $(CFLAGS) $(CORE) control.c test_control.c -o $@
	@for m in 1 2 3; do $(CC) $(CFLAGS) -DAESFH_PC_MUTANT=$$m $(CORE) control.c test_control.c -o test_control_mut || { echo "  FAULT-INJECT BROKEN: $$m does not compile (#38 G1)"; exit 1; }; \
	  if ./test_control_mut >/dev/null 2>&1; then echo "  FAULT-INJECT FAILED: power-law mutant $$m passed test_control"; rm -f test_control_mut test_control; exit 1; fi; done; \
	  rm -f test_control_mut; echo "  ok: power-law mutants 1 (old +2 on error) 2 (down on one sample) 3 (no last-known-good) all FAIL test_control"
	@for f in NONE_UNCONFIRMED:confirm NONE_UNBOUNDED:bounded NO_SEEK_DOWN:seekdown; do m=$${f%%:*}; t=$${f##*:}; \
	  $(CC) $(CFLAGS) -DAESFH_PC_FAULT_$$m $(CORE) control.c test_control.c -o test_control_mut || { echo "  FAULT-INJECT BROKEN: $$m does not compile (#38 G1)"; exit 1; }; \
	  if ./test_control_mut > test_control_mut.log 2>&1; then echo "  FAULT-INJECT FAILED: #461 AESFH_PC_FAULT_$$m passed test_control"; rm -f test_control_mut test_control_mut.log test_control; exit 1; fi; \
	  if ! grep -q "FAIL\] power#461 $$t" test_control_mut.log; then echo "  FAULT-INJECT FAILED: #461 AESFH_PC_FAULT_$$m failed, but not in its own check (power#461 $$t):"; grep FAIL test_control_mut.log; rm -f test_control_mut test_control_mut.log test_control; exit 1; fi; \
	done; rm -f test_control_mut test_control_mut.log; echo "  ok: #461 mutants (unconfirmed no-reply, unbounded no-reply, no seek-down) each FAIL test_control in their own check"
	@for m in AESFH_PB_FAULT_PRESENT_ONLY AESFH_PB_FAULT_NO_BOUND; do \
	  $(CC) $(CFLAGS) -D$$m $(CORE) control.c test_control.c -o test_control_mut || { echo "  FAULT-INJECT BROKEN: $$m does not compile"; exit 1; }; \
	  if ./test_control_mut >/dev/null 2>&1; then echo "  FAULT-INJECT FAILED: #116 $$m passed test_control"; rm -f test_control_mut test_control; exit 1; fi; \
	done; rm -f test_control_mut; echo "  ok: #116 mutants (the stored hour never used, heard once = expected for ever) each FAIL test_control"
	@$(CC) $(CFLAGS) -DCFG_FAULT_LONG_BLOB $(CORE) control.c test_control.c -o test_control_mut || { echo "  FAULT-INJECT BROKEN: CFG_FAULT_LONG_BLOB does not compile (#38 G1)"; exit 1; }; \
	  if ./test_control_mut >/dev/null 2>&1; then echo "  FAULT-INJECT FAILED: #337 K4 an over-long config blob passed test_control"; rm -f test_control_mut test_control; exit 1; fi; \
	  rm -f test_control_mut; echo "  ok: #337 K4 an over-long config blob judged on its digest FAILS test_control"
# ★ #301 a validly-MACed LEN above MAXPL must be refused before the copy; the mutant drops that check and must FAIL
test_ctrl_bounds: $(CORE) control.c test_ctrl_bounds.c
	$(CC) $(CFLAGS) $(CORE) test_ctrl_bounds.c -o $@
	@sed 's/if (plen > AESFH_CTRL_MAXPL) return 0;/(void)0;/' control.c > _ctrl_mut.c && grep -q '(void)0;' _ctrl_mut.c && \
	  sed 's/#include "control.c"/#include "_ctrl_mut.c"/' test_ctrl_bounds.c > _ctrl_mut_t.c && \
	  $(CC) $(CFLAGS) -Wno-array-bounds -Wno-stringop-overflow $(CORE) _ctrl_mut_t.c -o test_ctrl_bounds_mut 2>/dev/null || { echo "  FAULT-INJECT BROKEN: the plen-bound mutant does not compile (#38 G1)"; exit 1; }; \
	  if ./test_ctrl_bounds_mut >/dev/null 2>&1; then echo "  FAULT-INJECT FAILED: the plen bound removed and test_ctrl_bounds still passes"; rm -f _ctrl_mut*.c test_ctrl_bounds_mut test_ctrl_bounds; exit 1; fi; \
	  rm -f _ctrl_mut*.c test_ctrl_bounds_mut; echo "  ok: plen-bound mutant FAILS test_ctrl_bounds"

# The control plane's per-sender replay window (replay_window.c). R-C3: each mutant must FAIL test_replay_window in its
# own check (R-C5) — a plain high-water ("window:"), a full table that evicts a current-key sender ("full:"), a duplicate
# processed a second time ("dup:").
test_replay_window: replay_window.c replay_window.h test_replay_window.c
	$(CC) $(CFLAGS) replay_window.c test_replay_window.c -o $@
.PHONY: test_replay_window_faultinject
test_replay_window_faultinject: replay_window.c replay_window.h test_replay_window.c
	@for m in AESFH_RW_FAULT_NO_WINDOW:window AESFH_RW_FAULT_EVICT:full AESFH_RW_FAULT_DUP_NEW:dup; do d=$${m%%:*}; c=$${m##*:}; \
	  $(CC) $(CFLAGS) -D$$d replay_window.c test_replay_window.c -o test_replay_window_fi || { echo "  FAULT-INJECT BROKEN: $$d does not compile"; exit 1; }; \
	  if ./test_replay_window_fi > test_replay_window_fi.log 2>&1; then echo "  FAULT-INJECT FAILED: $$d still passed test_replay_window"; rm -f test_replay_window_fi test_replay_window_fi.log; exit 1; fi; \
	  if ! grep -q "FAIL  $$c:" test_replay_window_fi.log; then echo "  FAULT-INJECT FAILED: $$d failed, but not in a '$$c:' check:"; grep FAIL test_replay_window_fi.log; rm -f test_replay_window_fi test_replay_window_fi.log; exit 1; fi; \
	  echo "  ok: $$d FAILS test_replay_window in a '$$c:' check"; \
	done; rm -f test_replay_window_fi test_replay_window_fi.log
# The net's member registry (registry.c). R-C3: each mutant must FAIL test_registry in its own check (R-C5) — a DMR
# ID admitted twice, a low-16 clash admitted, reserved IDs admitted, a merge that resolves conflicts silently, a merge
# that takes next from the other registry (an index handed out twice), a deserialiser that accepts non-canonical blobs.
test_registry: registry.c registry.h test_registry.c
	$(CC) $(CFLAGS) registry.c test_registry.c -o $@
.PHONY: test_registry_faultinject
test_registry_faultinject: registry.c registry.h test_registry.c
	@for m in AESFH_REG_FAULT_DUP_OK:dup AESFH_REG_FAULT_LOW16_OK:low16 AESFH_REG_FAULT_RESERVED_OK:reserved \
	         AESFH_REG_FAULT_MERGE_SILENT:merge AESFH_REG_FAULT_NEXT_FROM_SRC:grow AESFH_REG_FAULT_DESER_LAX:deser; do d=$${m%%:*}; c=$${m##*:}; \
	  $(CC) $(CFLAGS) -D$$d registry.c test_registry.c -o test_registry_fi || { echo "  FAULT-INJECT BROKEN: $$d does not compile"; exit 1; }; \
	  if ./test_registry_fi > test_registry_fi.log 2>&1; then echo "  FAULT-INJECT FAILED: $$d still passed test_registry"; rm -f test_registry_fi test_registry_fi.log; exit 1; fi; \
	  if ! grep -q "FAIL  $$c:" test_registry_fi.log; then echo "  FAULT-INJECT FAILED: $$d failed, but not in a '$$c:' check:"; grep FAIL test_registry_fi.log; rm -f test_registry_fi test_registry_fi.log; exit 1; fi; \
	  echo "  ok: $$d FAILS test_registry in a '$$c:' check"; \
	done; rm -f test_registry_fi test_registry_fi.log
test_timesync: $(CORE) control.c test_timesync.c
	$(CC) $(CFLAGS) $(CORE) control.c test_timesync.c -o $@

# ★ #454 R-C3: a time-sync ask/reply may carry the operator's name + DMR ID; then it must be ENCRYPTED (and only then), and
# its tail must be parsed. Each mutant must FAIL test_timesync IN ITS OWN CHECK (a failure elsewhere means the gate is not the one firing).
.PHONY: test_timesync_faultinject
test_timesync_faultinject: $(CORE) control.c control.h test_timesync.c
	@for m in "AESFH_TS_FAULT_PLAIN:the name never appears in the wire bytes" \
	          "AESFH_TS_FAULT_TAIL_IGNORED:an ASK carries the asker's DMR ID and name" \
	          "AESFH_TS_FAULT_ENC_ANY:a tail sent PLAIN, or an ENCRYPTED message with no tail"; do \
	  d=$${m%%:*}; c=$${m#*:}; \
	  $(CC) $(CFLAGS) -D$$d $(CORE) control.c test_timesync.c -o test_timesync_fi 2>/dev/null || { echo "  FAULT-INJECT: $$d did not build"; exit 1; }; \
	  if ./test_timesync_fi > test_timesync_fi.log 2>&1; then echo "  FAULT-INJECT FAILED: $$d still passed test_timesync"; rm -f test_timesync_fi test_timesync_fi.log; exit 1; fi; \
	  if ! grep -F "FAIL" test_timesync_fi.log | grep -qF "$$c"; then echo "  FAULT-INJECT FAILED: $$d failed, but not in '$$c':"; grep FAIL test_timesync_fi.log; rm -f test_timesync_fi test_timesync_fi.log; exit 1; fi; \
	  echo "  ok: $$d FAILS test_timesync in '$$c'"; \
	done; rm -f test_timesync_fi test_timesync_fi.log
test_ping: $(CORE) control.c control.h test_ping.c
	$(CC) $(CFLAGS) $(CORE) control.c test_ping.c -o $@
# R-C3: the sender's pseudonym is checked for its header's index, not searched for over the index space. The search
# (-DAESFH_PS_FAULT_SCAN) must fail test_ping on the binding and on the cost. Phony, so it runs every time it is asked
# for (the firmware's cryptofwtests asks for it), not only when test_ping is rebuilt.
.PHONY: test_ping_faultinject
test_ping_faultinject: $(CORE) control.c control.h test_ping.c
	@$(CC) $(CFLAGS) -DAESFH_PS_FAULT_SCAN $(CORE) control.c test_ping.c -o test_ping_fi || { echo "  FAULT-INJECT BROKEN: AESFH_PS_FAULT_SCAN does not compile"; exit 1; }; \
	  ./test_ping_fi > test_ping_fi.log 2>&1; \
	  if ! grep -q "FAIL  ★ a pseudonym that is not the header index's" test_ping_fi.log || ! grep -q "FAIL  ★ resolving a sender costs" test_ping_fi.log; then \
	    echo "  FAULT-INJECT FAILED: the pseudonym search passed test_ping's binding or cost check"; rm -f test_ping_fi test_ping_fi.log; exit 1; fi; \
	  rm -f test_ping_fi test_ping_fi.log; echo "  ok: AESFH_PS_FAULT_SCAN (the index space searched) FAILS test_ping on the binding and the cost"
test_echo: $(CORE) control.c control.h test_echo.c
	$(CC) $(CFLAGS) $(CORE) control.c test_echo.c -o $@
# NOTE the header prerequisites: acquisition tuning lives in voice_session.h/mi.h, so
# without these a header-only edit leaves make running a STALE binary (that once made
# the lossy KAT read FAIL against a source tree that actually passes — 2026-08-12).
test_mi: $(CORE) $(MI) mi.h test_mi.c
	$(CC) $(CFLAGS) $(CORE) $(MI) test_mi.c -o $@
test_mi_v2: golay24.c mi.c mi.h test_mi_v2.c
	$(CC) $(CFLAGS) golay24.c mi.c test_mi_v2.c -o $@
test_voice_slot: $(CORE) $(VOICE) voice_session.h mi.h test_voice_slot.c
	$(CC) $(CFLAGS) $(CORE) $(VOICE) test_voice_slot.c -o $@
.PHONY: test_voice_slot_faultinject
# R-C3: with set_tx_slot a no-op the receiver keys from its own clock, so the skewed-clock cases must FAIL.
test_voice_slot_faultinject: $(CORE) $(VOICE) voice_session.h mi.h test_voice_slot.c
	@$(CC) $(CFLAGS) -DAESFH_V3_NO_TX_SLOT $(CORE) $(VOICE) test_voice_slot.c -o test_voice_slot_noadopt
	@if ./test_voice_slot_noadopt > test_voice_slot_noadopt.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: no-adopt build still passed — the slot test does not guard"; rm -f test_voice_slot_noadopt test_voice_slot_noadopt.log; exit 1; \
	elif ! grep -q "FAIL adopt@start" test_voice_slot_noadopt.log; then \
		echo "  FAULT-INJECT FAILED: failed, but not in the adoption check:"; cat test_voice_slot_noadopt.log; rm -f test_voice_slot_noadopt test_voice_slot_noadopt.log; exit 1; \
	else \
		echo "  ok: without slot adoption a skewed receiver decrypts garbage (adoption is load-bearing)"; rm -f test_voice_slot_noadopt test_voice_slot_noadopt.log; \
	fi
# The voice session keyed for its sender (voice_session.c, the talker): pinned keystream, two senders on one IV, an
# unknown talker releases nothing, a late talker releases what waited, a talker change mid-arm. R-C3: each fault below
# must FAIL it, in the check that guards it (R-C5): fault:check-prefix.
TALKER_FAULTS = KDF2_FAULT_NO_SENDER:sender AESFH_V3_FAULT_TALKER_GUESSED:unknown AESFH_V3_FAULT_TALKER_LATE_MUTED:late \
                AESFH_V3_FAULT_TALKER_KEPT:change AESFH_V3_FAULT_TALKER_KEEPS_KEY:change AESFH_V3_FAULT_TALKER_NO_VOID:change
test_voice_talker: $(CORE) $(VOICE) voice_session.h mi.h derive.h test_voice_talker.c
	$(CC) $(CFLAGS) $(CORE) $(VOICE) test_voice_talker.c -o $@
.PHONY: test_voice_talker_faultinject
test_voice_talker_faultinject: $(CORE) $(VOICE) voice_session.h mi.h derive.h test_voice_talker.c
	@for f in $(TALKER_FAULTS); do d=$${f%%:*}; want=$${f#*:}; \
	  $(CC) $(CFLAGS) -D$$d $(CORE) $(VOICE) test_voice_talker.c -o test_voice_talker_fi || { echo "  FAULT-INJECT BROKEN: $$d does not compile"; exit 1; }; \
	  if ./test_voice_talker_fi > test_voice_talker_fi.log 2>&1; then echo "  FAULT-INJECT FAILED: -D$$d passed test_voice_talker"; rm -f test_voice_talker_fi test_voice_talker_fi.log; exit 1; fi; \
	  if ! grep -q "FAIL  $$want:" test_voice_talker_fi.log; then echo "  FAULT-INJECT FAILED: -D$$d failed, but not in a '$$want:' check:"; grep FAIL test_voice_talker_fi.log; rm -f test_voice_talker_fi test_voice_talker_fi.log; exit 1; fi; \
	  echo "  ok: -D$$d FAILS test_voice_talker in a '$$want:' check"; \
	done; rm -f test_voice_talker_fi test_voice_talker_fi.log
test_voice_v3_e2e: $(CORE) $(VOICE) voice_session.h mi.h test_voice_v3_e2e.c
	$(CC) $(CFLAGS) $(CORE) $(VOICE) test_voice_v3_e2e.c -o $@
.PHONY: test_voice_v3_e2e_faultinject
# R-C3: rebuild v3 to lock on the FIRST clean window (no 2-of-2). It MUST fail — pure noise then
# false-locks and late entry drops below the bar, proving the advance-consistency gate is real.
test_voice_v3_e2e_faultinject: $(CORE) $(VOICE) voice_session.h mi.h test_voice_v3_e2e.c
	@$(CC) $(CFLAGS) -DAESFH_V3_NO2OF2 $(CORE) $(VOICE) test_voice_v3_e2e.c -o test_voice_v3_e2e_no2of2
	@if ./test_voice_v3_e2e_no2of2 >/dev/null 2>&1; then \
		echo "  FAULT-INJECT FAILED: NO2OF2 build still passed — the 2-of-2 does not guard"; rm -f test_voice_v3_e2e_no2of2; exit 1; \
	else \
		echo "  ok: locking on the first clean window false-locks on noise (the 2-of-2 is load-bearing)"; rm -f test_voice_v3_e2e_no2of2; \
	fi
test_v3_pianchor: $(CORE) $(VOICE) voice_session.h mi.h v3_pianchor_fixture.h v3_pianchor_fixture2.h v3_pianchor_fixture3.h v3_fixture_seed.h test_v3_pianchor.c
	$(CC) $(CFLAGS) $(CORE) $(VOICE) test_v3_pianchor.c -o $@
.PHONY: test_v3_pianchor_faultinject
test_v3_pianchor_faultinject: $(CORE) $(VOICE) voice_session.h mi.h v3_pianchor_fixture.h v3_pianchor_fixture2.h v3_pianchor_fixture3.h v3_fixture_seed.h test_v3_pianchor.c
	@$(CC) $(CFLAGS) -DAESFH_V3_NO_PI_ANCHOR $(CORE) $(VOICE) test_v3_pianchor.c -o test_v3_pianchor_nopi
	@if ./test_v3_pianchor_nopi > test_v3_pianchor_nopi.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: no-anchor build passed the captured-head test"; rm -f test_v3_pianchor_nopi test_v3_pianchor_nopi.log; exit 1; \
	elif ! grep -q "FAIL anchor" test_v3_pianchor_nopi.log; then \
		echo "  FAULT-INJECT FAILED: failed, but not in the anchor check:"; cat test_v3_pianchor_nopi.log; rm -f test_v3_pianchor_nopi test_v3_pianchor_nopi.log; exit 1; \
	else \
		echo "  ok: without the anchor the captured over falls back to the ~50 sub-frame blind head"; rm -f test_v3_pianchor_nopi test_v3_pianchor_nopi.log; \
	fi
	@$(CC) $(CFLAGS) -DAESFH_V3_FAULT_LAG_KEPT $(CORE) $(VOICE) test_v3_pianchor.c -o test_v3_pianchor_lag \
		|| { echo "  FAULT-INJECT BROKEN: -DAESFH_V3_FAULT_LAG_KEPT does not COMPILE"; exit 1; }
	@if ./test_v3_pianchor_lag > test_v3_pianchor_lag.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: #38 K1 the IV-only re-acquire passed the mid-over lag test"; rm -f test_v3_pianchor_lag test_v3_pianchor_lag.log; exit 1; \
	elif ! grep -q "FAIL mid-over lag" test_v3_pianchor_lag.log; then \
		echo "  FAULT-INJECT FAILED: #38 K1 failed, but not in the lag check:"; cat test_v3_pianchor_lag.log; rm -f test_v3_pianchor_lag test_v3_pianchor_lag.log; exit 1; \
	else \
		echo "  ok: #38 K1 with the IV-only re-acquire a 1-17 sub-frame lag is never re-aligned (FAILS)"; rm -f test_v3_pianchor_lag test_v3_pianchor_lag.log; \
	fi
.PHONY: test_v3_pianchor_hold_faultinject
test_v3_pianchor_hold_faultinject: $(CORE) $(VOICE) voice_session.h mi.h v3_pianchor_fixture.h v3_pianchor_fixture2.h v3_pianchor_fixture3.h v3_fixture_seed.h test_v3_pianchor.c
	@$(CC) $(CFLAGS) -DAESFH_V3_NO_HOLD_DECRYPT $(CORE) $(VOICE) test_v3_pianchor.c -o test_v3_pianchor_nohold
	@if ./test_v3_pianchor_nohold > test_v3_pianchor_nohold.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: a hold that releases the head muted passed"; rm -f test_v3_pianchor_nohold test_v3_pianchor_nohold.log; exit 1; \
	elif ! grep -q "FAIL hold-" test_v3_pianchor_nohold.log; then \
		echo "  FAULT-INJECT FAILED: failed, but not in a hold check:"; cat test_v3_pianchor_nohold.log; rm -f test_v3_pianchor_nohold test_v3_pianchor_nohold.log; exit 1; \
	else \
		echo "  ok: a hold that does not decrypt the head is caught"; rm -f test_v3_pianchor_nohold test_v3_pianchor_nohold.log; \
	fi
	@$(CC) $(CFLAGS) -DAESFH_V3_QUEUED_FROM_HELDN $(CORE) $(VOICE) test_v3_pianchor.c -o test_v3_pianchor_qheld
	@if ./test_v3_pianchor_qheld > test_v3_pianchor_qheld.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: queued() derived from held_n passed"; rm -f test_v3_pianchor_qheld test_v3_pianchor_qheld.log; exit 1; \
	elif ! grep -q "FAIL queued-invariant" test_v3_pianchor_qheld.log; then \
		echo "  FAULT-INJECT FAILED: failed, but not in the queued check:"; cat test_v3_pianchor_qheld.log; rm -f test_v3_pianchor_qheld test_v3_pianchor_qheld.log; exit 1; \
	else \
		echo "  ok: queued() counting past a held head (the firmware spin) is caught"; rm -f test_v3_pianchor_qheld test_v3_pianchor_qheld.log; \
	fi
	@$(CC) $(CFLAGS) -DAESFH_V3_FAULT_DROP_KEEPS_QUEUE $(CORE) $(VOICE) test_v3_pianchor.c -o test_v3_pianchor_dropq
	@if ./test_v3_pianchor_dropq > test_v3_pianchor_dropq.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: a call end that keeps the output queue passed"; rm -f test_v3_pianchor_dropq test_v3_pianchor_dropq.log; exit 1; \
	elif ! grep -q "FAIL drop-queue" test_v3_pianchor_dropq.log; then \
		echo "  FAULT-INJECT FAILED: failed, but not in the drop-queue check:"; cat test_v3_pianchor_dropq.log; rm -f test_v3_pianchor_dropq test_v3_pianchor_dropq.log; exit 1; \
	else \
		echo "  ok: a call end that keeps the dead call's queued frames is caught (#337 R8S-3)"; rm -f test_v3_pianchor_dropq test_v3_pianchor_dropq.log; \
	fi
	@$(CC) $(CFLAGS) -DAESFH_V3_HOLD_SLIDE_KEEPS_BASE $(CORE) $(VOICE) test_v3_pianchor.c -o test_v3_pianchor_base0
	@if ./test_v3_pianchor_base0 > test_v3_pianchor_base0.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: a sliding hold that forgets where it starts passed"; rm -f test_v3_pianchor_base0 test_v3_pianchor_base0.log; exit 1; \
	elif ! grep -qE "FAIL (hold|blind)-(place|head|hold|kp)" test_v3_pianchor_base0.log; then \
		echo "  FAULT-INJECT FAILED: failed, but not in the placement checks:"; cat test_v3_pianchor_base0.log; rm -f test_v3_pianchor_base0 test_v3_pianchor_base0.log; exit 1; \
	else \
		echo "  ok: a hold that misplaces a slid head is caught"; rm -f test_v3_pianchor_base0 test_v3_pianchor_base0.log; \
	fi
# ★ #336 K-LE4 (2026-10-18) the PI-lost head: held through the blind acquire, placed at the blind lock, capped at the
# operator's 0.36 s, never held mid-call. Each mutant must fail in ITS check (MUTANT:expected-FAIL-tag).
.PHONY: test_v3_pianchor_kle4_faultinject
test_v3_pianchor_kle4_faultinject: $(CORE) $(VOICE) voice_session.h mi.h v3_pianchor_fixture.h v3_pianchor_fixture2.h v3_pianchor_fixture3.h v3_fixture_seed.h test_v3_pianchor.c
	@for mt in AESFH_V3_HOLD_PI_ONLY:blind-hold AESFH_V3_NO_BLIND_HOLD_DECRYPT:blind-hold AESFH_V3_BLIND_PLACE_SKEW:blind-place \
	          AESFH_V3_HOLD_MAX=40:blind-cap AESFH_V3_HOLD_ANYTIME:midcall-hold AESFH_V3_FAULT_LOCK_SLOT_IGNORED:blind-slot; do \
		m=$${mt%%:*}; t=$${mt##*:}; \
		$(CC) $(CFLAGS) -D$$m $(CORE) $(VOICE) test_v3_pianchor.c -o test_v3_pianchor_kle4 || exit 1; \
		if ./test_v3_pianchor_kle4 > test_v3_pianchor_kle4.log 2>&1; then \
			echo "  FAULT-INJECT FAILED: -D$$m passed"; rm -f test_v3_pianchor_kle4 test_v3_pianchor_kle4.log; exit 1; \
		elif ! grep -q "FAIL $$t" test_v3_pianchor_kle4.log; then \
			echo "  FAULT-INJECT FAILED: -D$$m failed, but not in $$t:"; cat test_v3_pianchor_kle4.log; rm -f test_v3_pianchor_kle4 test_v3_pianchor_kle4.log; exit 1; \
		fi; \
		echo "  ok: -D$$m is caught ($$t)"; \
	done; rm -f test_v3_pianchor_kle4 test_v3_pianchor_kle4.log
.PHONY: test_v3_pianchor_rival_faultinject
test_v3_pianchor_rival_faultinject: $(CORE) $(VOICE) voice_session.h mi.h v3_pianchor_fixture.h v3_pianchor_fixture2.h v3_pianchor_fixture3.h v3_fixture_seed.h test_v3_pianchor.c
	@# ★ B3 (2026-11-20) with the ceiling (AESFH_V3_PI_NO_FEASIBLE) ALSO off: the ceiling excludes fixture 3's match 17 AHEAD too, so
	@# without this the mutant passed and the rival rule had no proof of its own. Each mechanism is proven in isolation.
	@$(CC) $(CFLAGS) -DAESFH_V3_PI_NO_RIVAL -DAESFH_V3_PI_NO_FEASIBLE $(CORE) $(VOICE) test_v3_pianchor.c -o test_v3_pianchor_norival
	@if ./test_v3_pianchor_norival > test_v3_pianchor_norival.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: full-window-only search passed the captured-head test"; rm -f test_v3_pianchor_norival test_v3_pianchor_norival.log; exit 1; \
	elif ! grep -q "FAIL decrypt \[#195 head, garbage nibble" test_v3_pianchor_norival.log; then \
		echo "  FAULT-INJECT FAILED: failed, but not on the garbage-nibble capture:"; cat test_v3_pianchor_norival.log; rm -f test_v3_pianchor_norival test_v3_pianchor_norival.log; exit 1; \
	else \
		echo "  ok: without partial-alignment rivals the garbage-nibble head locks 17 sub-frames off"; rm -f test_v3_pianchor_norival test_v3_pianchor_norival.log; \
	fi
	@# ★ B3 (2026-11-20) without the feasible window the one-bit head error locks one superframe off (bench B2 pair 21)
	@$(CC) $(CFLAGS) -DAESFH_V3_PI_NO_FEASIBLE $(CORE) $(VOICE) test_v3_pianchor.c -o test_v3_pianchor_nofeas
	@if ./test_v3_pianchor_nofeas > test_v3_pianchor_nofeas.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: no feasible window passed the anchor test"; rm -f test_v3_pianchor_nofeas test_v3_pianchor_nofeas.log; exit 1; \
	elif ! grep -q "FAIL superframe rival" test_v3_pianchor_nofeas.log; then \
		echo "  FAULT-INJECT FAILED: failed, but not on the superframe rival:"; cat test_v3_pianchor_nofeas.log; rm -f test_v3_pianchor_nofeas test_v3_pianchor_nofeas.log; exit 1; \
	else \
		echo "  ok: without the feasible window the one-bit head error locks one superframe off"; rm -f test_v3_pianchor_nofeas test_v3_pianchor_nofeas.log; \
	fi
.PHONY: test_voice_v3_pianchor_faultinject
# R-C3 (#191): build v3 with the PI anchor removed. It MUST fail, and in the pi-anchor test specifically
# (R-C5) — the "right IV" case falls back to the blind head, so first_sync != 1.
test_voice_v3_pianchor_faultinject: $(CORE) $(VOICE) voice_session.h mi.h test_voice_v3_e2e.c
	@$(CC) $(CFLAGS) -DAESFH_V3_NO_PI_ANCHOR $(CORE) $(VOICE) test_voice_v3_e2e.c -o test_voice_v3_e2e_nopi
	@if ./test_voice_v3_e2e_nopi > test_voice_v3_e2e_nopi.log 2>&1; then \
		echo "  FAULT-INJECT FAILED: no-PI-anchor build still passed — the anchor test does not guard"; rm -f test_voice_v3_e2e_nopi test_voice_v3_e2e_nopi.log; exit 1; \
	elif ! grep -q "FAIL pi-anchor right" test_voice_v3_e2e_nopi.log; then \
		echo "  FAULT-INJECT FAILED: failed, but not in the pi-anchor check:"; cat test_voice_v3_e2e_nopi.log; rm -f test_voice_v3_e2e_nopi test_voice_v3_e2e_nopi.log; exit 1; \
	else \
		echo "  ok: without the v3 PI anchor the head returns to the blind acquire (the anchor is load-bearing)"; rm -f test_voice_v3_e2e_nopi test_voice_v3_e2e_nopi.log; \
	fi
golden_vectors: $(CORE) $(VOICE) control.c golden_vectors.c
	$(CC) $(CFLAGS) $(CORE) $(VOICE) control.c golden_vectors.c -o $@

clean:
	rm -f test_fec test_fec_fi test_fec_fi.log tools/gen_v3_fixtures test_pqpair test_siv test_replay_window test_registry test_kdf_v2 test_voice_talker test_wipe test_ping test_echo test_echo_fi test_timesync test_timesync_fi test_timesync_fi.log test_voice_slot test_iv_lease test_rx_resync test_replay test_sfc_wrap test_hop_skew test_prims test_kdf test_curve test_ed25519 demo demo_kex demo_spake2 demo_voice test_ambe49 test_identity test_interop test_control test_ctrl_bounds test_mi test_voice_v3_e2e golden_vectors golden_vectors.txt

.PHONY: all test clean

# #146 the data transport's Reed-Solomon erasure coder; kat/rs_reedsolo.txt is made by tools/gen_fec_kat.py from the
# independent `reedsolo` library (not needed to build or test). Each mutant must FAIL test_fec in the check named after it.
test_fec: fec.c fec.h test_fec.c kat/rs_reedsolo.txt
	$(CC) $(CFLAGS) fec.c test_fec.c -o $@
.PHONY: test_fec_faultinject
test_fec_faultinject: fec.c fec.h test_fec.c kat/rs_reedsolo.txt
	@for m in "FEC_FAULT_ROOT_OFFSET:KAT encode" "FEC_FAULT_PARITY_ROW:KAT encode" "FEC_FAULT_OVER_ERASE:erasures is refused" \
	          "FEC_FAULT_COLUMN:8-byte rows"; do \
	  d=$${m%%:*}; want=$${m#*:}; \
	  $(CC) $(CFLAGS) -D$$d fec.c test_fec.c -o test_fec_fi || { echo "  FAULT-INJECT BROKEN: $$d does not compile"; exit 1; }; \
	  if ./test_fec_fi > test_fec_fi.log 2>&1; then echo "  FAULT-INJECT FAILED: $$d passed test_fec"; rm -f test_fec_fi test_fec_fi.log; exit 1; fi; \
	  if ! grep -q "FAIL  .*$$want" test_fec_fi.log; then echo "  FAULT-INJECT FAILED: $$d failed, but not in '$$want':"; cat test_fec_fi.log; rm -f test_fec_fi test_fec_fi.log; exit 1; fi; \
	  rm -f test_fec_fi test_fec_fi.log; echo "  ok: $$d FAILS test_fec ($$want)"; \
	done

# ★ #193 the v3 over counter's persistent lease log (reboot + power-loss unique over indices).
test_iv_lease: iv_lease.c iv_lease.h test_iv_lease.c
	$(CC) $(CFLAGS) iv_lease.c test_iv_lease.c -o $@

# R-C3 fault injection: each deliberately broken build MUST fail test_iv_lease, in the check that guards it.
.PHONY: test_iv_lease_faultinject
test_iv_lease_faultinject: iv_lease.c iv_lease.h test_iv_lease.c
	@for f in "AESFH_OVERCTR_FAULT_NOPERSIST:reboot reuse" "AESFH_LEASE_FAULT_NOLIMIT:over-limit record accepted" \
	          "AESFH_LEASE_FAULT_PAGEMAX:page B max ignored" "AESFH_LEASE_FAULT_NOROLESET:role assignment lost" \
	          "AESFH_OVERCTR_FAULT_RESERVE_ONE:reserve2"; do \
		d=$${f%%:*}; want=$${f#*:}; \
		$(CC) $(CFLAGS) -D$$d iv_lease.c test_iv_lease.c -o test_iv_lease_fi || exit 1; \
		if ./test_iv_lease_fi > test_iv_lease_fi.log 2>&1; then \
			echo "  FAULT-INJECT FAILED: -D$$d still passed"; rm -f test_iv_lease_fi test_iv_lease_fi.log; exit 1; \
		elif ! grep -q "FAIL $$want" test_iv_lease_fi.log; then \
			echo "  FAULT-INJECT FAILED: -D$$d failed, but not in '$$want' (wrong check):"; cat test_iv_lease_fi.log; rm -f test_iv_lease_fi test_iv_lease_fi.log; exit 1; \
		else echo "  ok: -D$$d fails in '$$want'"; fi; \
	done; rm -f test_iv_lease_fi test_iv_lease_fi.log
