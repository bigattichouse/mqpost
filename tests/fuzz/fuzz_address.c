/* V-150: the address parser; it must never accept a part that leaves the root. */
#include <stdlib.h>
#include <string.h>
#include "internal.h"

int LLVMFuzzerTestOneInput(const unsigned char *data, size_t size);

static void safe(const char *part)
{
    if (strchr(part, '/') != NULL || strcmp(part, "..") == 0 || strcmp(part, ".") == 0 ||
        strchr(part, '%') != NULL)
        abort();
}

int LLVMFuzzerTestOneInput(const unsigned char *data, size_t size)
{
    char *s = malloc(size + 1);
    mq_address a;

    memcpy(s, data, size);
    s[size] = '\0';
    if (mq_parse_address(s, &a) == MQ_OK) {
        safe(a.host);
        safe(a.mailbox);
        if (a.arity >= 0) {
            safe(a.service);
            safe(a.function);
            if (a.arity > 255)
                abort();
        }
    }
    free(s);
    return 0;
}
