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
- **Take:** list `cur/` first (a crash left it there, REQ-023), else the
  oldest in `new/`; `rename` from `new/` into `cur/`. Two receivers can race
  for one file: `rename` succeeds for one of them only, and the other tries
  the next file (REQ-021).
- **Finish:** `rename` from `cur/` into `done/` (REQ-022). `done/` is the
  log; a cleaner (`mqmail clean --older-than`) removes old entries.
- **Return:** `rename` from `cur/` back into `new/` with the try count one
  higher (REQ-024); over the try limit, into `dead/` (REQ-025).

### File names

`SECONDS.MICROS.SEQ.PID.HOST,T=TRIES` — the first fields sort in send order
(REQ-012); SEQ is a per-process counter, so two messages in one
microsecond still sort and stay unique (REQ-011). The try count is in the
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
Signature: ed25519:BASE64     (optional; required by box.conf signatures=yes)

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

Supervision (as OTP): a function that fails three times in 60 s is
paused, and a message goes to the `mqmail` mailbox. **Open:** restart
strategies beyond that.

## Between machines

Out of scope for the first version: mqmail works on one machine. A message
to another HOST goes to the outbox mailbox `out.HOST`, and a courier (a
separate program; rsync, scp, or a small sender over SSH) moves it and
holds it until the other side is reachable, as UUCP and NNCP do. With
signatures (REQ-061), the receiving side checks each message against the
keys listed in `box.conf` before it is in `new/`.

## box.conf

```
durable=yes          # or no: ephemeral
size_limit=65536     # bytes
try_limit=5
signatures=no        # yes: only messages signed by a key in keys=
keys=                # Ed25519 public keys, base64, comma-separated
types=               # if set, the only Type: values accepted
```

## The command and the library

```
mqmail send ADDRESS [--type T] [--reply-to A] [--expires SECS] [--ephemeral] < body
mqmail take BOX            prints the path of the claimed message (nothing: empty)
mqmail finish PATH | return PATH
mqmail watch BOX           waits for a message, prints its path, exits
mqmail count BOX | ls BOX | show PATH | header PATH NAME | body PATH
mqmail dispatch [-j N]     runs the functions
mqmail clean BOX --older-than SECS
```

Exit codes: 0 done, 1 error, 2 usage, 3 refused (size, headers, arity,
address), 4 unsafe (a link, a wrong owner or mode).

The C API is in `include/mqmail.h`; the command is a thin layer over it
(REQ-070).

## Security

- Folders 0700, files 0600, owner checked; a symbolic link anywhere in a
  mailbox path is refused (`O_NOFOLLOW`, `lstat`; REQ-060).
- Addresses are parsed strictly: letters, digits, `-`, `_`, `.` in a part;
  no empty part, no `.` or `..`, no percent-encoding (REQ-042).
- Signatures: Ed25519 over the headers (without `Signature:`) and the body;
  Monocypher (CC0 or BSD) as one vendored C file. **Open:** key rotation.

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
