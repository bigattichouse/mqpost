# mqpost — build, test, and check the spec.
CC      ?= cc
CFLAGS  ?= -O2
# REQ-152: hardening of the compiler and the linker, also apart from CFLAGS.
# RELRO is for ELF systems (not the linker of macOS). make HARDEN= turns it off.
HARDEN   ?= -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 -fPIE
LDHARDEN ?= -pie $(if $(filter Darwin,$(shell uname -s)),,-Wl,-z,relro,-z,now)
# The required flags (REQ-071): apart from CFLAGS, so `make CFLAGS=...` keeps them.
STD     := -std=c99 -pedantic -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -Iinclude
SRC     := $(wildcard src/*.c)
LIBSRC  := $(filter-out src/main.c,$(SRC))
VENDOR  := vendor/monocypher/monocypher.c vendor/monocypher/monocypher-ed25519.c
LIBOBJ  := $(LIBSRC:src/%.c=build/%.o) $(VENDOR:vendor/monocypher/%.c=build/vendor/%.o)
SPEC    := spec/requirements.req
EARS    ?= ears

PREFIX  ?= /usr/local
DESTDIR ?=

.PHONY: all test lint clean wasm install uninstall check fuzz analyze
all: build/mqpost build/libmqpost.a

build/%.o: src/%.c include/mqpost.h src/internal.h
	@mkdir -p build
	$(CC) $(STD) $(HARDEN) $(CFLAGS) -c $< -o $@

# Monocypher (vendored, spec/design.md): its own flags are the same.
build/vendor/%.o: vendor/monocypher/%.c vendor/monocypher/monocypher.h
	@mkdir -p build/vendor
	$(CC) $(STD) $(HARDEN) $(CFLAGS) -Ivendor/monocypher -c $< -o $@

build/sign.o: src/sign.c include/mqpost.h src/internal.h
	@mkdir -p build
	$(CC) $(STD) $(HARDEN) $(CFLAGS) -Ivendor/monocypher -c $< -o $@

build/libmqpost.a: $(LIBOBJ)
	@mkdir -p build
	ar rcs $@ $^

build/mqpost: src/main.c build/libmqpost.a
	$(CC) $(STD) $(HARDEN) $(CFLAGS) $(LDHARDEN) -o $@ src/main.c build/libmqpost.a

TESTSRC := $(wildcard tests/test_*.c) tests/take_body.c
TESTBIN := $(TESTSRC:tests/%.c=build/tests/%)
SAN     := -fsanitize=address,undefined -fno-sanitize-recover=all -g

build/tests/%: tests/%.c tests/tap.h src/internal.h build/libmqpost.a
	@mkdir -p build/tests
	$(CC) $(STD) $(CFLAGS) -Isrc -Ivendor/monocypher -o $@ $< build/libmqpost.a

# V-031: the watch test with the poll fallback only.
build/tests/test_watch_poll: tests/test_watch.c tests/tap.h $(LIBSRC) $(VENDOR) src/internal.h include/mqpost.h
	@mkdir -p build/tests
	$(CC) $(STD) $(CFLAGS) -DMQ_POLL_ONLY -Isrc -Ivendor/monocypher -o $@ tests/test_watch.c $(LIBSRC) $(VENDOR)

# V-086: the parser with the sanitizers, in a build of its own.
build/tests/fuzz_parse: tests/fuzz_parse.c src/message.c src/address.c src/wasmlimit.c src/internal.h
	@mkdir -p build/tests
	$(CC) $(STD) $(CFLAGS) $(SAN) -Isrc -o $@ tests/fuzz_parse.c src/message.c src/address.c src/wasmlimit.c

# WebAssembly modules: the examples and the modules of the dispatcher
# tests (V-050 to V-054, V-093). With WASI_SDK and IWASM set, make test
# runs the dispatcher with the real runtime; without them, those SKIP.
WASI_SDK ?=
IWASM    ?= iwasm
WASM_CC   = $(WASI_SDK)/bin/clang --target=wasm32-wasip1 --sysroot=$(WASI_SDK)/share/wasi-sysroot -O2
WASM     := $(if $(WASI_SDK),build/wasm/add.wasm build/wasm/escape.wasm build/wasm/hog.wasm build/wasm/loop.wasm)

build/wasm/add.wasm: examples/add.c
	@mkdir -p build/wasm
	$(WASM_CC) -o $@ $<

build/wasm/%.wasm: tests/wasm/%.c
	@mkdir -p build/wasm
	$(WASM_CC) -o $@ $<

wasm: $(WASM)

# V-150: libFuzzer targets for each parser of input from another party,
# with ASan and UBSan, from the seeds in tests/fuzz/corpus (copied, so the
# fuzzer never writes into the source). make fuzz FUZZ_TIME=60
FUZZ_TIME    ?= 60
FUZZ_TARGETS := message address verify wasm deliver
FUZZ_BIN     := $(FUZZ_TARGETS:%=build/fuzz/fuzz_%)
FUZZ_CFLAGS  := -std=c99 -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -Ivendor/monocypher -g -O1 \
                -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all

build/fuzz/fuzz_%: tests/fuzz/fuzz_%.c $(LIBSRC) $(VENDOR) src/internal.h include/mqpost.h
	@mkdir -p build/fuzz
	clang $(FUZZ_CFLAGS) -o $@ $< $(LIBSRC) $(VENDOR)

fuzz: $(FUZZ_BIN)
	@status=0; for t in $(FUZZ_TARGETS); do \
	    rm -rf build/fuzz/corpus-$$t; cp -r tests/fuzz/corpus/$$t build/fuzz/corpus-$$t; \
	    echo "# fuzz_$$t for $(FUZZ_TIME) s"; \
	    if build/fuzz/fuzz_$$t -max_total_time=$(FUZZ_TIME) -print_final_stats=1 \
	        -artifact_prefix=build/fuzz/crash-$$t- build/fuzz/corpus-$$t > build/fuzz/fuzz_$$t.log 2>&1; then \
	        echo "ok - V-150 coverage-fuzz: fuzz_$$t, $$(grep -o 'stat::number_of_executed_units: *[0-9]*' build/fuzz/fuzz_$$t.log | grep -o '[0-9]*$$') runs, no report"; \
	    else echo "not ok - V-150 coverage-fuzz: fuzz_$$t (build/fuzz/fuzz_$$t.log)"; status=1; fi; \
	done; exit $$status

# V-151: the static analyzers of gcc and clang on src/ (not vendor/). A
# warning fails the target.
analyze:
	@out=$$(for f in $(SRC); do \
	    gcc -std=c99 -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -Ivendor/monocypher -O1 -fanalyzer -c $$f -o /dev/null 2>&1; \
	    clang -std=c99 -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -Ivendor/monocypher --analyze $$f -o /dev/null 2>&1; \
	done | grep 'warning:'); \
	if [ -n "$$out" ]; then echo "$$out"; echo "not ok - V-151 static-analysis"; exit 1; fi; \
	echo "ok - V-151 static-analysis: gcc -fanalyzer and clang --analyze, no warning"

# Uninitialized reads, which ASan does not see: valgrind on the library tests.
VALGRIND_TESTS := test_parse test_sign test_flow
valgrind: $(VALGRIND_TESTS:%=build/tests/%)
	@status=0; for t in $(VALGRIND_TESTS); do \
	    if valgrind -q --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=definite \
	        build/tests/$$t > build/tests/$$t.valgrind 2>&1; then echo "ok - valgrind: $$t"; \
	    else echo "not ok - valgrind: $$t (build/tests/$$t.valgrind)"; status=1; fi; \
	done; exit $$status

# Each test program and script prints TAP; a failure fails the target.
test: export MQPOST_TEST_WASM = $(if $(WASI_SDK),$(CURDIR)/build/wasm)
test: export MQPOST_TEST_IWASM = $(if $(findstring /,$(IWASM)),$(abspath $(IWASM)),$(IWASM))
test: all $(TESTBIN) build/tests/test_watch_poll build/tests/fuzz_parse $(WASM)
	@status=0; \
	for t in build/tests/test_* build/tests/fuzz_parse; do \
	    echo "# $$t"; $$t || status=1; \
	done; \
	for t in tests/*.sh; do \
	    echo "# $$t"; sh $$t || status=1; \
	done; \
	exit $$status

# The spec gate: the three linters must pass with no warnings.
lint:
	$(EARS) lint --strict $(SPEC)
	python3 -I "$$(blueprint path ears-lint)" --strict $(SPEC)
	python3 -I "$$(blueprint path ste-lint)" --blueprint-spec $(SPEC)

# All the checks of a change: the tests with gcc, clang, the sanitizers,
# and the poll fallback; valgrind; the static analyzers; the fuzzers (10 s
# each here; V-150 asks for 60: make fuzz); then the spec. A stand-in for
# continuous integration.
SANFLAGS := -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all
CHECK_FUZZ_TIME ?= 10
check:
	$(MAKE) clean && $(MAKE) test CC=gcc
	$(MAKE) clean && $(MAKE) test CC=clang
	$(MAKE) clean && $(MAKE) test CFLAGS="$(SANFLAGS)"
	$(MAKE) clean && $(MAKE) test CFLAGS="-O2 -DMQ_POLL_ONLY"
	$(MAKE) clean && $(MAKE) all && $(MAKE) valgrind
	$(MAKE) analyze
	$(MAKE) fuzz FUZZ_TIME=$(CHECK_FUZZ_TIME)
	$(MAKE) lint

install: all
	mkdir -p $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/lib $(DESTDIR)$(PREFIX)/include \
	         $(DESTDIR)$(PREFIX)/share/man/man1
	cp build/mqpost $(DESTDIR)$(PREFIX)/bin/mqpost
	cp build/libmqpost.a $(DESTDIR)$(PREFIX)/lib/libmqpost.a
	cp include/mqpost.h $(DESTDIR)$(PREFIX)/include/mqpost.h
	chmod 0755 $(DESTDIR)$(PREFIX)/bin/mqpost
	cp doc/mqpost.1 $(DESTDIR)$(PREFIX)/share/man/man1/mqpost.1
	chmod 0644 $(DESTDIR)$(PREFIX)/lib/libmqpost.a $(DESTDIR)$(PREFIX)/include/mqpost.h \
	           $(DESTDIR)$(PREFIX)/share/man/man1/mqpost.1

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/mqpost $(DESTDIR)$(PREFIX)/lib/libmqpost.a \
	      $(DESTDIR)$(PREFIX)/include/mqpost.h $(DESTDIR)$(PREFIX)/share/man/man1/mqpost.1

clean:
	rm -rf build
