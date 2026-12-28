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

/* The 64-byte secret key and the public key of a seed in base64. */
static int key_pair(const char *secret_b64, unsigned char sk[64], unsigned char pk[32])
{
    unsigned char seed[32];
    size_t n = strlen(secret_b64);

    while (n > 0 && (secret_b64[n - 1] == '\n' || secret_b64[n - 1] == '\r' ||
                     secret_b64[n - 1] == ' '))
        n--;
    if (mq__b64_decode(secret_b64, n, seed, 32) != 0)
        return -1;
    crypto_ed25519_key_pair(sk, pk, seed);      /* it wipes the seed */
    return 0;
}

int mq_keygen(char *secret, size_t slen, char *public_key, size_t plen)
{
    unsigned char seed[32], sk[64], pk[32];

    if (slen < 45 || plen < 45) {
        errno = ERANGE;
        return MQ_ERR;
    }
    if (random_bytes(seed, sizeof seed) != 0)
        return MQ_ERR;
    mq__b64_encode(seed, sizeof seed, secret);
    crypto_ed25519_key_pair(sk, pk, seed);
    crypto_wipe(sk, sizeof sk);
    mq__b64_encode(pk, sizeof pk, public_key);
    return MQ_OK;
}

int mq_public_key(const char *secret, char *public_key, size_t plen)
{
    unsigned char sk[64], pk[32];

    if (plen < 45) {
        errno = ERANGE;
        return MQ_ERR;
    }
    if (key_pair(secret, sk, pk) != 0)
        return MQ_EREFUSED;
    crypto_wipe(sk, sizeof sk);
    mq__b64_encode(pk, sizeof pk, public_key);
    return MQ_OK;
}

int mq_sign(const char *secret, const void *msg, size_t len, char **out, size_t *outlen)
{
    unsigned char sk[64], pk[32], sig[64], rnd[16];
    char head[256], line[128], host[64];
    const char *in = msg;
    char *buf;
    size_t hl = 0, n, i;
    mq_msg m;

    if (mq__parse(in, len, &m) != MQ_OK || mq__find(&m, "Signature") != NULL ||
        m.count + 3 > MQ_MAX_HEADERS)
        return MQ_EREFUSED;
    if (key_pair(secret, sk, pk) != 0)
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
    crypto_ed25519_sign(sig, sk, (const unsigned char *)buf, n);
    crypto_wipe(sk, sizeof sk);

    /* The Signature line goes last in the headers, before the empty line. */
    memcpy(line, "Signature: ed25519:", 19);
    i = 19 + mq__b64_encode(sig, sizeof sig, line + 19);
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

int mq__verify(const char *keys, const char *msg, size_t len, const mq_msg *m)
{
    const mq_hdr *s = mq__find(m, "Signature");
    unsigned char sig[64], pk[32];
    const char *k;
    char *signed_bytes;
    size_t start, end;
    int good = 0;

    if (s == NULL || s->value_len != 8 + 88 || memcmp(s->value, "ed25519:", 8) != 0 ||
        mq__b64_decode(s->value + 8, 88, sig, 64) != 0)
        return -1;
    /* The line of the Signature header, with its LF. */
    start = (size_t)(s->name - msg);
    end = (size_t)(s->value + s->value_len - msg) + 1;
    signed_bytes = malloc(len - (end - start) + 1);
    if (signed_bytes == NULL)
        return -1;
    memcpy(signed_bytes, msg, start);
    memcpy(signed_bytes + start, msg + end, len - end);

    for (k = keys; *k && !good; ) {
        const char *c = strchr(k, ',');
        size_t n = c ? (size_t)(c - k) : strlen(k);
        while (n > 0 && *k == ' ') {
            k++;
            n--;
        }
        while (n > 0 && k[n - 1] == ' ')
            n--;
        if (mq__b64_decode(k, n, pk, 32) == 0 &&
            crypto_ed25519_check(sig, pk, (unsigned char *)signed_bytes, len - (end - start)) == 0)
            good = 1;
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
