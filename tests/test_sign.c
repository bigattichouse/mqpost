/* Signatures: V-061 V-094, the RFC 8032 test vector, and base64. */
#include <errno.h>
#include "tap.h"
#include "mqmail.h"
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
    snprintf(conf, sizeof conf, "signatures=yes\nkeys=%s\n%s", keys, extra);
    write_text(p, conf);
    if (mq_open(root, name, 0, &b) != MQ_OK)
        exit(2);
    return b;
}

static int deliver(mq_box *b, const char *msg, size_t len)
{
    return mq_deliver(b, msg, len, NULL, 0);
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
    mq__b64_encode(seed, 32, b64);
    ok(mq_public_key(b64, p1, sizeof p1) == MQ_OK && mq__b64_decode(p1, strlen(p1), back, 32) == 0 &&
       memcmp(back, want_pk, 32) == 0, "mq_public_key: the public key of the RFC 8032 seed");
    ok(mq__b64_decode("AAA=", 4, back, 2) == 0 && mq__b64_decode("AAA", 3, back, 2) != 0 &&
       mq__b64_decode("A=AA", 4, back, 2) != 0 && mq__b64_decode("AA*=", 4, back, 2) != 0 &&
       mq__b64_decode("AAAA", 4, back, 2) != 0, "base64: the right length only, and no bad characters");

    /* Two keys: k1 is listed, k2 is not. */
    mq_keygen(s1, sizeof s1, p1, sizeof p1);
    mq_keygen(s2, sizeof s2, p2, sizeof p2);
    ok(strcmp(s1, s2) != 0 && strlen(p1) == 44, "mq_keygen: two different keys of 44 characters");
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
    bad = malloc(l1);
    memcpy(bad, m1, l1);
    bad[l1 - 2] = 'x';                  /* "good" becomes "goox" */
    ok(deliver(b, bad, l1) == MQ_EREFUSED, "V-061 signatures: a changed body is refused");
    free(bad);
    {
        char *added = malloc(l1 + 32);
        int n = snprintf(added, l1 + 32, "From: mq://evil/x\n%.*s", (int)l1, m1);
        ok(deliver(b, added, (size_t)n) == MQ_EREFUSED, "V-061 signatures: an added header is refused");
        free(added);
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
       "signatures: each key of keys= is good; the message limit still gives MQ_EBUSY");
    {
        char path[4096];
        mq_take(b, path, sizeof path);
        mq_finish(b, path);
    }
    ok(deliver(b, m3, l3) == MQ_OK, "V-094 replay: a message that was refused for the limit can come again");
    mq_close(b);

    ok(mq_sign(s1, m1, l1, &bad, &l3) == MQ_EREFUSED, "mq_sign: a message with a Signature is refused");
    ok(mq_sign("not a key", "\nx\n", 3, &bad, &l3) == MQ_EREFUSED, "mq_sign: a bad secret key is refused");

    free(m1);
    free(m2);
    free(m3);
    remove_tree(root);
    free(root);
    return tap_done();
}
