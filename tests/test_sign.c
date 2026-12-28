/* Signatures: V-061 V-094, the RFC 8032 test vector, and base64. */
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include "tap.h"
#include "mqpost.h"
#include "internal.h"
#include "monocypher-ed25519.h"

static char *root;

static int unhex(const char *h, unsigned char *out, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++) {
        unsigned int v;
        if (sscanf(h + 2 * i, "%2x", &v) != 1)
            return -1;
        out[i] = (unsigned char)v;
    }
    return 0;
}

static mq_box *signed_box(const char *name, const char *keys, const char *extra)
{
    mq_box *b;
    char p[4096], conf[1024];

    if (mq_open(root, name, 0, &b) != MQ_OK)
        exit(2);
    mq_close(b);
    snprintf(p, sizeof p, "%s/%s/box.conf", root, name);
    {
        /* keys: comma-separated here; box.conf has one key= line each. */
        char list[400], *k;
        size_t n = 0;
        snprintf(list, sizeof list, "%s", keys);
        n += (size_t)snprintf(conf + n, sizeof conf - n, "signatures=yes\n");
        for (k = strtok(list, ", "); k != NULL; k = strtok(NULL, ", "))
            n += (size_t)snprintf(conf + n, sizeof conf - n, "key=%s\n", k);
        snprintf(conf + n, sizeof conf - n, "%s", extra);
    }
    write_text(p, conf);
    if (mq_open(root, name, 0, &b) != MQ_OK)
        exit(2);
    return b;
}

static int deliver(mq_box *b, const char *msg, size_t len)
{
    return mq_deliver(b, msg, len, NULL, 0);
}

static struct timespec fake_now;

static int fake_clock(struct timespec *ts)
{
    *ts = fake_now;
    return 0;
}

static int real_clock(struct timespec *ts)
{
    return clock_gettime(CLOCK_REALTIME, ts);
}

static void write_conf(const char *name, const char *conf)
{
    char p[4096];

    snprintf(p, sizeof p, "%s/%s/box.conf", root, name);
    write_text(p, conf);
}

/* V-110 to V-115: the form, unknown algorithms, end dates, revocation of
 * queued messages, the date window, and the cleanup of got/. */
/* An envelope of msg and sig (lengths from strlen); the caller frees it. */
static char *envelope(const char *msg, size_t mlen, const char *sig, size_t slen, size_t *len)
{
    char head[64];
    size_t hl = (size_t)snprintf(head, sizeof head, "mqpost-envelope 1 %lu %lu\n",
                                 (unsigned long)mlen, (unsigned long)slen);
    char *e = malloc(hl + mlen + slen + 1);

    memcpy(e, head, hl);
    memcpy(e + hl, msg, mlen);
    memcpy(e + hl + mlen, sig, slen);
    *len = hl + mlen + slen;
    return e;
}

/* The parts of an envelope from mq_sign, as strings. */
static void parts(const char *env, size_t len, char *msg, size_t mcap, char *sig, size_t scap)
{
    const char *mp, *sp;
    size_t ml, sl;

    msg[0] = sig[0] = '\0';
    if (mq__envelope(env, len, &mp, &ml, &sp, &sl) == 1) {
        snprintf(msg, mcap, "%.*s", (int)ml, mp);
        snprintf(sig, scap, "%.*s", (int)sl, sp);
    }
}

static void keys_v110_v115(const char *s1, const char *p1, const char *s2, const char *p2)
{
    char keys[400], conf[600], path[4096], v[600], date[40];
    char *m, *forged;
    size_t l;
    mq_box *b;
    int rc;
    char msg[2048], sig[512];

    /* V-110: the signature file of a message, from the envelope. */
    mq_sign(s1, "Type: t\n\nform\n", 14, &m, &l);
    parts(m, l, msg, sizeof msg, sig, sizeof sig);
    snprintf(v, sizeof v, "%s", sig);
    ok(strncmp(v, "ed25519:", 8) == 0, "V-110 signature-form: the algorithm name ed25519 in the file");
    {
        int hex = 1, i;
        for (i = 8; i < 24; i++)
            if (!((v[i] >= '0' && v[i] <= '9') || (v[i] >= 'a' && v[i] <= 'f')))
                hex = 0;
        ok(hex && v[24] == ':' && strlen(v) == 8 + 17 + 88 + 1, "V-110 signature-form: the key id, 16 hex digits");
    }
    b = signed_box("forms", p1, "");
    ok(mq_deliver(b, m, l, NULL, 0) == MQ_OK, "V-110 signature-form: a good signature of the whole message");

    /* V-116: sig/HASH, and the message as it was signed. */
    {
        char hash[65], sp[4096], name[256], np[4400];
        struct stat st;
        mq__id_name(msg, strlen(msg), hash);
        snprintf(sp, sizeof sp, "%s/forms/sig/%s", root, hash);
        only_in(root, "forms", "new", name, sizeof name);
        snprintf(np, sizeof np, "%s/forms/new/%s", root, name);
        ok(stat(sp, &st) == 0 && S_ISREG(st.st_mode), "V-116 signature-file: sig/ has the hash of the message as its name");
        ok(mq_header(np, "Signature", v, sizeof v) == MQ_EREFUSED || mq_header(np, "Signature", v, sizeof v) == MQ_EMPTY,
           "V-116 signature-file: no Signature header in the message");
        {
            char *body;
            size_t n;
            FILE *f = fopen(np, "r");
            body = malloc(4096);
            n = f ? fread(body, 1, 4096, f) : 0;
            if (f)
                fclose(f);
            ok(n == strlen(msg) && memcmp(body, msg, n) == 0, "V-116 signature-file: the message in new is the signed bytes");
            free(body);
        }
    }

    /* V-111: the same signature with another algorithm name. */
    {
        char other[600];
        size_t fl;
        snprintf(other, sizeof other, "rot13:%s", sig + 8);
        forged = envelope(msg, strlen(msg), other, strlen(other), &fl);
        ok(mq_deliver(b, forged, fl, NULL, 0) == MQ_EREFUSED, "V-111 unknown-algorithm: rot13 is refused");
        free(forged);
    }
    /* V-119: a message length one byte more than the message. */
    {
        char head[64];
        size_t hl;
        const char *mp, *sp;
        size_t ml, sl;
        mq__envelope(m, l, &mp, &ml, &sp, &sl);
        hl = (size_t)snprintf(head, sizeof head, "mqpost-envelope 1 %lu %lu\n", (unsigned long)ml + 1, (unsigned long)sl);
        forged = malloc(hl + ml + sl);
        memcpy(forged, head, hl);
        memcpy(forged + hl, mp, ml + sl);
        ok(mq_deliver(b, forged, hl + ml + sl, NULL, 0) == MQ_EREFUSED,
           "V-119 envelope-lengths: a message length one byte more is refused");
        free(forged);
    }
    free(m);
    mq_close(b);

    /* V-112: one key past its end date, one key with a date to come. */
    snprintf(keys, sizeof keys, "%s@2020-01-01, %s@2999-12-31", p1, p2);
    b = signed_box("dated", keys, "");
    mq_sign(s1, "\nold key\n", 9, &m, &l);
    ok(mq_deliver(b, m, l, NULL, 0) == MQ_EREFUSED, "V-112 key-expiry: a key past its end date is refused");
    free(m);
    mq_sign(s2, "\nnew key\n", 9, &m, &l);
    ok(mq_deliver(b, m, l, NULL, 0) == MQ_OK, "V-112 key-expiry: a key before its end date is accepted");
    free(m);
    mq_close(b);

    /* V-113: the key goes out of box.conf while its message waits. */
    b = signed_box("revoke", p1, "");
    mq_sign(s1, "From: mq://local/sender\n\nqueued\n", 32, &m, &l);
    rc = mq_deliver(b, m, l, NULL, 0);
    free(m);
    mq_close(b);
    snprintf(conf, sizeof conf, "signatures=yes\nkey=%s\n", p2);
    write_conf("revoke", conf);
    mq_open(root, "revoke", 0, &b);
    ok(rc == MQ_OK && mq_take(b, path, sizeof path) == MQ_EMPTY,
       "V-113 revoke-queued: no message for the receiver after the key is removed");
    ok(count_in(root, "revoke", "dead") == 1, "V-113 revoke-queued: the message is in dead");
    mq_close(b);

    /* V-114: a signed Date 86401 s before now. */
    b = signed_box("window", p1, "date_window=86400\n");
    clock_gettime(CLOCK_REALTIME, &fake_now);
    mq__date(fake_now.tv_sec - 86401, date, sizeof date);
    snprintf(conf, sizeof conf, "Date: %s\n\nold\n", date);
    mq_sign(s1, conf, strlen(conf), &m, &l);
    ok(mq_deliver(b, m, l, NULL, 0) == MQ_EREFUSED, "V-114 date-window: a Date 86401 s before now is refused");
    free(m);
    mq__date(fake_now.tv_sec - 86000, date, sizeof date);
    snprintf(conf, sizeof conf, "Date: %s\n\nin the window\n", date);
    mq_sign(s1, conf, strlen(conf), &m, &l);
    ok(mq_deliver(b, m, l, NULL, 0) == MQ_OK, "V-114 date-window: a Date 86000 s before now is accepted");

    /* V-115: the record of that message, 172801 s old. */
    {
        char gp[4400], name[256];
        struct timespec t[2];
        only_in(root, "window", "got", name, sizeof name);
        snprintf(gp, sizeof gp, "%s/window/got/%s", root, name);
        t[0] = fake_now;
        t[0].tv_sec -= 172801;
        t[1] = t[0];
        utimensat(AT_FDCWD, gp, t, 0);
        mq_clean(b, 1000000);
        ok(count_in(root, "window", "got") == 0, "V-115 got-cleanup: no record older than two date windows");
        /* With the clock two windows on, the same message is refused by the window. */
        fake_now.tv_sec += 172801;
        mq__clock = fake_clock;
        ok(mq_deliver(b, m, l, NULL, 0) == MQ_EREFUSED,
           "V-115 got-cleanup: the window still refuses the message after its record is gone");
        mq__clock = real_clock;
    }
    free(m);
    mq_close(b);

    /* clean and sig/: the old signature of a finished message goes; the
     * old signature of a message that still waits stays. */
    {
        char path2[4096], sp[4400];
        struct timespec t[2];
        DIR *d;
        struct dirent *e;
        mq__clock = real_clock;
        b = signed_box("sigclean", p1, "");
        mq_sign(s1, "\nfinished\n", 10, &m, &l);
        mq_deliver(b, m, l, NULL, 0);
        free(m);
        mq_take(b, path2, sizeof path2);
        mq_finish(b, path2);
        mq_sign(s1, "\nwaiting\n", 9, &m, &l);
        mq_deliver(b, m, l, NULL, 0);
        free(m);
        clock_gettime(CLOCK_REALTIME, &t[0]);
        t[0].tv_sec -= 7200;
        t[1] = t[0];
        snprintf(sp, sizeof sp, "%s/sigclean/sig", root);
        d = opendir(sp);
        while (d && (e = readdir(d)) != NULL) {
            char f[4700];
            if (e->d_name[0] == '.')
                continue;
            snprintf(f, sizeof f, "%s/%s", sp, e->d_name);
            utimensat(AT_FDCWD, f, t, 0);
        }
        if (d)
            closedir(d);
        ok(count_in(root, "sigclean", "sig") == 2, "clean: two signature files before the clean");
        mq_clean(b, 3600);
        ok(count_in(root, "sigclean", "sig") == 1 && mq_take(b, path2, sizeof path2) == MQ_OK,
           "clean: the old signature of the finished message goes; the waiting one keeps its own");
        mq_close(b);
    }
}

int main(void)
{
    /* RFC 8032, 7.1, TEST 1: the empty message. */
    static const char sk_hex[] = "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60";
    static const char pk_hex[] = "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a";
    static const char sig_hex[] =
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b";
    unsigned char seed[32], sk[64], pk[32], want_pk[32], sig[64], want_sig[64], back[32];
    char s1[64], p1[64], s2[64], p2[64], b64[64], keys[200];
    char *m1, *m2, *m3, *bad;
    size_t l1, l2, l3;
    mq_box *b;
    int rc;

    root = new_root();

    unhex(sk_hex, seed, 32);
    unhex(pk_hex, want_pk, 32);
    unhex(sig_hex, want_sig, 64);
    crypto_ed25519_key_pair(sk, pk, seed);
    crypto_ed25519_sign(sig, sk, (const unsigned char *)"", 0);
    ok(memcmp(pk, want_pk, 32) == 0 && memcmp(sig, want_sig, 64) == 0 &&
       crypto_ed25519_check(sig, pk, (const unsigned char *)"", 0) == 0,
       "Ed25519: the RFC 8032 test vector 1 (the public key and the signature)");

    unhex(sk_hex, seed, 32);
    memcpy(b64, "ed25519:", 8);
    mq__b64_encode(seed, 32, b64 + 8);
    ok(mq_public_key(b64, p1, sizeof p1) == MQ_OK && strncmp(p1, "ed25519:", 8) == 0 &&
       mq__b64_decode(p1 + 8, strlen(p1) - 8, back, 32) == 0 && memcmp(back, want_pk, 32) == 0,
       "mq_public_key: the public key of the RFC 8032 seed, as ed25519:BASE64");
    ok(mq_public_key(b64 + 8, p1, sizeof p1) == MQ_EREFUSED, "mq_public_key: a key with no algorithm is refused");
    ok(mq__b64_decode("AAA=", 4, back, 2) == 0 && mq__b64_decode("AAA", 3, back, 2) != 0 &&
       mq__b64_decode("A=AA", 4, back, 2) != 0 && mq__b64_decode("AA*=", 4, back, 2) != 0 &&
       mq__b64_decode("AAAA", 4, back, 2) != 0, "base64: the right length only, and no bad characters");

    /* Two keys: k1 is listed, k2 is not. */
    mq_keygen(s1, sizeof s1, p1, sizeof p1);
    mq_keygen(s2, sizeof s2, p2, sizeof p2);
    ok(strcmp(s1, s2) != 0 && strlen(p1) == 52 && strncmp(p1, "ed25519:", 8) == 0 &&
       strncmp(s1, "ed25519:", 8) == 0, "mq_keygen: two different keys, as ed25519:BASE64");
    snprintf(keys, sizeof keys, "%s", p1);
    b = signed_box("signed", keys, "");

    /* V-061: no signature, a bad signature, and a good one. */
    {
        static const char none[] = "Message-ID: <a@x>\nDate: Sun, 27 Dec 2026 18:40:00 +0000\n\nnone\n";
        rc = deliver(b, none, sizeof none - 1);
    }
    ok(rc == MQ_EREFUSED, "V-061 signatures: a message with no signature is refused");
    mq_sign(s2, "Type: t\n\nfrom k2\n", 17, &m2, &l2);
    ok(deliver(b, m2, l2) == MQ_EREFUSED, "V-061 signatures: a message signed by a key that is not listed is refused");
    mq_sign(s1, "Type: t\n\ngood\n", 14, &m1, &l1);
    {
        char msg[2048], sig[512], *x;
        char *goox;
        size_t xl;
        parts(m1, l1, msg, sizeof msg, sig, sizeof sig);
        goox = strstr(msg, "good");
        goox[3] = 'x';                  /* "good" becomes "goox" */
        x = envelope(msg, strlen(msg), sig, strlen(sig), &xl);
        ok(deliver(b, x, xl) == MQ_EREFUSED, "V-061 signatures: a changed body is refused");
        free(x);
        goox[3] = 'd';
        {
            char added[2200];
            snprintf(added, sizeof added, "From: mq://evil/x\n%s", msg);
            x = envelope(added, strlen(added), sig, strlen(sig), &xl);
            ok(deliver(b, x, xl) == MQ_EREFUSED, "V-061 signatures: an added header is refused");
            free(x);
        }
        ok(deliver(b, msg, strlen(msg)) == MQ_EREFUSED, "V-061 signatures: the message with no signature file is refused");
    }
    ok(deliver(b, m1, l1) == MQ_OK, "V-061 signatures: the message signed by the listed key is accepted");
    ok(count_in(root, "signed", "new") == 1, "V-061 signatures: only the signed message is in new");
    ok(mq_send(b, NULL, "x\n", 2, NULL, 0) == MQ_EREFUSED, "V-061 signatures: mq_send to the mailbox is refused");

    /* V-094: the same message again. */
    ok(deliver(b, m1, l1) == MQ_EREFUSED && count_in(root, "signed", "new") == 1,
       "V-094 replay: the same signed message again is refused");
    {
        char path[4096];
        mq_take(b, path, sizeof path);
        mq_finish(b, path);
        mq_clean(b, 0);
        ok(deliver(b, m1, l1) == MQ_EREFUSED, "V-094 replay: refused also after the message is finished and cleaned");
    }
    mq_close(b);

    /* Two listed keys; a refused delivery does not use up its ID. */
    snprintf(keys, sizeof keys, "%s, %s", p2, p1);
    b = signed_box("two", keys, "message_limit=1\n");
    mq_sign(s1, "\nfirst\n", 7, &m3, &l3);
    ok(deliver(b, m2, l2) == MQ_OK && deliver(b, m3, l3) == MQ_EBUSY,
       "signatures: each key= line is good; the message limit still gives MQ_EBUSY");
    {
        char path[4096];
        mq_take(b, path, sizeof path);
        mq_finish(b, path);
    }
    ok(deliver(b, m3, l3) == MQ_OK, "V-094 replay: a message that was refused for the limit can come again");
    mq_close(b);

    ok(mq_sign(s1, "Signature: x\n\nb\n", 16, &bad, &l3) == MQ_EREFUSED,
       "mq_sign: a message with a Signature header is refused (not in the header set)");
    {
        /* The old one-line list is refused at the open, so no box runs with no keys. */
        char p[4096];
        mq_box *old;
        mq_close(signed_box("oldform", p1, ""));
        snprintf(p, sizeof p, "%s/oldform/box.conf", root);
        write_text(p, "signatures=yes\nkeys=x,y\n");
        ok(mq_open(root, "oldform", 0, &old) == MQ_ERR && errno == EINVAL, "box.conf: keys= (the old form) is refused");
    }
    ok(mq_sign("not a key", "\nx\n", 3, &bad, &l3) == MQ_EREFUSED, "mq_sign: a bad secret key is refused");

    keys_v110_v115(s1, p1, s2, p2);
    free(m1);
    free(m2);
    free(m3);
    remove_tree(root);
    free(root);
    return tap_done();
}
