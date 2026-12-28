# mqmail — threat model

STRIDE at each trust boundary (blueprint-security, "Secure Development
Lifecycle"). Each threat names the requirement that mitigates it, or says
that the risk is accepted (spec/risks.md). Review this file with each change
to a boundary.

## Assets

- The messages in the mailboxes (their content, their order, that each one
  arrives one time).
- The secret keys (`mqmail keygen`), and the `key=` lists of the receivers.
- The data folders of the functions (`ROOT/data/SERVICE`).
- The machine: its disk, its memory, its CPU, its user account.

## Trust boundaries

| # | Boundary | The other side | What it sends in |
|---|---|---|---|
| B1 | A local sender → a mailbox | The owner's own programs (same user) | message bodies, header values, whole messages (`--raw`) |
| B2 | A peer → `mqmail receive` | Another host, by its SSH key | whole messages and envelopes |
| B3 | A message → a function (the dispatcher) | The sender of the message | the arguments of a WebAssembly module |
| B4 | A module → the dispatcher | The author of the module | a result on stdout, its memory, its time |
| B5 | Other users of the machine → the files | Users with no rights to the mailboxes | links, files in shared temp folders |
| B6 | The courier → a transport → the network | The network between hosts | (out) messages; (back) the exit code |

## STRIDE

### Spoofing

| Threat | Boundary | Mitigation | Requirement |
|---|---|---|---|
| A peer sends as a sender that it is not | B2 | Signatures from listed keys; the key id; end dates | REQ-061, REQ-110, REQ-112 |
| A peer claims to be this host (a local From) | B2 | `receive` refuses a From of this host | REQ-107 |
| A stolen secret key | B2 | Key end dates, removal stops queued messages too | REQ-112, REQ-113 |
| A false sender gets bounces (backscatter) | B2 | No bounce to another host without a good signature | REQ-134 |
| A forged message leaves this host | B6 | The outbox checks each signature with its keys | REQ-140 to REQ-142 |
| A peer with a valid SSH key gets a shell | B2 | `restrict,command="mqmail receive --peer NAME"` | design.md, Courier |

### Tampering

| Threat | Boundary | Mitigation | Requirement |
|---|---|---|---|
| A changed message in transit | B6 | SSH; the signature of the whole message | REQ-061, REQ-116 |
| A header added by a line break in a value | B1 | Values with CR or LF are refused | REQ-087 |
| A message seen in part (a crash, a race) | B1 | tmp/, fsync, rename | REQ-004, REQ-010 |
| A link swapped in under a mailbox (TOCTOU) | B5 | Folders opened one time with `O_NOFOLLOW`; `openat` | REQ-060, REQ-091 |
| A message without its signature | B1, B6 | The signature file first; one envelope | REQ-117, REQ-118 |
| A false length in an envelope | B2 | Parts by length, which must agree exactly | REQ-119 |

### Repudiation

| Threat | Boundary | Mitigation | Requirement |
|---|---|---|---|
| A sender says it did not send | B2 | The signature file stays in `sig/` with the message in `done/` | REQ-116 |
| A message vanishes with no record | all | `done/` and `dead/` are the record; a bounce for each dead letter | REQ-022, REQ-025, REQ-026 |
| No record of why a function failed | B4 | The dispatcher logs the exit code, signal, or time limit | design.md, As built |

### Information disclosure

| Threat | Boundary | Mitigation | Requirement |
|---|---|---|---|
| Other users read the mailboxes | B5 | Folders 0700, files 0600, owner checked | REQ-002, REQ-092 |
| A function reads the data of another service | B3 | One data folder per service; no environment | REQ-052 |
| A transport recorded now, broken later (quantum) | B6 | SSH with a hybrid post-quantum key exchange | design.md, Courier |
| A secret key readable by others | B1 | `sign` refuses a key file with access for others | tests/cli.sh |
| Messages at rest on the disk | B5 | **Accepted** for now: file modes only; `Encryption:` is kept for later | doc/plan.md |

### Denial of service

| Threat | Boundary | Mitigation | Requirement |
|---|---|---|---|
| A flood fills the disk | B1, B2 | Size, message, and byte limits; the disk reserve; "busy" | REQ-013, REQ-089, REQ-130 to REQ-132 |
| One peer fills a shared mailbox | B2 | A quota for each key id or peer | REQ-133 |
| A message that crashes each receiver | B1, B3 | Try counts, the lease, `dead/` | REQ-024, REQ-025, REQ-080 |
| A function loops or uses all memory | B4 | Time limit; memory maximum of the module | REQ-053, REQ-093 |
| A function that fails for each message | B4 | The breaker | REQ-124 to REQ-128 |
| A very large result | B4 | 1 MiB at most | design.md, As built |
| Parsers on hostile input (overflow, loops) | B2, B3, B4 | Fixed bounds; fuzzed with sanitizers; static analysis | REQ-084 to REQ-086, REQ-150, REQ-151 |
| A host that is away for a long time | B6 | Outbox limits; `max_age` 5 days | REQ-100, REQ-083 |

### Elevation of privilege

| Threat | Boundary | Mitigation | Requirement |
|---|---|---|---|
| An address that reaches outside the root | B1, B2 | Strict address parts; reserved names | REQ-042, REQ-096 |
| A peer sends on to other hosts (relay) | B2 | `receive` refuses another host and outboxes | REQ-106 |
| A module escapes the sandbox | B4 | A WASI runtime (WAMR), one process per run, no environment; **accepted** for a bug in the runtime | REQ-052, risks.md |
| A memory error turned into code execution | all | Bounds everywhere; hardening of the build | REQ-086, REQ-152 |
| A mailbox in `data/` or `functions/` | B1 | The two names are refused | REQ-096 |

## Crypto inventory

(blueprint-postquantum, rule 9; review with each change.)

```blueprint
Crypto Mqmail {
  links: [
    { peer: "other hosts (the courier)", transport: "SSH (OpenSSH 9.0+)",
      key_exchange: "mlkem768x25519-sha256 or sntrup761x25519-sha512 only, at both ends (no fallback)",
      authentication: "Ed25519 SSH keys; each peer a forced command (restrict)" }
  ],
  signatures: { objects: "messages", algorithm: "ed25519 (Monocypher, RFC 8032)",
                agility: "ALG:KEYID:SIG in sig/HASH; a table of algorithms; unknown names refused",
                size: "a signature file of up to 131072 bytes (REQ-153): each planned PQ signature fits",
                plan: "ed25519+mldsa65 (mldsa-native), both must be good; sooner if mqmail signs long-lived objects" },
  hashes: { use: "names of signature files and replay records; key ids", algorithm: "BLAKE2b-256",
            note: "names only: a signature is checked over the message bytes" },
  at_rest: { data: "queued messages", encryption: "none (file modes 0700/0600); accepted",
             plan: "Encryption: header kept; X25519 + XChaCha20-Poly1305 (256-bit keys), then a hybrid with ML-KEM" },
  secret_for: "the life of a message (days); a signed message is good for one date window (1 day)"
}
```

## Out of scope

- An attacker with the user's account: that user owns the mailboxes.
- The security of the WASI runtime and of OpenSSH themselves: mqmail uses
  maintained versions and documents the minimum (`SECURITY.md`).
