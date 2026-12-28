/* mqmail: mailboxes and message queues for functions (spec/design.md).
 *
 * A draft of the C API: the declarations the requirements need. Each
 * function returns MQ_OK (0) or a negative MQ_E* code; the command maps
 * them to exit codes (spec/design.md, "The command and the library").
 *
 * Threads: the library is not safe for threads. It keeps one counter of
 * message names for each process; use mailboxes from one thread, or one
 * process for each sender (processes are safe: REQ-011, REQ-021).
 */
#ifndef MQMAIL_H
#define MQMAIL_H

#include <stddef.h>

#define MQMAIL_VERSION "0.1.0"

enum {
    MQ_OK = 0,
    MQ_EMPTY = 1,        /* take: no message */
    MQ_ERR = -1,         /* an I/O error: errno has the cause */
    MQ_EREFUSED = -3,    /* size, headers, arity, address (exit code 3) */
    MQ_EUNSAFE = -4,     /* a symbolic link, a wrong owner or mode (exit code 4) */
    MQ_EBUSY = -5        /* a limit, the disk reserve, a quota: try later (exit code 5) */
};

/* Flags for mq_open and mq_send. */
enum {
    MQ_EPHEMERAL = 1 << 0,   /* $TMPDIR/mqmail-UID/, not fsynced */
    MQ_EXISTING = 1 << 1     /* mq_open: do not make the mailbox (ENOENT) */
};

/* A parsed address: mq://HOST/MAILBOX or mq://HOST/SERVICE/FUNCTION/ARITY. */
typedef struct {
    char host[64];
    char mailbox[128];       /* the mailbox name (for a function: SERVICE.FUNCTION.ARITY) */
    char service[64];        /* empty for a plain mailbox */
    char function[64];
    int arity;               /* -1 for a plain mailbox */
} mq_address;

int mq_parse_address(const char *uri, mq_address *out);

/* A mailbox handle. */
typedef struct mq_box mq_box;

int mq_open(const char *root, const char *name, int flags, mq_box **out);
/* Open the mailbox of an address of this machine. For a function, each
 * send must have exactly ARITY arguments, one per line (REQ-041). */
int mq_open_address(const char *root, const char *uri, int flags, mq_box **out);
void mq_close(mq_box *box);

/* Headers for a new message; NULL fields are left out. */
typedef struct {
    const char *from;
    const char *to;
    const char *type;
    const char *reply_to;
    const char *in_reply_to;
    long expires_in;         /* seconds from now; 0: no Expires header */
} mq_headers;

/* Send: writes into tmp/, (fsync), renames into new/. The new Message-ID
 * goes into id (at least 128 bytes). */
int mq_send(mq_box *box, const mq_headers *h, const void *body, size_t len,
            char *id, size_t idlen);

/* Deliver a whole message (headers, an empty line, a body), as a courier
 * or `mqmail send --raw` gives it. The parser checks it (REQ-014, REQ-084,
 * REQ-085); mqmail adds Date and Message-ID when they are missing. The
 * Message-ID of the message goes into id. */
int mq_deliver(mq_box *box, const void *msg, size_t len, char *id, size_t idlen);

/* Take: claims the oldest message: first a message in cur/ whose lease has
 * ended (REQ-023, REQ-095), else the oldest in new/. The path of the
 * claimed file goes into path. MQ_EMPTY when there is none. */
int mq_take(mq_box *box, char *path, size_t pathlen);
int mq_finish(mq_box *box, const char *path);
int mq_return(mq_box *box, const char *path);   /* try count + 1; dead/ over the limit */

/* Wait until a message is in new/ (inotify, kqueue, or a 1 s poll), or
 * timeout_ms passes (-1: no limit). MQ_OK, or MQ_EMPTY at the timeout. */
int mq_watch(mq_box *box, int timeout_ms);

/* The path of the oldest message in new/, without a claim (for `mqmail
 * watch`). MQ_EMPTY when there is none. */
int mq_peek(mq_box *box, char *path, size_t pathlen);

size_t mq_count(mq_box *box);                    /* new/ and cur/ */

/* Call fn for each message in new/ and in cur/ (folder "new" or "cur"),
 * oldest first in each folder, the order of a take. A non-zero return of
 * fn stops the list. */
int mq_list(mq_box *box, int (*fn)(void *ctx, const char *folder, const char *path), void *ctx);
long mq_clean(mq_box *box, long older_than);     /* removes done/ files older than that (s) */

/* Run the functions (spec/design.md, "Functions and the dispatcher"):
 * each message of ROOT/SERVICE.FUNCTION.ARITY runs ROOT/functions/
 * SERVICE/FUNCTION.wasm with the WASI runtime (NULL: "iwasm"), up to
 * jobs functions at the same time. once: stop when no message waits;
 * else run until SIGTERM or SIGINT. root NULL: the durable root. */
int mq_dispatch(const char *root, const char *runtime, int jobs, int once);

/* Close the breaker of the function at uri (REQ-127). MQ_EMPTY: it was
 * not open. */
int mq_resume(const char *root, const char *uri);

/* Between machines (spec/design.md, "Courier as built"). mq_receive
 * delivers one whole message from a transport to the mailbox of its To
 * header (REQ-105 to REQ-107); peer names the other side for its quota.
 * mq_courier moves the messages of each outbox (host NULL: all) with the
 * transports of ROOT/hosts.conf (REQ-101 to REQ-104). */
int mq_receive(const char *root, const void *msg, size_t len, const char *peer,
               char *id, size_t idlen);
int mq_courier(const char *root, const char *host, int once);

/* Signatures (REQ-061, REQ-110, REQ-116 to REQ-119). Keys are
 * "ALG:BASE64" ("ed25519:..."): a secret key holds the seed; each buffer
 * at least 64 bytes. mq_sign signs a whole message: it adds Date and
 * Message-ID when they are missing, and gives an envelope of the message
 * and its signature ("ALG:KEYID:SIG") in *out, which the caller frees.
 * mq_deliver and mq_receive take a message or an envelope. */
int mq_keygen(char *secret, size_t slen, char *public_key, size_t plen);
int mq_public_key(const char *secret, char *public_key, size_t plen);
int mq_sign(const char *secret, const void *msg, size_t len, char **out, size_t *outlen);

/* Read a header (value into out; MQ_EMPTY: no such header) or the body of
 * a message file. */
int mq_header(const char *path, const char *name, char *out, size_t outlen);
int mq_body(const char *path, char **body, size_t *len);   /* caller frees *body */

#endif
