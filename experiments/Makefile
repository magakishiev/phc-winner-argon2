# Standalone builds for the Argon2 HPC experiments.
#
# This builds experiments/thp_bench and experiments/digest_check by compiling
# the unmodified Argon2 sources from the repository root (the same code that
# `make test` validates). Only the optimized (opt.c) or reference (ref.c)
# implementation is linked, mirroring the repository Makefile's selection
# logic; nothing in src/ or include/ is modified.
#
# Two flavours of every binary are produced:
#   <name>      baseline build
#   <name>_pw   identical build, adding only -DARGON2_EXPERIMENT_PERSISTENT_WORKERS
# Both flavours use exactly the same -O3 (and -march=native on AVX2-capable
# hosts) flags; the single extra define is the only difference.

CC ?= cc

CPPFLAGS += -I../include -Isrc
CFLAGS ?= -O3 -Wall -Wextra -pthread
CFLAGS += -D_GNU_SOURCE -std=c11

OPT ?= native
OPT_TEST := $(shell $(CC) -I../include -Isrc -march=$(OPT) ../src/opt.c -c \
			-o /dev/null 2>/dev/null; echo $$?)
ifeq ($(OPT_TEST), 0)
$(info experiments: building with optimized implementation for $(OPT))
	CFLAGS += -march=$(OPT)
	SRC_IMPL := ../src/opt.c
else
$(info experiments: building with reference implementation)
	SRC_IMPL := ../src/ref.c
endif

SRC = ../src/argon2.c ../src/core.c ../src/blake2/blake2b.c \
	  ../src/thread.c ../src/encoding.c $(SRC_IMPL)

# The only difference between baseline and experimental builds.
PW_FLAGS = -DARGON2_EXPERIMENT_PERSISTENT_WORKERS

# Adds an opt-in stderr line whenever the persistent path runs, used only to
# prove on the target node that the experiment is active (not for timing).
PW_DEBUG_FLAGS = $(PW_FLAGS) -DARGON2_EXPERIMENT_PERSISTENT_WORKERS_DEBUG

# Adds the controlled failure-injection hooks used by experiments/pw_fault_tests.sh.
# The hooks are compiled out of every other binary.
PW_INJ_FLAGS = $(PW_FLAGS) -DARGON2_EXPERIMENT_PERSISTENT_WORKERS_DEBUG \
	       -DARGON2_EXPERIMENT_TEST_HOOKS

# Address/undefined-behavior sanitizers for the fault-injection suite.
SAN_FLAGS = -fsanitize=address,undefined -fno-omit-frame-pointer -g

BENCHES = thp_bench thp_bench_pw digest_check digest_check_pw \
	  digest_check_pwdbg digest_check_pwinj fail_cleanup_test

.PHONY: all clean flags test test-sanitize
all: $(BENCHES)

# Print the effective build configuration so the Slurm scripts can record the
# actual compiler flags that produced the binaries (CC, OPT, SRC_IMPL, CFLAGS).
flags:
	@echo "CC=$(CC)"
	@echo "OPT=$(OPT)"
	@echo "SRC_IMPL=$(SRC_IMPL)"
	@echo "CFLAGS=$(CFLAGS)"
	@echo "CPPFLAGS=$(CPPFLAGS)"
	@echo "LDFLAGS=$(LDFLAGS)"
	@echo "PW_FLAGS=$(PW_FLAGS)"
	@echo "PW_DEBUG_FLAGS=$(PW_DEBUG_FLAGS)"
	@echo "PW_INJ_FLAGS=$(PW_INJ_FLAGS)"

thp_bench: thp_bench.c $(SRC)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) thp_bench.c $(SRC) -o $@

thp_bench_pw: thp_bench.c $(SRC)
	$(CC) $(CFLAGS) $(PW_FLAGS) $(CPPFLAGS) $(LDFLAGS) thp_bench.c $(SRC) -o $@

digest_check: digest_check.c $(SRC)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) digest_check.c $(SRC) -o $@

digest_check_pw: digest_check.c $(SRC)
	$(CC) $(CFLAGS) $(PW_FLAGS) $(CPPFLAGS) $(LDFLAGS) digest_check.c $(SRC) -o $@

digest_check_pwdbg: digest_check.c $(SRC)
	$(CC) $(CFLAGS) $(PW_DEBUG_FLAGS) $(CPPFLAGS) $(LDFLAGS) digest_check.c $(SRC) -o $@

digest_check_pwinj: digest_check.c $(SRC)
	$(CC) $(CFLAGS) $(PW_INJ_FLAGS) $(CPPFLAGS) $(LDFLAGS) digest_check.c $(SRC) -o $@

# Sanitized fault-injection binaries (ASan/UBSan), built on demand.
digest_check_pwsan: digest_check.c $(SRC)
	$(CC) $(CFLAGS) $(PW_INJ_FLAGS) $(SAN_FLAGS) $(CPPFLAGS) $(LDFLAGS) \
	  digest_check.c $(SRC) -o $@

fail_cleanup_test: fail_cleanup_test.c $(SRC)
	$(CC) $(CFLAGS) $(PW_INJ_FLAGS) $(CPPFLAGS) $(LDFLAGS) \
	  fail_cleanup_test.c $(SRC) -o $@

fail_cleanup_test_san: fail_cleanup_test.c $(SRC)
	$(CC) $(CFLAGS) $(PW_INJ_FLAGS) $(SAN_FLAGS) -DARGON2_EXP_NO_RSS_CHECK \
	  $(CPPFLAGS) $(LDFLAGS) fail_cleanup_test.c $(SRC) -o $@

clean:
	rm -f $(BENCHES) digest_check_pwsan fail_cleanup_test_san
	rm -rf *.dSYM

# Local correctness gate: byte-identical digests between the baseline and the
# experimental builds (including the production p=4 workload case), proof that
# the persistent path is exercised, the controlled failure-injection tests (no
# deadlock, bounded waits), and the allocation-cleanup test.
test: $(BENCHES)
	./digest_check > digest_base.out 2>/dev/null
	./digest_check_pw > digest_pw.out 2>/dev/null
	diff -u digest_base.out digest_pw.out
	./digest_check_pwdbg > digest_pwdbg.out 2> digest_pwdbg.err
	diff -u digest_base.out digest_pwdbg.out
	grep -q 'experimental persistent workers active' digest_pwdbg.err
	# Explicit p=4 (lanes==threads==4) correctness gate, baseline and
	# experimental builds, in the automated workflow.
	grep -q 'workload_id_p4.*rc=0 ' digest_base.out
	grep -q 'workload_id_p4.*rc=0 ' digest_pw.out
	grep -q 'workload_id_p4.*rc=0 ' digest_pwdbg.out
	bash pw_fault_tests.sh
	ARGON2_PW_FAIL_CREATE_AT=1 ./fail_cleanup_test
	@echo "make -C experiments test: digest checks, fault-injection tests and allocation-cleanup test passed"

# Sanitized fault-injection run (ASan/UBSan where the toolchain supports it).
test-sanitize: digest_check_pwsan fail_cleanup_test_san
	PW_FAULT_BIN=experiments/digest_check_pwsan \
	  PW_FAULT_CLEANUP_BIN=experiments/fail_cleanup_test_san \
	  bash pw_fault_tests.sh
	@echo "make -C experiments test-sanitize: sanitized fault-injection tests passed"
