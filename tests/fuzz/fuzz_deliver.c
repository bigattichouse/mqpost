/* V-150: end to end on disk. Input: BOX.CONF NUL HOSTS.CONF NUL MESSAGE
 * (a message or an envelope). The message goes to mq_deliver and to
 * mq_receive, and a take reads it back. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "internal.h"

int LLVMFuzzerTestOneInput(const unsigned char *data, size_t size);

static char root[256];

static void put(const char *name, const char *text, size_t len)
{
    char p[512];
    FILE *f;

    snprintf(p, sizeof p, "%s/%s", root, name);
    if ((f = fopen(p, "w")) != NULL) {
        fwrite(text, 1, len, f);
        fclose(f);
    }
}

int LLVMFuzzerTestOneInput(const unsigned char *data, size_t size)
{
    const char *in = (const char *)data, *z1, *z2;
    char path[4096];
    mq_box *b;

    if (root[0] == '\0') {
        const char *t = getenv("TMPDIR");
        snprintf(root, sizeof root, "%s/mqpost-fuzz-XXXXXX", t && *t ? t : "/tmp");
        if (mkdtemp(root) == NULL)
            abort();
    }
    z1 = memchr(in, '\0', size);
    if (z1 == NULL)
        return 0;
    z2 = memchr(z1 + 1, '\0', size - (size_t)(z1 + 1 - in));
    if (z2 == NULL)
        return 0;

    /* A fresh mailbox each time: its box.conf, then the root's hosts.conf. */
    {
        char cmd[400];
        snprintf(cmd, sizeof cmd, "rm -rf '%s/box' '%s/notes' '%s'/out.*", root, root, root);
        if (system(cmd) != 0)
            abort();
    }
    if (mq_open(root, "box", 0, &b) != MQ_OK)
        abort();
    mq_close(b);
    put("box/box.conf", in, (size_t)(z1 - in));
    put("hosts.conf", z1 + 1, (size_t)(z2 - z1 - 1));

    if (mq_open(root, "box", 0, &b) == MQ_OK) {
        const char *msg = z2 + 1;
        size_t len = size - (size_t)(z2 + 1 - in);
        char *copy = malloc(len ? len : 1);
        memcpy(copy, msg, len);
        (void)mq_deliver(b, copy, len, NULL, 0);
        while (mq_take(b, path, sizeof path) == MQ_OK)
            mq_finish(b, path);
        mq_clean(b, 0);
        mq_close(b);
        (void)mq_receive(root, copy, len, "peer", NULL, 0);
        free(copy);
    }
    return 0;
}
