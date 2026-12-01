# bench_guard.mk — targets that reach past this checkout run only when asked for on purpose.
# Included by firmware/monitor/Makefile and firmware/blink/Makefile, each of which sets BENCH_TARGETS first.
#
# A target that touches a radio on a serial port, an SWD programmer, the bench lab over ssh or a container runtime runs
# only with BENCH=1: on the command line (`make wirecheck BENCH=1`) or in the environment, which is how a bench harness
# sets it. Without it the target refuses and says why. A gate runner that enumerates the targets (`make -k <every
# target>`) therefore reaches no radio and no lab: one did, by running `make wirecheck` and `make wirerecord` four
# times, each of which ssh'd to the lab.
#
# Two checks, one rule. At parse time for the goals on the command line, so nothing is built or opened first (`make
# flash` would otherwise run every gate before refusing). And on each such recipe's own shell line ($(BENCH_ONLY) as
# its first words), so the refusal holds however the target is reached: as a prerequisite, or under `make -i`, which
# runs the next recipe line after a failed one.
BENCH_WHY = it reaches a radio, an SWD programmer, the bench lab or a container
BENCH_ASKED := $(filter $(BENCH_TARGETS),$(MAKECMDGOALS))
ifneq ($(BENCH_ASKED),)
ifneq ($(BENCH),1)
$(error make $(BENCH_ASKED): REFUSED — $(BENCH_WHY). Run it on purpose: make $(BENCH_ASKED) BENCH=1)
endif
endif
BENCH_ONLY = [ "$(BENCH)" = 1 ] || { echo "make $@: REFUSED — $(BENCH_WHY). Run it on purpose: make $@ BENCH=1"; exit 1; };
