/* The dispatcher, with a stand-in runtime (tests/fake-runtime):
 * V-050 V-051 V-053 V-054, supervision, and no environment. V-052 and
 * V-093 need a real WASI runtime and module: they SKIP without iwasm. */
#include <errno.h>
#include <limits.h>
#include <time.h>
#include "tap.h"
#include "mqmail.h"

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

static double now_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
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
    b = function_box("mq://local/notes/add/2", NULL);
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
    b = function_box("mq://local/t/args/2", NULL);
    call(b, "a b\n\n", "mq://local/argv", NULL, 0);
    mq_dispatch(root, runtime, 1, 1);
    ok(reply_body("argv", body, sizeof body, path, sizeof path) && strcmp(body, "[a b]\n[]\n") == 0,
       "V-050 run-function: each line of the body is one argument");
    mq_close(b);

    /* REQ-052, for the part that the dispatcher does: no environment, and
     * the data folder of the service as the one directory. */
    module("sys", "env", "env\n");
    b = function_box("mq://local/sys/env/0", NULL);
    setenv("MQMAIL_SECRET", "x", 1);
    call(b, "", "mq://local/envout", NULL, 0);
    mq_dispatch(root, runtime, 1, 1);
    ok(reply_body("envout", body, sizeof body, path, sizeof path) && strstr(body, "MQMAIL_SECRET") == NULL &&
       strstr(body, "PATH") == NULL && strstr(body, "HOME") == NULL,
       "V-052 function-sandbox: the function gets no environment");
    mq_close(b);
    module("sys", "dir", "dir\n");
    b = function_box("mq://local/sys/dir/0", NULL);
    call(b, "", "mq://local/dirout", NULL, 0);
    mq_dispatch(root, runtime, 1, 1);
    snprintf(want, sizeof want, "%s/data/sys\n%s/data/sys\n", root, root);
    ok(reply_body("dirout", body, sizeof body, path, sizeof path) && strcmp(body, want) == 0,
       "V-052 function-sandbox: --dir and the working folder are the data folder of the service");
    mq_close(b);

    /* V-053 time-limit, V-054 return-after-stop. try_limit=0: one run. */
    module("slow", "loop", "loop\n");
    b = function_box("mq://local/slow/loop/0", "time_limit=1\ntry_limit=0\n");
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

    /* Supervision: 3 failures in 60 s pause the function. */
    module("bad", "fail", "fail\n");
    b = function_box("mq://local/bad/fail/0", "try_limit=10\n");
    call(b, "", NULL, NULL, 0);
    t0 = now_s();
    mq_dispatch(root, runtime, 1, 1);
    ok(now_s() - t0 < 10 && count_in(root, "bad.fail.0", "new") == 1 &&
       reply_body("mqmail", body, sizeof body, path, sizeof path) &&
       strstr(body, "mq://local/bad/fail/0") != NULL &&
       mq_header(path, "Type", v, sizeof v) == MQ_OK && strcmp(v, "mqmail.paused") == 0,
       "supervision: 3 failures in 60 s pause the function, with a message to the mailbox mqmail");
    {
        char name[512];
        ok(only_in(root, "bad.fail.0", "new", name, sizeof name) && strstr(name, ",T=3") != NULL,
           "supervision: each failure counts a try");
    }
    mq_close(b);

    ok(mq_dispatch(root, "/no/such/runtime", 1, 1) == MQ_ERR, "dispatch: a missing runtime is an error");

    skip("needs iwasm and a WASI module", "V-052 function-sandbox: an open outside the data folder is refused");
    skip("needs iwasm and a WASI module", "V-093 memory-limit: 2 GiB with a limit of 64 MiB fails");

    remove_tree(root);
    free(root);
    return tap_done();
}
