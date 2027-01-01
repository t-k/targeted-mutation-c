CC ?= /usr/bin/clang
LLVM_INC ?= $(shell /opt/homebrew/opt/llvm@22/bin/llvm-config --includedir 2>/dev/null || llvm-config --includedir 2>/dev/null || echo /usr/include)
PREFIX ?= $(HOME)/.local
# Output directory (sanitizer builds use their own: see `make sanitize` / `make tsan`)
BUILD ?= build

# Extra flags appended to every compile and link (e.g. -fsanitize=address,undefined)
SAN_FLAGS ?=
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror -Wno-format-truncation -Isrc/generated -Isrc/runtime -Isrc/c -I$(LLVM_INC) $(SAN_FLAGS)
GEN_CFLAGS ?= -std=c11 -O2 -Wall -Wno-parentheses -Isrc/generated -Isrc/runtime $(SAN_FLAGS)
LDFLAGS ?= -lm -lpthread -ldl

HOST_SRCS = src/c/main.c src/c/util.c src/c/config.c src/c/candidates.c src/c/ast_clang.c src/c/instrument.c \
            src/c/tmt_cc.c src/c/cc_flags.c src/c/header_context.c src/c/scan_diag.c src/c/proc_stop.c src/c/runner.c src/c/baseline.c src/c/source_replay.c src/c/campaign.c src/c/report.c
HOST_OBJS = $(patsubst src/c/%.c,$(BUILD)/%.o,$(HOST_SRCS))
RT_OBJS = $(BUILD)/tmt_c_rt_core.o
# Each object records the headers it read in a .d file next to it (included at the end of this file)
DEP_FLAGS = -MMD -MP

# Test suites run at a time by `make test` (1: one after the other)
TEST_JOBS ?= $(shell nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)

.PHONY: all build test sanitize tsan fuzz-build fuzz-smoke verify-fstar verify-pal verify-tla verify-pict verify-tmc verify-cbmc check-proved-c check-proved-c-list verify-all install uninstall clean

all: build

build: $(BUILD)/runtime/tmt_c_rt.h $(BUILD)/targeted-mutation-c $(BUILD)/tmtc $(BUILD)/tmt-cc $(BUILD)/tmt-source-cc $(BUILD)/tmt-cxx

# Development builds can live several directories below the source tree.
$(BUILD)/runtime/tmt_c_rt.h: src/runtime/tmt_c_rt.h src/runtime/tmt_c_rt_core.c src/runtime/tmt_c_rt.c src/runtime/pal.h
	@mkdir -p $(BUILD)/runtime
	cp $^ $(BUILD)/runtime/

$(BUILD)/Custard.o: src/generated/Custard.c src/generated/Custard.h
	@mkdir -p $(BUILD)
	$(CC) $(GEN_CFLAGS) $(DEP_FLAGS) -c src/generated/Custard.c -o $@

$(BUILD)/tmt_c_rt_core.o: src/runtime/tmt_c_rt_core.c src/runtime/tmt_c_rt.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(DEP_FLAGS) -c src/runtime/tmt_c_rt_core.c -o $@

$(BUILD)/%.o: src/c/%.c src/c/tmt_internal.h src/c/tmt_trace_policy.h src/c/tmt_merge_policy.h src/c/tmt_gate_policy.h src/c/tmt_verdict.h src/generated/Custard.h $(wildcard src/runtime/*.h)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(DEP_FLAGS) -c $< -o $@

$(BUILD)/targeted-mutation-c: $(HOST_OBJS) $(RT_OBJS) $(BUILD)/Custard.o
	$(CC) $(CFLAGS) $^ $(LDFLAGS) -o $@

$(BUILD)/tmtc: $(BUILD)/targeted-mutation-c
	ln -sf targeted-mutation-c $@

$(BUILD)/tmt-cc $(BUILD)/tmt-source-cc: $(BUILD)/targeted-mutation-c
	ln -sf targeted-mutation-c $@

$(BUILD)/tmt-cxx: $(BUILD)/targeted-mutation-c
	ln -sf targeted-mutation-c $@

$(BUILD)/tmt_c_rt.o: src/runtime/tmt_c_rt.c src/runtime/tmt_c_rt.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(DEP_FLAGS) -c src/runtime/tmt_c_rt.c -o $@

# test_manifest.c and test_proc_stop.c include campaign.c and proc_stop.c to reach their static functions
$(BUILD)/tests/%.o: tests/%.c src/runtime/tmt_c_rt.h
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) $(DEP_FLAGS) -c $< -o $@

$(BUILD)/test_core: $(BUILD)/tests/test_core.o $(RT_OBJS) $(BUILD)/tmt_c_rt.o $(BUILD)/Custard.o
	$(CC) $(CFLAGS) $^ -lm -lpthread -o $@

$(BUILD)/test_manifest: $(BUILD)/tests/test_manifest.o $(filter-out $(BUILD)/main.o $(BUILD)/campaign.o,$(HOST_OBJS)) $(RT_OBJS) $(BUILD)/Custard.o
	$(CC) $(CFLAGS) $^ $(LDFLAGS) -o $@

$(BUILD)/test_scan_diag: $(BUILD)/tests/test_scan_diag.o $(BUILD)/scan_diag.o $(BUILD)/util.o $(BUILD)/cc_flags.o
	$(CC) $(CFLAGS) $^ $(LDFLAGS) -o $@

$(BUILD)/test_proc_stop: $(BUILD)/tests/test_proc_stop.o
	$(CC) $(CFLAGS) $^ $(LDFLAGS) -o $@

verify-fstar:
	sh scripts/verify-fstar.sh

verify-pal:
	sh scripts/verify-pal.sh

TMC ?= tmc
verify-tmc:
	$(TMC) --engine independent verification/tmc/rank.c check_rank

verify-tla:
	sh scripts/verify-tla.sh

# Every table in verification/pict against its model and its mandatory rows (needs pict and pict-check)
verify-pict:
	sh scripts/verify-pict.sh

# Bounded checks of new C that PAL cannot hold (needs cbmc)
verify-cbmc:
	sh scripts/verify-cbmc.sh

# New C functions need a proof or an entry in verification/unproved-c.tsv
# The full gate creates commits in temporary Git repositories for the history tests.
# Use make check-proved-c-list to check only the lists without creating commits.
check-proved-c: check-proved-c-list
	@echo "Running history tests that create commits in temporary Git repositories"
	python3 tests/test_check_proved_c.py

check-proved-c-list:
	python3 scripts/check-proved-c.py

verify-all: check-proved-c verify-fstar verify-pal verify-cbmc verify-tla verify-pict

# The C unit tests first, then the end-to-end suites side by side (tests/run_tests_parallel.py).
# test_scan_diag works in a fresh directory under $(BUILD)
test: check-proved-c build $(BUILD)/test_core $(BUILD)/test_scan_diag $(BUILD)/test_manifest $(BUILD)/test_proc_stop
	./$(BUILD)/test_core
	./$(BUILD)/test_scan_diag "$$(mktemp -d $(BUILD)/scan-diag-XXXXXX)"
	./$(BUILD)/test_manifest "$$(mktemp -d $(BUILD)/manifest-XXXXXX)"
	./$(BUILD)/test_proc_stop
	TEST_JOBS="$(TEST_JOBS)" python3 tests/run_tests_parallel.py "$(BUILD)"

# ---- Dynamic analysis (see README "Development") ----
# ASan + UBSan over the whole test suite. UBSan aborts on the first finding.
# Sanitizer runtimes are the compiler's own, so these targets pin clang (GCC on macOS has none)
# LeakSanitizer runs on Linux; Apple clang ships none, so macOS leaves leak detection off
ifeq ($(shell uname),Darwin)
SAN_CC ?= /usr/bin/clang
SAN_DETECT_LEAKS ?= 0
else
SAN_CC ?= clang
SAN_DETECT_LEAKS ?= 1
endif
SANITIZE_FLAGS = -g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined
sanitize:
	ASAN_OPTIONS=$${ASAN_OPTIONS:-detect_leaks=$(SAN_DETECT_LEAKS):abort_on_error=1} \
	UBSAN_OPTIONS=$${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1} \
	$(MAKE) CC=$(SAN_CC) BUILD=build-asan SAN_FLAGS="$(SANITIZE_FLAGS)" test

# TSan over the probe runtime, which runs inside the user's (possibly multi-threaded) tests.
# The tmtc host itself is not run under TSan: its worker pool forks from several threads, which
# deadlocks inside the TSan runtime on macOS.
TSAN_FLAGS = -g -O1 -fno-omit-frame-pointer -fsanitize=thread
TSAN_CFLAGS = -std=c11 -Wall -Wextra -Werror -Isrc/generated -Isrc/runtime $(TSAN_FLAGS)
build-tsan/test_rt_threads: tests/test_rt_threads.c src/runtime/tmt_c_rt.c src/runtime/tmt_c_rt_core.c src/runtime/tmt_c_rt.h
	@mkdir -p build-tsan
	$(SAN_CC) $(TSAN_CFLAGS) tests/test_rt_threads.c src/runtime/tmt_c_rt.c src/runtime/tmt_c_rt_core.c -lm -lpthread -o $@

# Each run traces into a fresh directory under build-tsan/ (removed by `make clean`)
tsan: build-tsan/test_rt_threads
	@set -e; for mode in baseline replay replay-guard; do \
	  dir=$$(mktemp -d build-tsan/trace-$$mode-XXXXXX); \
	  case $$mode in \
	    replay) export TMT_C_MUTANT="$$(./build-tsan/test_rt_threads spec)" ;; \
	    replay-guard) export TMT_C_MUTANT="$$(./build-tsan/test_rt_threads spec-guard)" ;; \
	  esac; \
	  TMT_C_TRACE_DIR="$$dir" TSAN_OPTIONS=$${TSAN_OPTIONS:-halt_on_error=1:second_deadlock_stack=1} \
	    ./build-tsan/test_rt_threads $$mode; \
	  if [ $$mode = baseline ]; then \
	    test -n "$$(find "$$dir" -name '*.done' -print -quit)" || { echo "tsan: no .done trace for baseline" >&2; exit 1; }; \
	  fi; \
	  if grep -l "ERR" "$$dir"/rt-status-* >/dev/null 2>&1; then echo "tsan: runtime error marker in $$mode" >&2; exit 1; fi; \
	done; echo "tsan: ALL PASSED"

# libFuzzer harnesses for the parsers of files tmtc reads back (config, checkpoint, baseline,
# scan records, trace .done files, manifests). Apple clang ships no libFuzzer runtime, so macOS
# uses Homebrew LLVM with the Xcode SDK.
ifeq ($(shell uname),Darwin)
FUZZ_CC ?= $(firstword $(wildcard /opt/homebrew/opt/llvm@22/bin/clang /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang) clang)
FUZZ_SYSROOT ?= -isysroot $(shell xcrun --show-sdk-path 2>/dev/null)
else
FUZZ_CC ?= clang
FUZZ_SYSROOT ?=
endif
FUZZ_TIME ?= 20
FUZZ_TARGETS = text config records trace
FUZZ_CFLAGS = -std=c11 -g -O1 -fno-omit-frame-pointer -Wno-parentheses \
              -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined \
              -Isrc/generated -Isrc/runtime -Isrc/c -I$(LLVM_INC) $(FUZZ_SYSROOT)
FUZZ_LIB_SRCS = $(filter-out src/c/main.c src/c/campaign.c,$(HOST_SRCS)) src/runtime/tmt_c_rt_core.c src/generated/Custard.c

# fuzz_trace includes campaign.c itself to reach its static trace/manifest parsers
FUZZ_DEPS = fuzz/fuzz_common.h $(HOST_SRCS) $(FUZZ_LIB_SRCS) src/c/tmt_internal.h \
            src/c/tmt_trace_policy.h src/c/tmt_merge_policy.h src/c/tmt_gate_policy.h src/c/tmt_verdict.h src/generated/Custard.h $(wildcard src/runtime/*.h)
build-fuzz/fuzz_trace: fuzz/fuzz_trace.c $(FUZZ_DEPS)
	@mkdir -p build-fuzz
	$(FUZZ_CC) $(FUZZ_CFLAGS) fuzz/fuzz_trace.c $(FUZZ_LIB_SRCS) $(LDFLAGS) -o $@

build-fuzz/fuzz_%: fuzz/fuzz_%.c $(FUZZ_DEPS)
	@mkdir -p build-fuzz
	$(FUZZ_CC) $(FUZZ_CFLAGS) $< $(FUZZ_LIB_SRCS) src/c/campaign.c $(LDFLAGS) -o $@

fuzz-build: $(addprefix build-fuzz/fuzz_,$(FUZZ_TARGETS))

# Short, bounded run of every harness from its seed corpus (new inputs stay in build-fuzz/)
fuzz-smoke: fuzz-build
	@set -e; for t in $(FUZZ_TARGETS); do \
	  mkdir -p build-fuzz/corpus/$$t build-fuzz/artifacts/$$t; \
	  echo "[fuzz] $$t ($(FUZZ_TIME)s)"; \
	  ASAN_OPTIONS=$${ASAN_OPTIONS:-detect_leaks=$(SAN_DETECT_LEAKS)} ./build-fuzz/fuzz_$$t -max_total_time=$(FUZZ_TIME) -max_len=4096 \
	    -rss_limit_mb=2048 -timeout=10 -print_final_stats=0 -verbosity=0 \
	    -artifact_prefix=build-fuzz/artifacts/$$t/ build-fuzz/corpus/$$t fuzz/corpus/$$t \
	    > build-fuzz/$$t.log 2>&1 || { cat build-fuzz/$$t.log; exit 1; }; \
	done; echo "fuzz-smoke: ALL PASSED"

install: build
	mkdir -p $(PREFIX)/bin $(PREFIX)/share/targeted-mutation-c/runtime
	# A new file, not the old one overwritten: macOS kills a signed executable rewritten in place
	rm -f $(PREFIX)/bin/targeted-mutation-c
	cp $(BUILD)/targeted-mutation-c $(PREFIX)/bin/targeted-mutation-c
	ln -sf targeted-mutation-c $(PREFIX)/bin/tmtc
	ln -sf targeted-mutation-c $(PREFIX)/bin/tmt-cc
	ln -sf targeted-mutation-c $(PREFIX)/bin/tmt-source-cc
	ln -sf targeted-mutation-c $(PREFIX)/bin/tmt-cxx
	cp src/runtime/tmt_c_rt.h src/runtime/tmt_c_rt_core.c src/runtime/tmt_c_rt.c src/runtime/pal.h $(PREFIX)/share/targeted-mutation-c/runtime/

uninstall:
	rm -f $(PREFIX)/bin/targeted-mutation-c $(PREFIX)/bin/tmtc $(PREFIX)/bin/tmt-cc $(PREFIX)/bin/tmt-source-cc $(PREFIX)/bin/tmt-cxx
	rm -rf $(PREFIX)/share/targeted-mutation-c

clean:
	rm -rf build build-asan build-tsan build-fuzz

-include $(wildcard $(BUILD)/*.d $(BUILD)/tests/*.d)
