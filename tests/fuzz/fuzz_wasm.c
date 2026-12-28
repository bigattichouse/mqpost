/* V-150: the module rewriter of the memory limit (REQ-093). */
#include <stdlib.h>
#include <string.h>
#include "internal.h"

int LLVMFuzzerTestOneInput(const unsigned char *data, size_t size);

int LLVMFuzzerTestOneInput(const unsigned char *data, size_t size)
{
    unsigned char *out;
    size_t outlen;
    unsigned long pages;

    if (size < 2)
        return 0;
    pages = (unsigned long)data[0] << 8 | data[1];
    if (mq__wasm_limit(data + 2, size - 2, pages, &out, &outlen) == 0) {
        if (outlen > size - 2 + 64)
            abort();
        free(out);
    }
    return 0;
}
