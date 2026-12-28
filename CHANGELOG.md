# Changelog

All important changes to mqpost are in this file. The format is
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and mqpost uses
[Semantic Versioning](https://semver.org/).

## [Unreleased]

### Changed

- `make test IWASM=...` takes a relative path to iwasm too (the Makefile
  makes it absolute); before, the dispatcher tests failed with exit 127.
- The project is mqpost now; it was mqmail (and before that, mqbox). The
  command, the library (libmqpost.a, mqpost.h), the macros (MQPOST_*),
  the environment (MQPOST_ROOT, MQPOST_RUNTIME), the ephemeral root
  ($TMPDIR/mqpost-UID), the envelope line (mqpost-envelope), the notice
  mailbox and types (mqpost, mqpost.bounce), and the Message-IDs
  (@mqpost) have the new name. The C functions (mq_*) and the addresses
  (mq://) keep theirs. Version 0.1.0 is the last one named mqmail.

### Added

- The MIT licence (LICENSE), and a GitHub Actions workflow that runs
  `make` and `make test` with gcc and with clang.
- An outbox checks the signature of each signed message, at the send
  and when the courier takes it, with the `key =` lines of hosts.conf
  (REQ-140 to REQ-142). With no key, a signed message is refused.
- Security testing (REQ-150 to REQ-152): libFuzzer targets with ASan
  and UBSan for the message, envelope, address, signature, module, and
  delivery parsers (`make fuzz`); the static analyzers of gcc and clang
  (`make analyze`); valgrind (`make valgrind`); a hardened default build
  (stack protector, FORTIFY_SOURCE, full RELRO, PIE). All are in
  `make check`.
- spec/threat-model.md (STRIDE, and a crypto inventory) and SECURITY.md
  (safe use, a stolen key, the dependencies).
- A signature file can be 131072 bytes (REQ-153), so the largest
  post-quantum signature in base64 fits.
- The docs give only hybrid post-quantum key exchanges for SSH, at both
  ends, so a link never falls back to a classical one.

### Fixed

- The objects of the build did not depend on src/internal.h, so a change
  there did not build them again.
- Static analysis: a qsort of a NULL array for an empty folder; a static
  header struct that kept pointers to the stack of a caller; a dup2 of
  -1 when /dev/null does not open; errno read after a call that does not
  set it.

## [0.1.0] - 2026-12-28

The first version: each requirement in spec/requirements.req has code
and a test. See doc/plan.md for the next steps.

### Added

- `mqpost ls` and mq_list; `mqpost --version` and MQPOST_VERSION.
- The specification: requirements, design, risks, and a draft C API.
- REQ-095 and the lease: a message in cur belongs to its receiver until
  its lease ends. The default lease is 300 s.
- The keys lease, message_limit, and max_age in box.conf.
- A note in the design: a bridge to AMQP is possible later. It is not
  planned for the first version.

- The mailbox core in C: send, take, finish, and return, with leases,
  try counts, the folder dead, size and message limits, and the cleanup
  of tmp. The library is libmqpost.a.
- The parser of messages, with a closed header set and limits on lines
  and headers. A fuzzer tests it with the sanitizers.
- The parser of addresses.
- The command mqpost: send, take, finish, return, count, show, header,
  and body.
- mq_deliver and `mqpost send --raw`: send a whole message as it is.
- Tests in TAP for each Verify block of the core.
- Watch: inotify on Linux, kqueue on the BSDs and macOS, and a poll each
  1 s with `-DMQ_POLL_ONLY` or with neither. The command `mqpost watch`.
- mq_open_address and the arity check for functions.
- Bounces: a message that goes to dead (expired, too old, or too many
  tries) sends a bounce to its Reply-To or its From.
- The duplicate check: a take finishes a copy of a message in done
  without a delivery.
- mq_clean and `mqpost clean`; mq_peek.
- The dispatcher: mq_dispatch and `mqpost dispatch [-j N] [--once]
  [--runtime PATH]`. It runs each function with an external WASI runtime,
  sends the result to Reply-To, stops a run at its time limit, and pauses
  a function after 3 failures in 60 s.
- The keys time_limit and memory_limit in box.conf.
- The memory limit of a function: the dispatcher runs a copy of the
  module with a memory maximum that is no more than the limit.
- An example function (examples/add.c) and test modules in tests/wasm.
  `make test WASI_SDK=... IWASM=...` runs the dispatcher tests with the
  real runtime.
- Signatures: mq_keygen, mq_public_key, mq_sign, and `mqpost keygen`,
  `pubkey`, and `sign`. A mailbox with signatures=yes accepts only a
  message with a good Ed25519 signature from a key in keys=, and refuses
  a Message-ID that it got before (the folder got).
- Monocypher 4.0.3 in vendor/monocypher, with its licence.
- The fuzzer also tests the module rewriter of the memory limit.

- REQ-096: the names functions and data are not mailboxes.
- REQ-097: a mailbox name SERVICE.FUNCTION.ARITY has the arity check also
  when a sender uses the name in place of the address.
- `make install` and `make uninstall` (PREFIX, DESTDIR).
- Tests for types=, for the dispatcher as a daemon (SIGTERM), and for -j.
- The flag MQ_EXISTING for mq_open: open a mailbox only if it is there.
- A man page, doc/mqpost.1; `make install` installs it.
- A test with crashes at random: 8 receivers and 2000 messages, and each
  message is in done one time.

- Busy: the exit code 5 (MQ_EBUSY) for a refusal that can change later;
  byte_limit and reserve in box.conf.
- Keys: `Signature: ALG:KEYID:SIG`, keys as `ALG:BASE64[@YYYY-MM-DD]`, a
  table of algorithms, a check of the signature again at a take, and the
  date window. `mqpost clean` removes old replay records.
- A backoff for each return, and order=strict or order=skip.
- The breaker of a function, and `mqpost resume`. A systemd unit in doc/.

- Between machines: the outbox out.HOST, `mqpost courier` with the
  transports of hosts.conf, and `mqpost receive` for the other side (no
  relay, no From of this host). `local =` in hosts.conf names this host.
- Quotas for each sender (key id or peer), and no backscatter: no bounce
  to another host for a message with no good signature.

- Signature files (REQ-116 to REQ-119): the signature of a message is
  the file sig/HASH of its mailbox (BLAKE2b-256 of the whole message),
  written before the message is in new. Between hosts, a message and its
  signature go in one envelope, read by the lengths of its parts.
  `mqpost sign` writes an envelope; `send --raw` and `receive` take one.
  A signature of any size fits, and each header line keeps 998 bytes.

### Changed

- box.conf has one `key=` line for each key; `keys=` is refused.
- A message has no Signature header: the header set does not have it.
- V-089: the message limit gives the exit code 5, not 3.
- A function is not paused until a restart: its breaker opens and
  closes (REQ-124 to REQ-128).

- REQ-023: a take gives a message in cur only after its lease ends, so
  that a second receiver does not take a message that a live receiver
  handles.
- `make CFLAGS=...` keeps the required flags of REQ-071.
- The dispatcher opens each mailbox of a function one time, not each
  0.5 s.

### Fixed

- The dispatcher did not run again a message that a crashed worker left
  in cur. Now it also starts a worker for a message in cur whose lease
  ended.
- mq_dispatch kept its signal handlers after it returned. Now it puts
  back the handlers of the caller.
- `mqpost finish` and `mqpost return` on a wrong path made a mailbox
  there. Now they exit 1.

[Unreleased]: https://github.com/bigattichouse/mqpost/compare/v0.1.0...HEAD
[0.1.0]: https://github.com/bigattichouse/mqpost/releases/tag/v0.1.0
