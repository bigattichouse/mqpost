# mqpost — plan

Version 0.1.0 (2026-12-28) has code and a test for each requirement in
`spec/requirements.req`. This file lists the work that is next, in order.
Each step starts in the spec, as `CLAUDE.md` says.

## 1. Checks that need another machine

These are not done yet. They need no change to the design, only a
machine of the right kind. Write each result in this file.

### 1a. Build and test on a BSD and on macOS (REQ-071, REQ-030)

The code is POSIX.1-2008, but it was built and tested on Linux only. The
kqueue backend of watch (`src/watch.c`) has never been compiled.

On FreeBSD (or OpenBSD, NetBSD) and on macOS:

1. Install a C99 compiler and `make` (on the BSDs, use `gmake`: the
   Makefile uses GNU make functions).
2. `make test`. Expect no `not ok` line.
3. Look at the result of `V-030 watch-latency` (kqueue) and of
   `V-031 poll-fallback`.
4. `make CFLAGS="-O2 -DMQ_POLL_ONLY" test`. Expect no `not ok` line.
5. If `strace` is not there, V-004 and V-117 SKIP. On the BSDs, check
   them by hand with `truss` (or `dtruss` on macOS): an `fsync` of the
   file, a `rename` into `new/`, an `fsync` of `new/`; the rename into
   `sig/` before the rename into `new/`.
6. With `iwasm` and wasi-sdk for that system:
   `make test WASI_SDK=... IWASM=...`. Expect no `SKIP`.

### 1a'. Build and test with musl and busybox (Alpine)

A second C library and a second `/bin/sh` find code that depends on
glibc and tests that depend on GNU tools. The script is ready; it needs a
user who can use Docker:

```
docker run --rm --cap-add SYS_PTRACE -v "$PWD":/src:ro \
    -v "$PWD/tests/ports/alpine.sh":/alpine.sh:ro alpine:3 sh /alpine.sh
```

Expect no `not ok` line. A test that fails only there can use a GNU
option of a tool (the tests use POSIX `touch -t`, not GNU `touch -d`);
change the test, not the code.

### 1b. The courier between two real machines (REQ-100 to REQ-107, REQ-118)

The tests use two roots on one machine and `mqpost receive` as the
transport. On two machines, A ("laptop") and B ("far"):

1. On both: `make install`. Make a user `mq` on B.
2. On A: `ssh-keygen -t ed25519 -f ~/.ssh/mqpost` (no passphrase, or an
   agent).
3. On B, in `~mq/.ssh/authorized_keys`, one line:
   `restrict,command="mqpost receive --peer laptop" ssh-ed25519 AAAA...`
4. On A, in `ROOT/hosts.conf`:
   ```
   local = laptop
   far = ssh -T -i ~/.ssh/mqpost -o BatchMode=yes -o KexAlgorithms=mlkem768x25519-sha256,sntrup761x25519-sha512@openssh.com mq@far.example mqpost receive
   ```
   On B, in `ROOT/hosts.conf`: `local = far`.
5. Check the key exchange: `ssh -v -i ~/.ssh/mqpost mq@far.example 2>&1 |
   grep 'kex: algorithm'`. Expect `mlkem768x25519-sha256` (OpenSSH 10) or
   `sntrup761x25519-sha512` (OpenSSH 9). With an older OpenSSH, update it.
   Put the `KexAlgorithms` line of SECURITY.md in B's `sshd_config` (a
   global line, or a second sshd for `mq`), and check that a classical key
   exchange fails:
   `ssh -o KexAlgorithms=curve25519-sha256 -i ~/.ssh/mqpost mq@far.example`
   must stop with "no matching key exchange method".
6. On A: `echo hi | mqpost send mq://far/notes --from mq://local/me`, then
   `mqpost courier --once`. On B: `mqpost take notes` gives the message.
7. On B, try a shell with the key: `ssh -i ~/.ssh/mqpost mq@far.example
   sh`. Expect no shell: the forced command runs and reads stdin.
8. Stop B's network, send from A, run the courier: the message stays in
   `out.far/new` with a try count of 1. Start the network, run the
   courier again: the message arrives.
9. With signatures: `mqpost keygen` on A; put `key=` of its public key in
   the box.conf of `notes` on B with `signatures=yes`; send with
   `mqpost sign KEY < msg | mqpost send --raw mq://far/notes`. Expect the
   message and its file in `sig/` on B.

### 1c. The two tests that need root

- V-088 disk-full uses `RLIMIT_FSIZE`. With root, make a small file
  system (a 1 MiB loop device or tmpfs), put a mailbox on it, fill it to
  4 KiB free, and send 64 KiB: expect the exit code 1, and no file in
  `tmp/` or `new/`.
- V-092 ephemeral-owner tests the mode only. With root, make
  `/tmp/mqpost-UID` as another user with the mode 0700, then send as the
  user: expect the exit code 4.

## 2. Small work

- Done (2026-12-28): security testing per blueprint-security: a threat
  model, libFuzzer targets, static analysis, valgrind, a hardened build,
  SECURITY.md. Next: run `make fuzz FUZZ_TIME=3600` from time to time and
  keep the corpus that grows (`build/fuzz/corpus-*`) as new seeds.

- A take reads all of `new/` (about 2.5 ms for 10000 messages; V-021).
  A cache of names must not break REQ-020 (a returned message comes
  first); measure before a change.
- The library is not safe for threads: now written in `mqpost.h`. Make
  the counter safe if a user needs threads.
- Done: `doc/mqpost-courier.service`, the courier as a service.
- Done: `make check` runs all the builds of `make test` (gcc, clang, the
  sanitizers, poll-only) and `make lint`. Continuous integration on a
  server runs it on Linux and on a BSD (there is no remote yet).

## 3. Later (decided: not now)

- **Post-quantum signatures.** The plan is the hybrid `ed25519+mldsa65`
  (both signatures must be good), with mldsa-native (PQ Code Package),
  vendored and pinned like Monocypher. The signature file and the
  envelope hold a signature of each size. Do this sooner if mqpost signs
  things that live long, for example the modules of functions.
- **End-to-end encryption.** The header name `Encryption:` is kept:
  X25519 with XChaCha20-Poly1305 (Monocypher), then a hybrid with
  ML-KEM.
- **An AMQP bridge.** Not designed.
- **More transports** (TLS 1.3 with X25519MLKEM768, NNCP): a new command
  in `hosts.conf`, with no change to mqpost.

## 4. Open in the design

- Restart strategies of OTP past the breaker (one_for_all, rest_for_one).
- (Decided 2026-12-28: an outbox checks signatures, REQ-140 to REQ-142.)
