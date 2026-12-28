# mqmail

Mailboxes and message queues for functions, in POSIX C.

- **A mailbox is a directory** with Maildir semantics: a sender writes a
  message into `tmp/` and renames it into `new/`; a receiver claims it by
  renaming it into `cur/`, and files it in `done/`. No daemon, no lock, no
  database. A crash loses nothing that was written, and what was being
  handled gets one more try.
- **A message is like mail:** a few headers (`From`, `To`, `Message-ID`,
  `In-Reply-To`, `Reply-To`, `Expires`, `Type`) and a body.
- **A function is a WebAssembly module** with a mailbox of its own, named
  by a URI with its arity, as in Erlang:
  `mq://host/notes/add/2`. The dispatcher runs the module for each message,
  in a sandbox, and sends the result to the `Reply-To` address.
- **Durable or ephemeral:** a durable mailbox is on disk and fsynced; an
  ephemeral one lives in the temporary directory and goes away at a
  restart.

```
echo hello | mqmail send mq://local/notes
m=$(mqmail take notes) && mqmail body "$m" && mqmail finish "$m"
printf '2\n3\n' | mqmail send mq://local/math/add/2 --reply-to mq://local/me
```

**Status:** the mailbox core works: send, take, finish, return, leases,
limits, backoff, watch, bounces, duplicates, the dispatcher with a
breaker per function, signatures with key rotation, quotas, and messages
between machines (an outbox per host and a courier over SSH). The
dispatcher needs a WASI runtime (`iwasm`).

```
# on laptop: ROOT/hosts.conf
local = laptop
far = ssh -T -o BatchMode=yes -o KexAlgorithms=mlkem768x25519-sha256,sntrup761x25519-sha512@openssh.com mq@far.example mqmail receive
key = ed25519:...      # may sign messages that leave (mqmail keygen)
# on far: ~mq/.ssh/authorized_keys
restrict,command="mqmail receive --peer laptop" ssh-ed25519 AAAA...

echo hi | mqmail send mq://far/notes --from mq://local/me
mqmail courier --once        # or run it as a service
```

```
pub=$(mqmail keygen ~/.mqmail.key)        # on the sender
printf 'signatures=yes\nkey=%s\n' "$pub" > ~/.local/share/mqmail/inbox/box.conf
echo hi | mqmail sign ~/.mqmail.key | mqmail send --raw mq://local/inbox
```

Run `mqmail clean BOX --older-than 604800` from cron to keep `done/` small. `make test` runs the tests (TAP); see `spec/`.

mqmail needs a local file system: `rename` on NFS is not atomic.

- `doc/plan.md` — what is next, and the tests that need a second machine
- `doc/mqmail.1` — the man page (`man -l doc/mqmail.1`); `make install`
  installs it with the command, the library, and `mqmail.h`
- `spec/requirements.req` — requirements and tests (BluePrint format)
- `spec/design.md` — the design and its decisions
- `spec/risks.md` — the risks and their mitigations
- `include/mqmail.h` — the draft C API
