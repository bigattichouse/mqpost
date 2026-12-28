# mqmail — build, test, and check the spec.
CC      ?= cc
CFLAGS  ?= -O2
CFLAGS  += -std=c99 -pedantic -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -Iinclude
SRC     := $(wildcard src/*.c)
LIBSRC  := $(filter-out src/main.c,$(SRC))
LIBOBJ  := $(LIBSRC:src/%.c=build/%.o)
SPEC    := spec/requirements.req
EARS    ?= ears

.PHONY: all test lint clean
all: build/mqmail build/libmqmail.a

build/%.o: src/%.c include/mqmail.h
	@mkdir -p build
	$(CC) $(CFLAGS) -c $< -o $@

build/libmqmail.a: $(LIBOBJ)
	@mkdir -p build
	ar rcs $@ $^

build/mqmail: src/main.c build/libmqmail.a
	$(CC) $(CFLAGS) -o $@ src/main.c build/libmqmail.a

test: all
	@for t in tests/*.sh; do [ -f "$$t" ] && sh "$$t"; done; true

# The spec gate: the three linters must pass with no warnings.
lint:
	$(EARS) lint --strict $(SPEC)
	python3 -I "$$(blueprint path ears-lint)" --strict $(SPEC)
	python3 -I "$$(blueprint path ste-lint)" --blueprint-spec $(SPEC)

clean:
	rm -rf build
