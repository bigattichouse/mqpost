/* V-086 parser-fuzz: the parser on 1000000 random and changed messages,
 * built with AddressSanitizer and UndefinedBehaviorSanitizer. Each input
 * is in a buffer of its exact size, so a read past the end is a report. */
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
};

static const char pieces[] = "\n\r\0: \tTypeFromArgs-ID";

int main(void)
{
    static char work[4096];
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
                else if (op == 2 && len + 1000 < sizeof work) {
                    size_t at = len ? next() % len : 0, run = next() % 1000;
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
    return tap_done();
}
