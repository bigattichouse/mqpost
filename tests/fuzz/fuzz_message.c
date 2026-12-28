/* V-150: the message parser, the dates of its headers, and the envelope. */
#include <stdlib.h>
#include <string.h>
#include "internal.h"

int LLVMFuzzerTestOneInput(const unsigned char *data, size_t size);

int LLVMFuzzerTestOneInput(const unsigned char *data, size_t size)
{
    const char *in = (const char *)data, *mp, *sp;
    size_t ml, sl;
    mq_msg m;
    int i;

    if (mq__envelope(in, size, &mp, &ml, &sp, &sl) == 1) {
        if (mp < in || mp + ml > in + size || sp + sl != in + size)
            abort();
        in = mp;
        size = ml;
    }
    if (mq__parse(in, size, &m) == MQ_OK) {
        if (m.body_off > size || m.count > MQ_MAX_HEADERS)
            abort();
        for (i = 0; i < m.count; i++) {
            time_t t;
            const mq_hdr *h = &m.h[i];
            if (h->value < in || h->value + h->value_len > in + size)
                abort();
            (void)mq__parse_date(h->value, h->value_len, &t);
        }
        (void)mq__find(&m, "Message-ID");
    }
    return 0;
}
