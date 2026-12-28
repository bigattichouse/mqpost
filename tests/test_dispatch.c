/* The dispatcher, with a stand-in runtime (tests/fake-runtime):
 * V-050 V-051 V-053 V-054, supervision, and no environment. Then with
 * the real runtime and modules (MQPOST_TEST_IWASM, MQPOST_TEST_WASM, set
 * by `make test WASI_SDK=...`): V-050, V-052, V-053, V-054, V-093. The
 * stand-in modules are text, so their mailboxes have memory_limit=0. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include "tap.h"
#include "mqpost.h"

#define NOLIMIT "memory_limit=0\n"

static char *root;
static char runtime[PATH_MAX];

static void module(const char *service, const char *function, const char *what)
{
    char p[4096];

    snprintf(p, sizeof p, "%s/functions", root);
    mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/functions/%s", root, service);
    mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/functions/%s/%s.wasm", root, service, function);
    write_text(p, what);
}

static mq_box *function_box(const char *uri, const char *conf)
{
    mq_box *b;
    mq_address a;
    char p[4096];

    if (mq_open_address(root, uri, 0, &b) != MQ_OK) {
        printf("# mq_open_address %s: %s\n", uri, strerror(errno));
        exit(2);
    }
    if (conf != NULL) {
        mq_close(b);
        mq_parse_address(uri, &a);
        snprintf(p, sizeof p, "%s/%s/box.conf", root, a.mailbox);
        write_text(p, conf);
        mq_open_address(root, uri, 0, &b);
    }
    return b;
}

static int call(mq_box *b, const char *args, const char *reply_to, char *id, size_t idlen)
{
    mq_headers h;

    memset(&h, 0, sizeof h);
    h.from = "mq://local/me";
    h.reply_to = reply_to;
    return mq_send(b, &h, args, strlen(args), id, idlen);
}

/* The body of the one message in ROOT/BOX/new, into out. */
static int reply_body(const char *box, char *out, size_t len, char *path, size_t plen)
{
    char name[512], *body;
    size_t n;

    if (!only_in(root, box, "new", name, sizeof name))
        return 0;
    snprintf(path, plen, "%s/%s/new/%s", root, box, name);
    if (mq_body(path, &body, &n) != MQ_OK)
        return 0;
    snprintf(out, len, "%.*s", (int)n, body);
    free(body);
    return 1;
}

/* Copy a built module into ROOT/functions/SERVICE/FUNCTION.wasm. */
static int copy_module(const char *dir, const char *file, const char *service, const char *function)
{
    char src[4096], dst[4096], buf[65536];
    FILE *in, *out;
    size_t n;

    module(service, function, "");
    snprintf(src, sizeof src, "%s/%s", dir, file);
    snprintf(dst, sizeof dst, "%s/functions/%s/%s.wasm", root, service, function);
    in = fopen(src, "rb");
    out = fopen(dst, "wb");
    if (in == NULL || out == NULL) {
        if (in) fclose(in);
        if (out) fclose(out);
        return 0;
    }
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        fwrite(buf, 1, n, out);
    fclose(in);
    return fclose(out) == 0;
}

static double now_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* The dispatcher as a daemon: it runs a message that comes after its
 * start, and ends on SIGTERM. -j 2 runs two functions at the same time. */
/* The text of ROOT/BOX/.breaker, into out; 0 if there is none. */
static int breaker_text(const char *box, char *out, size_t len)
{
    char p[4096];
    FILE *f;
    size_t n;

    snprintf(p, sizeof p, "%s/%s/.breaker", root, box);
    if ((f = fopen(p, "r")) == NULL)
        return 0;
    n = fread(out, 1, len - 1, f);
    out[n] = '\0';
    fclose(f);
    return 1;
}

static void breaker_set(const char *box, long until_from_now, long cooldown)
{
    char p[4096], text[128];
    struct timespec now;

    clock_gettime(CLOCK_REALTIME, &now);
    snprintf(p, sizeof p, "%s/%s/.breaker", root, box);
    snprintf(text, sizeof text, "until=%ld\ncooldown=%ld\n", (long)now.tv_sec + until_from_now, cooldown);
    write_text(p, text);
}

/* The number of notices in the mailbox mqpost whose body has want. */
static int notices(const char *want)
{
    char p[4096], f[4400], *body;
    size_t n;
    DIR *d;
    struct dirent *e;
    int count = 0;

    snprintf(p, sizeof p, "%s/mqpost/new", root);
    if ((d = opendir(p)) == NULL)
        return 0;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        snprintf(f, sizeof f, "%s/%s", p, e->d_name);
        if (mq_body(f, &body, &n) == MQ_OK) {
            if (strstr(body, want) != NULL)
                count++;
            free(body);
        }
    }
    closedir(d);
    return count;
}

/* V-124 to V-127. */
static void breaker_tests(void)
{
    char text[256], name[512], p[4096];
    mq_box *b;
    int i;

    /* V-124: a function that fails for each of 3 messages. */
    module("bad", "fail", "fail\n");
    b = function_box("mq://local/bad/fail/0", NOLIMIT "try_limit=10\nbackoff=0\ncooldown=10\n");
    for (i = 0; i < 3; i++)
        call(b, "", NULL, NULL, 0);
    mq_dispatch(root, runtime, 1, 1);
    ok(breaker_text("bad.fail.0", text, sizeof text) && strstr(text, "cooldown=10") != NULL,
       "V-124 breaker-open: an open breaker after 3 failures in a row");
    ok(notices("mq://local/bad/fail/0\nbreaker: open") == 1, "V-124 breaker-open: a message in the mailbox mqpost");
    ok(count_in(root, "bad.fail.0", "dead") == 0 && count_in(root, "bad.fail.0", "new") == 3,
       "V-124 breaker-open: no message in dead; the messages wait while it is open");
    mq_close(b);

    /* V-128: order=skip, one bad message among good ones. */
    module("one", "pick", "failon\n");
    b = function_box("mq://local/one/pick/1", NOLIMIT "order=skip\ntry_limit=4\nbackoff=0\n");
    call(b, "bad\n", NULL, NULL, 0);
    for (i = 0; i < 4; i++)
        call(b, "good\n", NULL, NULL, 0);
    mq_dispatch(root, runtime, 1, 1);
    ok(!breaker_text("one.pick.1", text, sizeof text), "V-128 breaker-one-message: no open breaker");
    ok(count_in(root, "one.pick.1", "done") == 4 && only_in(root, "one.pick.1", "dead", name, sizeof name) &&
       strstr(name, ",T=5") != NULL,
       "V-128 breaker-one-message: each good message in done, the bad one in dead at its try limit");
    mq_close(b);

    /* V-125: the cooldown ended, and the function works now. */
    module("bad", "fail", "args\n");
    breaker_set("bad.fail.0", -1, 1);
    mq_dispatch(root, runtime, 1, 1);
    ok(!breaker_text("bad.fail.0", text, sizeof text), "V-125 breaker-half-open: a closed breaker after a good try");
    ok(notices("mq://local/bad/fail/0\nbreaker: closed") == 1, "V-125 breaker-half-open: a message in the mailbox mqpost");
    ok(count_in(root, "bad.fail.0", "new") == 0 && count_in(root, "bad.fail.0", "done") == 3,
       "V-125 breaker-half-open: the waiting messages run after the breaker closes");

    /* V-126: the try after a cooldown of 10 s fails. */
    module("bad", "fail", "fail\n");
    b = function_box("mq://local/bad/fail/0", NOLIMIT "try_limit=10\nbackoff=0\n");
    call(b, "", NULL, NULL, 0);
    breaker_set("bad.fail.0", -1, 10);
    mq_dispatch(root, runtime, 1, 1);
    ok(breaker_text("bad.fail.0", text, sizeof text) && strstr(text, "cooldown=20") != NULL,
       "V-126 breaker-growth: a cooldown of 20 s after a failed try");
    breaker_set("bad.fail.0", -1, 400);
    mq_dispatch(root, runtime, 1, 1);
    ok(breaker_text("bad.fail.0", text, sizeof text) && strstr(text, "cooldown=600") != NULL,
       "V-126 breaker-growth: no more than 600 s");
    mq_close(b);

    /* V-127 */
    ok(mq_resume(root, "mq://local/bad/fail/0") == MQ_OK && !breaker_text("bad.fail.0", text, sizeof text),
       "V-127 resume: a closed breaker");
    ok(mq_resume(root, "mq://local/bad/fail/0") == MQ_EMPTY && mq_resume(root, "mq://local/notes") == MQ_EREFUSED,
       "V-127 resume: MQ_EMPTY when it is closed; a mailbox that is not a function is refused");

    snprintf(p, sizeof p, "%s/functions/bad/fail.wasm", root);
    unlink(p);                          /* not a function for the next tests */
    snprintf(p, sizeof p, "%s/functions/one/pick.wasm", root);
    unlink(p);
}

static void daemon_mode(void)
{
    char body[4096], path[4096];
    mq_box *a, *s1, *s2;
    double t0, took;
    pid_t pid;
    int status, i, got = 0;

    module("svc", "add", "add\n");
    a = function_box("mq://local/svc/add/2", NOLIMIT);
    pid = fork();
    if (pid == 0)
        _exit(mq_dispatch(root, runtime, 2, 0) == MQ_OK ? 0 : 1);
    call(a, "20\n22\n", "mq://local/daemonout", NULL, 0);
    for (i = 0; i < 100 && !got; i++) {
        struct timespec ts = { 0, 50000000L };
        nanosleep(&ts, NULL);
        got = reply_body("daemonout", body, sizeof body, path, sizeof path) && strcmp(body, "42\n") == 0;
    }
    ok(got, "dispatch: a running dispatcher runs a message that comes after its start");
    kill(pid, SIGTERM);
    for (i = 0; i < 100 && waitpid(pid, &status, WNOHANG) == 0; i++) {
        struct timespec ts = { 0, 50000000L };
        nanosleep(&ts, NULL);
    }
    if (i == 100) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    ok(i < 100 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
       "dispatch: SIGTERM ends the dispatcher in 5 s or less, with exit 0");
    mq_close(a);

    /* Two functions that each run for their time limit of 1 s. */
    module("p1", "loop", "loop\n");
    module("p2", "loop", "loop\n");
    s1 = function_box("mq://local/p1/loop/0", NOLIMIT "time_limit=1\ntry_limit=0\n");
    s2 = function_box("mq://local/p2/loop/0", NOLIMIT "time_limit=1\ntry_limit=0\n");
    call(s1, "", NULL, NULL, 0);
    call(s2, "", NULL, NULL, 0);
    t0 = now_s();
    mq_dispatch(root, runtime, 2, 1);
    took = now_s() - t0;
    ok(took < 1.8 && count_in(root, "p1.loop.0", "dead") == 1 && count_in(root, "p2.loop.0", "dead") == 1,
       "dispatch: -j 2 runs two functions at the same time (%.2f s for two runs of 1 s)", took);
    call(s1, "", NULL, NULL, 0);
    call(s2, "", NULL, NULL, 0);
    t0 = now_s();
    mq_dispatch(root, runtime, 1, 1);
    took = now_s() - t0;
    ok(took >= 2.0, "dispatch: -j 1 runs one function at a time (%.2f s)", took);
    mq_close(s1);
    mq_close(s2);
}

static void real_runtime(void)
{
    const char *wasm = getenv("MQPOST_TEST_WASM"), *iwasm = getenv("MQPOST_TEST_IWASM");
    char rt[4096], body[9000], path[4096], p[4096], own[4096], other[4096], want[9000], name[512];
    mq_box *b;
    double t0, took;
    int have;

    have = wasm && *wasm && iwasm && *iwasm && copy_module(wasm, "add.wasm", "math", "add");
    if (have) {
        /* The runtime by its full path, so that a test does not hang on PATH. */
        snprintf(rt, sizeof rt, "%s", iwasm);
        b = NULL;
        have = mq_dispatch(root, rt, 1, 1) == MQ_OK;
    }
    if (!have) {
        const char *why = "needs make test WASI_SDK=... IWASM=...";
        skip(why, "V-050 run-function: with iwasm");
        skip(why, "V-052 function-sandbox: an open outside the data folder is refused");
        skip(why, "V-053 time-limit: with iwasm");
        skip(why, "V-093 memory-limit: 2 GiB with a limit of 64 MiB fails");
        return;
    }

    /* backoff=0: a run that fails for a moment (the runtime) gets its
     * next try in the same --once. */
    b = function_box("mq://local/math/add/2", "backoff=0\n");
    call(b, "2\n3\n", "mq://local/real", NULL, 0);
    mq_dispatch(root, rt, 1, 1);
    ok(reply_body("real", body, sizeof body, path, sizeof path) && strcmp(body, "5\n") == 0,
       "V-050 run-function: with iwasm, add 2 3 gives the body 5");
    if (count_in(root, "real", "new") != 1)
        printf("# math.add.2: new %d cur %d done %d dead %d; real %d\n", count_in(root, "math.add.2", "new"),
               count_in(root, "math.add.2", "cur"), count_in(root, "math.add.2", "done"),
               count_in(root, "math.add.2", "dead"), count_in(root, "real", "new"));
    mq_close(b);

    /* V-052: its own data folder, yes; another service, and /etc, no. */
    copy_module(wasm, "escape.wasm", "spy", "look");
    snprintf(p, sizeof p, "%s/data", root);
    mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/data/spy", root);
    mkdir(p, 0700);
    snprintf(own, sizeof own, "%s/data/spy/mine.txt", root);
    write_text(own, "mine\n");
    snprintf(p, sizeof p, "%s/data/bank", root);
    mkdir(p, 0700);
    snprintf(other, sizeof other, "%s/data/bank/secret.txt", root);
    write_text(other, "secret\n");
    b = function_box("mq://local/spy/look/2", "backoff=0\n");
    snprintf(body, sizeof body, "%s\n%s\n", own, other);
    call(b, body, "mq://local/spyout", NULL, 0);
    mq_dispatch(root, rt, 1, 1);
    snprintf(want, sizeof want, "opened %s\nrefused %s\nrefused /etc/passwd\n", own, other);
    ok(reply_body("spyout", body, sizeof body, path, sizeof path) && strcmp(body, want) == 0,
       "V-052 function-sandbox: the function opens its own data, and an open outside it is refused");
    if (strcmp(body, want) != 0)
        printf("# got: %s", body);
    mq_close(b);

    /* V-053 and V-054 with iwasm. */
    copy_module(wasm, "loop.wasm", "spin", "loop");
    b = function_box("mq://local/spin/loop/0", "time_limit=1\ntry_limit=0\n");
    call(b, "", NULL, NULL, 0);
    t0 = now_s();
    mq_dispatch(root, rt, 1, 1);
    took = now_s() - t0;
    ok(took >= 1.0 && took <= 2.0 && only_in(root, "spin.loop.0", "dead", name, sizeof name) &&
       strstr(name, ",T=1") != NULL,
       "V-053 time-limit: with iwasm, stopped in 1 s to 2 s (%.2f s), a try count of 1", took);
    mq_close(b);

    /* V-093: 2 GiB with a limit of 64 MiB (the default). */
    copy_module(wasm, "hog.wasm", "mem", "hog");
    b = function_box("mq://local/mem/hog/0", "memory_limit=67108864\ntry_limit=0\n");
    call(b, "", "mq://local/hogout", NULL, 0);
    mq_dispatch(root, rt, 1, 1);
    {
        char v[64];
        /* No reply: only the bounce of the dead letter. */
        ok(reply_body("hogout", body, sizeof body, path, sizeof path) &&
           mq_header(path, "Type", v, sizeof v) == MQ_OK && strcmp(v, "mqpost.bounce") == 0,
           "V-093 memory-limit: a failure of the function (a bounce, no reply)");
    }
    ok(only_in(root, "mem.hog.0", "dead", name, sizeof name) && strstr(name, ",T=1") != NULL,
       "V-093 memory-limit: a try count of 1 on the message");
    mq_close(b);
}

int main(void)
{
    char id[256], body[4096], path[4096], v[1024], want[4200];
    mq_box *b;
    double t0, took;
    int rc;

    /* make test runs in the top folder of the source. */
    if (getcwd(runtime, sizeof runtime - 32) == NULL)
        return 2;
    strcat(runtime, "/tests/fake-runtime");
    root = new_root();

    /* V-050 run-function, V-051 reply */
    module("notes", "add", "add\n");
    b = function_box("mq://local/notes/add/2", NOLIMIT);
    call(b, "2\n3\n", "mq://local/me", id, sizeof id);
    rc = mq_dispatch(root, runtime, 1, 1);
    ok(rc == MQ_OK && reply_body("me", body, sizeof body, path, sizeof path) && strcmp(body, "5\n") == 0,
       "V-050 run-function: add with the arguments 2 and 3 gives a reply with the body 5");
    ok(mq_header(path, "In-Reply-To", v, sizeof v) == MQ_OK && strcmp(v, id) == 0,
       "V-051 reply: the Message-ID of the call in the In-Reply-To of the reply");
    ok(mq_header(path, "From", v, sizeof v) == MQ_OK && strcmp(v, "mq://local/notes/add/2") == 0,
       "V-051 reply: the reply is from the address of the function");
    ok(count_in(root, "notes.add.2", "done") == 1 && count_in(root, "notes.add.2", "new") == 0,
       "V-050 run-function: the call is finished");

    /* A cast: no Reply-To, so no reply. */
    call(b, "1\n1\n", NULL, NULL, 0);
    mq_dispatch(root, runtime, 1, 1);
    ok(count_in(root, "me", "new") == 1 && count_in(root, "notes.add.2", "done") == 2,
       "cast: a message with no Reply-To is finished with no reply");
    mq_close(b);

    /* The arguments are argv, one line each, spaces kept. */
    module("t", "args", "args\n");
    b = function_box("mq://local/t/args/2", NOLIMIT);
    call(b, "a b\n\n", "mq://local/argv", NULL, 0);
    mq_dispatch(root, runtime, 1, 1);
    ok(reply_body("argv", body, sizeof body, path, sizeof path) && strcmp(body, "[a b]\n[]\n") == 0,
       "V-050 run-function: each line of the body is one argument");
    mq_close(b);

    /* REQ-052, for the part that the dispatcher does: no environment, and
     * the data folder of the service as the one directory. */
    module("sys", "env", "env\n");
    b = function_box("mq://local/sys/env/0", NOLIMIT);
    setenv("MQPOST_SECRET", "x", 1);
    call(b, "", "mq://local/envout", NULL, 0);
    mq_dispatch(root, runtime, 1, 1);
    ok(reply_body("envout", body, sizeof body, path, sizeof path) && strstr(body, "MQPOST_SECRET") == NULL &&
       strstr(body, "PATH") == NULL && strstr(body, "HOME") == NULL,
       "V-052 function-sandbox: the function gets no environment");
    mq_close(b);
    module("sys", "dir", "dir\n");
    b = function_box("mq://local/sys/dir/0", NOLIMIT);
    call(b, "", "mq://local/dirout", NULL, 0);
    mq_dispatch(root, runtime, 1, 1);
    snprintf(want, sizeof want, "%s/data/sys\n%s/data/sys\n", root, root);
    ok(reply_body("dirout", body, sizeof body, path, sizeof path) && strcmp(body, want) == 0,
       "V-052 function-sandbox: --dir and the working folder are the data folder of the service");
    mq_close(b);

    /* V-053 time-limit, V-054 return-after-stop. try_limit=0: one run. */
    module("slow", "loop", "loop\n");
    b = function_box("mq://local/slow/loop/0", NOLIMIT "time_limit=1\ntry_limit=0\n");
    call(b, "", NULL, NULL, 0);
    t0 = now_s();
    mq_dispatch(root, runtime, 1, 1);
    took = now_s() - t0;
    printf("# the dispatch took %.2f s\n", took);
    ok(took >= 1.0 && took <= 2.0, "V-053 time-limit: the function is stopped in 1 s to 2 s");
    {
        char name[512];
        ok(only_in(root, "slow.loop.0", "dead", name, sizeof name) && strstr(name, ",T=1") != NULL,
           "V-054 return-after-stop: a try count of 1 on the message");
    }
    mq_close(b);

    breaker_tests();

    ok(mq_dispatch(root, "/no/such/runtime", 1, 1) == MQ_ERR, "dispatch: a missing runtime is an error");

    {
        struct sigaction now;
        sigaction(SIGTERM, NULL, &now);
        ok(now.sa_handler == SIG_DFL, "dispatch: the handler of SIGTERM is the caller's again after mq_dispatch");
    }

    /* A worker that crashed left its message in cur/: after the lease,
     * the dispatcher runs it again, with one more try (REQ-023, REQ-080). */
    {
        struct timespec t[2];
        char name[512];
        b = function_box("mq://local/notes/add/2", NOLIMIT "lease=300\n");
        call(b, "7\n8\n", "mq://local/crashout", NULL, 0);
        mq_take(b, path, sizeof path);          /* the worker that crashes */
        clock_gettime(CLOCK_REALTIME, &t[0]);
        t[0].tv_sec -= 301;
        t[1] = t[0];
        utimensat(AT_FDCWD, path, t, 0);
        mq_dispatch(root, runtime, 1, 1);
        ok(reply_body("crashout", body, sizeof body, path, sizeof path) && strcmp(body, "15\n") == 0,
           "dispatch: a message in cur after a crash is run again when its lease ends");
        ok(only_in(root, "notes.add.2", "cur", name, sizeof name) == 0 && count_in(root, "notes.add.2", "cur") == 0,
           "dispatch: nothing stays in cur after the run");
        mq_close(b);
    }

    daemon_mode();
    real_runtime();

    remove_tree(root);
    free(root);
    return tap_done();
}
