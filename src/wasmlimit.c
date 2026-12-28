/* mqpost: the memory limit of a function (REQ-093).
 *
 * A WebAssembly module declares the minimum and maximum size of each of
 * its memories. The dispatcher gives the runtime a copy of the module
 * whose maximum is no more than the limit, so a memory.grow past the limit
 * fails in the sandbox, with each runtime. (A limit on the process, such as
 * RLIMIT_AS, stops a runtime that reserves guard pages; see design.md.)
 *
 * Only the memory section changes; each other section is copied as it is.
 * A memory that the module imports, a 64-bit memory, or a minimum over the
 * limit can not be limited: the function fails.
 */
#include <stdlib.h>
#include <string.h>
#include "internal.h"

/* Read an unsigned LEB128 of at most 32 bits, inside [*p, end). */
static int leb(const unsigned char *in, size_t end, size_t *p, unsigned long *out)
{
    unsigned long v = 0;
    int shift = 0;

    for (;;) {
        unsigned char b;
        if (*p >= end || shift > 28)
            return -1;
        b = in[(*p)++];
        if (shift == 28 && (b & 0x70) != 0)
            return -1;          /* more than 32 bits */
        v |= (unsigned long)(b & 0x7f) << shift;
        if (!(b & 0x80))
            break;
        shift += 7;
    }
    *out = v;
    return 0;
}

static size_t put_leb(unsigned char *o, unsigned long v)
{
    size_t n = 0;

    do {
        unsigned char b = v & 0x7f;
        v >>= 7;
        o[n++] = (unsigned char)(v ? b | 0x80 : b);
    } while (v);
    return n;
}

/* Skip a name: a length and the bytes. */
static int skip_name(const unsigned char *in, size_t end, size_t *p)
{
    unsigned long n;

    if (leb(in, end, p, &n) != 0 || n > end - *p)
        return -1;
    *p += n;
    return 0;
}

static int skip_limits(const unsigned char *in, size_t end, size_t *p)
{
    unsigned long v;
    unsigned char flags;

    if (*p >= end)
        return -1;
    flags = in[(*p)++];
    if (flags > 7 || leb(in, end, p, &v) != 0)
        return -1;
    if ((flags & 1) && leb(in, end, p, &v) != 0)
        return -1;
    return 0;
}

/* 0, or -2 when the import section imports a memory. */
static int check_imports(const unsigned char *in, size_t end, size_t p)
{
    unsigned long count, i, v;

    if (leb(in, end, &p, &count) != 0)
        return -1;
    for (i = 0; i < count; i++) {
        unsigned char kind;
        if (skip_name(in, end, &p) != 0 || skip_name(in, end, &p) != 0 || p >= end)
            return -1;
        kind = in[p++];
        switch (kind) {
        case 0:                 /* a function: a type index */
            if (leb(in, end, &p, &v) != 0)
                return -1;
            break;
        case 1:                 /* a table: a type and limits */
            if (p >= end)
                return -1;
            p++;
            if (skip_limits(in, end, &p) != 0)
                return -1;
            break;
        case 2:                 /* a memory: it can not be limited here */
            return -2;
        case 3:                 /* a global: a type and a flag */
            if (end - p < 2)
                return -1;
            p += 2;
            break;
        case 4:                 /* a tag: an attribute and a type index */
            if (p >= end)
                return -1;
            p++;
            if (leb(in, end, &p, &v) != 0)
                return -1;
            break;
        default:
            return -1;
        }
    }
    return 0;
}

int mq__wasm_limit(const unsigned char *in, size_t len, unsigned long max_pages,
                   unsigned char **out, size_t *outlen)
{
    static const unsigned char head[8] = { 0, 'a', 's', 'm', 1, 0, 0, 0 };
    unsigned char *o;
    size_t p = 8, n = 8;
    int rc, memories = 0;

    if (len < 8 || memcmp(in, head, 8) != 0)
        return -1;
    /* A section is copied with a size of the same or fewer bytes; the one
     * memory section grows to at most 6 + 4 * 11 bytes. */
    o = malloc(len + 64);
    if (o == NULL)
        return -1;
    memcpy(o, head, 8);

    while (p < len) {
        unsigned char id = in[p++];
        unsigned long size;
        size_t start;

        if (leb(in, len, &p, &size) != 0 || size > len - p)
            goto bad;
        start = p;
        if (id == 2 && (rc = check_imports(in, start + size, start)) != 0) {
            free(o);
            return rc;
        }
        if (id == 5) {
            unsigned char body[16 * 4 + 5], *b = body;
            unsigned long count, i, min, max;
            size_t q = start;

            if (memories++ > 0 || leb(in, start + size, &q, &count) != 0 || count > 4)
                goto bad;
            b += put_leb(b, count);
            for (i = 0; i < count; i++) {
                unsigned char flags;
                if (q >= start + size)
                    goto bad;
                flags = in[q++];
                if (flags & 4) {        /* a 64-bit memory */
                    free(o);
                    return -2;
                }
                if (flags > 3 || leb(in, start + size, &q, &min) != 0)
                    goto bad;
                max = max_pages;
                if (flags & 1) {
                    if (leb(in, start + size, &q, &max) != 0)
                        goto bad;
                    if (max > max_pages)
                        max = max_pages;
                }
                if (min > max) {
                    free(o);
                    return -2;          /* the minimum is over the limit */
                }
                *b++ = (unsigned char)(flags | 1);
                b += put_leb(b, min);
                b += put_leb(b, max);
            }
            if (q != start + size)
                goto bad;
            o[n++] = 5;
            n += put_leb(o + n, (unsigned long)(b - body));
            memcpy(o + n, body, (size_t)(b - body));
            n += (size_t)(b - body);
        } else {
            o[n++] = id;
            n += put_leb(o + n, size);
            memcpy(o + n, in + start, size);
            n += size;
        }
        p = start + size;
    }
    *out = o;
    *outlen = n;
    return 0;

bad:
    free(o);
    return -1;
}
