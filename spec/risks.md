# mqmail — risks

Each risk: what can go wrong, what it does, how mqmail stops it, and the
requirement that tests the mitigation (`requirements.req`). A risk with no
requirement is accepted, and says why. Review this list with each change
to the design.

## Restarts and crashes

| Risk | Effect | Mitigation | Requirement |
|---|---|---|---|
| Power fails during a send | A part of a message | Write into `tmp/`, fsync, rename into `new/`, fsync the folder: a message is in `new/` whole or not at all | REQ-004, REQ-010 |
| A send stops in `tmp/` (crash) | Files pile up in `tmp/` | Remove `tmp/` files older than 36 h when a mailbox opens (the Maildir rule) | REQ-081 |
| A receiver crashes while it handles a message | The message is lost | It stays in `cur/` and is taken again first, after its lease | REQ-023 |
| A second receiver takes a message that a live receiver still handles | An action runs two times | A message in `cur/` is held until its lease ends | REQ-095 |
| A handler runs longer than the lease | The message is given a second time | The lease is set per mailbox; the copy is dropped at `done/` | REQ-082 |
| A message crashes its receiver each time (a poison pill) | A crash loop after each restart | A take from `cur/` counts as a try; over the try limit, into `dead/` | REQ-080, REQ-024, REQ-025 |
| A retry delivers a message two times | An action runs two times | `Message-ID` in `done/` is checked on take; handlers are idempotent where they can be | REQ-082, REQ-011 |
| The clock steps back (NTP after a restart, a dead RTC battery) | The queue order changes | A name is at least one past the newest name in the mailbox | REQ-090 |

## Stale and unwanted messages

| Risk | Effect | Mitigation | Requirement |
|---|---|---|---|
| A message waits too long (a receiver was off) | A late action that is wrong now ("turn the oven on") | `Expires:` per message, a maximum age per mailbox; both go to `dead/` with a bounce | REQ-026, REQ-083 |
| A message vanishes | The sender waits for ever | Every failure ends in `dead/` and a bounce; nothing is deleted without `done/` or `dead/` | REQ-025, REQ-026 |
| A flood of messages | The disk fills | A message limit and a size limit per mailbox | REQ-013, REQ-089 |
| The disk fills during a send | A part of a message | The part in `tmp/` is removed; the send fails | REQ-088 |
| A duplicate is found only while `done/` keeps its ID | A copy after a clean is delivered again | The ID index is removed with the old messages; handlers are idempotent where they can be | REQ-082 |
| `done/` grows without end | The disk fills slowly | `mqmail clean --older-than`; **accepted** for now: the owner runs it (a cron line in the README) | — |

## Parsing and memory safety

| Risk | Effect | Mitigation | Requirement |
|---|---|---|---|
| A long header line (a buffer overflow) | Memory corruption, code execution | Lines over 998 bytes are refused (RFC 5322's limit); bounded reads only | REQ-084, REQ-086 |
| Many headers | Much memory | 32 header lines at most | REQ-085 |
| Malformed messages in general | A crash, undefined behavior | The parser is fuzzed under ASan and UBSan in the tests | REQ-086 |
| A line break in a header value (header injection) | A false `From:` or `Type:` | Values with CR or LF are refused at the API | REQ-087 |
| An unknown header | Behavior that nobody checked | A closed header set | REQ-014 |
| An argument count that does not match | A function reads past its arguments | The arity in the address is checked against `Args:` | REQ-041 |

## Files and permissions

| Risk | Effect | Mitigation | Requirement |
|---|---|---|---|
| A path in an address (`..`, `/`, `%2F`) | A write outside the root | Strict address parsing | REQ-042 |
| A mailbox named `functions` or `data` | Messages in the folder of the modules, or in the data folder of a service | The two names are refused | REQ-096 |
| A send by the name `S.F.N` in place of the address | A function gets the wrong number of arguments | The arity comes from the name too | REQ-097 |
| A symbolic link in a mailbox | Messages go where an attacker chose | Links are refused | REQ-060 |
| A link swapped in between a check and an open (TOCTOU) | The same | `openat` relative to the mailbox folder, `O_NOFOLLOW` | REQ-091 |
| Another user makes `$TMPDIR/mqmail-UID` first | Ephemeral messages readable or redirected by that user | Owner and mode checked; refused otherwise | REQ-092 |
| Other users read the mailboxes | Private messages leak | Folders 0700, files 0600 | REQ-002 |
| A network file system (NFS) | `rename` is not atomic, names collide | **Accepted:** local file systems only; documented in the README | — |

## Functions (WebAssembly)

| Risk | Effect | Mitigation | Requirement |
|---|---|---|---|
| A function loops for ever | The dispatcher hangs | A time limit; the message returns | REQ-053, REQ-054 |
| A function asks for much memory | The machine runs out | The memory maximum of the module is set to the limit of the function | REQ-093 |
| A function writes a very large result | The dispatcher uses much memory | A result of 1 MiB or more is a failure | design.md, As built |
| A function reads other data | Data of another service leaks | One data folder per service, no sockets, no environment | REQ-052 |
| A function fails three times in a short time | A loop of failures | The function pauses, a message to the `mqmail` mailbox | design.md, Supervision |
| A bug in the WASI runtime | Escape from the sandbox | **Accepted, with care:** a maintained runtime (WAMR), one process per message, the runtime's own limits; update it | — |

## Messages from other machines

| Risk | Effect | Mitigation | Requirement |
|---|---|---|---|
| A false sender | An action from an attacker | Ed25519 signatures, listed keys only, checked before `new/` | REQ-061 |
| A replay of a good signed message | The action runs again | A `Message-ID` that the mailbox already got is refused | REQ-094 |
| A stolen key | Signed false messages | **Open:** key rotation and revocation (design.md) | — |
| `got/` grows with each signed message | The disk fills slowly | **Accepted** for now: about 100 bytes a message; it must stay for the replay check | REQ-094 |
| A bug in the vendored crypto | False signatures pass | Monocypher (audited, maintained), its SHA-512 checked at the vendor step; the RFC 8032 test vector in the tests | REQ-061 |
