/* mqmail: mailboxes and message queues for functions (spec/design.md).
 *
 * A draft of the C API: the declarations the requirements need. Each
 * function returns MQ_OK (0) or a negative MQ_E* code; the command maps
 * them to exit codes (spec/design.md, "The command and the library").
 */
#ifndef MQMAIL_H
#define MQMAIL_H

#include <stddef.h>

enum {
    MQ_OK = 0,
    MQ_EMPTY = 1,        /* take: no message */
    MQ_ERR = -1,         /* an I/O error: errno has the cause */
    MQ_EREFUSED = -3,    /* size, headers, arity, address (exit code 3) */
    MQ_EUNSAFE = -4      /* a symbolic link, a wrong owner or mode (exit code 4) */
};

/* Flags for mq_open and mq_send. */
enum {
    MQ_EPHEMERAL = 1 << 0    /* $TMPDIR/mqmail-UID/, not fsynced */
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

/* Take: claims the oldest message (cur/ first). The path of the claimed
 * file goes into path. MQ_EMPTY when there is none. */
int mq_take(mq_box *box, char *path, size_t pathlen);
int mq_finish(mq_box *box, const char *path);
int mq_return(mq_box *box, const char *path);   /* try count + 1; dead/ over the limit */

/* Wait until a message is in new/ (inotify, kqueue, or a 1 s poll), or
 * timeout_ms passes (-1: no limit). */
int mq_watch(mq_box *box, int timeout_ms);

size_t mq_count(mq_box *box);                    /* new/ and cur/ */

/* Read a header (value into out) or the body of a message file. */
int mq_header(const char *path, const char *name, char *out, size_t outlen);
int mq_body(const char *path, char **body, size_t *len);   /* caller frees *body */

#endif
