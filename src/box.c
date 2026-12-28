/* mqpost: the mailbox core (spec/design.md, "On disk").
 *
 * A mailbox is a directory with the folders tmp, new, cur, done, and dead.
 * mq_open opens each folder one time, relative to the mailbox and with no
 * link following (REQ-060, REQ-091); every later file operation is
 * relative to those descriptors, so a folder that is swapped for a link
 * after the open does not move a message out of the mailbox.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <unistd.h>
#include "internal.h"

enum { F_TMP, F_NEW, F_CUR, F_DONE, F_DEAD, F_COUNT };
static const char *const folder_name[F_COUNT] = { "tmp", "new", "cur", "done", "dead" };

#define MQ_PATH_MAX 4096

struct mq_box {
    int dirfd;
    int fd[F_COUNT];
    char path[MQ_PATH_MAX];
    char root[MQ_PATH_MAX];
    char name[128];
    int flags;
    int arity;                /* -1: not the mailbox of a function */
    int outbox;               /* the name is out.HOST (REQ-100) */
    long quota;               /* messages per minute for each sender (REQ-133) */
    int quota_fd;             /* quota/: one token bucket for each sender */
    int durable;
    long size_limit;
    long try_limit;
    long lease;
    long message_limit;
    long byte_limit;          /* bytes in new/ (REQ-132) */
    long reserve;             /* percent of the file system that stays free (REQ-131) */
    long max_age;
    long time_limit;          /* for a function: seconds (REQ-053) */
    long cooldown;            /* for a function: the first cooldown of its breaker (REQ-124) */
    long memory_limit;        /* for a function: bytes (REQ-093) */
    char types[512];          /* box.conf types=: comma-separated, or empty */
    int signatures;           /* box.conf signatures=yes (REQ-061) */
    char keys[65536];         /* box.conf key= lines, joined with commas */
    long date_window;         /* seconds, for signed messages (REQ-114) */
    long backoff;             /* seconds before the first retry (REQ-120) */
    long backoff_limit;       /* the longest backoff (REQ-121) */
    int order_skip;           /* order=skip (REQ-123), else strict (REQ-122) */
    int got_fd;               /* got/: the IDs of signed messages (REQ-094) */
    int sig_fd;               /* sig/: the signature files (REQ-116); opened when needed */
    long last_sec, last_usec; /* the newest name in new/ and cur/ at the open */
};

static int real_clock(struct timespec *ts)
{
    return clock_gettime(CLOCK_REALTIME, ts);
}

int (*mq__clock)(struct timespec *ts) = real_clock;

/* For the names of this process (REQ-011, REQ-090). */
static unsigned long proc_seq;
static long proc_last_sec, proc_last_usec;

static int is_entry(const char *name)
{
    return name[0] != '.';
}

/* Make each missing directory of path, with the mode 0700. */
static int mkdir_p(const char *path)
{
    char buf[MQ_PATH_MAX];
    size_t i, n = strlen(path);

    if (n == 0 || n >= sizeof buf)
        return -1;
    memcpy(buf, path, n + 1);
    for (i = 1; i <= n; i++) {
        if (buf[i] == '/' || buf[i] == '\0') {
            char c = buf[i];
            buf[i] = '\0';
            if (mkdir(buf, 0700) != 0 && errno != EEXIST)
                return -1;
            buf[i] = c;
        }
    }
    return 0;
}

/* The root of the ephemeral mailboxes: $TMPDIR/mqpost-UID, made by this
 * user with the mode 0700, and no link (REQ-003, REQ-092). */
static int ephemeral_root(char *out, size_t outlen)
{
    const char *tmp = getenv("TMPDIR");
    struct stat st;
    int n;

    if (tmp == NULL || tmp[0] == '\0')
        tmp = "/tmp";
    n = snprintf(out, outlen, "%s/mqpost-%ld", tmp, (long)geteuid());
    if (n < 0 || (size_t)n >= outlen) {
        errno = ENAMETOOLONG;
        return MQ_ERR;
    }
    if (mkdir(out, 0700) != 0 && errno != EEXIST)
        return MQ_ERR;
    if (lstat(out, &st) != 0)
        return MQ_ERR;
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 07777) != 0700)
        return MQ_EUNSAFE;
    return MQ_OK;
}

int mq__durable_root(char *out, size_t outlen)
{
    const char *r = getenv("MQPOST_ROOT");
    int n;

    if (r != NULL && r[0] != '\0') {
        n = snprintf(out, outlen, "%s", r);
    } else {
        const char *home = getenv("HOME");
        if (home == NULL || home[0] == '\0') {
            errno = ENOENT;
            return MQ_ERR;
        }
        n = snprintf(out, outlen, "%s/.local/share/mqpost", home);
    }
    if (n < 0 || (size_t)n >= outlen) {
        errno = ENAMETOOLONG;
        return MQ_ERR;
    }
    return mkdir_p(out) == 0 ? MQ_OK : MQ_ERR;
}

/* Open (and make, if missing) the directory name in dirfd: a directory of
 * this user, not a link; a new one gets the mode 0700 exactly (REQ-002). */
static int open_dir(int dirfd, const char *name, int *out)
{
    struct stat st;
    int made, fd;

    made = mkdirat(dirfd, name, 0700) == 0;
    if (!made && errno != EEXIST)
        return MQ_ERR;
    if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
        return MQ_ERR;
    if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode))
        return MQ_EUNSAFE;
    fd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0)
        return (errno == ELOOP || errno == ENOTDIR) ? MQ_EUNSAFE : MQ_ERR;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return MQ_ERR;
    }
    if (st.st_uid != geteuid()) {
        close(fd);
        return MQ_EUNSAFE;
    }
    if (made && fchmod(fd, 0700) != 0) {
        close(fd);
        return MQ_ERR;
    }
    *out = fd;
    return MQ_OK;
}

static int parse_long(const char *s, long *out)
{
    long v = 0;

    if (*s == '\0')
        return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || v > 100000000000L)
            return -1;
        v = v * 10 + (*s - '0');
    }
    *out = v;
    return 0;
}

/* Read box.conf (spec/design.md, "box.conf"). A key that mqpost does not
 * enforce yet (signatures=yes) makes the open fail, so that a mailbox is
 * never less safe than its owner wrote. */
static int read_conf(mq_box *b)
{
    static char buf[65536];   /* box.conf; one key of a post-quantum algorithm is ~2.6 KB */
    size_t got = 0;
    char *line, *next;
    int fd;

    fd = openat(b->dirfd, "box.conf", O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT)
            return MQ_OK;
        return errno == ELOOP ? MQ_EUNSAFE : MQ_ERR;
    }
    while (got < sizeof buf - 1) {
        ssize_t r = read(fd, buf + got, sizeof buf - 1 - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    close(fd);
    buf[got] = '\0';

    for (line = buf; line != NULL && *line; line = next) {
        char *eq, *hash, *end;
        long v;

        next = strchr(line, '\n');
        if (next != NULL)
            *next++ = '\0';
        if ((hash = strchr(line, '#')) != NULL)
            *hash = '\0';
        end = line + strlen(line);
        while (end > line && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r'))
            *--end = '\0';
        while (*line == ' ' || *line == '\t')
            line++;
        if (*line == '\0' || (eq = strchr(line, '=')) == NULL)
            continue;
        *eq = '\0';

#define NUMBER(key, field) \
        if (strcmp(line, key) == 0) { \
            if (parse_long(eq + 1, &v) != 0) { errno = EINVAL; return MQ_ERR; } \
            b->field = v; continue; }
        NUMBER("size_limit", size_limit)
        NUMBER("try_limit", try_limit)
        NUMBER("lease", lease)
        NUMBER("message_limit", message_limit)
        NUMBER("byte_limit", byte_limit)
        NUMBER("reserve", reserve)
        NUMBER("date_window", date_window)
        NUMBER("backoff", backoff)
        NUMBER("backoff_limit", backoff_limit)
        NUMBER("max_age", max_age)
        NUMBER("time_limit", time_limit)
        NUMBER("cooldown", cooldown)
        NUMBER("quota", quota)
        NUMBER("memory_limit", memory_limit)
#undef NUMBER
        if (strcmp(line, "durable") == 0) {
            b->durable = strcmp(eq + 1, "no") != 0;
        } else if (strcmp(line, "order") == 0) {
            if (strcmp(eq + 1, "skip") != 0 && strcmp(eq + 1, "strict") != 0) {
                errno = EINVAL;
                return MQ_ERR;
            }
            b->order_skip = strcmp(eq + 1, "skip") == 0;
        } else if (strcmp(line, "signatures") == 0) {
            b->signatures = strcmp(eq + 1, "no") != 0;
        } else if (strcmp(line, "key") == 0) {
            /* One key for each line (spec/design.md, "Keys as built"). */
            size_t have = strlen(b->keys), add = strlen(eq + 1);
            if (add == 0 || strchr(eq + 1, ',') != NULL || have + add + 2 >= sizeof b->keys) {
                errno = EINVAL;
                return MQ_ERR;
            }
            if (have > 0)
                b->keys[have++] = ',';
            memcpy(b->keys + have, eq + 1, add + 1);
        } else if (strcmp(line, "keys") == 0) {
            errno = EINVAL;     /* the old form: a list in one line; now key= lines */
            return MQ_ERR;
        } else if (strcmp(line, "types") == 0) {
            if (strlen(eq + 1) >= sizeof b->types) {
                errno = EINVAL;
                return MQ_ERR;
            }
            strcpy(b->types, eq + 1);
        }
    }
    return MQ_OK;
}

/* The time in a file name SECONDS.MICROS..., or -1. */
static int name_time(const char *name, long *sec, long *usec)
{
    int i;

    for (i = 0; i < 17; i++) {
        if (i == 10 ? name[i] != '.' : (name[i] < '0' || name[i] > '9'))
            return -1;
    }
    *sec = strtol(name, NULL, 10);
    *usec = strtol(name + 11, NULL, 10);
    return 0;
}

/* Call fn for each entry of a folder. */
static int each_entry(int fd, void (*fn)(void *ctx, const char *name), void *ctx)
{
    DIR *d;
    struct dirent *e;
    int dfd = openat(fd, ".", O_RDONLY | O_DIRECTORY);

    if (dfd < 0)
        return MQ_ERR;
    d = fdopendir(dfd);
    if (d == NULL) {
        close(dfd);
        return MQ_ERR;
    }
    while ((e = readdir(d)) != NULL)
        if (is_entry(e->d_name))
            fn(ctx, e->d_name);
    closedir(d);
    return MQ_OK;
}

/* As each_entry, with the dot names too (not . and ..). */
static int each_entry_all(int fd, void (*fn)(void *ctx, const char *name), void *ctx)
{
    DIR *d;
    struct dirent *e;
    int dfd = openat(fd, ".", O_RDONLY | O_DIRECTORY);

    if (dfd < 0)
        return MQ_ERR;
    d = fdopendir(dfd);
    if (d == NULL) {
        close(dfd);
        return MQ_ERR;
    }
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
            fn(ctx, e->d_name);
    closedir(d);
    return MQ_OK;
}

static void newest_fn(void *ctx, const char *name)
{
    mq_box *b = ctx;
    long s, u;

    if (name_time(name, &s, &u) == 0 &&
        (s > b->last_sec || (s == b->last_sec && u > b->last_usec))) {
        b->last_sec = s;
        b->last_usec = u;
    }
}

struct clean_ctx {
    int fd;
    time_t now;
};

static void clean_fn(void *ctx, const char *name)
{
    struct clean_ctx *c = ctx;
    struct stat st;

    if (fstatat(c->fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
        !S_ISDIR(st.st_mode) && st.st_mtime + MQ_TMP_MAX_AGE < c->now)
        unlinkat(c->fd, name, 0);
}

static void count_fn(void *ctx, const char *name)
{
    (void)name;
    ++*(size_t *)ctx;
}

/* The arity of a mailbox name SERVICE.FUNCTION.ARITY, else -1 (REQ-097):
 * three parts, and the last is 0 to 255 in digits, as in an address. */
static int name_arity(const char *name)
{
    const char *d1 = strchr(name, '.'), *d2, *a;
    int arity = 0;

    if (strncmp(name, "out.", 4) == 0)
        return -1;                      /* an outbox, not a function */
    if (d1 == NULL || d1 == name || (d2 = strchr(d1 + 1, '.')) == NULL || d2 == d1 + 1 ||
        strchr(d2 + 1, '.') != NULL)
        return -1;
    a = d2 + 1;
    if (*a == '\0' || strlen(a) > 3 || (a[0] == '0' && a[1] != '\0'))
        return -1;
    for (; *a; a++) {
        if (*a < '0' || *a > '9')
            return -1;
        arity = arity * 10 + (*a - '0');
    }
    return arity > 255 ? -1 : arity;
}

void mq_close(mq_box *box)
{
    int i;

    if (box == NULL)
        return;
    for (i = 0; i < F_COUNT; i++)
        if (box->fd[i] >= 0)
            close(box->fd[i]);
    if (box->dirfd >= 0)
        close(box->dirfd);
    if (box->got_fd >= 0)
        close(box->got_fd);
    if (box->quota_fd >= 0)
        close(box->quota_fd);
    if (box->sig_fd >= 0)
        close(box->sig_fd);
    free(box);
}

static int resolve_root(const char *root, int flags, char *buf, size_t len, const char **out);
static void conf_keys(const char *root, char *keys, size_t len);

int mq_open(const char *root, const char *name, int flags, mq_box **out)
{
    char rootbuf[MQ_PATH_MAX];
    struct clean_ctx cc;
    struct timespec now;
    mq_box *b;
    int rootfd, made, rc, i, n;

    *out = NULL;
    if (name == NULL || !mq__valid_part(name, strlen(name), sizeof ((mq_address *)0)->mailbox))
        return MQ_EREFUSED;
    /* REQ-096: the folders of the modules and of the data of functions. */
    if (strcmp(name, "functions") == 0 || strcmp(name, "data") == 0)
        return MQ_EREFUSED;
    if ((rc = resolve_root(root, flags, rootbuf, sizeof rootbuf, &root)) != MQ_OK)
        return rc;

    b = calloc(1, sizeof *b);
    if (b == NULL)
        return MQ_ERR;
    b->dirfd = -1;
    b->got_fd = -1;
    b->quota_fd = -1;
    b->sig_fd = -1;
    for (i = 0; i < F_COUNT; i++)
        b->fd[i] = -1;
    b->durable = !(flags & MQ_EPHEMERAL);
    b->flags = flags;
    b->arity = name_arity(name);
    b->outbox = strncmp(name, "out.", 4) == 0;
    snprintf(b->root, sizeof b->root, "%s", root);
    snprintf(b->name, sizeof b->name, "%s", name);
    b->size_limit = 65536;
    b->try_limit = 5;
    b->lease = 300;
    b->reserve = 1;
    b->date_window = 86400;
    b->backoff = 1;
    b->backoff_limit = 300;
    b->time_limit = 10;
    b->cooldown = 10;
    b->memory_limit = 64L * 1024 * 1024;
    n = snprintf(b->path, sizeof b->path, "%s/%s", root, name);
    if (n < 0 || (size_t)n >= sizeof b->path) {
        free(b);
        errno = ENAMETOOLONG;
        return MQ_ERR;
    }

    rootfd = open(root, O_RDONLY | O_DIRECTORY);
    if (rootfd < 0) {
        free(b);
        return MQ_ERR;
    }
    made = !(flags & MQ_EXISTING) && mkdirat(rootfd, name, 0700) == 0;
    if ((flags & MQ_EXISTING) && faccessat(rootfd, name, F_OK, AT_EACCESS) != 0) {
        close(rootfd);
        free(b);
        return MQ_ERR;          /* errno: ENOENT */
    }
    rc = open_dir(rootfd, name, &b->dirfd);
    close(rootfd);
    if (rc != MQ_OK)
        goto fail;
    if (made && fchmod(b->dirfd, 0700) != 0) {
        rc = MQ_ERR;
        goto fail;
    }
    for (i = 0; i < F_COUNT; i++)
        if ((rc = open_dir(b->dirfd, folder_name[i], &b->fd[i])) != MQ_OK)
            goto fail;

    /* The first create decides durable or ephemeral, and box.conf records it. */
    if (made) {
        int fd = openat(b->dirfd, "box.conf", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            /* An outbox waits for a host that can be off for days. */
            const char *line = b->outbox
                ? (b->durable ? "durable=yes\ntry_limit=100000\nmax_age=432000\nbackoff_limit=600\ntime_limit=60\n"
                              : "durable=no\ntry_limit=100000\nmax_age=432000\nbackoff_limit=600\ntime_limit=60\n")
                : (b->durable ? "durable=yes\n" : "durable=no\n");
            ssize_t w = write(fd, line, strlen(line));
            close(fd);
            if (w < 0) {
                rc = MQ_ERR;
                goto fail;
            }
        }
    }
    if ((rc = read_conf(b)) != MQ_OK)
        goto fail;
    if (b->outbox)
        conf_keys(root, b->keys, sizeof b->keys);       /* REQ-140 */
    if (b->signatures && (rc = open_dir(b->dirfd, "got", &b->got_fd)) != MQ_OK)
        goto fail;
    if (b->quota > 0 && (rc = open_dir(b->dirfd, "quota", &b->quota_fd)) != MQ_OK)
        goto fail;

    /* REQ-081: a send that a crash stopped leaves a file in tmp. */
    if (mq__clock(&now) != 0) {
        rc = MQ_ERR;
        goto fail;
    }
    cc.fd = b->fd[F_TMP];
    cc.now = now.tv_sec;
    each_entry(b->fd[F_TMP], clean_fn, &cc);

    /* REQ-090: a new name is after the newest name in the mailbox. */
    each_entry(b->fd[F_NEW], newest_fn, b);
    each_entry(b->fd[F_CUR], newest_fn, b);

    *out = b;
    return MQ_OK;

fail:
    mq_close(b);
    return rc;
}

/* The names of this machine: "local", "localhost", the host name, and
 * the names of the line "local = NAME..." of ROOT/hosts.conf (the names
 * that other hosts use for it; the first one goes into From headers that
 * leave the machine). */
static int conf_local_names(const char *root, char *out, size_t len)
{
    char path[MQ_PATH_MAX + 16], line[1024];
    FILE *f;

    out[0] = '\0';
    if (root == NULL || (size_t)snprintf(path, sizeof path, "%s/hosts.conf", root) >= sizeof path ||
        (f = fopen(path, "r")) == NULL)
        return 0;
    while (fgets(line, sizeof line, f) != NULL) {
        char *p = line, *eq, *hash;
        if ((hash = strchr(p, '#')) != NULL)
            *hash = '\0';
        while (*p == ' ' || *p == '\t')
            p++;
        if (strncmp(p, "local", 5) != 0)
            continue;
        eq = p + 5;
        while (*eq == ' ' || *eq == '\t')
            eq++;
        if (*eq != '=')
            continue;
        snprintf(out, len, "%s", eq + 1);
        break;
    }
    fclose(f);
    return out[0] != '\0';
}

/* REQ-140: the "key = ..." lines of ROOT/hosts.conf, the keys that may
 * sign a message that leaves this machine, added to keys (comma-joined). */
static void conf_keys(const char *root, char *keys, size_t len)
{
    char path[MQ_PATH_MAX + 16], line[8192];
    FILE *f;

    if (root == NULL || (size_t)snprintf(path, sizeof path, "%s/hosts.conf", root) >= sizeof path ||
        (f = fopen(path, "r")) == NULL)
        return;
    while (fgets(line, sizeof line, f) != NULL) {
        char *p = line, *v, *end;
        size_t have, add;
        while (*p == ' ' || *p == '\t')
            p++;
        if (strncmp(p, "key", 3) != 0)
            continue;
        v = p + 3;
        while (*v == ' ' || *v == '\t')
            v++;
        if (*v++ != '=')
            continue;
        while (*v == ' ' || *v == '\t')
            v++;
        end = v + strlen(v);
        while (end > v && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t'))
            *--end = '\0';
        have = strlen(keys);
        add = strlen(v);
        if (add == 0 || strchr(v, ',') != NULL || strchr(v, '#') != NULL || have + add + 2 >= len)
            continue;
        if (have > 0)
            keys[have++] = ',';
        memcpy(keys + have, v, add + 1);
    }
    fclose(f);
}

static int is_local(const char *root, const char *host)
{
    char h[256], names[1024], *p;

    if (strcmp(host, "local") == 0 || strcmp(host, "localhost") == 0)
        return 1;
    if (gethostname(h, sizeof h) == 0) {
        h[sizeof h - 1] = '\0';
        if (strcmp(host, h) == 0)
            return 1;
    }
    if (!conf_local_names(root, names, sizeof names))
        return 0;
    for (p = strtok(names, " \t\r\n"); p != NULL; p = strtok(NULL, " \t\r\n"))
        if (strcmp(p, host) == 0)
            return 1;
    return 0;
}

/* The name of this machine for other hosts. */
static int self_name(const char *root, char *out, size_t len)
{
    char names[1024], *p;

    if (conf_local_names(root, names, sizeof names) &&
        (p = strtok(names, " \t\r\n")) != NULL && mq__valid_part(p, strlen(p), 64)) {
        snprintf(out, len, "%s", p);
        return 0;
    }
    if (gethostname(out, len) != 0)
        return -1;
    out[len - 1] = '\0';
    return 0;
}

/* The root for flags when root is NULL ($MQPOST_ROOT or the ephemeral one). */
static int resolve_root(const char *root, int flags, char *buf, size_t len, const char **out)
{
    int rc;

    if (root != NULL) {
        *out = root;
        return MQ_OK;
    }
    rc = (flags & MQ_EPHEMERAL) ? ephemeral_root(buf, len) : mq__durable_root(buf, len);
    *out = buf;
    return rc;
}

int mq_open_address(const char *root, const char *uri, int flags, mq_box **out)
{
    char rootbuf[MQ_PATH_MAX];
    mq_address a;
    int rc;

    *out = NULL;
    if ((rc = resolve_root(root, flags, rootbuf, sizeof rootbuf, &root)) != MQ_OK)
        return rc;
    if (mq_parse_address(uri, &a) != MQ_OK)
        return MQ_EREFUSED;
    if (a.arity >= 0 && strcmp(a.service, "out") == 0)
        return MQ_EREFUSED;             /* out.* names are outboxes */
    if (!is_local(root, a.host)) {
        /* REQ-100: the outbox of that host; the To header keeps the address. */
        char name[128];
        if (strcmp(a.host, "key") == 0)
            return MQ_EREFUSED;         /* "key" is a word of hosts.conf, not a host */
        if ((size_t)snprintf(name, sizeof name, "out.%s", a.host) >= sizeof name)
            return MQ_EREFUSED;
        if ((rc = mq_open(root, name, flags, out)) != MQ_OK)
            return rc;
        (*out)->arity = a.arity;
        return MQ_OK;
    }
    if ((rc = mq_open(root, a.mailbox, flags, out)) != MQ_OK)
        return rc;
    (*out)->arity = a.arity;
    return MQ_OK;
}

/* For a message to another host: "mq://local/x" becomes "mq://HOSTNAME/x",
 * so that the other host can answer (and does not refuse it, REQ-107). */
static const char *with_host_name(const char *root, const char *addr, char *out, size_t len)
{
    mq_address a;
    char h[256];
    const char *rest;

    if (addr == NULL || mq_parse_address(addr, &a) != MQ_OK || !is_local(root, a.host) ||
        self_name(root, h, sizeof h) != 0)
        return addr;
    rest = strchr(addr + 5, '/');
    if (rest == NULL || (size_t)snprintf(out, len, "mq://%s%s", h, rest) >= len)
        return addr;
    return out;
}

/* The number of arguments in a body: one per line (REQ-041). */
static long count_args(const char *body, size_t len)
{
    long n = 0;
    size_t i;

    for (i = 0; i < len; i++)
        if (body[i] == '\n')
            n++;
    if (len > 0 && body[len - 1] != '\n')
        n++;
    return n;
}

/* The next name: SECONDS.MICROS.SEQ.PID.HOST, after each name that this
 * process made and after the newest name in the mailbox at the open. */
static int next_name(mq_box *b, char *base, size_t len)
{
    static char host[64];
    struct timespec ts;
    long sec, usec;
    int n;

    if (host[0] == '\0') {
        char h[256];
        size_t i;
        if (gethostname(h, sizeof h) != 0)
            strcpy(h, "localhost");
        h[sizeof h - 1] = '\0';
        for (i = 0; h[i] != '\0' && i < sizeof host - 1; i++) {
            char c = h[i];
            host[i] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '-' || c == '_') ? c : '-';
        }
        if (i == 0)
            host[i++] = 'x';
        host[i] = '\0';
    }

    if (mq__clock(&ts) != 0)
        return MQ_ERR;
    sec = (long)ts.tv_sec;
    usec = ts.tv_nsec / 1000;
    if (sec < b->last_sec || (sec == b->last_sec && usec <= b->last_usec)) {
        sec = b->last_sec;
        usec = b->last_usec + 1;
    }
    if (sec < proc_last_sec || (sec == proc_last_sec && usec <= proc_last_usec)) {
        sec = proc_last_sec;
        usec = proc_last_usec + 1;
    }
    if (usec >= 1000000) {
        sec++;
        usec -= 1000000;
    }
    b->last_sec = proc_last_sec = sec;
    b->last_usec = proc_last_usec = usec;
    proc_seq = (proc_seq + 1) % 1000000;

    n = snprintf(base, len, "%010ld.%06ld.%06lu.%ld.%s",
                 sec, usec, proc_seq, (long)getpid(), host);
    if (n < 0 || (size_t)n >= len) {
        errno = ENAMETOOLONG;
        return MQ_ERR;
    }
    return MQ_OK;
}

struct bytes_ctx {
    int fd;
    long long bytes;
};

static void bytes_fn(void *ctx, const char *name)
{
    struct bytes_ctx *c = ctx;
    struct stat st;

    if (fstatat(c->fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode))
        c->bytes += (long long)st.st_size;
}

/* REQ-133: one token from the bucket of sender; MQ_OK, or MQ_EBUSY when
 * the sender used its quota. The bucket is quota/SENDER: "MS TOKENS" (in
 * thousandths), changed under an fcntl lock. */
static int quota_take(mq_box *b, const char *sender)
{
    char name[80], buf[64];
    struct flock lk;
    struct timespec now;
    long long last = 0, tokens, cap = (long long)b->quota * 1000, ms;
    size_t i;
    ssize_t r;
    int fd, rc = MQ_OK;

    if (b->quota <= 0 || b->quota_fd < 0 || sender == NULL || sender[0] == '\0')
        return MQ_OK;
    for (i = 0; sender[i] && i < sizeof name - 2; i++) {
        char c = sender[i];
        name[i] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '-' || c == '_') ? c : '_';
    }
    name[i] = '\0';
    fd = openat(b->quota_fd, name, O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    if (fd < 0)
        return MQ_ERR;
    memset(&lk, 0, sizeof lk);
    lk.l_type = F_WRLCK;
    lk.l_whence = SEEK_SET;
    while (fcntl(fd, F_SETLKW, &lk) != 0) {
        if (errno != EINTR) {
            close(fd);
            return MQ_ERR;
        }
    }
    mq__clock(&now);
    ms = (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    tokens = cap;
    r = pread(fd, buf, sizeof buf - 1, 0);
    if (r > 0) {
        buf[r] = '\0';
        if (sscanf(buf, "%lld %lld", &last, &tokens) != 2)
            tokens = cap;
        if (ms > last)
            tokens += (ms - last) * b->quota / 60;      /* quota*1000 per 60000 ms */
        if (tokens > cap)
            tokens = cap;
    }
    if (tokens < 1000)
        rc = MQ_EBUSY;
    else
        tokens -= 1000;
    i = (size_t)snprintf(buf, sizeof buf, "%lld %lld\n", ms, tokens);
    if (pwrite(fd, buf, i, 0) != (ssize_t)i || ftruncate(fd, (off_t)i) != 0)
        rc = rc == MQ_OK ? MQ_ERR : rc;
    close(fd);                          /* the lock goes with the descriptor */
    return rc;
}

/* The limits that can change later (REQ-130): MQ_OK or MQ_EBUSY. */
static int room_for(mq_box *b, size_t len)
{
    if (b->message_limit > 0) {
        size_t n = 0;
        if (each_entry(b->fd[F_NEW], count_fn, &n) != MQ_OK)
            return MQ_ERR;
        if ((long)n >= b->message_limit)
            return MQ_EBUSY;                    /* REQ-089 */
    }
    if (b->byte_limit > 0) {
        struct bytes_ctx c;
        c.fd = b->fd[F_NEW];
        c.bytes = 0;
        if (each_entry(b->fd[F_NEW], bytes_fn, &c) != MQ_OK)
            return MQ_ERR;
        if (c.bytes + (long long)len > b->byte_limit)
            return MQ_EBUSY;                    /* REQ-132 */
    }
    if (b->reserve > 0) {
        struct statvfs vfs;
        if (fstatvfs(b->fd[F_TMP], &vfs) == 0 && vfs.f_blocks > 0) {
            /* free < reserve% of all, in blocks; both sides in 1/100 blocks */
            double free_blocks = (double)vfs.f_bavail, all = (double)vfs.f_blocks;
            double need = (double)len / (vfs.f_frsize ? (double)vfs.f_frsize : 512.0);
            if (b->reserve >= 100 || (free_blocks - need) * 100.0 < all * (double)b->reserve)
                return MQ_EBUSY;                /* REQ-131 */
        }
    }
    return MQ_OK;
}

static int count_folder(int fd, size_t *n)
{
    *n = 0;
    return each_entry(fd, count_fn, n);
}

/* Write the message into tmp/, fsync it, rename it into new/, and fsync
 * new/ (REQ-004, REQ-010). On a failure, no part stays in tmp/ (REQ-088). */
static int write_message(mq_box *b, const char *base, const char *buf, size_t len)
{
    char file[MQ_NAME_MAX];
    size_t done = 0;
    int fd, saved;

    if ((long)len > b->size_limit)
        return MQ_EREFUSED;
    {
        int rc = room_for(b, len);
        if (rc != MQ_OK)
            return rc;
    }
    if ((size_t)snprintf(file, sizeof file, "%s,T=0", base) >= sizeof file) {
        errno = ENAMETOOLONG;
        return MQ_ERR;
    }

    fd = openat(b->fd[F_TMP], file, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0)
        return MQ_ERR;
    if (fchmod(fd, 0600) != 0)
        goto fail;
    while (done < len) {
        ssize_t w = write(fd, buf + done, len - done);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            if (w == 0)
                errno = EIO;
            goto fail;
        }
        done += (size_t)w;
    }
    if (b->durable && fsync(fd) != 0)
        goto fail;
    if (close(fd) != 0) {
        fd = -1;
        goto fail;
    }
    fd = -1;
    if (renameat(b->fd[F_TMP], file, b->fd[F_NEW], file) != 0)
        goto fail;
    if (b->durable && fsync(b->fd[F_NEW]) != 0)
        return MQ_ERR;          /* the message is in new/; the sync failed */
    return MQ_OK;

fail:
    saved = errno;
    if (fd >= 0)
        close(fd);
    unlinkat(b->fd[F_TMP], file, 0);
    errno = saved;
    return MQ_ERR;
}

static int type_allowed(const mq_box *b, const char *type, size_t tlen)
{
    const char *p = b->types;

    if (b->types[0] == '\0')
        return 1;
    while (*p) {
        const char *c = strchr(p, ',');
        size_t n = c ? (size_t)(c - p) : strlen(p);
        if (type != NULL && n == tlen && strncmp(p, type, n) == 0)
            return 1;
        if (c == NULL)
            break;
        p = c + 1;
    }
    return 0;
}

static int copy_id(const char *base, char *id, size_t idlen)
{
    if (id != NULL && idlen > 0 &&
        (size_t)snprintf(id, idlen, "<%s@mqpost>", base) >= idlen) {
        errno = ERANGE;
        return MQ_ERR;
    }
    return MQ_OK;
}

int mq_send(mq_box *box, const mq_headers *h, const void *body, size_t len,
            char *id, size_t idlen)
{
    static const mq_headers none = { NULL, NULL, NULL, NULL, NULL, 0 };
    struct { const char *name; const char *value; } hv[5];
    char base[MQ_NAME_MAX], date[40], expires[40];
    struct timespec ts;
    char *buf;
    size_t cap, off = 0;
    int i, rc;

    if (h == NULL)
        h = &none;
    if (box->signatures)
        return MQ_EREFUSED;             /* REQ-061: mq_send can not sign */
    mq_headers out_h;
    char out_from[1100], out_reply[1100];
    if (box->outbox) {
        char *from = out_from, *reply = out_reply;
        out_h = *h;
        out_h.from = with_host_name(box->root, h->from, from, sizeof out_from);
        out_h.reply_to = with_host_name(box->root, h->reply_to, reply, sizeof out_reply);
        h = &out_h;
    }
    hv[0].name = "From";        hv[0].value = h->from;
    hv[1].name = "To";          hv[1].value = h->to;
    hv[2].name = "In-Reply-To"; hv[2].value = h->in_reply_to;
    hv[3].name = "Reply-To";    hv[3].value = h->reply_to;
    hv[4].name = "Type";        hv[4].value = h->type;
    for (i = 0; i < 5; i++)
        if (hv[i].value != NULL && !mq__valid_value(hv[i].name, hv[i].value))
            return MQ_EREFUSED;         /* REQ-087 */
    if (h->expires_in < 0)
        return MQ_EREFUSED;
    if (!type_allowed(box, h->type, h->type ? strlen(h->type) : 0))
        return MQ_EREFUSED;
    if (len > (size_t)box->size_limit)
        return MQ_EREFUSED;             /* REQ-013, before any work */
    if (box->arity >= 0 && count_args(body, len) != box->arity)
        return MQ_EREFUSED;             /* REQ-041 */

    if ((rc = next_name(box, base, sizeof base)) != MQ_OK)
        return rc;
    if (mq__clock(&ts) != 0)
        return MQ_ERR;
    mq__date(ts.tv_sec, date, sizeof date);

    cap = len + 80 + sizeof date + sizeof base;
    for (i = 0; i < 5; i++)
        if (hv[i].value != NULL)
            cap += strlen(hv[i].name) + strlen(hv[i].value) + 3;
    if (h->expires_in > 0) {
        mq__date(ts.tv_sec + (time_t)h->expires_in, expires, sizeof expires);
        cap += sizeof expires + 12;
    }
    buf = malloc(cap);
    if (buf == NULL)
        return MQ_ERR;

#define ADD(name, value) \
    off += (size_t)snprintf(buf + off, cap - off, "%s: %s\n", name, value)
    if (h->from) ADD("From", h->from);
    if (h->to) ADD("To", h->to);
    ADD("Date", date);
    off += (size_t)snprintf(buf + off, cap - off, "Message-ID: <%s@mqpost>\n", base);
    if (h->in_reply_to) ADD("In-Reply-To", h->in_reply_to);
    if (h->reply_to) ADD("Reply-To", h->reply_to);
    if (h->expires_in > 0) ADD("Expires", expires);
    if (h->type) ADD("Type", h->type);
    if (box->arity >= 0)
        off += (size_t)snprintf(buf + off, cap - off, "Args: %d\n", box->arity);
#undef ADD
    buf[off++] = '\n';
    if (len > 0)
        memcpy(buf + off, body, len);
    off += len;

    rc = write_message(box, base, buf, off);
    free(buf);
    if (rc != MQ_OK)
        return rc;
    return copy_id(base, id, idlen);
}

static int deliver_as(mq_box *box, const void *input, size_t inlen, const char *peer,
                      char *id, size_t idlen);

int mq_deliver(mq_box *box, const void *msg, size_t len, char *id, size_t idlen)
{
    return deliver_as(box, msg, len, NULL, id, idlen);
}

static int read_at(int fd, const char *name, char **out, size_t *len);

/* sig/, made when a mailbox first needs it. */
static int sig_folder(mq_box *b)
{
    if (b->sig_fd >= 0)
        return MQ_OK;
    return open_dir(b->dirfd, "sig", &b->sig_fd);
}

/* REQ-116, REQ-117: the signature of msg into sig/HASH, by a rename, so
 * that it is there before the message is in new/. */
static int write_sig(mq_box *b, const char *msg, size_t len, const char *sig, size_t slen)
{
    char name[65], tmp[96];
    size_t done = 0;
    int fd, rc;

    if ((rc = sig_folder(b)) != MQ_OK)
        return rc;
    mq__id_name(msg, len, name);
    snprintf(tmp, sizeof tmp, ".tmp.%s.%ld", name, (long)getpid());
    fd = openat(b->sig_fd, tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return MQ_ERR;
    while (done < slen) {
        ssize_t w = write(fd, sig + done, slen - done);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            break;
        done += (size_t)w;
    }
    if (done != slen || (b->durable && fsync(fd) != 0) || close(fd) != 0 ||
        renameat(b->sig_fd, tmp, b->sig_fd, name) != 0) {
        int saved = errno;
        unlinkat(b->sig_fd, tmp, 0);
        errno = saved;
        return MQ_ERR;
    }
    if (b->durable)
        fsync(b->sig_fd);
    return MQ_OK;
}

/* The signature file of msg, or MQ_EMPTY when it has none. */
static int read_sig(mq_box *b, const char *msg, size_t len, char **sig, size_t *slen)
{
    char name[65];

    if (sig_folder(b) != MQ_OK)
        return MQ_ERR;
    mq__id_name(msg, len, name);
    {
        struct stat st;
        if (fstatat(b->sig_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            return errno == ENOENT ? MQ_EMPTY : MQ_ERR;
    }
    return read_at(b->sig_fd, name, sig, slen) == MQ_OK ? MQ_OK : MQ_ERR;
}

/* 1 when msg has a signature file with a good signature by a key of now. */
static int stored_sig_ok(mq_box *b, const char *msg, size_t len)
{
    char *sig;
    size_t slen;
    int good;

    if (read_sig(b, msg, len, &sig, &slen) != MQ_OK)
        return 0;
    good = mq__verify(b->keys, msg, len, sig, slen, NULL) == 0;
    free(sig);
    return good;
}

/* A whole message or an envelope (REQ-118), from peer (NULL: this machine). */
static int deliver_as(mq_box *box, const void *input, size_t inlen, const char *peer,
                      char *id, size_t idlen)
{
    char base[MQ_NAME_MAX], head[256], date[40], got_name[65] = "", kid[17] = "";
    const mq_hdr *mid, *type;
    struct timespec ts;
    const char *msg = input, *sig = NULL;
    size_t len = inlen, slen = 0;
    mq_msg m;
    char *buf;
    size_t hl = 0;
    int rc;

    rc = mq__envelope(input, inlen, &msg, &len, &sig, &slen);
    if (rc < 0)
        return MQ_EREFUSED;             /* REQ-119 */
    if (rc == 0) {
        msg = input;
        len = inlen;
        sig = NULL;
        slen = 0;
    }
    if (slen == 0)
        sig = NULL;

    if (len > (size_t)box->size_limit)
        return MQ_EREFUSED;
    if (mq__parse(msg, len, &m) != MQ_OK)
        return MQ_EREFUSED;
    type = mq__find(&m, "Type");
    if (!type_allowed(box, type ? type->value : NULL, type ? type->value_len : 0))
        return MQ_EREFUSED;
    {
        const mq_hdr *d = mq__find(&m, "Date"), *e = mq__find(&m, "Expires");
        const mq_hdr *args = mq__find(&m, "Args");
        time_t t;
        if ((d && mq__parse_date(d->value, d->value_len, &t) != 0) ||
            (e && mq__parse_date(e->value, e->value_len, &t) != 0))
            return MQ_EREFUSED;
        if (box->arity >= 0) {
            /* REQ-041: Args, the arity, and the lines of the body agree. */
            char want[8];
            int n = snprintf(want, sizeof want, "%d", box->arity);
            if (args == NULL || args->value_len != (size_t)n ||
                memcmp(args->value, want, (size_t)n) != 0 ||
                count_args(msg + m.body_off, len - m.body_off) != box->arity)
                return MQ_EREFUSED;
        }
    }
    if (m.count + 2 > MQ_MAX_HEADERS && (!mq__find(&m, "Date") || !mq__find(&m, "Message-ID")))
        return MQ_EREFUSED;
    /* mqpost never changes a signed message: it must have its Date and
     * Message-ID already. */
    if (sig != NULL && (mq__find(&m, "Date") == NULL || mq__find(&m, "Message-ID") == NULL))
        return MQ_EREFUSED;
    /* REQ-140, REQ-141: a signed message leaves only with a good signature
     * by a key of the outbox; with no key, no signature is good. */
    if (sig != NULL && box->outbox && mq__verify(box->keys, msg, len, sig, slen, NULL) != 0)
        return MQ_EREFUSED;
    if (box->signatures) {
        /* REQ-061: a good signature from a listed key, on a message that
         * needs no header from mqpost. REQ-094: a Message-ID that the
         * mailbox got before is a replay. */
        const mq_hdr *id = mq__find(&m, "Message-ID"), *dh = mq__find(&m, "Date");
        struct timespec now;
        time_t dt;
        int fd;
        if (id == NULL || dh == NULL || mq__verify(box->keys, msg, len, sig, slen, kid) != 0)
            return MQ_EREFUSED;
        /* REQ-114: the signed Date in the window, before or after now. */
        if (mq__parse_date(dh->value, dh->value_len, &dt) != 0 || mq__clock(&now) != 0 ||
            (long)dt < (long)now.tv_sec - box->date_window ||
            (long)dt > (long)now.tv_sec + box->date_window)
            return MQ_EREFUSED;
        if ((rc = quota_take(box, kid)) != MQ_OK)
            return rc;                  /* REQ-133: by the key id */
        mq__id_name(id->value, id->value_len, got_name);
        fd = openat(box->got_fd, got_name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 0)
            return errno == EEXIST ? MQ_EREFUSED : MQ_ERR;
        if (write(fd, id->value, id->value_len) != (ssize_t)id->value_len ||
            write(fd, "\n", 1) != 1 || (box->durable && fsync(fd) != 0)) {
            close(fd);
            unlinkat(box->got_fd, got_name, 0);
            return MQ_ERR;
        }
        close(fd);
    }

    if (!box->signatures && peer != NULL && (rc = quota_take(box, peer)) != MQ_OK)
        return rc;                      /* REQ-133: by the peer */
    if ((rc = next_name(box, base, sizeof base)) != MQ_OK)
        goto unget;
    if (mq__clock(&ts) != 0) {
        rc = MQ_ERR;
        goto unget;
    }
    /* A message keeps its own Date and Message-ID; mqpost adds them when
     * they are missing (REQ-011). */
    if (mq__find(&m, "Date") == NULL) {
        mq__date(ts.tv_sec, date, sizeof date);
        hl += (size_t)snprintf(head + hl, sizeof head - hl, "Date: %s\n", date);
    }
    mid = mq__find(&m, "Message-ID");
    if (mid == NULL)
        hl += (size_t)snprintf(head + hl, sizeof head - hl, "Message-ID: <%s@mqpost>\n", base);

    /* REQ-117: the signature first. (hl is 0 for a signed message.) */
    if (sig != NULL && (rc = write_sig(box, msg, len, sig, slen)) != MQ_OK)
        goto unget;
    buf = malloc(hl + len + 1);
    if (buf == NULL) {
        rc = MQ_ERR;
        goto unget;
    }
    memcpy(buf, head, hl);
    memcpy(buf + hl, msg, len);
    rc = write_message(box, base, buf, hl + len);
    free(buf);
    if (rc != MQ_OK)
        goto unget;
    if (mid != NULL) {
        if (id != NULL && idlen > 0) {
            if (mid->value_len >= idlen) {
                errno = ERANGE;
                return MQ_ERR;
            }
            memcpy(id, mid->value, mid->value_len);
            id[mid->value_len] = '\0';
        }
        return MQ_OK;
    }
    return copy_id(base, id, idlen);

unget:
    /* Not delivered: the same message may come again. */
    if (got_name[0] != '\0') {
        int saved = errno;
        unlinkat(box->got_fd, got_name, 0);
        errno = saved;
    }
    return rc;
}

/* The smallest name in a folder; with a lease, only the files whose lease
 * has ended. */
struct pick_ctx {
    int fd;
    time_t ended_before;      /* 0: any file */
    char best[MQ_NAME_MAX];
};

static void pick_fn(void *ctx, const char *name)
{
    struct pick_ctx *p = ctx;
    struct stat st;

    if (strlen(name) >= sizeof p->best)
        return;
    if (p->best[0] != '\0' && strcmp(name, p->best) >= 0)
        return;
    if (fstatat(p->fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))
        return;
    if (p->ended_before != 0 && st.st_mtime > p->ended_before)
        return;
    strcpy(p->best, name);
}

/* The next message of new/ for a take (REQ-020, REQ-122, REQ-123): a
 * file whose mtime is after now waits for its backoff. In nanoseconds:
 * a backoff of 1 s must not end 0.9 s early. */
struct ready_ctx {
    int fd;
    struct timespec now;
    int strict;
    char best[MQ_NAME_MAX];
    struct timespec best_mtime;
    struct timespec next;     /* the first mtime after now of a waiting file; 0: none */
};

static int ts_after(const struct timespec *a, const struct timespec *b)
{
    return a->tv_sec > b->tv_sec || (a->tv_sec == b->tv_sec && a->tv_nsec > b->tv_nsec);
}

static void ready_fn(void *ctx, const char *name)
{
    struct ready_ctx *r = ctx;
    struct stat st;

    if (strlen(name) >= sizeof r->best)
        return;
    if (r->strict && r->best[0] != '\0' && strcmp(name, r->best) >= 0)
        return;
    if (fstatat(r->fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))
        return;
    if (!r->strict && ts_after(&st.st_mtim, &r->now)) {
        if ((r->next.tv_sec == 0 && r->next.tv_nsec == 0) || ts_after(&r->next, &st.st_mtim))
            r->next = st.st_mtim;
        return;
    }
    if (r->best[0] != '\0' && strcmp(name, r->best) >= 0)
        return;
    strcpy(r->best, name);
    r->best_mtime = st.st_mtim;
}

/* best: the name to take, or "" (then next: when to look again, 0: never). */
static int pick_ready(mq_box *box, const struct timespec *now, char *best, size_t len,
                      struct timespec *next)
{
    struct ready_ctx r;

    memset(&r, 0, sizeof r);
    r.fd = box->fd[F_NEW];
    r.now = *now;
    r.strict = !box->order_skip;
    if (each_entry(box->fd[F_NEW], ready_fn, &r) != MQ_OK)
        return MQ_ERR;
    if (r.strict && r.best[0] != '\0' && ts_after(&r.best_mtime, now)) {
        r.next = r.best_mtime;          /* the oldest waits, and so do the others */
        r.best[0] = '\0';
    }
    snprintf(best, len, "%s", r.best);
    *next = r.next;
    return MQ_OK;
}

/* A little at random, for the backoff (no rand state of the program). */
static unsigned long jitter_state;

static unsigned long jitter(void)
{
    if (jitter_state == 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        jitter_state = ((unsigned long)ts.tv_nsec ^ ((unsigned long)getpid() << 16)) | 1;
    }
    jitter_state ^= jitter_state << 13;
    jitter_state ^= jitter_state >> 7;
    jitter_state ^= jitter_state << 17;
    jitter_state &= 0xffffffffUL;
    return jitter_state;
}

/* The backoff before try n+1 (REQ-120, REQ-121), in ms. */
static long backoff_ms(const mq_box *b, int tries)
{
    long ms = b->backoff * 1000L;
    int i;

    if (ms <= 0)
        return 0;
    for (i = 1; i < tries && ms < b->backoff_limit * 1000L; i++)
        ms *= 2;
    if (ms > b->backoff_limit * 1000L)
        ms = b->backoff_limit * 1000L;
    return ms + (long)(jitter() % (unsigned long)(ms / 4 + 1));
}

/* name without ",T=N", and with the try count n. */
static int with_tries(const char *name, int n, char *out, size_t outlen)
{
    const char *t = strstr(name, ",T=");
    size_t base = t ? (size_t)(t - name) : strlen(name);
    int w = snprintf(out, outlen, "%.*s,T=%d", (int)base, name, n);

    if (w < 0 || (size_t)w >= outlen) {
        errno = ENAMETOOLONG;
        return MQ_ERR;
    }
    return MQ_OK;
}

static int set_path(const mq_box *b, const char *name, char *path, size_t pathlen)
{
    int n = snprintf(path, pathlen, "%s/cur/%s", b->path, name);

    if (n < 0 || (size_t)n >= pathlen) {
        errno = ERANGE;
        return MQ_ERR;
    }
    return MQ_OK;
}

/* Read a file of a folder, with no link following (REQ-091). */
static int read_at(int fd, const char *name, char **out, size_t *len)
{
    struct stat st;
    size_t got = 0;
    char *b;
    int f = openat(fd, name, O_RDONLY | O_NOFOLLOW);

    if (f < 0)
        return MQ_ERR;
    if (fstat(f, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 64L * 1024 * 1024) {
        close(f);
        errno = EINVAL;
        return MQ_ERR;
    }
    b = malloc((size_t)st.st_size + 1);
    if (b == NULL) {
        close(f);
        return MQ_ERR;
    }
    while (got < (size_t)st.st_size) {
        ssize_t r = read(f, b + got, (size_t)st.st_size - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    close(f);
    b[got] = '\0';
    *out = b;
    *len = got;
    return MQ_OK;
}

/* The index of the Message-IDs in done/ (REQ-082): done/.id.HASH holds
 * each Message-ID with that hash, one per line. The hash only finds the
 * file; the full Message-ID decides. Dot names are not messages. */
static void id_index_name(const char *id, size_t len, char *out, size_t outlen)
{
    unsigned long h1 = 2166136261UL, h2 = 5381UL;
    size_t i;

    for (i = 0; i < len; i++) {
        h1 = ((h1 ^ (unsigned char)id[i]) * 16777619UL) & 0xffffffffUL;
        h2 = ((h2 * 33) ^ (unsigned char)id[i]) & 0xffffffffUL;
    }
    snprintf(out, outlen, ".id.%08lx%08lx", h1, h2);
}

static int id_in_done(mq_box *box, const char *id, size_t len)
{
    char name[64], *buf, *line;
    size_t n;
    int found = 0;

    id_index_name(id, len, name, sizeof name);
    if (read_at(box->fd[F_DONE], name, &buf, &n) != MQ_OK)
        return 0;
    for (line = buf; line < buf + n; ) {
        char *end = memchr(line, '\n', (size_t)(buf + n - line));
        size_t l = end ? (size_t)(end - line) : (size_t)(buf + n - line);
        if (l == len && memcmp(line, id, len) == 0) {
            found = 1;
            break;
        }
        if (end == NULL)
            break;
        line = end + 1;
    }
    free(buf);
    return found;
}

static void id_add_done(mq_box *box, const char *id, size_t len)
{
    char name[64];
    int fd;

    id_index_name(id, len, name, sizeof name);
    fd = openat(box->fd[F_DONE], name, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    if (fd < 0)
        return;
    if (write(fd, id, len) == (ssize_t)len && write(fd, "\n", 1) == 1 && box->durable)
        fsync(fd);
    close(fd);
}

/* Send a bounce for the message dead/name to its Reply-To, else its From
 * (REQ-026, REQ-083; spec/design.md, "Bounces"). A bounce never gets a
 * bounce. A bounce that can not be sent is lost; the message stays in
 * dead/, where a person can find it. */
static void bounce(mq_box *box, const char *name, const char *reason)
{
    char *buf, to[1024], id[1024], from[200], body[1400];
    const mq_hdr *h;
    mq_headers bh;
    mq_box *dst;
    mq_msg m;
    size_t len;

    if (read_at(box->fd[F_DEAD], name, &buf, &len) != MQ_OK)
        return;
    if (mq__parse(buf, len, &m) != MQ_OK) {
        free(buf);
        return;
    }
    h = mq__find(&m, "Type");
    if (h && h->value_len == 13 && memcmp(h->value, "mqpost.bounce", 13) == 0) {
        free(buf);
        return;
    }
    h = mq__find(&m, "Reply-To");
    if (h == NULL)
        h = mq__find(&m, "From");
    if (h == NULL || h->value_len >= sizeof to) {
        free(buf);
        return;
    }
    memcpy(to, h->value, h->value_len);
    to[h->value_len] = '\0';
    {
        /* REQ-134: no bounce to another host for a message with no good
         * signature: its sender address can be false (backscatter). */
        mq_address ta;
        if (mq_parse_address(to, &ta) != MQ_OK ||
            (!is_local(box->root, ta.host) && (!box->signatures || !stored_sig_ok(box, buf, len)))) {
            free(buf);
            return;
        }
    }
    h = mq__find(&m, "Message-ID");
    id[0] = '\0';
    if (h != NULL && h->value_len < sizeof id) {
        memcpy(id, h->value, h->value_len);
        id[h->value_len] = '\0';
    }
    free(buf);

    /* Only the place (durable or ephemeral) carries over; MQ_EXISTING of
     * the courier must not stop the bounce to a new mailbox. */
    if (mq_open_address(box->root, to, box->flags & MQ_EPHEMERAL, &dst) != MQ_OK)
        return;
    if (quota_take(dst, "mqpost.bounce") != MQ_OK) {
        mq_close(dst);                  /* bounces count in the quota of the target */
        return;
    }
    snprintf(from, sizeof from, "mq://local/%s", box->name);
    memset(&bh, 0, sizeof bh);
    bh.from = from;
    bh.to = to;
    bh.type = "mqpost.bounce";
    bh.in_reply_to = id[0] ? id : NULL;
    snprintf(body, sizeof body, "reason: %s\nmessage: %s\nmailbox: %s\n", reason, id, box->name);
    mq_send(dst, &bh, body, strlen(body), NULL, 0);
    mq_close(dst);
}

/* Move a message from a folder into dead/ with a new name, and bounce it.
 * MQ_OK, or MQ_ERR with ENOENT when another receiver moved it first. */
static int dead_letter(mq_box *box, int from, const char *name, const char *dead_name,
                       const char *reason)
{
    if (renameat(box->fd[from], name, box->fd[F_DEAD], dead_name) != 0)
        return MQ_ERR;
    if (box->durable)
        fsync(box->fd[F_DEAD]);
    bounce(box, dead_name, reason);
    return MQ_OK;
}

/* Checks on a message that this receiver just claimed into cur/: a copy
 * of a message in done/ (REQ-082), past its Expires (REQ-026), or older
 * than the maximum age of the mailbox (REQ-083). 1: give it to the
 * receiver; 0: it went to done/ or dead/. */
static int give_claimed(mq_box *box, const char *name, time_t now)
{
    const mq_hdr *h;
    char *buf;
    size_t len;
    mq_msg m;
    time_t t;

    if (read_at(box->fd[F_CUR], name, &buf, &len) != MQ_OK)
        return 1;               /* the receiver sees the error itself */
    if (mq__parse(buf, len, &m) != MQ_OK) {
        free(buf);
        dead_letter(box, F_CUR, name, name, "unreadable");
        return 0;
    }
    /* REQ-142: in an outbox, a signed message (one with a signature file)
     * leaves only if a key of now is good for it. */
    if (box->outbox && !box->signatures) {
        char *sig;
        size_t slen;
        int src = read_sig(box, buf, len, &sig, &slen);
        if (src == MQ_OK) {
            int good = mq__verify(box->keys, buf, len, sig, slen, NULL) == 0;
            free(sig);
            if (!good) {
                free(buf);
                dead_letter(box, F_CUR, name, name, "the key is not a key of the outbox now");
                return 0;
            }
        }
    }
    /* REQ-113: the keys of now; a removed or old key stops the message. */
    if (box->signatures && !stored_sig_ok(box, buf, len)) {
        free(buf);
        dead_letter(box, F_CUR, name, name, "the key is not listed now");
        return 0;
    }
    h = mq__find(&m, "Message-ID");
    if (h != NULL && id_in_done(box, h->value, h->value_len)) {
        free(buf);
        renameat(box->fd[F_CUR], name, box->fd[F_DONE], name);
        return 0;
    }
    h = mq__find(&m, "Expires");
    if (h != NULL && mq__parse_date(h->value, h->value_len, &t) == 0 && now > t) {
        free(buf);
        dead_letter(box, F_CUR, name, name, "expired");
        return 0;
    }
    h = mq__find(&m, "Date");
    if (box->max_age > 0 && h != NULL && mq__parse_date(h->value, h->value_len, &t) == 0 &&
        now - t > box->max_age) {
        free(buf);
        dead_letter(box, F_CUR, name, name, "older than the maximum age");
        return 0;
    }
    free(buf);
    return 1;
}

int mq_take(mq_box *box, char *path, size_t pathlen)
{
    for (;;) {
        struct timespec now;
        struct pick_ctx p;
        char next[MQ_NAME_MAX];
        int tries;

        if (mq__clock(&now) != 0)
            return MQ_ERR;

        /* A message in cur/ whose lease has ended: its receiver crashed
         * (REQ-023). The take counts as a try (REQ-080). First set the
         * mtime, so that no third receiver sees an ended lease; then the
         * rename within cur/ decides the one receiver that gets it. */
        p.fd = box->fd[F_CUR];
        p.ended_before = now.tv_sec - box->lease;
        if (p.ended_before <= 0)
            p.ended_before = 1;
        p.best[0] = '\0';
        if (each_entry(box->fd[F_CUR], pick_fn, &p) != MQ_OK)
            return MQ_ERR;
        if (p.best[0] != '\0') {
            tries = mq__tries(p.best) + 1;
            if (with_tries(p.best, tries, next, sizeof next) != MQ_OK)
                return MQ_ERR;
            if (utimensat(box->fd[F_CUR], p.best, NULL, AT_SYMLINK_NOFOLLOW) != 0) {
                if (errno == ENOENT)
                    continue;
                return MQ_ERR;
            }
            if (tries > box->try_limit) {
                /* REQ-025: a poison pill goes to dead/. */
                if (dead_letter(box, F_CUR, p.best, next, "too many tries") != MQ_OK &&
                    errno != ENOENT)
                    return MQ_ERR;
                continue;
            }
            if (renameat(box->fd[F_CUR], p.best, box->fd[F_CUR], next) != 0) {
                if (errno == ENOENT)
                    continue;
                return MQ_ERR;
            }
            if (!give_claimed(box, next, now.tv_sec))
                continue;
            return set_path(box, next, path, pathlen);
        }

        /* Else the oldest in new/ (REQ-020). The mtime starts the lease;
         * it is set before the rename, so the file is never in cur/ with
         * an old mtime. Two receivers: one rename succeeds (REQ-021). */
        {
            struct timespec next;
            if (pick_ready(box, &now, p.best, sizeof p.best, &next) != MQ_OK)
                return MQ_ERR;
        }
        if (p.best[0] == '\0')
            return MQ_EMPTY;
        if (utimensat(box->fd[F_NEW], p.best, NULL, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT)
                continue;
            return MQ_ERR;
        }
        if (renameat(box->fd[F_NEW], p.best, box->fd[F_CUR], p.best) != 0) {
            if (errno == ENOENT)
                continue;
            return MQ_ERR;
        }
        if (!give_claimed(box, p.best, now.tv_sec))
            continue;
        return set_path(box, p.best, path, pathlen);
    }
}

/* The file name at the end of path: not empty, not a dot name. */
static const char *file_name(const char *path)
{
    const char *s = strrchr(path, '/');

    s = s ? s + 1 : path;
    if (*s == '\0' || *s == '.' || strlen(s) >= MQ_NAME_MAX)
        return NULL;
    return s;
}

int mq_finish(mq_box *box, const char *path)
{
    const char *name = file_name(path);

    if (name == NULL)
        return MQ_EREFUSED;
    if (renameat(box->fd[F_CUR], name, box->fd[F_DONE], name) != 0)
        return MQ_ERR;
    {
        char *buf;
        size_t len;
        mq_msg m;
        const mq_hdr *h;
        if (read_at(box->fd[F_DONE], name, &buf, &len) == MQ_OK) {
            if (mq__parse(buf, len, &m) == MQ_OK && (h = mq__find(&m, "Message-ID")) != NULL)
                id_add_done(box, h->value, h->value_len);
            free(buf);
        }
    }
    if (box->durable && fsync(box->fd[F_DONE]) != 0)
        return MQ_ERR;
    return MQ_OK;
}

int mq_return(mq_box *box, const char *path)
{
    const char *name = file_name(path);
    char next[MQ_NAME_MAX];
    int tries, to;

    if (name == NULL)
        return MQ_EREFUSED;
    tries = mq__tries(name) + 1;                    /* REQ-024 */
    if (with_tries(name, tries, next, sizeof next) != MQ_OK)
        return MQ_ERR;
    to = tries > box->try_limit ? F_DEAD : F_NEW;   /* REQ-025 */
    if (to == F_DEAD)
        return dead_letter(box, F_CUR, name, next, "too many tries");
    {
        /* REQ-120: the mtime is the time of the next try. It is set
         * before the rename, so no take sees the file in new/ too early. */
        long ms = backoff_ms(box, tries);
        if (ms > 0) {
            struct timespec t[2];
            if (mq__clock(&t[0]) != 0)
                return MQ_ERR;
            t[0].tv_sec += ms / 1000;
            t[0].tv_nsec += (ms % 1000) * 1000000L;
            if (t[0].tv_nsec >= 1000000000L) {
                t[0].tv_sec++;
                t[0].tv_nsec -= 1000000000L;
            }
            t[1] = t[0];
            if (utimensat(box->fd[F_CUR], name, t, AT_SYMLINK_NOFOLLOW) != 0)
                return MQ_ERR;
        }
    }
    if (renameat(box->fd[F_CUR], name, box->fd[to], next) != 0)
        return MQ_ERR;
    if (box->durable && fsync(box->fd[to]) != 0)
        return MQ_ERR;
    return MQ_OK;
}

size_t mq_count(mq_box *box)
{
    size_t a = 0, c = 0;

    count_folder(box->fd[F_NEW], &a);
    count_folder(box->fd[F_CUR], &c);
    return a + c;
}

/* For watch.c (internal.h), and mq_peek. */
int mq__new_fd(const mq_box *box)
{
    return box->fd[F_NEW];
}

const char *mq__path(const mq_box *box)
{
    return box->path;
}

size_t mq__count_new(mq_box *box)
{
    size_t n = 0;

    count_folder(box->fd[F_NEW], &n);
    return n;
}


int mq_peek(mq_box *box, char *path, size_t pathlen)
{
    struct pick_ctx p;
    int n;

    {
        struct timespec now, next;
        if (mq__clock(&now) != 0 || pick_ready(box, &now, p.best, sizeof p.best, &next) != MQ_OK)
            return MQ_ERR;
    }
    if (p.best[0] == '\0')
        return MQ_EMPTY;
    n = snprintf(path, pathlen, "%s/new/%s", box->path, p.best);
    if (n < 0 || (size_t)n >= pathlen) {
        errno = ERANGE;
        return MQ_ERR;
    }
    return MQ_OK;
}

struct old_ctx {
    int fd;
    time_t before;
    long removed;
};

static void old_fn(void *ctx, const char *name)
{
    struct old_ctx *c = ctx;
    struct stat st;

    if (fstatat(c->fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) &&
        st.st_mtime < c->before && unlinkat(c->fd, name, 0) == 0)
        c->removed++;
}

/* For the cleanup of sig/: the hashes of the messages that wait. */
struct keep_ctx {
    mq_box *box;
    int fd;
    char (*names)[65];
    size_t n, cap;
    time_t before, tmp_before;
};

static void keep_fn(void *ctx, const char *name)
{
    struct keep_ctx *k = ctx;
    char *buf;
    size_t len;

    if (read_at(k->fd, name, &buf, &len) != MQ_OK)
        return;
    if (k->n == k->cap) {
        size_t cap = k->cap ? k->cap * 2 : 64;
        char (*nn)[65] = realloc(k->names, cap * sizeof *nn);
        if (nn == NULL) {
            free(buf);
            return;
        }
        k->names = nn;
        k->cap = cap;
    }
    mq__id_name(buf, len, k->names[k->n++]);
    free(buf);
}

static void sig_clean_fn(void *ctx, const char *name)
{
    struct keep_ctx *k = ctx;
    struct stat st;
    size_t i;

    if (fstatat(k->box->sig_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))
        return;
    if (name[0] == '.') {               /* a .tmp. file that a crash left */
        if (strncmp(name, ".tmp.", 5) == 0 && st.st_mtime < k->tmp_before)
            unlinkat(k->box->sig_fd, name, 0);
        return;
    }
    if (st.st_mtime >= k->before)
        return;
    for (i = 0; i < k->n; i++)
        if (strcmp(k->names[i], name) == 0)
            return;
    unlinkat(k->box->sig_fd, name, 0);
}

long mq_clean(mq_box *box, long older_than)
{
    struct timespec now;
    struct old_ctx c;
    DIR *d;
    struct dirent *e;
    int dfd;

    if (older_than < 0 || mq__clock(&now) != 0)
        return -1;
    c.fd = box->fd[F_DONE];
    c.before = now.tv_sec - older_than;
    c.removed = 0;
    each_entry(box->fd[F_DONE], old_fn, &c);
    /* The index files too, so the duplicate check forgets old IDs. */
    dfd = openat(box->fd[F_DONE], ".", O_RDONLY | O_DIRECTORY);
    if (dfd >= 0 && (d = fdopendir(dfd)) != NULL) {
        while ((e = readdir(d)) != NULL) {
            struct stat st;
            if (strncmp(e->d_name, ".id.", 4) == 0 &&
                fstatat(c.fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISREG(st.st_mode) && st.st_mtime < c.before)
                unlinkat(c.fd, e->d_name, 0);
        }
        closedir(d);
    } else if (dfd >= 0) {
        close(dfd);
    }
    /* sig/: old signature files, but not those of a message that still
     * waits in new/ or cur/ (its take checks it again, REQ-113). */
    if (sig_folder(box) == MQ_OK) {
        struct keep_ctx k;
        k.box = box;
        k.n = 0;
        k.cap = 0;
        k.names = NULL;
        k.fd = box->fd[F_NEW];
        each_entry(box->fd[F_NEW], keep_fn, &k);
        k.fd = box->fd[F_CUR];
        each_entry(box->fd[F_CUR], keep_fn, &k);
        k.before = now.tv_sec - older_than;
        k.tmp_before = now.tv_sec - MQ_TMP_MAX_AGE;
        each_entry_all(box->sig_fd, sig_clean_fn, &k);
        free(k.names);
    }
    /* REQ-115: the date window refuses a message older than one window,
     * and a record is at most one window older than its Date. */
    if (box->signatures && box->got_fd >= 0) {
        struct old_ctx g;
        g.fd = box->got_fd;
        g.before = now.tv_sec - 2 * box->date_window;
        g.removed = 0;
        each_entry(box->got_fd, old_fn, &g);
    }
    return c.removed;
}

/* For dispatch.c. */
long mq__time_limit(const mq_box *box)
{
    return box->time_limit;
}

int mq__order_skip(const mq_box *box)
{
    return box->order_skip;
}

long mq__cooldown(const mq_box *box)
{
    return box->cooldown > 0 ? box->cooldown : 1;
}

long mq__memory_limit(const mq_box *box)
{
    return box->memory_limit;
}

static void ended_fn(void *ctx, const char *name)
{
    struct old_ctx *c = ctx;
    struct stat st;

    if (fstatat(c->fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) &&
        st.st_mtime < c->before)
        c->removed++;
}

/* 1 when a take can give a message of new/ now; else 0, and *wait_ms is
 * the time until one is ready (-1: none in new/). For mq_watch. */
int mq__ready(mq_box *box, long *wait_ms)
{
    struct timespec now, next;
    char best[MQ_NAME_MAX];

    *wait_ms = -1;
    if (mq__clock(&now) != 0 || pick_ready(box, &now, best, sizeof best, &next) != MQ_OK)
        return 0;
    if (best[0] != '\0')
        return 1;
    if (next.tv_sec != 0 || next.tv_nsec != 0) {
        *wait_ms = (long)(next.tv_sec - now.tv_sec) * 1000L + (next.tv_nsec - now.tv_nsec) / 1000000L + 1;
        if (*wait_ms < 1)
            *wait_ms = 1;
    }
    return 0;
}

/* What a take can give now: a ready message of new/, or a message in cur/
 * whose lease has ended (REQ-023). For the dispatcher, which must see a
 * message that a crashed worker left in cur/. */
size_t mq__count_ready(mq_box *box)
{
    struct timespec now;
    struct old_ctx c;
    long wait;

    if (mq__ready(box, &wait))
        return 1;
    if (mq__clock(&now) != 0)
        return 0;
    c.fd = box->fd[F_CUR];
    c.before = now.tv_sec - box->lease + 1;     /* mtime <= now - lease */
    c.removed = 0;
    each_entry(box->fd[F_CUR], ended_fn, &c);
    return (size_t)c.removed;
}

/* For the courier: a taken message that the other host refused (REQ-103). */
int mq__dead(mq_box *box, const char *path, const char *reason)
{
    const char *name = strrchr(path, '/');

    name = name ? name + 1 : path;
    if (*name == '\0' || *name == '.')
        return MQ_EREFUSED;
    return dead_letter(box, F_CUR, name, name, reason);
}

int mq_receive(const char *root, const void *msg, size_t len, const char *peer,
               char *id, size_t idlen)
{
    char to[1024], from[1024], rootbuf[MQ_PATH_MAX];
    const mq_hdr *h;
    mq_address a;
    mq_box *box;
    mq_msg m;
    int rc;

    if ((rc = resolve_root(root, 0, rootbuf, sizeof rootbuf, &root)) != MQ_OK)
        return rc;
    {
        const char *mp, *sp;
        size_t ml, sl;
        int env = mq__envelope(msg, len, &mp, &ml, &sp, &sl);
        if (env < 0)
            return MQ_EREFUSED;
        if (env == 0) {
            mp = msg;
            ml = len;
        }
        if (mq__parse(mp, ml, &m) != MQ_OK)
            return MQ_EREFUSED;
    }
    /* REQ-105: the To header names the mailbox; REQ-106: of this host,
     * and not an outbox (no relay). */
    h = mq__find(&m, "To");
    if (h == NULL || h->value_len >= sizeof to)
        return MQ_EREFUSED;
    memcpy(to, h->value, h->value_len);
    to[h->value_len] = '\0';
    if (mq_parse_address(to, &a) != MQ_OK || !is_local(root, a.host) || strncmp(a.mailbox, "out.", 4) == 0)
        return MQ_EREFUSED;
    /* REQ-107: a message from another host is not from this host. */
    h = mq__find(&m, "From");
    if (h != NULL) {
        mq_address fa;
        if (h->value_len >= sizeof from)
            return MQ_EREFUSED;
        memcpy(from, h->value, h->value_len);
        from[h->value_len] = '\0';
        if (mq_parse_address(from, &fa) != MQ_OK || is_local(root, fa.host))
            return MQ_EREFUSED;
    }
    if ((rc = mq_open_address(root, to, 0, &box)) != MQ_OK)
        return rc;
    rc = deliver_as(box, msg, len, peer && *peer ? peer : "peer", id, idlen);
    mq_close(box);
    return rc;
}

/* For the courier (REQ-118): the envelope of the taken message at path
 * and its signature file; MQ_EMPTY when it has no signature. */
int mq__envelope_of(mq_box *box, const char *path, char **out, size_t *outlen)
{
    const char *name = strrchr(path, '/');
    char *msg, *sig, head[64];
    size_t mlen, slen, hl;
    int rc;

    name = name ? name + 1 : path;
    if (*name == '\0' || *name == '.' || read_at(box->fd[F_CUR], name, &msg, &mlen) != MQ_OK)
        return MQ_ERR;
    if ((rc = read_sig(box, msg, mlen, &sig, &slen)) != MQ_OK) {
        free(msg);
        return rc;
    }
    hl = (size_t)snprintf(head, sizeof head, "mqpost-envelope 1 %lu %lu\n", (unsigned long)mlen,
                          (unsigned long)slen);
    *out = malloc(hl + mlen + slen);
    if (*out == NULL) {
        free(msg);
        free(sig);
        return MQ_ERR;
    }
    memcpy(*out, head, hl);
    memcpy(*out + hl, msg, mlen);
    memcpy(*out + hl + mlen, sig, slen);
    *outlen = hl + mlen + slen;
    free(msg);
    free(sig);
    return MQ_OK;
}

struct names_ctx {
    char (*names)[MQ_NAME_MAX];
    size_t n, cap;
};

static void names_fn(void *ctx, const char *name)
{
    struct names_ctx *c = ctx;

    if (strlen(name) >= MQ_NAME_MAX)
        return;
    if (c->n == c->cap) {
        size_t cap = c->cap ? c->cap * 2 : 64;
        char (*nn)[MQ_NAME_MAX] = realloc(c->names, cap * sizeof *nn);
        if (nn == NULL)
            return;
        c->names = nn;
        c->cap = cap;
    }
    strcpy(c->names[c->n++], name);
}

static int cmp_name(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

int mq_list(mq_box *box, int (*fn)(void *ctx, const char *folder, const char *path), void *ctx)
{
    static const int folders[2] = { F_NEW, F_CUR };
    static const char *const label[2] = { "new", "cur" };
    int f;

    for (f = 0; f < 2; f++) {
        struct names_ctx c;
        size_t i;
        c.names = NULL;
        c.n = c.cap = 0;
        if (each_entry(box->fd[folders[f]], names_fn, &c) != MQ_OK)
            return MQ_ERR;
        if (c.n > 0)            /* qsort of a NULL array is undefined, also for 0 */
            qsort(c.names, c.n, sizeof *c.names, cmp_name);
        for (i = 0; i < c.n; i++) {
            char path[MQ_PATH_MAX + MQ_NAME_MAX + 8];
            snprintf(path, sizeof path, "%s/%s/%s", box->path, label[f], c.names[i]);
            if (fn(ctx, label[f], path) != 0) {
                free(c.names);
                return MQ_OK;
            }
        }
        free(c.names);
    }
    return MQ_OK;
}

