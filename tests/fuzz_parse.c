/* V-086 parser-fuzz: the parser on 1000000 random and changed messages,
 * built with AddressSanitizer and UndefinedBehaviorSanitizer. Each input
 * is in a buffer of its exact size, so a read past the end is a report.
 * Then the same for the module rewriter of the memory limit (REQ-093). */
#include "tap.h"
#include "internal.h"

static unsigned long rng = 88172645463325252UL;

static unsigned long next(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static const char *const seeds[] = {
    "From: mq://laptop/notes\nTo: mq://local/notes/add/2\nDate: Sun, 27 Dec 2026 18:40:00 +0000\nMessage-ID: <1.2.3.4.h@mqmail>\nArgs: 2\n\n2\n3\n",
    "Type: t\n\nbody",
    "\n",
    "Type:\n\n",
    ":\n\n",
    "Signature: ed25519:AAAA\nIn-Reply-To: <x>\nReply-To: mq://a/b\nExpires: x\n\n",
    "mqmail-envelope 1 12 4\nType: t\n\nb\nsig\n",
    "mqmail-envelope 1 0 0\n",
};

static const char pieces[] = "\n\r\0: \tTypeFromArgs-ID";

int main(void)
{
    static char work[40000];
    mq_msg m;
    long i, accepted = 0;
    size_t nseeds = sizeof seeds / sizeof seeds[0];

    for (i = 0; i < 1000000; i++) {
        size_t len, k, changes;
        char *buf;

        if (i % 4 == 0) {
            /* Random bytes, mostly from the parts that matter. */
            len = next() % 1200;
            for (k = 0; k < len; k++)
                work[k] = (next() % 4) ? pieces[next() % (sizeof pieces - 1)] : (char)next();
        } else {
            /* A seed with a few changes: a byte, a cut, or a long run. */
            const char *s = seeds[next() % nseeds];
            len = strlen(s);
            memcpy(work, s, len);
            for (changes = 1 + next() % 4; changes > 0; changes--) {
                unsigned long op = next() % 4;
                if (op == 0 && len > 0)
                    work[next() % len] = (char)next();
                else if (op == 1 && len > 0)
                    len = next() % len;
                else if (op == 2 && len + 34000 < sizeof work) {
                    /* a long run; at times past the bound of a Signature line */
                    size_t at = len ? next() % len : 0, run = next() % 8 == 0 ? 32000 + next() % 1600 : next() % 1000;
                    memmove(work + at + run, work + at, len - at);
                    memset(work + at, 'x', run);
                    len += run;
                } else if (len < sizeof work) {
                    work[len++] = pieces[next() % (sizeof pieces - 1)];
                }
            }
        }
        buf = malloc(len ? len : 1);
        memcpy(buf, work, len);
        {
            const char *mp, *sp;
            size_t ml, sl;
            if (mq__envelope(buf, len, &mp, &ml, &sp, &sl) == 1 &&
                (mp < buf || mp + ml > buf + len || sp + sl != buf + len))
                printf("# an envelope part outside the input\n"), exit(1);
        }
        if (mq__parse(buf, len, &m) == MQ_OK) {
            int h;
            accepted++;
            if (m.body_off > len)
                printf("# body_off past the end\n"), exit(1);
            for (h = 0; h < m.count; h++)
                (void)mq__find(&m, "Type");
        }
        free(buf);
    }
    printf("# %ld of 1000000 inputs accepted\n", accepted);
    ok(1, "V-086 parser-fuzz: 1000000 inputs, no sanitizer report, no crash");

    {
        /* A small module: a type, an import of a function, a memory of
         * 2 pages with no maximum, and an export. */
        static const unsigned char mod[] = {
            0, 'a', 's', 'm', 1, 0, 0, 0,
            1, 4, 1, 0x60, 0, 0,
            2, 11, 1, 3, 'e', 'n', 'v', 3, 'f', 'o', 'o', 0, 0,
            5, 3, 1, 0, 2,
            7, 10, 1, 6, 'm', 'e', 'm', 'o', 'r', 'y', 2, 0,
        };
        unsigned char *out;
        size_t outlen;
        long good = 0;
        int rc = mq__wasm_limit(mod, sizeof mod, 1024, &out, &outlen);
        ok(rc == 0 && outlen == sizeof mod + 2 && memcmp(out + 27, "\x05\x05\x01\x01\x02\x80\x08", 7) == 0,
           "wasm limit: a memory of 2 pages gets the maximum 1024");
        if (rc == 0)
            free(out);
        ok(mq__wasm_limit(mod, sizeof mod, 1, &out, &outlen) == -2, "wasm limit: a minimum over the limit is refused");
        for (i = 0; i < 200000; i++) {
            size_t len = sizeof mod, k;
            unsigned char *buf;
            memcpy(work, mod, len);
            for (k = 1 + next() % 3; k > 0; k--) {
                unsigned long op = next() % 3;
                if (op == 0)
                    work[next() % len] = (char)next();
                else if (op == 1 && len > 8)
                    len = 8 + next() % (len - 8);
                else if (len < 200)
                    work[len++] = (char)next();
            }
            buf = malloc(len);
            memcpy(buf, work, len);
            if (mq__wasm_limit(buf, len, next() % 70000, &out, &outlen) == 0) {
                good++;
                free(out);
            }
            free(buf);
        }
        printf("# %ld of 200000 changed modules accepted\n", good);
        ok(1, "wasm limit: 200000 changed modules, no sanitizer report, no crash");
    }
    return tap_done();
}
