/* V-150: the key list, the signature file, base64, and end dates.
 * Input: KEYS NUL SIGNATURE NUL MESSAGE. */
#include <stdlib.h>
#include <string.h>
#include "internal.h"

int LLVMFuzzerTestOneInput(const unsigned char *data, size_t size);

int LLVMFuzzerTestOneInput(const unsigned char *data, size_t size)
{
    const char *in = (const char *)data, *z1, *z2;
    char *keys;
    size_t kl;

    z1 = memchr(in, '\0', size);
    if (z1 == NULL)
        return 0;
    z2 = memchr(z1 + 1, '\0', size - (size_t)(z1 + 1 - in));
    if (z2 == NULL)
        return 0;
    kl = (size_t)(z1 - in);
    keys = malloc(kl + 1);
    memcpy(keys, in, kl);
    keys[kl] = '\0';
    {
        /* the signature by itself, in a buffer of its exact size */
        size_t sl = (size_t)(z2 - z1 - 1), ml = size - (size_t)(z2 + 1 - in);
        char *sig = malloc(sl ? sl : 1), *msg = malloc(ml ? ml : 1);
        char kid[17];
        memcpy(sig, z1 + 1, sl);
        memcpy(msg, z2 + 1, ml);
        (void)mq__verify(keys, msg, ml, sl ? sig : NULL, sl, kid);
        free(sig);
        free(msg);
    }
    {
        unsigned char out[64];
        (void)mq__b64_decode(keys, kl, out, kl % 65);
    }
    free(keys);
    return 0;
}
