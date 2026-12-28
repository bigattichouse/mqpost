# mqmail — design

The requirements are in `requirements.req`. This document says how mqmail
meets them, and why. Decisions that are open are marked **Open**.

## The idea

A mailbox and message queue for functions, in the spirit of Erlang: each
function has a mailbox; senders drop messages in and move on; the function
works through its messages in order, one at a time. Names are URIs, and a
function's name carries its arity, as in Erlang (`add/2`):

```
mq://HOST/MAILBOX                    a mailbox
mq://HOST/SERVICE/FUNCTION/ARITY     a function of a service
```

The queue is Maildir (qmail, 1995): plain directories and atomic renames.
No daemon, no lock, no database. `ls` shows the queue, a backup takes it,
and a crash loses nothing that was written.

## On disk

```
ROOT/                                  $MQMAIL_ROOT, else ~/.local/share/mqmail
  notes/                               a mailbox (mode 0700)
    box.conf                           optional: limits and policy (below)
    tmp/   new/   cur/   done/   dead/
  notes.add.2/                         the mailbox of the function notes/add/2
  functions/notes/add.wasm             the module of that function
  data/notes/                          the data folder of the service notes
$TMPDIR/mqmail-UID/                     the root of the ephemeral mailboxes
```

- **Send:** write `tmp/NAME`, `fsync` it (durable mailboxes), `rename` into
  `new/NAME`, `fsync` the folder `new/` (REQ-004, REQ-010).
- **Take:** list `cur/` first for a message whose lease has ended (a crash
  left it there, REQ-023), else the oldest in `new/`; `rename` from `new/`
  into `cur/`. Two receivers can race for one file: `rename` succeeds for
  one of them only, and the other tries the next file (REQ-021).
- **Lease** (decision, 2026-12-27): a take sets the mtime of the file in
  `cur/` to now. A message in `cur/` belongs to its receiver until the
  lease ends (`lease=` in box.conf, default 300 s; REQ-095); after that,
  a take may claim it again, and that take counts as a try (REQ-080). A
  re-take renames the file within `cur/` (`T=` one higher) so that only
  one receiver wins it. A PID or a lock can't do this: the command's
  `take` exits as soon as it prints the path. A handler that runs longer
  than the lease can see its message given to another receiver
  (at-least-once; REQ-082).
- **Finish:** `rename` from `cur/` into `done/` (REQ-022). `done/` is the
  log; a cleaner (`mqmail clean --older-than`) removes old entries.
- **Return:** `rename` from `cur/` back into `new/` with the try count one
  higher (REQ-024); over the try limit, into `dead/` (REQ-025).

### Decisions for the core (2026-12-27)

- **A whole message as given:** `mq_deliver()` and `mqmail send --raw`
  take headers and a body, for a courier and for the tests of the parser
  (REQ-014, REQ-084, REQ-085). mqmail adds `Date:` and `Message-ID:` when
  they are missing, and keeps them when they are there.
- **The size limit** (REQ-013) counts the whole file, headers and body.
- **A take from an empty mailbox** prints nothing and exits 0, as above.
- **One handle, one thread:** the library keeps a per-process counter
  for the names; it is not safe for threads.
- **`signatures=yes`** makes `mq_open` fail (`ENOTSUP`) until REQ-061 is
  built, so a mailbox is never less safe than its box.conf says.
- **Watch** prints the path in `new/` of the oldest message and does not
  claim it; `mqmail take` claims it. `mq_peek()` is the same in C.
- **Functions:** `mq_open_address()` opens the mailbox of an address. For
  a function, each send has exactly ARITY argument lines (else refused),
  and mqmail adds `Args:`. `mq_deliver()` checks `Args:`, the arity, and
  the lines of the body. `Date:` and `Expires:` must parse as dates.
- **Checks at a take:** after the rename into `cur/`, mqmail reads the
  headers. A Message-ID already in `done/` is finished with no delivery
  (REQ-082); a message past `Expires:` (REQ-026) or older than `max_age`
  by its `Date:` (REQ-083) goes to `dead/`. Each move to `dead/`, also
  over the try limit, sends a bounce, but never for a bounce.
- **The ID index:** `mq_finish` appends the Message-ID to
  `done/.id.HASH` (a dot name, so not a message; the full ID decides, so
  a hash collision never drops a message). `mqmail clean` removes old
  index files with the old messages, so the duplicate check covers the
  time that `done/` keeps.
- **Reserved names** (REQ-096): `functions` and `data` are folders of the
  root, not mailboxes; `mq_open` refuses them.
- **The arity by name** (REQ-097): a mailbox name SERVICE.FUNCTION.ARITY
  (three parts, the last in digits) is the mailbox of a function, also
  when it is opened by its name, so the arity check always applies.
- **Tests that the machine limits:** V-088 uses `RLIMIT_FSIZE` (a short
  write, `EFBIG`) in place of a full file system; V-092 tests the mode, not
  another owner (that needs a second user).

### File names

`SECONDS.MICROS.SEQ.PID.HOST,T=TRIES` — SECONDS (10 digits), MICROS (6)
and SEQ (6) have a fixed width, so a sort of the names is the send order
(REQ-012); SEQ is a per-process counter, so two messages in one
microsecond still sort and stay unique (REQ-011). The Message-ID is
`<SECONDS.MICROS.SEQ.PID.HOST@mqmail>`. A sender never uses a time at or
before the newest name in `new/` and `cur/`, or its own last name: it
steps one microsecond past it (REQ-090). The try count is in the
name, so a return is one rename and the file never changes after it is in
`new/`. (Maildir puts flags after `:2,`; a colon is not portable to every
filesystem, so mqmail uses `,T=`.)

### Durable and ephemeral

A durable mailbox lives under ROOT and is fsynced. An ephemeral mailbox
(`--ephemeral`, `MQ_EPHEMERAL`) lives under `$TMPDIR/mqmail-UID/` (mode
0700, owned by the user, checked on each open), is not fsynced, and goes
away when the system clears its temporary directory (REQ-003). The same
name can't be both: the first create decides, and `box.conf` records it.

## Messages

Like mail (RFC 5322 style), with a closed header set (REQ-014):

```
From: mq://laptop/notes
To: mq://local/notes/add/2
Date: Sun, 27 Dec 2026 18:40:00 +0000
Message-ID: <1798418400.000123.0001.4211.laptop@mqmail>
In-Reply-To: <...>            (optional: a reply or a bounce)
Reply-To: mq://laptop/notes   (optional: where the result goes)
Expires: Sun, 27 Dec 2026 18:45:00 +0000   (optional)
Type: notes.add               (what the body is; the receiver may require one)
Args: 2                       (for a function: the number of arguments)

2
3
```

For a function, the body is the arguments, one per line (`Args:` must
match the arity of the address, REQ-041). Otherwise the body is free text,
up to the size limit (REQ-013; default 64 KiB).

**Bounces** (REQ-026): a message past its `Expires:` goes to `dead/`, and a
message of `Type: mqmail.bounce` goes to the `Reply-To:` (else the `From:`)
mailbox with `In-Reply-To:` set. A message never vanishes without a word.

## Watching

`mqmail watch BOX` and `mq_watch()` wake on a new file in `new/`: inotify
on Linux, kqueue on the BSDs and macOS, both behind one interface; with
neither, a poll every 1 s (REQ-030, REQ-031). The build picks the backend;
`-DMQ_POLL_ONLY` forces the poll for the portability test (REQ-071).

## Functions and the dispatcher

`mqmaild` (or `mqmail dispatch`) watches the mailbox of each function in
`functions/`, takes a message, and runs the module:

- The module is a WASI command (`_start`): the arguments of the message are
  its argv, and what it writes to stdout is the result (REQ-050). A
  non-zero exit or a trap is a failure: the message returns (REQ-024).
- The result goes to `Reply-To:` as a message with `In-Reply-To:` (REQ-051),
  like a `gen_server:call`; without `Reply-To:` it is a cast.
- The sandbox (REQ-052): the module sees only `data/SERVICE/` as its one
  directory, no sockets, no environment. The time limit (REQ-053) stops it.
- **Decision:** run modules with an external WASI runtime first (WAMR's
  `iwasm`, Apache-2.0: `iwasm --dir=data/SERVICE --addr-pool= module.wasm
  args...`), one process per message: simple, isolated, and easy to kill.
  Embedding a runtime (WAMR or wasm3, MIT) is a later step, for speed.
- One function handles one message at a time, in order, like an Erlang
  process. Different functions run in parallel (a worker per mailbox, up
  to `-j N`).

Supervision (as OTP, with a circuit breaker; decisions 2026-12-28):

- **Backoff** (REQ-120, REQ-121): a return sets the mtime of the file in
  `new/` to the time of its next try: `backoff` (default 1 s) times 2 for
  each try before, up to `backoff_limit` (default 300 s), plus up to 25 %
  at random. A take does not give a file whose mtime is after now.
- **Order** (REQ-122, REQ-123): `order=strict` (the default) gives no
  message while the oldest one waits; `order=skip` gives the oldest one
  that does not wait. `mq_watch` wakes when a message is ready, not only
  when one is in `new/`.
- **The breaker** (REQ-124 to REQ-128): 3 failures in 60 s with no
  success between them open it. With `order=strict` each failure counts:
  a failing message holds the queue in that order anyway, so the breaker
  costs nothing, and a broken function stops in seconds and does not move
  each message into `dead/`. With `order=skip` only different
  Message-IDs count (REQ-128), so one bad message among good ones never
  opens it. (Decision 2026-12-28; the first form, "3 different messages"
  in each order, almost never opened in the order strict, because there a
  failing message reaches its try limit before the next one runs.) It is the file `.breaker` of the mailbox
  of the function (`until=` and `cooldown=`), so a restart of the
  dispatcher keeps it. When the cooldown (`cooldown=`, default 10 s) ends,
  one message runs: a success closes the breaker; a failure opens it
  again with two times the cooldown, up to 600 s. Each open and close
  sends a message to the mailbox `mqmail`. `mqmail resume ADDRESS`
  removes the file. One bad message alone does not open the breaker: its
  backoff and its try limit stop it.
- **The dispatcher process** runs under the supervisor of the system
  (systemd `Restart=on-failure`, launchd, runit); `doc/` has a unit file.
  All of its state is on disk, so a restart is safe.

**As built (2026-12-27):**

- The call is `RUNTIME --dir=ROOT/data/SERVICE MODULE ARG...` by
  `execve` with an empty environment, the data folder as the working
  folder, stdin and stderr on `/dev/null`, and its own process group, so
  that the time limit (`time_limit=` in the box.conf of the function,
  default 10 s) kills each process of the run. The runtime is `iwasm`,
  `--runtime PATH`, or `$MQMAIL_RUNTIME`.
- The parent looks for function mailboxes (a name SERVICE.FUNCTION.ARITY
  with a module) each 0.5 s and starts a worker for each one with a
  message in `new/`, up to `-j N` (default 4). A worker handles its
  messages in order and stops after 2 s with no message. `--once` stops
  the dispatcher when no message waits.
- A paused function stays paused until the dispatcher restarts.
- A result of 1 MiB or more is a failure. A reply has
  `Type: mqmail.reply` and is from the address of the function.
- **The memory limit** (REQ-093; decision 2026-12-27): the runtime gets a
  copy of the module, `functions/SERVICE/.FUNCTION.PAGES.wasm`, whose
  memory maximum is no more than `memory_limit` (default 64 MiB), so a
  `memory.grow` past it fails in the sandbox. This works with each
  runtime. A process limit does not: `RLIMIT_AS` crashes `iwasm`, which
  reserves 8 GB of guard pages, and `RLIMIT_DATA` does not count wasm
  memory (tested with WAMR 2.4.6). A module that imports its memory, has
  a 64-bit memory, or has a minimum over the limit fails without a run.
  `memory_limit=0` turns the limit off, as the owner of the box chooses.
- The sandbox of the files (REQ-052) is the runtime's `--dir`: tested
  with WAMR 2.4.6, a function opens its own data folder, and not another
  service's or `/etc`.
- Tested with WAMR `iwasm` 2.4.6 and wasi-sdk 35 (`make test WASI_SDK=...
  IWASM=...`).

## Between machines

(The first version was for one machine; the outbox and the courier are in
scope since 2026-12-28. See "Courier as built" below.) A message
to another HOST goes to the outbox mailbox `out.HOST`, and a courier (a
separate program; rsync, scp, or a small sender over SSH) moves it and
holds it until the other side is reachable, as UUCP and NNCP do. With
signatures (REQ-061), the receiving side checks each message against the
keys listed in `box.conf` before it is in `new/`.

**Courier as built (decisions 2026-12-28):**

- **The outbox** (REQ-100): `mq_open_address` of another host opens
  `out.HOST` with the To header unchanged. The prefix `out.` belongs to
  outboxes: a function of a service `out` is refused, and a name `out.*`
  is never a function name. A new outbox gets a box.conf for a host that
  can be off for days: `try_limit=100000`, `max_age=432000` (5 days, as
  Postfix's queue lifetime), `backoff_limit=600`.
- **The transport** (REQ-101): `ROOT/hosts.conf` has `HOST = COMMAND
  ARG...` lines. The courier runs the command with no shell (split at
  blanks) and the whole message on stdin, for example
  `far = ssh -T -o BatchMode=yes -o KexAlgorithms=mlkem768x25519-sha256,sntrup761x25519-sha512@openssh.com mq@far.example
  mqmail receive`. A new
  transport (TLS, NNCP, a USB stick) is a new command, not a change to
  mqmail. The `time_limit` of the outbox stops a transport that hangs.
- **Signed messages that leave** (REQ-140 to REQ-142; decision
  2026-12-28): an outbox checks the signature of each signed message, at
  the send and again when the courier takes it. Its keys are the `key =
  ALG:BASE64[@YYYY-MM-DD]` lines of `hosts.conf` (the keys that may sign
  a message that leaves this machine, for each outbox) and the `key=`
  lines of its own box.conf (for one host). With no key, a signed
  message is refused: a signature that mqmail can not check is not a good
  one. A message with no signature (a bounce, a plain send) passes; the
  other host decides about it.
- **The names of this machine:** `local = NAME...` in `hosts.conf` lists
  the names that other hosts use for this one (besides `local`,
  `localhost`, and the host name). A message that leaves gets the first
  one in place of `local` in `From:` and `Reply-To:`, so the other host
  can answer it, and does not refuse it as a From of itself (REQ-107).
- **The exit code of the transport** decides (REQ-102 to REQ-104): 0
  finish; 3 or 4 dead letter (with a bounce, see REQ-134); any other
  code, also 5 (busy) and 255 (ssh could not connect), a return with
  backoff (REQ-120).
- **`mqmail courier [HOST] [--once]`** takes from each outbox (or one)
  and runs the transport, one message at a time per host, in order.
- **`mqmail receive [--peer NAME]`** (REQ-105 to REQ-107) reads one whole
  message, refuses a To of another host or of an outbox (no relay) and a
  From of this host, and delivers to the To mailbox with `mq_deliver`'s
  checks (and signatures, where the box requires them). The far side
  limits the SSH key of each peer in `authorized_keys`:
  `restrict,command="mqmail receive --peer laptop" ssh-ed25519 AAAA...`.
  The key can deliver and do nothing else.
- **Post-quantum transport, no fallback** (blueprint-postquantum, rule
  2): OpenSSH 9.0 and later have the hybrid key exchange
  `sntrup761x25519-sha512`, and OpenSSH 9.9 and later
  `mlkem768x25519-sha256`. The transport offers only those two
  (`-o KexAlgorithms=`), and the `sshd_config` of the receiver accepts
  only those two (SECURITY.md), so a link with a classical key exchange
  fails. TLS 1.3 with X25519MLKEM768 can be a transport later, with no
  change to mqmail. The crypto inventory is in spec/threat-model.md.

**Keys as built (decisions 2026-12-28):**

- **The form** (REQ-110, REQ-111): `ALG:KEYID:SIG` in the signature
  file, for example `ed25519:0123456789abcdef:BASE64`. KEYID is the first 8 bytes,
  in hex, of the BLAKE2b-256 of the public key. A key is `ALG:BASE64`; a
  secret key file holds `ALG:BASE64` of the seed. sign.c has a table of
  algorithms (name, key and signature sizes, sign, verify); only
  `ed25519` is in it now. An unknown algorithm is refused.
- **Expiry** (REQ-112): a listed key can have an end date,
  `ALG:BASE64@YYYY-MM-DD`; it is good to the end of that day (UTC).
- **Revocation** is the removal of a key from `keys=` on the receiver; no
  message can change `keys=`. A take checks the signature again with the
  keys of now (REQ-113), so a removed key also stops its queued messages.
- **The date window** (REQ-114): `date_window=` (default 86400 s) for a
  mailbox with signatures; a signed Date more than that before or after
  now is refused. `mqmail clean` removes replay records older than two
  windows (REQ-115), so `got/` no longer grows without end.
- **Signature files and envelopes** (REQ-116 to REQ-119; decision
  2026-12-28, in place of a long `Signature:` header): a message file
  never holds its signature. The signature is the file
  `sig/HASH` of the mailbox, where HASH is the BLAKE2b-256 of the whole
  message file, in hex, and the file holds one line `ALG:KEYID:BASE64`
  (64 KiB at most). The signed bytes are the whole message file, with no
  change. The message parser never sees a signature, so each header line
  keeps 998 bytes (REQ-084), and the message is plain mail.
  - **One rename per message, as before:** `sig/` does not move. The
    message file does not change after it is in `new/` (the try count is
    in its name), so its hash finds its signature in `cur/` and `done/`.
  - **The order of a delivery** (REQ-117): the signature into
    `sig/.tmp.HASH`, fsync, rename to `sig/HASH`, and then the message as
    always. A crash between leaves only a signature with no message,
    which `clean` removes.
  - **The envelope** (REQ-118, REQ-119), the one stream for a message and
    its signature, read by lengths and not by a mark (the form that is
    safest to parse): the line `mqmail-envelope 1 MLEN SLEN` and a LF,
    then MLEN bytes of message and SLEN bytes of signature, and no more
    bytes. MLEN and SLEN are decimal, at most 9 digits, with no leading
    zero. `mqmail sign` writes an envelope; `send --raw` and `receive`
    take a message or an envelope; the courier sends an envelope when the
    message has a signature file. Each mailbox keeps the signature of an
    envelope that it accepts, so an outbox can pass it on.
  - **mqmail never changes a signed message:** an envelope with a
    signature must have its `Date:` and `Message-ID:` already.
  - `clean` removes the signature files older than its limit, but not
    the ones of a message that is still in `new/` or `cur/`.
- **Keys one per line:** `key=ALG:BASE64[@YYYY-MM-DD]`, one line for each
  key (a post-quantum public key is about 2.6 KB in base64). `keys=` with
  commas is gone. box.conf can be 64 KiB.
- **Post-quantum signatures, later** (decision 2026-12-28, by best
  practice): key exchange first (the SSH transport has it now), then
  signatures on the slower clock of CNSA 2.0, because a forgery needs a
  quantum computer at the time of the check, and a signed mqmail message
  lives one date window. The algorithm name `ed25519+mldsa65` is kept for
  the hybrid (both signatures must be good), with mldsa-native (PQ Code
  Package) as the planned code. Do it sooner if mqmail signs long-lived
  things, such as modules. The header name `Encryption:` is kept for
  end-to-end encryption later (X25519, then a hybrid with ML-KEM).

**Floods as built (decisions 2026-12-28):**

- **Busy** (REQ-130): `MQ_EBUSY`, exit code 5, for a refusal that can
  change: the message limit, the byte limit (`byte_limit=`, REQ-132), the
  disk reserve (`reserve=`, a percent of the file system, default 1,
  `fstatvfs`; REQ-131), and the quota (REQ-133). A courier keeps a
  message that gets 5 and tries again later.
- **The quota** (`quota=` messages per minute; REQ-133) is a token bucket
  per sender: the key id of a signed message, else the `--peer` of
  `mqmail receive`. A local send with no signature has no quota: it is
  the owner. The buckets are files in `quota/` of the mailbox, changed
  under an `fcntl` lock. A bounce counts against the quota of its target
  as the sender `mqmail.bounce`.
- **No backscatter** (REQ-134): a bounce goes to another host only when
  the message has a good signature now. `receive` refuses a From of this
  host (REQ-107), so a local bounce target is always a local sender.

**Later, not now** (2026-12-27): a bridge to AMQP, so that mqmail
mailboxes can speak to AMQP brokers and clients. Not designed and not
planned for the first version; nothing in the core depends on it.

## box.conf

```
durable=yes          # or no: ephemeral
size_limit=65536     # bytes
try_limit=5
lease=300            # seconds a taken message belongs to its receiver
order=strict         # or skip: while a returned message waits (REQ-122)
backoff=1            # seconds before the first retry; two times for each try
backoff_limit=300    # seconds, the longest backoff
byte_limit=0         # bytes in new/ at most; 0: no limit
reserve=1            # percent of the file system that stays free
quota=0              # messages per minute for each sender; 0: no quota
date_window=86400    # seconds, for signed messages
cooldown=10          # seconds, the first cooldown of the breaker of a function
time_limit=10        # for a function: seconds a run may take
memory_limit=67108864  # for a function: bytes
message_limit=0      # messages in new/ at most; 0: no limit
max_age=0            # seconds; older messages go to dead/; 0: no limit
signatures=no        # yes: only messages signed by a key in keys=
key=                 # ALG:BASE64[@YYYY-MM-DD]; one line for each key
types=               # if set, the only Type: values accepted
```

## The command and the library

```
mqmail send ADDRESS [--type T] [--from A] [--reply-to A] [--in-reply-to ID]
            [--expires SECS] [--ephemeral] [--raw] < body
mqmail take BOX            prints the path of the claimed message (nothing: empty)
mqmail finish PATH | return PATH
mqmail watch BOX [--timeout SECS]   waits for a message, prints its path in new/, exits
mqmail count BOX | ls BOX | show PATH | header PATH NAME | body PATH
                           ls: "FOLDER PATH" for new/ then cur/, oldest first
mqmail --version
mqmail dispatch [-j N] [--once] [--runtime PATH]   runs the functions
mqmail keygen FILE | pubkey FILE | sign FILE < message
mqmail clean BOX --older-than SECS   prints the number removed
```

Exit codes: 0 done, 1 error, 2 usage, 3 refused (size, headers, arity,
address, signature), 4 unsafe (a link, a wrong owner or mode), 5 busy (a
limit, the disk reserve, a quota: try again later).

```
mqmail courier [HOST] [--once]      moves the outboxes to their hosts
mqmail receive [--peer NAME]        one message on stdin, from a transport
mqmail resume ADDRESS               closes the breaker of a function
```

The C API is in `include/mqmail.h`; the command is a thin layer over it
(REQ-070).

## Security

- Folders 0700, files 0600, owner checked; a symbolic link anywhere in a
  mailbox path is refused (`O_NOFOLLOW`, `lstat`; REQ-060).
- Addresses are parsed strictly: letters, digits, `-`, `_`, `.` in a part;
  no empty part, no `.` or `..`, no percent-encoding (REQ-042).
- Signatures: Ed25519 over the whole message file, in a signature file
  of its own (see "Signature files and envelopes"); Monocypher (CC0 or
  BSD) as one vendored C file. Key rotation: see "Keys as built".

**Signatures as built (2026-12-27):**

- **The signed bytes** are the whole message file, byte for byte (see
  "Signature files and envelopes" above). The signature is
  Ed25519 (RFC 8032, SHA-512: Monocypher's `optional/monocypher-ed25519`)
  of those bytes; BASE64 is the 64 bytes in standard base64.
- **Keys:** a secret key is the base64 of a 32-byte seed in a file of
  mode 0600; a public key is the base64 of 32 bytes. `mqmail keygen FILE`
  makes a secret key and prints its public key; `mqmail sign FILE <
  message` adds `Date:` and `Message-ID:` when they are missing and
  writes an envelope of the message and its signature; `mqmail send
  --raw` delivers it.
- **A mailbox with `signatures=yes`** accepts only `mq_deliver` of a
  message with `Date:`, `Message-ID:`, and a good signature from a
  `key=` of its box.conf (REQ-061); `mq_send` to it is refused, because it can not sign.
  mqmail never adds a header to a signed message.
- **Replays** (REQ-094): the mailbox keeps the folder `got/`, with one
  file per Message-ID that it accepted, named by the BLAKE2b-256 of the
  ID and made with `O_EXCL`, so two copies at the same time can not both
  pass. `mqmail clean` does not remove `got/`: a replay must fail also
  after a clean (see risks.md).
- Vendored in `vendor/monocypher/` (4.0.3, SHA-512 checked against
  monocypher.org), with its licence.

## Prior art

- Maildir (D. J. Bernstein, qmail): the tmp/new/cur protocol.
- `nq` (Leah Neukirchen): a tiny file-based job queue in C.
- NNCP and UUCP: store and forward between machines.
- AtomVM: a small BEAM in C, for how OTP's pieces map onto C.
- Erlang/OTP: mailboxes, arity, `gen_server` call and cast, supervisors.

## Build

C99 with POSIX.1-2008 (`-std=c99 -D_POSIX_C_SOURCE=200809L -Wall -Wextra
-Werror`). `make` builds `mqmail` and `libmqmail.a`; `make test` runs
tests/ (TAP); `make lint` checks the spec with the BluePrint linters.
Example functions in `examples/` build to WASI with `zig cc -target
wasm32-wasi` or clang with a WASI sysroot.
