/* mqmail: signatures (REQ-061, REQ-094; spec/design.md, "Signatures as
 * built").
 *
 * The signed bytes are the message with its one Signature line taken out.
 * Ed25519 (RFC 8032) is Monocypher's optional/monocypher-ed25519.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "internal.h"
#include "monocypher.h"
#include "monocypher-ed25519.h"

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t mq__b64_encode(const unsigned char *in, size_t len, char *out)
{
    size_t i, o = 0;

    for (i = 0; i + 2 < len; i += 3) {
        unsigned long v = (unsigned long)in[i] << 16 | (unsigned long)in[i + 1] << 8 | in[i + 2];
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = b64[v >> 6 & 63];
        out[o++] = b64[v & 63];
    }
    if (i < len) {
        unsigned long v = (unsigned long)in[i] << 16 | (i + 1 < len ? (unsigned long)in[i + 1] << 8 : 0);
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = i + 1 < len ? b64[v >> 6 & 63] : '=';
        out[o++] = '=';
    }
    out[o] = '\0';
    return o;
}

/* Decode exactly want bytes from in[0..len); 0, or -1. */
int mq__b64_decode(const char *in, size_t len, unsigned char *out, size_t want)
{
    unsigned long v = 0;
    size_t i, o = 0, pad = 0;
    int bits = 0;

    if (len % 4 != 0 || (len / 4) * 3 < want || (len / 4) * 3 > want + 2)
        return -1;
    for (i = 0; i < len; i++) {
        const char *c;
        if (in[i] == '=') {
            if (i < len - 2)
                return -1;
            pad++;
            continue;
        }
        if (pad > 0 || in[i] == '\0' || (c = strchr(b64, in[i])) == NULL)
            return -1;
        v = (v << 6 | (unsigned long)(c - b64)) & 0xffffff;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= want)
                return -1;
            out[o++] = (unsigned char)(v >> bits & 0xff);
        }
    }
    return o == want && (len / 4) * 3 - pad == want ? 0 : -1;
}

static int random_bytes(unsigned char *out, size_t n)
{
    size_t got = 0;
    int fd = open("/dev/urandom", O_RDONLY);

    if (fd < 0)
        return -1;
    while (got < n) {
        ssize_t r = read(fd, out + got, n - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) {
            close(fd);
            return -1;
        }
        got += (size_t)r;
    }
    close(fd);
    return 0;
}

/* The algorithms (REQ-110, REQ-111). A new one, such as a hybrid with
 * ML-DSA, is a new row; its sizes must fit the buffers below. */
#define MAX_PK   64
#define MAX_SIG  128
#define MAX_SEED 64
#define MAX_SK   128

typedef struct {
    const char *name;
    size_t seed_len, pk_len, sig_len;
    void (*key_pair)(unsigned char *sk, unsigned char *pk, unsigned char *seed);
    void (*sign)(unsigned char *sig, const unsigned char *sk, const unsigned char *msg, size_t len);
    int (*check)(const unsigned char *sig, const unsigned char *pk, const unsigned char *msg, size_t len);
} sig_alg;

static void ed_key_pair(unsigned char *sk, unsigned char *pk, unsigned char *seed)
{
    crypto_ed25519_key_pair(sk, pk, seed);      /* it wipes the seed */
}

static void ed_sign(unsigned char *sig, const unsigned char *sk, const unsigned char *msg, size_t len)
{
    crypto_ed25519_sign(sig, sk, msg, len);
}

static int ed_check(const unsigned char *sig, const unsigned char *pk, const unsigned char *msg, size_t len)
{
    return crypto_ed25519_check(sig, pk, msg, len);
}

static const sig_alg algs[] = {
    { "ed25519", 32, 32, 64, ed_key_pair, ed_sign, ed_check },
};

/* The algorithm of "NAME:...", and the rest after the colon. */
static const sig_alg *find_alg(const char *s, size_t len, const char **rest)
{
    size_t i, n;

    for (i = 0; i < sizeof algs / sizeof algs[0]; i++) {
        n = strlen(algs[i].name);
        if (len > n && memcmp(s, algs[i].name, n) == 0 && s[n] == ':') {
            *rest = s + n + 1;
            return &algs[i];
        }
    }
    return NULL;
}

/* KEYID: the first 8 bytes of the BLAKE2b-256 of the public key, in hex. */
static void key_id(const unsigned char *pk, size_t len, char out[17])
{
    unsigned char h[32];
    int i;

    crypto_blake2b(h, sizeof h, pk, len);
    for (i = 0; i < 8; i++) {
        out[2 * i] = "0123456789abcdef"[h[i] >> 4];
        out[2 * i + 1] = "0123456789abcdef"[h[i] & 15];
    }
    out[16] = '\0';
}

static size_t trimmed(const char *s)
{
    size_t n = strlen(s);

    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' '))
        n--;
    return n;
}

/* A secret key "ALG:BASE64-SEED": its algorithm and key pair. */
static const sig_alg *key_pair(const char *secret, unsigned char *sk, unsigned char *pk)
{
    unsigned char seed[MAX_SEED];
    const char *rest;
    size_t n = trimmed(secret);
    const sig_alg *a = find_alg(secret, n, &rest);

    if (a == NULL || mq__b64_decode(rest, n - (size_t)(rest - secret), seed, a->seed_len) != 0)
        return NULL;
    a->key_pair(sk, pk, seed);
    crypto_wipe(seed, sizeof seed);
    return a;
}

static int public_text(const sig_alg *a, const unsigned char *pk, char *out, size_t outlen)
{
    size_t n = strlen(a->name);

    if (outlen < n + 1 + 4 * ((a->pk_len + 2) / 3) + 1) {
        errno = ERANGE;
        return MQ_ERR;
    }
    memcpy(out, a->name, n);
    out[n] = ':';
    mq__b64_encode(pk, a->pk_len, out + n + 1);
    return MQ_OK;
}

int mq_keygen(char *secret, size_t slen, char *public_key, size_t plen)
{
    const sig_alg *a = &algs[0];
    unsigned char seed[MAX_SEED], copy[MAX_SEED], sk[MAX_SK], pk[MAX_PK];
    size_t n = strlen(a->name);

    if (slen < n + 1 + 4 * ((a->seed_len + 2) / 3) + 1) {
        errno = ERANGE;
        return MQ_ERR;
    }
    if (random_bytes(seed, a->seed_len) != 0)
        return MQ_ERR;
    memcpy(secret, a->name, n);
    secret[n] = ':';
    mq__b64_encode(seed, a->seed_len, secret + n + 1);
    memcpy(copy, seed, a->seed_len);
    a->key_pair(sk, pk, copy);
    crypto_wipe(seed, sizeof seed);
    crypto_wipe(sk, sizeof sk);
    return public_text(a, pk, public_key, plen);
}

int mq_public_key(const char *secret, char *public_key, size_t plen)
{
    unsigned char sk[MAX_SK], pk[MAX_PK];
    const sig_alg *a = key_pair(secret, sk, pk);

    if (a == NULL)
        return MQ_EREFUSED;
    crypto_wipe(sk, sizeof sk);
    return public_text(a, pk, public_key, plen);
}

int mq_sign(const char *secret, const void *msg, size_t len, char **out, size_t *outlen)
{
    unsigned char sk[MAX_SK], pk[MAX_PK], sig[MAX_SIG], rnd[16];
    char head[256], line[64 + 4 * ((MAX_SIG + 2) / 3)], host[64], kid[17];
    const char *in = msg;
    const sig_alg *a;
    char *buf;
    size_t hl = 0, n, i;
    mq_msg m;

    if (mq__parse(in, len, &m) != MQ_OK || mq__find(&m, "Signature") != NULL ||
        m.count + 3 > MQ_MAX_HEADERS)
        return MQ_EREFUSED;
    if ((a = key_pair(secret, sk, pk)) == NULL)
        return MQ_EREFUSED;

    /* The headers that a receiver needs; they must be signed too. */
    if (mq__find(&m, "Date") == NULL) {
        struct timespec ts;
        char date[40];
        mq__clock(&ts);
        mq__date(ts.tv_sec, date, sizeof date);
        hl += (size_t)snprintf(head + hl, sizeof head - hl, "Date: %s\n", date);
    }
    if (mq__find(&m, "Message-ID") == NULL) {
        char hex[33];
        if (random_bytes(rnd, sizeof rnd) != 0 || gethostname(host, sizeof host) != 0) {
            crypto_wipe(sk, sizeof sk);
            return MQ_ERR;
        }
        host[sizeof host - 1] = '\0';
        for (i = 0; host[i]; i++)
            if (!((host[i] >= 'a' && host[i] <= 'z') || (host[i] >= 'A' && host[i] <= 'Z') ||
                  (host[i] >= '0' && host[i] <= '9') || host[i] == '-'))
                host[i] = '-';
        for (i = 0; i < sizeof rnd; i++) {
            hex[2 * i] = "0123456789abcdef"[rnd[i] >> 4];
            hex[2 * i + 1] = "0123456789abcdef"[rnd[i] & 15];
        }
        hex[32] = '\0';
        hl += (size_t)snprintf(head + hl, sizeof head - hl, "Message-ID: <%s.%s@mqmail>\n", hex, host);
    }

    /* The signed bytes: the new headers, then the message as it is. */
    n = hl + len;
    buf = malloc(n + sizeof line);
    if (buf == NULL) {
        crypto_wipe(sk, sizeof sk);
        return MQ_ERR;
    }
    memcpy(buf, head, hl);
    memcpy(buf + hl, in, len);
    a->sign(sig, sk, (const unsigned char *)buf, n);
    crypto_wipe(sk, sizeof sk);

    /* "Signature: ALG:KEYID:SIG", last in the headers (REQ-110). */
    key_id(pk, a->pk_len, kid);
    i = (size_t)snprintf(line, sizeof line, "Signature: %s:%s:", a->name, kid);
    i += mq__b64_encode(sig, a->sig_len, line + i);
    line[i++] = '\n';
    {
        size_t at = hl + m.body_off - 1;        /* the empty line */
        memmove(buf + at + i, buf + at, n - at);
        memcpy(buf + at, line, i);
    }
    *out = buf;
    *outlen = n + i;
    return MQ_OK;
}

/* The last second of the day YYYY-MM-DD (UTC), or -1. */
static long end_of_day(const char *s, size_t len)
{
    long y = 0, m = 0, d = 0;
    size_t i;

    if (len != 10 || s[4] != '-' || s[7] != '-')
        return -1;
    for (i = 0; i < 10; i++) {
        if (i == 4 || i == 7)
            continue;
        if (s[i] < '0' || s[i] > '9')
            return -1;
        if (i < 4)
            y = y * 10 + (s[i] - '0');
        else if (i < 7)
            m = m * 10 + (s[i] - '0');
        else
            d = d * 10 + (s[i] - '0');
    }
    if (y < 1970 || m < 1 || m > 12 || d < 1 || d > 31)
        return -1;
    return mq__days_from_civil(y, m, d) * 86400L + 86399L;
}

int mq__verify(const char *keys, const char *msg, size_t len, const mq_msg *m, char kid_out[17])
{
    const mq_hdr *s = mq__find(m, "Signature");
    unsigned char sig[MAX_SIG], pk[MAX_PK];
    const sig_alg *a;
    const char *rest, *k;
    char *signed_bytes;
    size_t start, end, siglen;
    struct timespec now;
    int good = 0;

    if (s == NULL || (a = find_alg(s->value, s->value_len, &rest)) == NULL)
        return -1;                                      /* REQ-111 */
    /* rest: KEYID ":" BASE64 */
    siglen = s->value_len - (size_t)(rest - s->value);
    if (siglen != 17 + 4 * ((a->sig_len + 2) / 3) || rest[16] != ':' ||
        mq__b64_decode(rest + 17, siglen - 17, sig, a->sig_len) != 0)
        return -1;
    if (mq__clock(&now) != 0)
        return -1;

    /* The line of the Signature header, with its LF. */
    start = (size_t)(s->name - msg);
    end = (size_t)(s->value + s->value_len - msg) + 1;
    signed_bytes = malloc(len - (end - start) + 1);
    if (signed_bytes == NULL)
        return -1;
    memcpy(signed_bytes, msg, start);
    memcpy(signed_bytes + start, msg + end, len - end);

    /* The listed key with this algorithm and key id (REQ-110). */
    for (k = keys; *k && !good; ) {
        const char *c = strchr(k, ','), *at, *kb;
        size_t n = c ? (size_t)(c - k) : strlen(k);
        const sig_alg *ka;
        char kid[17];
        while (n > 0 && *k == ' ') {
            k++;
            n--;
        }
        while (n > 0 && k[n - 1] == ' ')
            n--;
        at = memchr(k, '@', n);
        ka = find_alg(k, at ? (size_t)(at - k) : n, &kb);
        if (ka == a) {
            size_t blen = (size_t)((at ? at : k + n) - kb);
            long until = at ? end_of_day(at + 1, (size_t)(k + n - at - 1)) : 0;
            if (mq__b64_decode(kb, blen, pk, a->pk_len) == 0 && (at == NULL || until >= 0)) {
                key_id(pk, a->pk_len, kid);
                if (memcmp(kid, rest, 16) == 0 &&
                    (at == NULL || (long)now.tv_sec <= until) &&           /* REQ-112 */
                    a->check(sig, pk, (unsigned char *)signed_bytes, len - (end - start)) == 0) {
                    good = 1;
                    if (kid_out != NULL)
                        memcpy(kid_out, kid, 17);
                }
            }
        }
        if (c == NULL)
            break;
        k = c + 1;
    }
    free(signed_bytes);
    return good ? 0 : -1;
}

void mq__id_name(const char *id, size_t len, char out[65])
{
    unsigned char h[32];
    int i;

    crypto_blake2b(h, sizeof h, (const unsigned char *)id, len);
    for (i = 0; i < 32; i++) {
        out[2 * i] = "0123456789abcdef"[h[i] >> 4];
        out[2 * i + 1] = "0123456789abcdef"[h[i] & 15];
    }
    out[64] = '\0';
}
