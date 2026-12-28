# mqmail — notes for a coding session

mqmail is a small, single-purpose tool: mailboxes and message queues for
functions, in POSIX C, with WebAssembly functions addressed by URI (with
arity, as in Erlang). Read these first, in order:

1. `spec/requirements.req` — the requirements and their Verify blocks
   (BluePrint format, EARS, Simplified Technical English).
2. `spec/design.md` — the design and the decisions; **Open** items are not
   decided yet: ask the owner.
3. `spec/risks.md` — the risks (restarts, stale messages, poison pills,
   memory safety, files, functions, other machines) and the requirement
   that tests each mitigation. Keep it current with each change.
4. `spec/blueprint-prompt.md` and `spec/blueprint-specification.md` — how
   specs, tests, and code go together here.
5. `include/mqmail.h` — the draft C API.

## How to work

- The spec comes first. A change of behavior starts as a change to
  `spec/requirements.req` (and passes `make lint`), then a test, then code.
- Each Verify block becomes a test in `tests/` with its V- id in the test
  name; `make test` prints TAP.
- C99 and POSIX.1-2008 only (`-std=c99 -D_POSIX_C_SOURCE=200809L -Wall
  -Wextra -Werror`). inotify and kqueue only behind the watch interface,
  with the poll fallback (`-DMQ_POLL_ONLY`).
- No dependencies for the core. Monocypher (one vendored C file) for
  signatures; a WASI runtime (`iwasm` from WAMR) only for the dispatcher.
- Small steps: the mailbox core (send, take, finish, return) first, then
  watch, addresses, the command, then the dispatcher, then signatures.

## Commands

```
make          # mqmail and libmqmail.a
make test     # the tests (TAP)
make lint     # the spec: ears, ears-lint, ste-lint
make check    # all of it: gcc, clang, sanitizers, poll-only, then lint
```

`make lint` needs an `ears` binary on the PATH, or `make lint EARS=/path/to/ears`.
`make test WASI_SDK=/path/to/wasi-sdk IWASM=/path/to/iwasm` also runs the
dispatcher tests with the real runtime; without them, those tests SKIP.
