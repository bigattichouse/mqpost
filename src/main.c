/* mqmail: the command (spec/design.md, "The command and the library").
 *
 * A thin layer over libmqmail (REQ-070). Exit codes: 0 done, 1 error,
 * 2 usage, 3 refused, 4 unsafe.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "mqmail.h"

#define MAX_INPUT (64L * 1024 * 1024)

static const char *prog = "mqmail";

static int usage(void)
{
    fprintf(stderr,
        "usage: mqmail send ADDRESS [--type T] [--from A] [--reply-to A]\n"
        "                   [--in-reply-to ID] [--expires SECS] [--ephemeral] [--raw] < body\n"
        "       mqmail take BOX [--ephemeral]\n"
        "       mqmail watch BOX [--timeout SECS] [--ephemeral]\n"
        "       mqmail clean BOX --older-than SECS [--ephemeral]\n"
        "       mqmail finish PATH | return PATH\n"
        "       mqmail count BOX [--ephemeral] | ls BOX [--ephemeral]\n"
        "       mqmail --version\n"
        "       mqmail show PATH | header PATH NAME | body PATH\n"
        "       mqmail dispatch [-j N] [--once] [--runtime PATH] | resume ADDRESS\n"
        "       mqmail keygen SECRETFILE | pubkey SECRETFILE | sign SECRETFILE < message\n"
        "       mqmail courier [HOST] [--once] | receive [--peer NAME] < message\n");
    return 2;
}

static int exit_code(int rc, const char *what)
{
    switch (rc) {
    case MQ_OK:
    case MQ_EMPTY:
        return 0;
    case MQ_EREFUSED:
        fprintf(stderr, "%s: %s: refused\n", prog, what);
        return 3;
    case MQ_EUNSAFE:
        fprintf(stderr, "%s: %s: unsafe (a link, a wrong owner, or a wrong mode)\n", prog, what);
        return 4;
    case MQ_EBUSY:
        fprintf(stderr, "%s: %s: busy (a limit or a quota): try again later\n", prog, what);
        return 5;
    default:
        fprintf(stderr, "%s: %s: %s\n", prog, what, strerror(errno));
        return 1;
    }
}

/* A mailbox name, or an address of this machine. */
static int box_name(const char *arg, char *out, size_t outlen)
{
    mq_address a;
    char host[256];

    if (strncmp(arg, "mq://", 5) != 0) {
        if (strlen(arg) >= outlen)
            return MQ_EREFUSED;
        strcpy(out, arg);
        return MQ_OK;
    }
    if (mq_parse_address(arg, &a) != MQ_OK)
        return MQ_EREFUSED;
    if (gethostname(host, sizeof host) != 0)
        host[0] = '\0';
    host[sizeof host - 1] = '\0';
    if (strcmp(a.host, "local") != 0 && strcmp(a.host, "localhost") != 0 &&
        strcmp(a.host, host) != 0) {
        fprintf(stderr, "%s: %s: other machines are not supported yet\n", prog, arg);
        errno = ENOTSUP;
        return MQ_ERR;
    }
    if (strlen(a.mailbox) >= outlen)
        return MQ_EREFUSED;
    strcpy(out, a.mailbox);
    return MQ_OK;
}

/* Open the mailbox of a message path ROOT/BOX/cur/NAME. */
static int open_by_path(const char *path, mq_box **box)
{
    char buf[4096];
    char *cur, *slash;

    if (strlen(path) >= sizeof buf)
        return MQ_EREFUSED;
    strcpy(buf, path);
    cur = strrchr(buf, '/');
    if (cur == NULL)
        return MQ_EREFUSED;
    *cur = '\0';
    slash = strrchr(buf, '/');
    if (slash == NULL || strcmp(slash + 1, "cur") != 0)
        return MQ_EREFUSED;
    *slash = '\0';
    slash = strrchr(buf, '/');
    if (slash == NULL)
        return mq_open(".", buf, MQ_EXISTING, box);
    *slash = '\0';
    return mq_open(buf[0] ? buf : "/", slash + 1, MQ_EXISTING, box);
}

static int read_all(FILE *f, char **out, size_t *len)
{
    size_t cap = 65536, n = 0;
    char *b = malloc(cap);

    if (b == NULL)
        return MQ_ERR;
    for (;;) {
        size_t r, want;
        if (n == cap) {
            char *nb;
            if ((long)cap >= MAX_INPUT) {
                free(b);
                return MQ_EREFUSED;
            }
            nb = realloc(b, cap * 2);
            if (nb == NULL) {
                free(b);
                return MQ_ERR;
            }
            b = nb;
            cap *= 2;
        }
        want = cap - n;
        r = fread(b + n, 1, want, f);
        n += r;
        if (r < want) {                 /* a short read: the end, or an error */
            if (ferror(f)) {
                free(b);
                return MQ_ERR;
            }
            if (feof(f))
                break;
        }
    }
    *out = b;
    *len = n;
    return MQ_OK;
}

static int cmd_send(int argc, char **argv)
{
    mq_headers h;
    mq_box *box;
    char id[256];
    char *body;
    size_t len;
    int i, flags = 0, raw = 0, rc;
    const char *addr = NULL;

    memset(&h, 0, sizeof h);
    for (i = 0; i < argc && argv[i] != NULL; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (strcmp(a, "--ephemeral") == 0) {
            flags |= MQ_EPHEMERAL;
        } else if (strcmp(a, "--raw") == 0) {
            raw = 1;
        } else if (v != NULL && strcmp(a, "--type") == 0) {
            h.type = v; i++;
        } else if (v != NULL && strcmp(a, "--from") == 0) {
            h.from = v; i++;
        } else if (v != NULL && strcmp(a, "--reply-to") == 0) {
            h.reply_to = v; i++;
        } else if (v != NULL && strcmp(a, "--in-reply-to") == 0) {
            h.in_reply_to = v; i++;
        } else if (v != NULL && strcmp(a, "--expires") == 0) {
            char *end;
            h.expires_in = strtol(v, &end, 10);
            if (*end != '\0' || h.expires_in <= 0)
                return usage();
            i++;
        } else if (a[0] == '-' || addr != NULL) {
            return usage();
        } else {
            addr = a;
        }
    }
    if (addr == NULL)
        return usage();
    h.to = strncmp(addr, "mq://", 5) == 0 ? addr : NULL;

    if ((rc = read_all(stdin, &body, &len)) != MQ_OK)
        return exit_code(rc, "the input");
    rc = h.to ? mq_open_address(NULL, addr, flags, &box) : mq_open(NULL, addr, flags, &box);
    if (rc != MQ_OK) {
        free(body);
        if (rc == MQ_ERR && errno == ENOTSUP)
            fprintf(stderr, "%s: %s: other machines are not supported yet\n", prog, addr);
        return exit_code(rc, addr);
    }
    rc = raw ? mq_deliver(box, body, len, id, sizeof id)
             : mq_send(box, &h, body, len, id, sizeof id);
    free(body);
    mq_close(box);
    if (rc == MQ_OK)
        printf("%s\n", id);
    return exit_code(rc, addr);
}

static int print_entry(void *ctx, const char *folder, const char *path)
{
    (void)ctx;
    printf("%s %s\n", folder, path);
    return 0;
}

static int box_cmd(const char *cmd, int argc, char **argv)
{
    mq_box *box;
    char name[128], path[4096];
    const char *arg = NULL;
    long secs = -1;
    int i, flags = 0, rc;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--ephemeral") == 0) {
            flags |= MQ_EPHEMERAL;
        } else if (i + 1 < argc && (strcmp(argv[i], "--timeout") == 0 ||
                                    strcmp(argv[i], "--older-than") == 0)) {
            char *end;
            if ((strcmp(argv[i], "--timeout") == 0) != (strcmp(cmd, "watch") == 0))
                return usage();
            secs = strtol(argv[++i], &end, 10);
            if (*end != '\0' || secs < 0 || secs > 2000000)
                return usage();
        } else if (argv[i][0] == '-' || arg != NULL)
            return usage();
        else
            arg = argv[i];
    }
    if (arg == NULL || (strcmp(cmd, "clean") == 0 && secs < 0))
        return usage();
    if ((rc = box_name(arg, name, sizeof name)) != MQ_OK)
        return exit_code(rc, arg);
    if ((rc = mq_open(NULL, name, flags, &box)) != MQ_OK)
        return exit_code(rc, name);
    if (strcmp(cmd, "take") == 0) {
        rc = mq_take(box, path, sizeof path);
        if (rc == MQ_OK)
            printf("%s\n", path);
    } else if (strcmp(cmd, "watch") == 0) {
        /* Wait, then print the path of the oldest message in new/. It is
         * not claimed: `mqmail take` claims it. */
        rc = mq_watch(box, secs < 0 ? -1 : (int)(secs * 1000));
        if (rc == MQ_OK && (rc = mq_peek(box, path, sizeof path)) == MQ_OK)
            printf("%s\n", path);
    } else if (strcmp(cmd, "ls") == 0) {
        rc = mq_list(box, print_entry, NULL);
    } else if (strcmp(cmd, "clean") == 0) {
        long n = mq_clean(box, secs);
        rc = n < 0 ? MQ_ERR : MQ_OK;
        if (n >= 0)
            printf("%ld\n", n);
    } else {
        printf("%lu\n", (unsigned long)mq_count(box));
        rc = MQ_OK;
    }
    mq_close(box);
    return exit_code(rc, arg);
}

static int path_cmd(const char *cmd, int argc, char **argv)
{
    mq_box *box;
    int rc;

    if (argc != 1)
        return usage();
    if ((rc = open_by_path(argv[0], &box)) != MQ_OK)
        return exit_code(rc, argv[0]);
    rc = strcmp(cmd, "finish") == 0 ? mq_finish(box, argv[0]) : mq_return(box, argv[0]);
    mq_close(box);
    return exit_code(rc, argv[0]);
}

static int cmd_read(const char *cmd, int argc, char **argv)
{
    char value[1024];
    char *body;
    size_t len;
    int rc;

    if (strcmp(cmd, "header") == 0) {
        if (argc != 2)
            return usage();
        rc = mq_header(argv[0], argv[1], value, sizeof value);
        if (rc == MQ_EMPTY) {
            fprintf(stderr, "%s: %s: no header %s\n", prog, argv[0], argv[1]);
            return 1;
        }
        if (rc == MQ_OK)
            printf("%s\n", value);
        return exit_code(rc, argv[0]);
    }
    if (argc != 1)
        return usage();
    if (strcmp(cmd, "show") == 0) {
        FILE *f = fopen(argv[0], "r");
        if (f == NULL)
            return exit_code(MQ_ERR, argv[0]);
        rc = read_all(f, &body, &len);
        fclose(f);
    } else {
        rc = mq_body(argv[0], &body, &len);
    }
    if (rc != MQ_OK)
        return exit_code(rc, argv[0]);
    fwrite(body, 1, len, stdout);
    free(body);
    return fflush(stdout) == 0 ? 0 : 1;
}

/* Read a secret key file: it must be of this user, with no access for
 * others. */
static int read_secret(const char *file, char *out, size_t outlen)
{
    FILE *f;
    int fd = open(file, O_RDONLY | O_NOFOLLOW);
    size_t n;
    struct stat st;

    if (fd < 0)
        return MQ_ERR;
    if (fstat(fd, &st) != 0 || st.st_uid != geteuid() || (st.st_mode & 077) != 0) {
        close(fd);
        return MQ_EUNSAFE;
    }
    f = fdopen(fd, "r");
    if (f == NULL) {
        close(fd);
        return MQ_ERR;
    }
    n = fread(out, 1, outlen - 1, f);
    fclose(f);
    out[n] = '\0';
    return MQ_OK;
}

static int cmd_keys(const char *cmd, int argc, char **argv)
{
    char secret[128], pub[64];
    int rc;

    if (argc != 1)
        return usage();
    if (strcmp(cmd, "keygen") == 0) {
        FILE *f;
        int fd;
        if ((rc = mq_keygen(secret, sizeof secret, pub, sizeof pub)) != MQ_OK)
            return exit_code(rc, "keygen");
        fd = open(argv[0], O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 0 || (f = fdopen(fd, "w")) == NULL)
            return exit_code(MQ_ERR, argv[0]);
        fprintf(f, "%s\n", secret);
        if (fclose(f) != 0)
            return exit_code(MQ_ERR, argv[0]);
        printf("%s\n", pub);
        return 0;
    }
    if ((rc = read_secret(argv[0], secret, sizeof secret)) != MQ_OK)
        return exit_code(rc, argv[0]);
    if (strcmp(cmd, "pubkey") == 0) {
        if ((rc = mq_public_key(secret, pub, sizeof pub)) != MQ_OK)
            return exit_code(rc, argv[0]);
        printf("%s\n", pub);
        return 0;
    } else {
        char *msg, *out;
        size_t len, outlen;
        if ((rc = read_all(stdin, &msg, &len)) != MQ_OK)
            return exit_code(rc, "the input");
        rc = mq_sign(secret, msg, len, &out, &outlen);
        free(msg);
        if (rc != MQ_OK)
            return exit_code(rc, "sign");
        fwrite(out, 1, outlen, stdout);
        free(out);
        return fflush(stdout) == 0 ? 0 : 1;
    }
}

static int cmd_dispatch(int argc, char **argv)
{
    const char *runtime = getenv("MQMAIL_RUNTIME");
    int i, jobs = 4, once = 0;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--once") == 0) {
            once = 1;
        } else if (i + 1 < argc && strcmp(argv[i], "-j") == 0) {
            char *end;
            long j = strtol(argv[++i], &end, 10);
            if (*end != '\0' || j < 1 || j > 256)
                return usage();
            jobs = (int)j;
        } else if (i + 1 < argc && strcmp(argv[i], "--runtime") == 0) {
            runtime = argv[++i];
        } else {
            return usage();
        }
    }
    return exit_code(mq_dispatch(NULL, runtime, jobs, once), "dispatch");
}

static int cmd_courier(int argc, char **argv)
{
    const char *host = NULL;
    int i, once = 0;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--once") == 0)
            once = 1;
        else if (argv[i][0] == '-' || host != NULL)
            return usage();
        else
            host = argv[i];
    }
    return exit_code(mq_courier(NULL, host, once), "courier");
}

/* The other side of a transport: one whole message on stdin. A forced
 * command in authorized_keys runs it: restrict,command="mqmail receive
 * --peer NAME" (spec/design.md, "Courier as built"). */
static int cmd_receive(int argc, char **argv)
{
    const char *peer = NULL;
    char id[1024];
    char *msg;
    size_t len;
    int rc;

    if (argc == 2 && strcmp(argv[0], "--peer") == 0)
        peer = argv[1];
    else if (argc != 0)
        return usage();
    if ((rc = read_all(stdin, &msg, &len)) != MQ_OK)
        return exit_code(rc, "the input");
    rc = mq_receive(NULL, msg, len, peer, id, sizeof id);
    free(msg);
    return exit_code(rc, "receive");
}

int main(int argc, char **argv)
{
    const char *cmd;

    if (argc < 2)
        return usage();
    cmd = argv[1];
    argc -= 2;
    argv += 2;
    if (strcmp(cmd, "send") == 0)
        return cmd_send(argc, argv);
    if (strcmp(cmd, "dispatch") == 0)
        return cmd_dispatch(argc, argv);
    if (strcmp(cmd, "courier") == 0)
        return cmd_courier(argc, argv);
    if (strcmp(cmd, "receive") == 0)
        return cmd_receive(argc, argv);
    if (strcmp(cmd, "resume") == 0) {
        int rc;
        if (argc != 1)
            return usage();
        rc = mq_resume(NULL, argv[0]);
        if (rc == MQ_EMPTY) {
            fprintf(stderr, "%s: %s: the breaker is not open\n", prog, argv[0]);
            return 1;
        }
        return exit_code(rc, argv[0]);
    }
    if (strcmp(cmd, "keygen") == 0 || strcmp(cmd, "pubkey") == 0 || strcmp(cmd, "sign") == 0)
        return cmd_keys(cmd, argc, argv);
    if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "version") == 0) {
        printf("mqmail %s\n", MQMAIL_VERSION);
        return 0;
    }
    if (strcmp(cmd, "take") == 0 || strcmp(cmd, "count") == 0 || strcmp(cmd, "ls") == 0 ||
        strcmp(cmd, "watch") == 0 || strcmp(cmd, "clean") == 0)
        return box_cmd(cmd, argc, argv);
    if (strcmp(cmd, "finish") == 0 || strcmp(cmd, "return") == 0)
        return path_cmd(cmd, argc, argv);
    if (strcmp(cmd, "show") == 0 || strcmp(cmd, "header") == 0 || strcmp(cmd, "body") == 0)
        return cmd_read(cmd, argc, argv);
    return usage();
}
