CC ?= /usr/bin/clang
LLVM_INC ?= $(shell /opt/homebrew/opt/llvm@22/bin/llvm-config --includedir 2>/dev/null || llvm-config --includedir 2>/dev/null || echo /usr/include)
PREFIX ?= $(HOME)/.local

CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror -Wno-format-truncation -Isrc/generated -Isrc/runtime -Isrc/c -I$(LLVM_INC)
GEN_CFLAGS ?= -std=c11 -O2 -Wall -Wno-parentheses -Isrc/generated -Isrc/runtime
LDFLAGS ?= -lm -lpthread -ldl

HOST_SRCS = src/c/main.c src/c/util.c src/c/config.c src/c/ast_clang.c src/c/instrument.c \
            src/c/tmt_cc.c src/c/scan_diag.c src/c/runner.c src/c/baseline.c src/c/source_replay.c src/c/campaign.c src/c/report.c
HOST_OBJS = $(patsubst src/c/%.c,build/%.o,$(HOST_SRCS))
RT_OBJS = build/tmt_c_rt_core.o

.PHONY: all build test verify-fstar verify-pal verify-tla verify-all install uninstall clean

all: build

build: build/targeted-mutation-c build/tmtc build/tmt-cc build/tmt-cxx

build/Custard.o: src/generated/Custard.c src/generated/Custard.h
	@mkdir -p build
	$(CC) $(GEN_CFLAGS) -c src/generated/Custard.c -o $@

build/tmt_c_rt_core.o: src/runtime/tmt_c_rt_core.c src/runtime/tmt_c_rt.h
	@mkdir -p build
	$(CC) $(CFLAGS) -c src/runtime/tmt_c_rt_core.c -o $@

build/%.o: src/c/%.c src/c/tmt_internal.h src/c/tmt_trace_policy.h src/c/tmt_merge_policy.h src/generated/Custard.h src/runtime/tmt_c_rt.h
	@mkdir -p build
	$(CC) $(CFLAGS) -c $< -o $@

build/targeted-mutation-c: $(HOST_OBJS) $(RT_OBJS) build/Custard.o
	$(CC) $(CFLAGS) $^ $(LDFLAGS) -o $@

build/tmtc: build/targeted-mutation-c
	ln -sf targeted-mutation-c $@

build/tmt-cc: build/targeted-mutation-c
	ln -sf targeted-mutation-c $@

build/tmt-cxx: build/targeted-mutation-c
	ln -sf targeted-mutation-c $@

build/test_core: tests/test_core.c src/c/tmt_trace_policy.h src/c/tmt_merge_policy.h src/runtime/tmt_c_rt_core.c src/runtime/tmt_c_rt.c build/Custard.o
	@mkdir -p build
	$(CC) $(CFLAGS) tests/test_core.c src/runtime/tmt_c_rt_core.c src/runtime/tmt_c_rt.c build/Custard.o -lm -lpthread -o $@

verify-fstar:
	sh scripts/verify-fstar.sh

verify-pal:
	sh scripts/verify-pal.sh

verify-tla:
	sh scripts/verify-tla.sh

verify-all: verify-fstar verify-pal verify-tla

test: build build/test_core
	./build/test_core
	sh tests/test_semantics.sh
	sh tests/test_cli.sh

install: build
	mkdir -p $(PREFIX)/bin $(PREFIX)/share/targeted-mutation-c/runtime
	cp build/targeted-mutation-c $(PREFIX)/bin/targeted-mutation-c
	ln -sf targeted-mutation-c $(PREFIX)/bin/tmtc
	ln -sf targeted-mutation-c $(PREFIX)/bin/tmt-cc
	ln -sf targeted-mutation-c $(PREFIX)/bin/tmt-cxx
	cp src/runtime/tmt_c_rt.h src/runtime/tmt_c_rt_core.c src/runtime/tmt_c_rt.c src/runtime/pal.h $(PREFIX)/share/targeted-mutation-c/runtime/

uninstall:
	rm -f $(PREFIX)/bin/targeted-mutation-c $(PREFIX)/bin/tmtc $(PREFIX)/bin/tmt-cc $(PREFIX)/bin/tmt-cxx
	rm -rf $(PREFIX)/share/targeted-mutation-c

clean:
	rm -rf build
