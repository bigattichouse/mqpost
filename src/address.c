/* mqpost: addresses (REQ-040, REQ-042).
 *
 *   mq://HOST/MAILBOX
 *   mq://HOST/SERVICE/FUNCTION/ARITY
 *
 * Each part has only letters, digits, '-', '_', and '.', is not empty,
 * and is not "." or "..". There is no percent-encoding: a '%' is refused.
 */
#include <string.h>
#include "internal.h"

int mq__valid_part(const char *s, size_t len, size_t max)
{
    size_t i;

    if (len == 0 || len >= max)
        return 0;
    if ((len == 1 && s[0] == '.') || (len == 2 && s[0] == '.' && s[1] == '.'))
        return 0;
    for (i = 0; i < len; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return 0;
    }
    return 1;
}

static void copy_part(char *dst, const char *src, size_t len)
{
    memcpy(dst, src, len);
    dst[len] = '\0';
}

int mq_parse_address(const char *uri, mq_address *out)
{
    const char *part[4];
    size_t plen[4];
    const char *p, *slash;
    int n = 0;
    int arity = 0;
    size_t i;

    if (uri == NULL || out == NULL || strncmp(uri, "mq://", 5) != 0)
        return MQ_EREFUSED;
    memset(out, 0, sizeof *out);
    out->arity = -1;

    /* HOST, then the path parts. */
    p = uri + 5;
    slash = strchr(p, '/');
    if (slash == NULL || !mq__valid_part(p, (size_t)(slash - p), sizeof out->host))
        return MQ_EREFUSED;
    copy_part(out->host, p, (size_t)(slash - p));

    p = slash + 1;
    for (;;) {
        slash = strchr(p, '/');
        if (n == 4)
            return MQ_EREFUSED;
        part[n] = p;
        plen[n] = slash ? (size_t)(slash - p) : strlen(p);
        n++;
        if (slash == NULL)
            break;
        p = slash + 1;
    }

    if (n == 1) {
        if (!mq__valid_part(part[0], plen[0], sizeof out->mailbox))
            return MQ_EREFUSED;
        copy_part(out->mailbox, part[0], plen[0]);
        return MQ_OK;
    }
    if (n != 3)
        return MQ_EREFUSED;

    /* SERVICE/FUNCTION/ARITY: the arity is 0 to 255, in digits only. */
    if (!mq__valid_part(part[0], plen[0], sizeof out->service) ||
        !mq__valid_part(part[1], plen[1], sizeof out->function) ||
        plen[2] == 0 || plen[2] > 3)
        return MQ_EREFUSED;
    for (i = 0; i < plen[2]; i++) {
        if (part[2][i] < '0' || part[2][i] > '9')
            return MQ_EREFUSED;
        arity = arity * 10 + (part[2][i] - '0');
    }
    if (arity > 255 || (plen[2] > 1 && part[2][0] == '0'))
        return MQ_EREFUSED;
    /* The mailbox name SERVICE.FUNCTION.ARITY must fit too. */
    if (plen[0] + plen[1] + plen[2] + 2 >= sizeof out->mailbox)
        return MQ_EREFUSED;

    copy_part(out->service, part[0], plen[0]);
    copy_part(out->function, part[1], plen[1]);
    out->arity = arity;
    memcpy(out->mailbox, part[0], plen[0]);
    out->mailbox[plen[0]] = '.';
    memcpy(out->mailbox + plen[0] + 1, part[1], plen[1]);
    out->mailbox[plen[0] + 1 + plen[1]] = '.';
    copy_part(out->mailbox + plen[0] + plen[1] + 2, part[2], plen[2]);
    return MQ_OK;
}
