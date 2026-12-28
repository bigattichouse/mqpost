/* mqpost: declarations shared by the files of the library, and the hooks
 * that the tests use. Not part of the public API. */
#ifndef MQPOST_INTERNAL_H
#define MQPOST_INTERNAL_H

#include <stddef.h>
#include <time.h>
#include "mqpost.h"

#define MQ_MAX_LINE     998             /* RFC 5322 (REQ-084) */
#define MQ_MAX_SIG       131072         /* a signature file (REQ-116, REQ-153): SLH-DSA-256f
                                          * is 49856 bytes, ~66.5 KB in base64 */
#define MQ_MAX_HEADERS  32              /* REQ-085 */
#define MQ_TMP_MAX_AGE  (36L * 3600)    /* REQ-081 */
#define MQ_NAME_MAX     200             /* a message file name */

/* The clock: CLOCK_REALTIME. A test can set another (REQ-090). */
extern int (*mq__clock)(struct timespec *ts);

/* One part of an address or a mailbox name: letters, digits, '-', '_',
 * '.'; not empty, not "." or "..", at most max-1 bytes (REQ-042). */
int mq__valid_part(const char *s, size_t len, size_t max);

/* A parsed message: the headers point into the buffer, which must stay. */
typedef struct {
    const char *name;
    size_t name_len;
    const char *value;
    size_t value_len;
} mq_hdr;

typedef struct {
    mq_hdr h[MQ_MAX_HEADERS];
    int count;
    size_t body_off;
} mq_msg;

/* Check a whole message: the closed header set (REQ-014), the line limit
 * (REQ-084), the header limit (REQ-085), no CR or NUL in a header line,
 * no repeated header, an empty line after the headers. MQ_OK or
 * MQ_EREFUSED. It reads no byte outside buf[0..len) (REQ-086). */
int mq__parse(const char *buf, size_t len, mq_msg *out);

/* An envelope (REQ-118, REQ-119): "mqpost-envelope 1 MLEN SLEN\n", MLEN
 * bytes of message, SLEN bytes of signature, and no more. 1 and the two
 * parts; 0: buf is not an envelope (a plain message); MQ_EREFUSED: an
 * envelope with lengths that do not agree. Reads only buf[0..len). */
int mq__envelope(const char *buf, size_t len, const char **msg, size_t *mlen,
                 const char **sig, size_t *slen);

/* The header 'name' of a parsed message (case does not matter), or NULL. */
const mq_hdr *mq__find(const mq_msg *m, const char *name);

/* A header value from a sender: no CR, no LF (REQ-087), short enough to
 * fit in one line with its name. */
int mq__valid_value(const char *name, const char *value);

/* RFC 5322 date of t, in UTC, with no locale: at least 32 bytes. */
void mq__date(time_t t, char *out, size_t outlen);

/* Parse an RFC 5322 date ("Sun, 27 Dec 2026 18:40:00 +0000"; the day
 * name and the seconds are optional). 0, or -1 if it is not a date. */
int mq__parse_date(const char *s, size_t len, time_t *out);

/* The try count in a file name (",T=N"), or 0. */
int mq__tries(const char *name);

/* For watch.c: the folder new/ of a mailbox. */
int mq__new_fd(const mq_box *box);
const char *mq__path(const mq_box *box);
size_t mq__count_new(mq_box *box);
size_t mq__count_ready(mq_box *box);   /* > 0: a take can give a message now */
int mq__ready(mq_box *box, long *wait_ms);  /* 1: a message of new/ is ready */

/* A copy of a WebAssembly module whose memories have a maximum of no more
 * than max_pages (64 KiB each; REQ-093). 0; -1: not a module that mqpost
 * can read; -2: it can not be limited (an imported or 64-bit memory, or a
 * minimum over the limit). The caller frees *out. */
int mq__wasm_limit(const unsigned char *in, size_t len, unsigned long max_pages,
                   unsigned char **out, size_t *outlen);

/* Signatures (sign.c). */
size_t mq__b64_encode(const unsigned char *in, size_t len, char *out);  /* out: 4*((len+2)/3)+1 */
int mq__b64_decode(const char *in, size_t len, unsigned char *out, size_t want);
/* 0 when sig ("ALG:KEYID:BASE64", a signature file) is a good signature
 * of the whole message msg by one of keys ("ALG:BASE64[@YYYY-MM-DD]",
 * comma-separated), of a known algorithm, by a key that is not past its
 * end date. The key id goes into kid_out. */
int mq__verify(const char *keys, const char *msg, size_t len, const char *sig, size_t slen,
               char kid_out[17]);
long mq__days_from_civil(long y, long m, long d);
/* BLAKE2b-256 in hex: the file name for a Message-ID in got/, and for a
 * message in sig/ (REQ-116). */
void mq__id_name(const char *id, size_t len, char out[65]);

/* For dispatch.c. */
int mq__durable_root(char *out, size_t outlen);  /* $MQPOST_ROOT, else ~/.local/share/mqpost */
long mq__time_limit(const mq_box *box);
long mq__memory_limit(const mq_box *box);
long mq__cooldown(const mq_box *box);
int mq__order_skip(const mq_box *box);
int mq__dead(mq_box *box, const char *path, const char *reason);   /* for the courier */
int mq__envelope_of(mq_box *box, const char *path, char **out, size_t *outlen);

#endif
