# mqmail — build, test, and check the spec.
CC      ?= cc
CFLAGS  ?= -O2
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

.PHONY: all test lint clean wasm install uninstall check
all: build/mqmail build/libmqmail.a

build/%.o: src/%.c include/mqmail.h
	@mkdir -p build
	$(CC) $(STD) $(CFLAGS) -c $< -o $@

# Monocypher (vendored, spec/design.md): its own flags are the same.
build/vendor/%.o: vendor/monocypher/%.c vendor/monocypher/monocypher.h
	@mkdir -p build/vendor
	$(CC) $(STD) $(CFLAGS) -Ivendor/monocypher -c $< -o $@

build/sign.o: src/sign.c include/mqmail.h src/internal.h
	@mkdir -p build
	$(CC) $(STD) $(CFLAGS) -Ivendor/monocypher -c $< -o $@

build/libmqmail.a: $(LIBOBJ)
	@mkdir -p build
	ar rcs $@ $^

build/mqmail: src/main.c build/libmqmail.a
	$(CC) $(STD) $(CFLAGS) -o $@ src/main.c build/libmqmail.a

TESTSRC := $(wildcard tests/test_*.c) tests/take_body.c
TESTBIN := $(TESTSRC:tests/%.c=build/tests/%)
SAN     := -fsanitize=address,undefined -fno-sanitize-recover=all -g

build/tests/%: tests/%.c tests/tap.h src/internal.h build/libmqmail.a
	@mkdir -p build/tests
	$(CC) $(STD) $(CFLAGS) -Isrc -Ivendor/monocypher -o $@ $< build/libmqmail.a

# V-031: the watch test with the poll fallback only.
build/tests/test_watch_poll: tests/test_watch.c tests/tap.h $(LIBSRC) $(VENDOR) src/internal.h include/mqmail.h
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

# Each test program and script prints TAP; a failure fails the target.
test: export MQMAIL_TEST_WASM = $(if $(WASI_SDK),$(CURDIR)/build/wasm)
test: export MQMAIL_TEST_IWASM = $(IWASM)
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

# All the checks of a change: the tests with gcc, clang, and the
# sanitizers, then the spec. A stand-in for continuous integration.
SANFLAGS := -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all
check:
	$(MAKE) clean && $(MAKE) test CC=gcc
	$(MAKE) clean && $(MAKE) test CC=clang
	$(MAKE) clean && $(MAKE) test CFLAGS="$(SANFLAGS)"
	$(MAKE) clean && $(MAKE) test CFLAGS="-O2 -DMQ_POLL_ONLY"
	$(MAKE) clean && $(MAKE) all
	$(MAKE) lint

install: all
	mkdir -p $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/lib $(DESTDIR)$(PREFIX)/include \
	         $(DESTDIR)$(PREFIX)/share/man/man1
	cp build/mqmail $(DESTDIR)$(PREFIX)/bin/mqmail
	cp build/libmqmail.a $(DESTDIR)$(PREFIX)/lib/libmqmail.a
	cp include/mqmail.h $(DESTDIR)$(PREFIX)/include/mqmail.h
	chmod 0755 $(DESTDIR)$(PREFIX)/bin/mqmail
	cp doc/mqmail.1 $(DESTDIR)$(PREFIX)/share/man/man1/mqmail.1
	chmod 0644 $(DESTDIR)$(PREFIX)/lib/libmqmail.a $(DESTDIR)$(PREFIX)/include/mqmail.h \
	           $(DESTDIR)$(PREFIX)/share/man/man1/mqmail.1

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/mqmail $(DESTDIR)$(PREFIX)/lib/libmqmail.a \
	      $(DESTDIR)$(PREFIX)/include/mqmail.h $(DESTDIR)$(PREFIX)/share/man/man1/mqmail.1

clean:
	rm -rf build
