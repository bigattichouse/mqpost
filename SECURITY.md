# Security

mqpost moves messages between programs and between machines, and runs
WebAssembly functions on them. Read `spec/threat-model.md` for what it
protects and from whom.

## Report a problem

Send a report to the owner of this repository privately (not as a public
issue), with the version (`mqpost --version`), the steps, and what you
expected. The owner answers in 7 days and gives a fix, or a reason, in 30
days. Only the newest version gets fixes.

## Run it safely

- **One user owns the mailboxes.** Do not run mqpost as root. The root
  (`$MQPOST_ROOT` or `~/.local/share/mqpost`) must not be in a folder that
  other users can write.
- **Secret keys:** `mqpost keygen` makes the file with the mode 0600, and
  `mqpost sign` refuses a key file that others can read. Keep a secret key
  on the machine that signs, and nowhere else.
- **Peers:** on the receiving host, give each peer its own SSH key, and
  limit it in `authorized_keys`:
  `restrict,command="mqpost receive --peer NAME" ssh-ed25519 AAAA...`
  With `restrict`, the key can not get a shell, forward ports, or use an
  agent.
- **A hybrid post-quantum key exchange, with no classical fallback, at
  both ends** (OpenSSH 9.0 or later; `mlkem768x25519-sha256` needs 9.9).
  A link that can not agree on a hybrid must fail, not fall back:
  - the courier (in the transport of `hosts.conf`, or in `~/.ssh/config`):
    `-o KexAlgorithms=mlkem768x25519-sha256,sntrup761x25519-sha512@openssh.com`
  - the receiver, in `sshd_config`, as a global line (the key exchange
    comes before sshd knows the user, so `KexAlgorithms` can not go in a
    `Match` block):
    ```
    KexAlgorithms mlkem768x25519-sha256,sntrup761x25519-sha512@openssh.com
    ```
    If other users of that sshd need classical clients, run a second sshd
    for `mq` on its own port, with its own config (`sshd -f`), and put the
    port in the transport (`-p PORT`).
  Test it: `ssh -o KexAlgorithms=curve25519-sha256 mq@HOST` must fail with
  "no matching key exchange method".
- **Mailboxes from other hosts:** use `signatures=yes` with `key=` lines,
  a `quota=`, and a `message_limit=`. Put `key =` lines in `hosts.conf`
  for the keys that may sign messages that leave.
- **Functions:** keep the default `memory_limit=` and `time_limit=`. Use a
  maintained `iwasm`, and update it.

## When a key is stolen (incident response)

1. **Contain:** on each receiver, remove the `key=` line of the key from
   each box.conf (and the `key =` line from `hosts.conf` of the senders).
   The next take of each queued message signed by it moves the message
   into `dead/` (REQ-113, REQ-142). No restart is needed.
2. **Rotate:** `mqpost keygen` a new key on the signing host; add its
   `key=` line on each receiver (with an end date, `@YYYY-MM-DD`); switch
   the sender to it.
3. **Investigate:** look in `done/` and `dead/` of each mailbox for the
   messages of the key: `sig/HASH` holds the signature of each message,
   with its key id (the first part after the algorithm name).
4. **Learn:** write what happened and the changes in `spec/risks.md`.

Give each key an end date, so that a key that nobody removes stops by
itself.

## Dependencies

| Code | Use | Version | How it is pinned |
|---|---|---|---|
| Monocypher (vendor/monocypher) | Ed25519, BLAKE2b | 4.0.3 | vendored; SHA-512 checked against monocypher.org at the vendor step |
| WAMR `iwasm` | runs functions (outside the build) | 2.4.6 tested | the owner installs it; update it with its releases |
| OpenSSH | the transport (outside the build) | 9.0 or later | the system's package |

A new version of Monocypher: download it, check its SHA-512 with the file
on monocypher.org, copy the four files, run `make check`, and write the
version here.

## Security tests

```
make check        # gcc, clang, ASan+UBSan, poll-only, valgrind, analyzers, fuzzers (10 s each), lint
make fuzz         # V-150: each libFuzzer target for 60 s
make analyze      # V-151: gcc -fanalyzer and clang --analyze
make valgrind     # uninitialized reads in the library tests
sh tests/hardening.sh   # V-152: stack protector, FORTIFY_SOURCE, RELRO, PIE
```
