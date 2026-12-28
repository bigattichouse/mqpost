/* mqpost: the message format (spec/design.md, "Messages").
 *
 * Headers, one per line ("Name: value"), an empty line, and a body. Lines
 * end in LF. The header set is closed (REQ-014); there are no folded
 * lines, no repeated headers, at most 32 header lines (REQ-085), and at
 * most 998 bytes in a header line (REQ-084). A signature is not in the
 * message (REQ-116).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "internal.h"

static const char *const header_set[] = {
    "From", "To", "Date", "Message-ID", "In-Reply-To", "Reply-To",
    "Expires", "Type", "Args", NULL     /* a signature is a file of its own (REQ-116) */
};

static int lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

static int same_name(const char *a, size_t alen, const char *b)
{
    size_t i;

    for (i = 0; i < alen; i++)
        if (b[i] == '\0' || lower((unsigned char)a[i]) != lower((unsigned char)b[i]))
            return 0;
    return b[alen] == '\0';
}

static int in_header_set(const char *name, size_t len)
{
    int i;

    for (i = 0; header_set[i] != NULL; i++)
        if (same_name(name, len, header_set[i]))
            return 1;
    return 0;
}

int mq__parse(const char *buf, size_t len, mq_msg *out)
{
    size_t pos = 0;
    int i;

    out->count = 0;
    out->body_off = 0;
    for (;;) {
        size_t start = pos, end, colon = 0, v;
        int have_colon = 0;

        if (pos >= len)
            return MQ_EREFUSED;           /* no empty line after the headers */
        if (buf[pos] == '\n') {
            out->body_off = pos + 1;
            return MQ_OK;
        }
        /* Find the end of the line, with a bound (REQ-084). */
        for (end = pos; end < len && buf[end] != '\n'; end++) {
            if (end - start >= MQ_MAX_LINE)
                return MQ_EREFUSED;
            if (buf[end] == '\r' || buf[end] == '\0')
                return MQ_EREFUSED;
            if (!have_colon && buf[end] == ':') {
                colon = end;
                have_colon = 1;
            }
        }
        if (end >= len)
            return MQ_EREFUSED;           /* a header line with no LF */
        if (out->count == MQ_MAX_HEADERS)
            return MQ_EREFUSED;
        if (!have_colon || colon == start || !in_header_set(buf + start, colon - start))
            return MQ_EREFUSED;
        for (i = 0; i < out->count; i++) {
            size_t k, n = colon - start;
            if (out->h[i].name_len != n)
                continue;
            for (k = 0; k < n; k++)
                if (lower((unsigned char)buf[start + k]) != lower((unsigned char)out->h[i].name[k]))
                    break;
            if (k == n)
                return MQ_EREFUSED;
        }
        v = colon + 1;
        while (v < end && (buf[v] == ' ' || buf[v] == '\t'))
            v++;
        out->h[out->count].name = buf + start;
        out->h[out->count].name_len = colon - start;
        out->h[out->count].value = buf + v;
        out->h[out->count].value_len = end - v;
        out->count++;
        pos = end + 1;
    }
}

/* A decimal length: 1 to 9 digits, no leading zero (but "0"). */
static int env_number(const char *buf, size_t len, size_t *pos, char stop, size_t *out)
{
    size_t v = 0, n = 0;

    while (*pos < len && buf[*pos] >= '0' && buf[*pos] <= '9') {
        if (n == 9 || (n == 1 && v == 0))
            return -1;
        v = v * 10 + (size_t)(buf[*pos] - '0');
        (*pos)++;
        n++;
    }
    if (n == 0 || *pos >= len || buf[*pos] != stop)
        return -1;
    (*pos)++;
    *out = v;
    return 0;
}

int mq__envelope(const char *buf, size_t len, const char **msg, size_t *mlen,
                 const char **sig, size_t *slen)
{
    static const char magic[] = "mqpost-envelope 1 ";
    size_t pos = sizeof magic - 1, m, s;

    if (len < sizeof magic - 1 || memcmp(buf, magic, sizeof magic - 1) != 0)
        return 0;
    if (env_number(buf, len, &pos, ' ', &m) != 0 || env_number(buf, len, &pos, '\n', &s) != 0)
        return MQ_EREFUSED;
    /* The parts by their lengths, and no byte more or less (REQ-119). */
    if (m == 0 || m > len - pos || s != len - pos - m || s > MQ_MAX_SIG)
        return MQ_EREFUSED;
    *msg = buf + pos;
    *mlen = m;
    *sig = buf + pos + m;
    *slen = s;
    return 1;
}

const mq_hdr *mq__find(const mq_msg *m, const char *name)
{
    int i;

    for (i = 0; i < m->count; i++)
        if (same_name(m->h[i].name, m->h[i].name_len, name))
            return &m->h[i];
    return NULL;
}

int mq__valid_value(const char *name, const char *value)
{
    size_t n = strlen(name), v = strlen(value);

    if (strchr(value, '\r') != NULL || strchr(value, '\n') != NULL)
        return 0;
    return n + 2 + v <= MQ_MAX_LINE;
}

void mq__date(time_t t, char *out, size_t outlen)
{
    static const char *const day[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char *const mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    struct tm tm;
    char buf[64];
    size_t i;

    gmtime_r(&t, &tm);
    /* No snprintf("%d") with a locale: build the digits by hand. */
    i = 0;
    memcpy(buf + i, day[tm.tm_wday], 3); i += 3;
    buf[i++] = ','; buf[i++] = ' ';
    buf[i++] = (char)('0' + tm.tm_mday / 10); buf[i++] = (char)('0' + tm.tm_mday % 10);
    buf[i++] = ' ';
    memcpy(buf + i, mon[tm.tm_mon], 3); i += 3;
    buf[i++] = ' ';
    {
        int y = tm.tm_year + 1900;
        buf[i++] = (char)('0' + y / 1000 % 10); buf[i++] = (char)('0' + y / 100 % 10);
        buf[i++] = (char)('0' + y / 10 % 10);   buf[i++] = (char)('0' + y % 10);
    }
    buf[i++] = ' ';
    buf[i++] = (char)('0' + tm.tm_hour / 10); buf[i++] = (char)('0' + tm.tm_hour % 10);
    buf[i++] = ':';
    buf[i++] = (char)('0' + tm.tm_min / 10);  buf[i++] = (char)('0' + tm.tm_min % 10);
    buf[i++] = ':';
    buf[i++] = (char)('0' + tm.tm_sec / 10);  buf[i++] = (char)('0' + tm.tm_sec % 10);
    memcpy(buf + i, " +0000", 7);
    if (outlen > 0) {
        strncpy(out, buf, outlen - 1);
        out[outlen - 1] = '\0';
    }
}

int mq__tries(const char *name)
{
    const char *t = strstr(name, ",T=");
    long n = 0;

    if (t == NULL)
        return 0;
    for (t += 3; *t >= '0' && *t <= '9' && n < 1000000; t++)
        n = n * 10 + (*t - '0');
    return (int)n;
}

/* Read a whole message file, with no link at the end of the path. */
static int read_file(const char *path, char **buf, size_t *len)
{
    struct stat st;
    char *b;
    size_t got = 0;
    int fd;

    fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0)
        return errno == ELOOP ? MQ_EUNSAFE : MQ_ERR;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return MQ_ERR;
    }
    b = malloc((size_t)st.st_size + 1);
    if (b == NULL) {
        close(fd);
        return MQ_ERR;
    }
    while (got < (size_t)st.st_size) {
        ssize_t r = read(fd, b + got, (size_t)st.st_size - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    close(fd);
    b[got] = '\0';
    *buf = b;
    *len = got;
    return MQ_OK;
}

int mq_header(const char *path, const char *name, char *out, size_t outlen)
{
    char *buf;
    size_t len;
    mq_msg m;
    const mq_hdr *h;
    int rc;

    if ((rc = read_file(path, &buf, &len)) != MQ_OK)
        return rc;
    if (mq__parse(buf, len, &m) != MQ_OK) {
        free(buf);
        return MQ_EREFUSED;
    }
    h = mq__find(&m, name);
    if (h == NULL) {
        free(buf);
        return MQ_EMPTY;
    }
    if (h->value_len >= outlen) {
        free(buf);
        errno = ERANGE;
        return MQ_ERR;
    }
    memcpy(out, h->value, h->value_len);
    out[h->value_len] = '\0';
    free(buf);
    return MQ_OK;
}

int mq_body(const char *path, char **body, size_t *len)
{
    char *buf;
    size_t n;
    mq_msg m;
    int rc;

    if ((rc = read_file(path, &buf, &n)) != MQ_OK)
        return rc;
    if (mq__parse(buf, n, &m) != MQ_OK) {
        free(buf);
        return MQ_EREFUSED;
    }
    *len = n - m.body_off;
    memmove(buf, buf + m.body_off, *len);
    buf[*len] = '\0';
    *body = buf;
    return MQ_OK;
}

/* Days from 1970-01-01 to y-m-d in the Gregorian calendar (no timegm in
 * POSIX). */
long mq__days_from_civil(long y, long m, long d)
{
    long era, yoe, doy, doe;

    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int digits(const char *s, size_t len, size_t *pos, int min, int max, long *out)
{
    long v = 0;
    int n = 0;

    while (*pos < len && s[*pos] >= '0' && s[*pos] <= '9' && n < max) {
        v = v * 10 + (s[*pos] - '0');
        (*pos)++;
        n++;
    }
    if (n < min)
        return -1;
    *out = v;
    return 0;
}

int mq__parse_date(const char *s, size_t len, time_t *out)
{
    static const char mon[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    size_t pos = 0, i;
    long day, month = 0, year, hh, mm, ss = 0, zone = 0;
    int sign;

    while (pos < len && s[pos] == ' ')
        pos++;
    /* An optional day name and a comma. */
    if (pos + 4 <= len && s[pos + 3] == ',') {
        pos += 4;
        while (pos < len && s[pos] == ' ')
            pos++;
    }
    if (digits(s, len, &pos, 1, 2, &day) != 0 || pos >= len || s[pos++] != ' ')
        return -1;
    if (pos + 3 > len)
        return -1;
    for (i = 0; i < 12; i++)
        if (memcmp(s + pos, mon + i * 3, 3) == 0)
            month = (long)i + 1;
    if (month == 0)
        return -1;
    pos += 3;
    if (pos >= len || s[pos++] != ' ' || digits(s, len, &pos, 4, 4, &year) != 0 ||
        pos >= len || s[pos++] != ' ' ||
        digits(s, len, &pos, 2, 2, &hh) != 0 || pos >= len || s[pos++] != ':' ||
        digits(s, len, &pos, 2, 2, &mm) != 0)
        return -1;
    if (pos < len && s[pos] == ':') {
        pos++;
        if (digits(s, len, &pos, 2, 2, &ss) != 0)
            return -1;
    }
    if (pos >= len || s[pos++] != ' ' || pos >= len || (s[pos] != '+' && s[pos] != '-'))
        return -1;
    sign = s[pos++] == '-' ? -1 : 1;
    if (digits(s, len, &pos, 4, 4, &zone) != 0)
        return -1;
    while (pos < len && s[pos] == ' ')
        pos++;
    if (pos != len || day < 1 || day > 31 || hh > 23 || mm > 59 || ss > 60 ||
        zone % 100 > 59 || year < 1970 || year > 9999)
        return -1;
    *out = (time_t)(mq__days_from_civil(year, month, day) * 86400L + hh * 3600 + mm * 60 + ss -
                    sign * ((zone / 100) * 3600 + (zone % 100) * 60));
    return 0;
}
