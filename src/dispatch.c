/* mqpost: the dispatcher (spec/design.md, "Functions and the dispatcher").
 *
 * The mailbox ROOT/SERVICE.FUNCTION.ARITY belongs to the module
 * ROOT/functions/SERVICE/FUNCTION.wasm. For each message, the dispatcher
 * runs the module with an external WASI runtime, one process per message:
 *
 *   RUNTIME --dir=ROOT/data/SERVICE MODULE ARG...
 *
 * with no environment, stdin from /dev/null, and stdout as the result
 * (REQ-050). Exit 0: the result goes to Reply-To (REQ-051) and the
 * message is finished. Else, or past the time limit (REQ-053), the
 * message returns (REQ-054). One worker process per function: one message
 * at a time, in order; up to `jobs` functions at the same time.
 *
 * Supervision: failures of 3 different messages in 60 s open the breaker
 * of the function; after its cooldown, one message decides; each change
 * sends a message to the mailbox "mqpost" (REQ-124 to REQ-127).
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "internal.h"

#define MAX_FUNCTIONS   256
#define MAX_RESULT      (1024L * 1024)
#define FAIL_COUNT      3
#define FAIL_WINDOW     60
#define WORKER_IDLE_MS  2000
#define EXIT_OPEN       3
#define BREAKER_CAP     600

static volatile sig_atomic_t stopping;

static void on_stop(int sig)
{
    (void)sig;
    stopping = 1;
}

static long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void pause_ms(long ms)
{
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR && !stopping)
        ;
}

typedef struct {
    char service[64];
    char function[64];
    int arity;
    char box[128];
    pid_t worker;       /* 0: none */
    mq_box *handle;     /* the parent's handle, to look for messages */
} fn_entry;

/* Find the runtime on the PATH once, so the child can run it with no
 * environment. A name with a slash is used as it is. */
static int find_runtime(const char *name, char *out, size_t outlen)
{
    const char *path = getenv("PATH"), *p;

    if (strchr(name, '/') != NULL) {
        snprintf(out, outlen, "%s", name);
        return access(out, X_OK) == 0 ? 0 : -1;
    }
    if (path == NULL)
        path = "/usr/bin:/bin";
    for (p = path; *p; ) {
        const char *c = strchr(p, ':');
        size_t n = c ? (size_t)(c - p) : strlen(p);
        if (n > 0 && (size_t)snprintf(out, outlen, "%.*s/%s", (int)n, p, name) < outlen &&
            access(out, X_OK) == 0)
            return 0;
        if (c == NULL)
            break;
        p = c + 1;
    }
    errno = ENOENT;
    return -1;
}

/* A mailbox name SERVICE.FUNCTION.ARITY whose module exists. */
static int function_of(const char *root, const char *name, fn_entry *f)
{
    const char *d1 = strchr(name, '.'), *d2, *a;
    char module[4096];
    struct stat st;
    int arity = 0;

    if (d1 == NULL || (d2 = strchr(d1 + 1, '.')) == NULL || strchr(d2 + 1, '.') != NULL)
        return 0;
    if (d1 - name >= (long)sizeof f->service || d2 - d1 - 1 >= (long)sizeof f->function ||
        d1 == name || d2 == d1 + 1 || d2[1] == '\0' || strlen(d2 + 1) > 3)
        return 0;
    for (a = d2 + 1; *a; a++) {
        if (*a < '0' || *a > '9')
            return 0;
        arity = arity * 10 + (*a - '0');
    }
    memset(f, 0, sizeof *f);
    memcpy(f->service, name, (size_t)(d1 - name));
    memcpy(f->function, d1 + 1, (size_t)(d2 - d1 - 1));
    f->arity = arity;
    if ((size_t)snprintf(f->box, sizeof f->box, "%s", name) >= sizeof f->box)
        return 0;
    if (!mq__valid_part(f->service, strlen(f->service), sizeof f->service) ||
        !mq__valid_part(f->function, strlen(f->function), sizeof f->function))
        return 0;
    if ((size_t)snprintf(module, sizeof module, "%s/functions/%s/%s.wasm", root, f->service,
                         f->function) >= sizeof module)
        return 0;
    return lstat(module, &st) == 0 && S_ISREG(st.st_mode);
}

/* Add each function mailbox of the root that is not in the list yet. */
static int scan(const char *root, fn_entry *fns, int n)
{
    DIR *d = opendir(root);
    struct dirent *e;
    fn_entry f;
    int i;

    if (d == NULL)
        return n;
    while ((e = readdir(d)) != NULL && n < MAX_FUNCTIONS) {
        if (e->d_name[0] == '.' || !function_of(root, e->d_name, &f))
            continue;
        for (i = 0; i < n; i++)
            if (strcmp(fns[i].box, f.box) == 0)
                break;
        if (i == n)
            fns[n++] = f;
    }
    closedir(d);
    return n;
}

/* The arguments of a message: the lines of its body (REQ-041). The
 * strings point into *body_out. */
static int message_args(const char *path, int arity, char ***argv_out, char **body_out)
{
    char *body, *p, *end, **args;
    size_t len;
    int n = 0;

    if (mq_body(path, &body, &len) != MQ_OK)
        return -1;
    args = calloc((size_t)arity + 1, sizeof *args);
    if (args == NULL || memchr(body, '\0', len) != NULL) {
        free(args);
        free(body);
        return -1;
    }
    end = body + len;
    for (p = body; p < end; n++) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        if (n == arity) {
            n++;        /* one line too many */
            break;
        }
        args[n] = p;
        if (nl == NULL)
            nl = end;   /* the last line has no LF; body[len] is NUL */
        *nl = '\0';
        p = nl + 1;
    }
    if (n != arity) {
        free(args);
        free(body);
        return -1;
    }
    *argv_out = args;
    *body_out = body;
    return 0;
}

enum { RUN_OK, RUN_FAIL, RUN_TIMEOUT };

/* The module with the memory limit (REQ-093), in path: a copy next to the
 * module, .FUNCTION.PAGES.wasm, made again when the module is newer. */
static int limited_module(const char *module, const char *dir, const char *function,
                          long limit, char *path, size_t pathlen)
{
    struct stat src, dst;
    unsigned char *in, *out;
    size_t len = 0, outlen;
    char tmp[4200];
    unsigned long pages = (unsigned long)(limit / 65536);
    int fd, rc;

    if ((size_t)snprintf(path, pathlen, "%s/.%s.%lu.wasm", dir, function, pages) >= pathlen ||
        (size_t)snprintf(tmp, sizeof tmp, "%s.%ld", path, (long)getpid()) >= sizeof tmp)
        return -1;
    if (lstat(module, &src) != 0 || !S_ISREG(src.st_mode) || src.st_size > 256L * 1024 * 1024)
        return -1;
    if (lstat(path, &dst) == 0 && S_ISREG(dst.st_mode) &&
        (dst.st_mtim.tv_sec > src.st_mtim.tv_sec ||
         (dst.st_mtim.tv_sec == src.st_mtim.tv_sec && dst.st_mtim.tv_nsec > src.st_mtim.tv_nsec)))
        return 0;

    fd = open(module, O_RDONLY | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    in = malloc((size_t)src.st_size + 1);
    while (in != NULL && len < (size_t)src.st_size) {
        ssize_t r = read(fd, in + len, (size_t)src.st_size - len);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        len += (size_t)r;
    }
    close(fd);
    if (in == NULL)
        return -1;
    rc = mq__wasm_limit(in, len, pages, &out, &outlen);
    free(in);
    if (rc != 0) {
        fprintf(stderr, "mqpost dispatch: %s: %s\n", module,
                rc == -2 ? "the memory can not be limited" : "not a module");
        return -1;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    rc = fd >= 0 && write(fd, out, outlen) == (ssize_t)outlen ? 0 : -1;
    free(out);
    if (fd >= 0 && close(fd) != 0)
        rc = -1;
    if (rc == 0 && rename(tmp, path) != 0)
        rc = -1;
    if (rc != 0)
        unlink(tmp);
    return rc;
}

/* Run the module of f with args; the result into *out. */
static int run_module(const char *runtime, const char *root, const fn_entry *f,
                      char **args, long time_limit, long memory_limit, char **out, size_t *outlen)
{
    char module[4096], dir[4200], data[4096], limited[4096], fdir[4096];
    char *argv[260];
    char *result;
    size_t got = 0;
    long deadline;
    int pipefd[2], status, i, timed_out = 0;
    pid_t pid;

#define FIT(buf, ...) ((size_t)snprintf(buf, sizeof buf, __VA_ARGS__) < sizeof buf)
    if (!FIT(module, "%s/functions/%s/%s.wasm", root, f->service, f->function) ||
        !FIT(data, "%s/data", root))
        return RUN_FAIL;
    mkdir(data, 0700);
    if (!FIT(data, "%s/data/%s", root, f->service))
        return RUN_FAIL;
    mkdir(data, 0700);
    if (!FIT(dir, "--dir=%s", data) || !FIT(fdir, "%s/functions/%s", root, f->service))
        return RUN_FAIL;
#undef FIT
    if (memory_limit > 0) {
        if (limited_module(module, fdir, f->function, memory_limit, limited, sizeof limited) != 0)
            return RUN_FAIL;
        strcpy(module, limited);
    }

    argv[0] = (char *)runtime;
    argv[1] = dir;
    argv[2] = module;
    for (i = 0; i < f->arity && i < 255; i++)
        argv[3 + i] = args[i];
    argv[3 + i] = NULL;

    result = malloc(MAX_RESULT + 1);
    if (result == NULL || pipe(pipefd) != 0) {
        free(result);
        return RUN_FAIL;
    }
    pid = fork();
    if (pid < 0) {
        free(result);
        close(pipefd[0]);
        close(pipefd[1]);
        return RUN_FAIL;
    }
    if (pid == 0) {
        static char *const empty_env[] = { NULL };
        int devnull = open("/dev/null", O_RDWR);
        long fd, maxfd = sysconf(_SC_OPEN_MAX);
        if (devnull < 0)
            _exit(126);
        setpgid(0, 0);
        dup2(devnull, 0);
        dup2(pipefd[1], 1);
        dup2(devnull, 2);
        for (fd = 3; fd < (maxfd > 0 && maxfd < 65536 ? maxfd : 1024); fd++)
            close((int)fd);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        if (chdir(data) != 0)
            _exit(126);
        execve(runtime, argv, empty_env);   /* no environment (REQ-052) */
        _exit(127);
    }
    setpgid(pid, pid);
    close(pipefd[1]);

    /* Read the result until EOF, the limit of the size, or the time limit. */
    deadline = now_ms() + time_limit * 1000;
    for (;;) {
        struct pollfd p;
        long wait = deadline - now_ms();
        ssize_t r;
        if (wait <= 0) {
            timed_out = 1;
            break;
        }
        p.fd = pipefd[0];
        p.events = POLLIN;
        if (poll(&p, 1, (int)wait) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (!(p.revents & (POLLIN | POLLHUP)))
            continue;
        r = read(pipefd[0], result + got, (size_t)(MAX_RESULT - (long)got));
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        got += (size_t)r;
        if ((long)got >= MAX_RESULT)
            break;      /* too large: a failure, below */
    }
    close(pipefd[0]);

    /* Wait for the exit, up to the deadline; then stop it (REQ-053). */
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid)
            break;
        if (w < 0 && errno != EINTR) {
            status = -1;
            break;
        }
        if (timed_out || now_ms() >= deadline) {
            timed_out = 1;
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
            break;
        }
        pause_ms(5);
    }
    if (timed_out) {
        fprintf(stderr, "mqpost dispatch: %s: stopped at its time limit of %ld s\n", f->box, time_limit);
        free(result);
        return RUN_TIMEOUT;
    }
    if (status == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || (long)got >= MAX_RESULT) {
        /* A person must see why a run failed: the runtime's own stderr
         * goes to /dev/null. */
        if ((long)got >= MAX_RESULT)
            fprintf(stderr, "mqpost dispatch: %s: the result is 1 MiB or more\n", f->box);
        else if (status != -1 && WIFSIGNALED(status))
            fprintf(stderr, "mqpost dispatch: %s: the runtime ended on signal %d\n", f->box, WTERMSIG(status));
        else if (status != -1)
            fprintf(stderr, "mqpost dispatch: %s: the run exited with %d\n", f->box, WEXITSTATUS(status));
        free(result);
        return RUN_FAIL;
    }
    result[got] = '\0';
    *out = result;
    *outlen = got;
    return RUN_OK;
}

/* The result of a call goes to Reply-To, with In-Reply-To (REQ-051).
 * With no Reply-To, the call was a cast: there is no reply. */
static void reply(const char *root, const fn_entry *f, const char *path,
                  const char *result, size_t len)
{
    char to[1024], id[1024], from[300];
    mq_headers h;
    mq_box *dst;

    if (mq_header(path, "Reply-To", to, sizeof to) != MQ_OK)
        return;
    if (mq_header(path, "Message-ID", id, sizeof id) != MQ_OK)
        id[0] = '\0';
    if (mq_open_address(root, to, 0, &dst) != MQ_OK) {
        fprintf(stderr, "mqpost dispatch: %s: can not reply to %s\n", f->box, to);
        return;
    }
    snprintf(from, sizeof from, "mq://local/%s/%s/%d", f->service, f->function, f->arity);
    memset(&h, 0, sizeof h);
    h.from = from;
    h.to = to;
    h.type = "mqpost.reply";
    h.in_reply_to = id[0] ? id : NULL;
    if (mq_send(dst, &h, result, len, NULL, 0) != MQ_OK)
        fprintf(stderr, "mqpost dispatch: %s: the reply to %s failed\n", f->box, to);
    mq_close(dst);
}

/* The breaker of a function (REQ-124 to REQ-127): the file .breaker in
 * its mailbox, with until= (the end of the cooldown, in seconds since
 * 1970) and cooldown= (seconds). A restart of the dispatcher keeps it. */
static int breaker_path(const char *root, const char *box, char *out, size_t len)
{
    return (size_t)snprintf(out, len, "%s/%s/.breaker", root, box) < len ? 0 : -1;
}

static int breaker_read(const char *root, const char *box, long *until, long *cooldown)
{
    char p[4200], line[64];
    FILE *f;

    *until = 0;
    *cooldown = 0;
    if (breaker_path(root, box, p, sizeof p) != 0 || (f = fopen(p, "r")) == NULL)
        return 0;
    while (fgets(line, sizeof line, f) != NULL) {
        if (strncmp(line, "until=", 6) == 0)
            *until = strtol(line + 6, NULL, 10);
        else if (strncmp(line, "cooldown=", 9) == 0)
            *cooldown = strtol(line + 9, NULL, 10);
    }
    fclose(f);
    return 1;
}

static void breaker_write(const char *root, const char *box, long until, long cooldown)
{
    char p[4200], tmp[4300];
    FILE *f;

    if (breaker_path(root, box, p, sizeof p) != 0 ||
        (size_t)snprintf(tmp, sizeof tmp, "%s.%ld", p, (long)getpid()) >= sizeof tmp)
        return;
    if ((f = fopen(tmp, "w")) == NULL)
        return;
    fprintf(f, "until=%ld\ncooldown=%ld\n", until, cooldown);
    if (fclose(f) != 0 || rename(tmp, p) != 0)
        unlink(tmp);
}

static int breaker_clear(const char *root, const char *box)
{
    char p[4200];

    return breaker_path(root, box, p, sizeof p) == 0 && unlink(p) == 0 ? MQ_OK : MQ_EMPTY;
}

static long wall_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    return (long)ts.tv_sec;
}

/* A notice to the mailbox mqpost, for a person. */
static void notify(const char *root, const char *service, const char *function, int arity,
                   const char *state, long cooldown)
{
    char body[512];
    mq_headers h;
    mq_box *b;

    if (mq_open(root, "mqpost", 0, &b) != MQ_OK)
        return;
    memset(&h, 0, sizeof h);
    h.from = "mq://local/mqpost";
    h.type = "mqpost.breaker";
    if (cooldown > 0)
        snprintf(body, sizeof body, "function: mq://local/%s/%s/%d\nbreaker: %s\ncooldown: %ld\n",
                 service, function, arity, state, cooldown);
    else
        snprintf(body, sizeof body, "function: mq://local/%s/%s/%d\nbreaker: %s\n",
                 service, function, arity, state);
    mq_send(b, &h, body, strlen(body), NULL, 0);
    mq_close(b);
}

int mq_resume(const char *root, const char *uri)
{
    char rootbuf[4096];
    mq_address a;
    int rc;

    if (mq_parse_address(uri, &a) != MQ_OK || a.arity < 0)
        return MQ_EREFUSED;
    if (root == NULL) {
        if (mq__durable_root(rootbuf, sizeof rootbuf) != MQ_OK)
            return MQ_ERR;
        root = rootbuf;
    }
    rc = breaker_clear(root, a.mailbox);
    if (rc == MQ_OK)
        notify(root, a.service, a.function, a.arity, "closed by hand", 0);
    return rc;
}

/* Run one message; its Message-ID goes into id. */
static int dispatch_one(const char *runtime, const char *root, mq_box *box, const char *path,
                        const fn_entry *f, char *id, size_t idlen)
{
    char **args = NULL, *body = NULL, *result = NULL;
    size_t len = 0;
    int rc;

    if (mq_header(path, "Message-ID", id, idlen) != MQ_OK) {
        const char *base = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
        size_t n = strlen(base);
        if (n >= idlen)
            n = idlen - 1;
        memcpy(id, base, n);        /* a file with no Message-ID: its name */
        id[n] = '\0';
    }
    if (message_args(path, f->arity, &args, &body) != 0) {
        mq_return(box, path);
        return RUN_FAIL;
    }
    rc = run_module(runtime, root, f, args, mq__time_limit(box), mq__memory_limit(box),
                    &result, &len);
    free(args);
    free(body);
    if (rc == RUN_OK) {
        reply(root, f, path, result, len);
        free(result);
        mq_finish(box, path);
    } else {
        mq_return(box, path);       /* REQ-054, with its backoff (REQ-120) */
    }
    return rc;
}

#define FAIL_IDS 16

/* A worker: the messages of one function, one at a time, in order. With
 * probe, the breaker is half open: one message decides (REQ-125). */
static int worker(const char *runtime, const char *root, const fn_entry *f, int once, int probe)
{
    char ids[FAIL_IDS][256];
    long when[FAIL_IDS];
    int nfail = 0;
    mq_box *box;
    long idle_since = now_ms();

    if (mq_open(root, f->box, 0, &box) != MQ_OK)
        return 1;
    while (!stopping) {
        char path[4096], id[256];
        int rc = mq_take(box, path, sizeof path);
        if (rc == MQ_EMPTY) {
            if (once || probe || now_ms() - idle_since >= WORKER_IDLE_MS)
                break;
            mq_watch(box, 500);
            continue;
        }
        if (rc != MQ_OK) {
            mq_close(box);
            return 1;
        }
        idle_since = now_ms();
        rc = dispatch_one(runtime, root, box, path, f, id, sizeof id);
        if (rc == RUN_OK)
            nfail = 0;                  /* a success ends the run of failures */
        if (probe) {
            long until, cooldown;
            breaker_read(root, f->box, &until, &cooldown);
            if (rc == RUN_OK) {
                breaker_clear(root, f->box);
                notify(root, f->service, f->function, f->arity, "closed", 0);
                probe = 0;
                continue;
            }
            /* REQ-126: two times longer, up to the cap. */
            cooldown = cooldown > 0 ? cooldown * 2 : mq__cooldown(box);
            if (cooldown > BREAKER_CAP)
                cooldown = BREAKER_CAP;
            breaker_write(root, f->box, wall_now() + cooldown, cooldown);
            notify(root, f->service, f->function, f->arity, "open", cooldown);
            mq_close(box);
            return EXIT_OPEN;
        }
        if (rc != RUN_OK) {
            /* REQ-124: 3 failures in 60 s with no success between them;
             * with order=skip, of 3 different messages (REQ-128). */
            long t = wall_now();
            int i, distinct = 0, skip = mq__order_skip(box);
            snprintf(ids[nfail % FAIL_IDS], sizeof ids[0], "%s", id);
            when[nfail % FAIL_IDS] = t;
            nfail++;
            for (i = 0; i < nfail && i < FAIL_IDS; i++) {
                int j, seen = 0;
                if (t - when[i] > FAIL_WINDOW)
                    continue;
                for (j = 0; skip && j < i; j++)
                    if (t - when[j] <= FAIL_WINDOW && strcmp(ids[j], ids[i]) == 0)
                        seen = 1;
                distinct += !seen;
            }
            if (distinct >= FAIL_COUNT) {
                long cooldown = mq__cooldown(box);
                breaker_write(root, f->box, t + cooldown, cooldown);
                notify(root, f->service, f->function, f->arity, "open", cooldown);
                mq_close(box);
                return EXIT_OPEN;
            }
        }
    }
    mq_close(box);
    return 0;
}

int mq_dispatch(const char *root, const char *runtime, int jobs, int once)
{
    char rootbuf[4096], rt[4096];
    fn_entry *fns;
    struct sigaction sa, old_term, old_int;
    int n = 0, i, running = 0;

    if (root == NULL) {
        if (mq__durable_root(rootbuf, sizeof rootbuf) != MQ_OK)
            return MQ_ERR;
        root = rootbuf;
    }
    if (runtime == NULL)
        runtime = "iwasm";
    if (find_runtime(runtime, rt, sizeof rt) != 0)
        return MQ_ERR;
    if (jobs < 1)
        jobs = 1;
    fns = calloc(MAX_FUNCTIONS, sizeof *fns);
    if (fns == NULL)
        return MQ_ERR;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_stop;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, &old_term);
    sigaction(SIGINT, &sa, &old_int);
    stopping = 0;

    for (;;) {
        int pending = 0, status;
        pid_t w;

        /* Collect the workers that ended. */
        while ((w = waitpid(-1, &status, WNOHANG)) > 0) {
            for (i = 0; i < n; i++)
                if (fns[i].worker == w) {
                    fns[i].worker = 0;
                    running--;
                    if (WIFEXITED(status) && WEXITSTATUS(status) == EXIT_OPEN)
                        fprintf(stderr, "mqpost dispatch: %s: the breaker is open\n", fns[i].box);
                }
        }
        if (stopping)
            break;

        /* Start a worker for each function with a message in new/. The
         * parent opens each mailbox one time: an open reads the folders. */
        n = scan(root, fns, n);
        for (i = 0; i < n; i++) {
            long until, cooldown;
            int probe;
            pid_t pid;
            if (fns[i].worker != 0)
                continue;
            /* An open breaker: wait for the end of its cooldown. */
            probe = breaker_read(root, fns[i].box, &until, &cooldown);
            if (probe && until > wall_now())
                continue;
            if (fns[i].handle == NULL && mq_open(root, fns[i].box, 0, &fns[i].handle) != MQ_OK) {
                fns[i].handle = NULL;
                continue;
            }
            if (mq__count_ready(fns[i].handle) == 0)
                continue;
            pending = 1;
            if (running >= jobs)
                continue;
            pid = fork();
            if (pid == 0)
                _exit(worker(rt, root, &fns[i], once, probe));
            if (pid > 0) {
                fns[i].worker = pid;
                running++;
            }
        }
        if (once && running == 0 && !pending)
            break;
        pause_ms(once ? 20 : 500);
    }

    /* Stop: the workers end after their message. */
    for (i = 0; i < n; i++)
        if (fns[i].worker != 0)
            kill(fns[i].worker, SIGTERM);
    for (i = 0; i < n; i++) {
        if (fns[i].worker != 0)
            while (waitpid(fns[i].worker, NULL, 0) < 0 && errno == EINTR)
                ;
        mq_close(fns[i].handle);
    }
    free(fns);
    /* The caller's handlers again: a library must not keep them. */
    sigaction(SIGTERM, &old_term, NULL);
    sigaction(SIGINT, &old_int, NULL);
    return MQ_OK;
}
