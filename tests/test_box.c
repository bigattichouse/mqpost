/* The mailbox core: sending, receiving, leases, limits, and files.
 * V-001 V-002 V-003 V-010 V-011 V-012 V-013 V-020 V-021 V-022 V-023 V-024
 * V-025 V-060 V-080 V-081 V-087 V-088 V-089 V-090 V-091 V-092 V-095. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include "tap.h"
#include "mqpost.h"
#include "internal.h"

static char *root;

static mq_box *open_box(const char *name)
{
    mq_box *b = NULL;
    int rc = mq_open(root, name, 0, &b);

    if (rc != MQ_OK) {
        printf("# mq_open %s: %d (%s)\n", name, rc, strerror(errno));
        exit(2);
    }
    return b;
}

static int send_text(mq_box *b, const char *text)
{
    return mq_send(b, NULL, text, strlen(text), NULL, 0);
}

/* The body of a message file, into out. */
static void body_of(const char *path, char *out, size_t len)
{
    char *body;
    size_t n;

    out[0] = '\0';
    if (mq_body(path, &body, &n) == MQ_OK) {
        snprintf(out, len, "%.*s", (int)n, body);
        free(body);
    }
}

/* Make a mailbox, and then write its box.conf. */
static void make_box(const char *name, const char *conf)
{
    char p[4096];

    mq_close(open_box(name));
    snprintf(p, sizeof p, "%s/%s/box.conf", root, name);
    write_text(p, conf);
}

/* Set the mtime of a file to now - ago seconds. */
static void age_file(const char *path, long ago)
{
    struct timespec t[2];

    clock_gettime(CLOCK_REALTIME, &t[0]);
    t[0].tv_sec -= ago;
    t[1] = t[0];
    if (utimensat(AT_FDCWD, path, t, 0) != 0)
        perror(path);
}

static void test_create(void)
{
    static const char *const folders[] = { "tmp", "new", "cur", "done" };
    mq_box *b;
    char p[4096];
    struct stat st;
    int i, all = 1, modes = 1;

    umask(022);
    b = open_box("notes");
    send_text(b, "hello\n");
    mq_close(b);
    for (i = 0; i < 4; i++) {
        snprintf(p, sizeof p, "%s/notes/%s", root, folders[i]);
        if (stat(p, &st) != 0 || !S_ISDIR(st.st_mode))
            all = 0;
        else if ((st.st_mode & 07777) != 0700)
            modes = 0;
    }
    ok(all && count_in(root, "notes", "new") == 1,
       "V-001 create-on-send: tmp, new, cur, done, and one message in new");
    snprintf(p, sizeof p, "%s/notes/dead", root);
    if (stat(p, &st) != 0 || (st.st_mode & 07777) != 0700)
        modes = 0;
    snprintf(p, sizeof p, "%s/notes", root);
    if (stat(p, &st) != 0 || (st.st_mode & 07777) != 0700)
        modes = 0;
    ok(modes, "V-002 folder-mode: the mode 0700 on the mailbox and each folder");
}

static void test_ephemeral(void)
{
    char *tmp = new_root(), p[4096], *old = getenv("TMPDIR");
    char saved[4096];
    mq_box *b;
    struct stat st;
    int rc;

    snprintf(saved, sizeof saved, "%s", old ? old : "");
    setenv("TMPDIR", tmp, 1);
    rc = mq_open(NULL, "scratch", MQ_EPHEMERAL, &b);
    if (rc == MQ_OK) {
        send_text(b, "x\n");
        mq_close(b);
    }
    snprintf(p, sizeof p, "%s/mqpost-%ld/scratch/new", tmp, (long)geteuid());
    ok(rc == MQ_OK && stat(p, &st) == 0 && count_in(root, "scratch", "new") == -1,
       "V-003 ephemeral-place: the mailbox is in TMPDIR, not in the root");

    /* V-092: the root of the ephemeral mailboxes with the mode 0777. (The
     * case of another owner needs a second user: not tested here.) */
    snprintf(p, sizeof p, "%s/mqpost-%ld", tmp, (long)geteuid());
    remove_tree(p);
    mkdir(p, 0777);
    chmod(p, 0777);
    rc = mq_open(NULL, "scratch", MQ_EPHEMERAL, &b);
    ok(rc == MQ_EUNSAFE, "V-092 ephemeral-owner: a root with the mode 0777 is refused (MQ_EUNSAFE)");
    if (rc == MQ_OK)
        mq_close(b);

    if (saved[0])
        setenv("TMPDIR", saved, 1);
    else
        unsetenv("TMPDIR");
    remove_tree(tmp);
    free(tmp);
}

/* V-010: a receiver lists new/ 10000 times while a sender sends 1000
 * messages; it reads each message the first time it sees it. The names
 * of one sender increase, so "first time" is "after the newest seen". */
static void test_atomic(void)
{
    char dir[4096], newest[256] = "", p[4400];
    pid_t pid;
    int lists, reads = 0, bad = 0, status, go[2];
    char c;

    make_box("atomic", "durable=no\n");
    if (pipe(go) != 0)
        exit(2);
    pid = fork();
    if (pid == 0) {
        mq_box *b = open_box("atomic");
        char body[2048];
        int i;
        if (write(go[1], "g", 1) != 1)
            _exit(1);
        memset(body, 'b', sizeof body - 5);
        memcpy(body + sizeof body - 5, "END\n", 5);
        for (i = 0; i < 1000; i++)
            mq_send(b, NULL, body, sizeof body - 1, NULL, 0);
        mq_close(b);
        _exit(0);
    }
    if (read(go[0], &c, 1) != 1)
        exit(2);
    snprintf(dir, sizeof dir, "%s/atomic/new", root);
    for (lists = 0; lists < 10000; lists++) {
        DIR *d = opendir(dir);
        struct dirent *e;
        char best[256] = "";
        if (d == NULL)
            continue;
        while ((e = readdir(d)) != NULL) {
            char *body;
            size_t n;
            if (e->d_name[0] == '.' || strcmp(e->d_name, newest) <= 0)
                continue;
            snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            reads++;
            if (mq_body(p, &body, &n) != MQ_OK) {
                bad++;
                continue;
            }
            if (n != 2047 || memcmp(body + n - 4, "END\n", 4) != 0)
                bad++;
            free(body);
            if (strcmp(e->d_name, best) > 0)
                snprintf(best, sizeof best, "%s", e->d_name);
        }
        closedir(d);
        if (best[0])
            snprintf(newest, sizeof newest, "%s", best);
    }
    waitpid(pid, &status, 0);
    printf("# V-010: %d reads during 10000 lists\n", reads);
    close(go[0]);
    close(go[1]);
    ok(bad == 0 && reads > 0, "V-010 atomic-send: each message that the receiver reads is complete");
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void test_unique(void)
{
    char dir[4096], p[4400], id[256];
    char **ids;
    DIR *d;
    struct dirent *e;
    int i, n = 0, dup = 0, status, failed = 0;

    make_box("unique", "durable=no\n");
    for (i = 0; i < 8; i++) {
        if (fork() == 0) {
            mq_box *b = open_box("unique");
            int k, f = 0;
            for (k = 0; k < 10000; k++)
                if (send_text(b, "u\n") != MQ_OK)
                    f = 1;
            mq_close(b);
            _exit(f);
        }
    }
    for (i = 0; i < 8; i++) {
        wait(&status);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
            failed = 1;
    }
    ids = calloc(90000, sizeof *ids);
    snprintf(dir, sizeof dir, "%s/unique/new", root);
    d = opendir(dir);
    while (d && (e = readdir(d)) != NULL && n < 90000) {
        if (e->d_name[0] == '.')
            continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (mq_header(p, "Message-ID", id, sizeof id) == MQ_OK)
            ids[n++] = strdup(id);
    }
    if (d)
        closedir(d);
    qsort(ids, (size_t)n, sizeof *ids, cmp_str);
    for (i = 1; i < n; i++)
        if (strcmp(ids[i - 1], ids[i]) == 0)
            dup++;
    ok(!failed && n == 80000 && dup == 0,
       "V-011 unique-id: 8 senders x 10000 messages give 80000 different Message-IDs (%d, %d repeats)",
       n, dup);
    for (i = 0; i < n; i++)
        free(ids[i]);
    free(ids);
}

static void test_order(void)
{
    mq_box *b;
    char path[4096], body[64], want[16];
    struct timespec t0, t1;
    int i, in_order = 1;

    make_box("order", "durable=no\n");
    b = open_box("order");
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (i = 1; i <= 1000; i++) {
        snprintf(want, sizeof want, "%d\n", i);
        send_text(b, want);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    for (i = 1; i <= 1000; i++) {
        snprintf(want, sizeof want, "%d\n", i);
        if (mq_take(b, path, sizeof path) != MQ_OK) {
            in_order = 0;
            break;
        }
        body_of(path, body, sizeof body);
        if (strcmp(body, want) != 0)
            in_order = 0;
        mq_finish(b, path);
    }
    mq_close(b);
    ok((t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9 <= 1.0,
       "V-012 send-order: 1000 sends in 1 s or less");
    ok(in_order, "V-012 send-order: the bodies 1 to 1000 in that order");
}

static void test_size_limit(void)
{
    mq_box *b;
    char *big = malloc(65537);
    int rc;

    make_box("small", "size_limit=65536\n");
    b = open_box("small");
    memset(big, 'x', 65537);
    rc = mq_send(b, NULL, big, 65537, NULL, 0);
    ok(rc == MQ_EREFUSED && count_in(root, "small", "new") == 0 && count_in(root, "small", "tmp") == 0,
       "V-013 size-limit: a message of 65537 bytes is refused, and nothing is in new");
    mq_close(b);
    free(big);
}

static void test_take(void)
{
    mq_box *b;
    char path[4096], body[64];
    int rc;

    make_box("take", "backoff=0\n");           /* the try count, not the time */
    b = open_box("take");
    send_text(b, "first\n");
    send_text(b, "second\n");
    send_text(b, "third\n");
    rc = mq_take(b, path, sizeof path);
    body_of(path, body, sizeof body);
    ok(rc == MQ_OK && strcmp(body, "first\n") == 0, "V-020 take-oldest: the first message that the sender sent");

    rc = mq_finish(b, path);
    ok(rc == MQ_OK && count_in(root, "take", "done") == 1 && count_in(root, "take", "cur") == 0,
       "V-022 finish: the message is in done, and cur is empty");

    rc = mq_take(b, path, sizeof path);
    rc = rc == MQ_OK ? mq_return(b, path) : rc;
    ok(rc == MQ_OK && count_in(root, "take", "new") == 2, "V-024 try-count: the returned message is in new again");
    rc = mq_take(b, path, sizeof path);
    body_of(path, body, sizeof body);
    ok(rc == MQ_OK && mq__tries(path) == 1 && strcmp(body, "second\n") == 0,
       "V-024 try-count: a try count of 1 after one return, and the message keeps its place");
    mq_finish(b, path);
    mq_take(b, path, sizeof path);
    mq_finish(b, path);
    ok(mq_take(b, path, sizeof path) == MQ_EMPTY, "take: MQ_EMPTY from an empty mailbox");
    mq_close(b);
}

static void test_dead(void)
{
    mq_box *b;
    char path[4096], name[256];
    int i;

    make_box("pill", "try_limit=3\nbackoff=0\n");
    b = open_box("pill");
    send_text(b, "pill\n");
    for (i = 0; i < 4; i++) {
        if (mq_take(b, path, sizeof path) != MQ_OK)
            break;
        mq_return(b, path);
    }
    ok(i == 4 && only_in(root, "pill", "dead", name, sizeof name) && mq__tries(name) == 4 &&
       count_in(root, "pill", "new") == 0,
       "V-025 dead-letter: after 4 returns with a try limit of 3, the message is in dead");
    mq_close(b);
}

static void test_one_taker(void)
{
    char p[4096], line[512];
    char **names;
    mq_box *b;
    int i, n = 0, dup = 0, status;

    make_box("many", "durable=no\n");
    b = open_box("many");
    for (i = 0; i < 10000; i++)
        send_text(b, "m\n");
    mq_close(b);
    for (i = 0; i < 8; i++) {
        if (fork() == 0) {
            FILE *f;
            char path[4096];
            snprintf(p, sizeof p, "%s/taken.%d", root, i);
            f = fopen(p, "w");
            b = open_box("many");
            while (mq_take(b, path, sizeof path) == MQ_OK) {
                fprintf(f, "%s\n", strrchr(path, '/') + 1);
                mq_finish(b, path);
            }
            mq_close(b);
            fclose(f);
            _exit(0);
        }
    }
    for (i = 0; i < 8; i++)
        wait(&status);
    names = calloc(20000, sizeof *names);
    for (i = 0; i < 8; i++) {
        FILE *f;
        snprintf(p, sizeof p, "%s/taken.%d", root, i);
        f = fopen(p, "r");
        while (f && n < 20000 && fgets(line, sizeof line, f))
            names[n++] = strdup(line);
        if (f)
            fclose(f);
    }
    qsort(names, (size_t)n, sizeof *names, cmp_str);
    for (i = 1; i < n; i++)
        if (strcmp(names[i - 1], names[i]) == 0)
            dup++;
    ok(n == 10000 && dup == 0 && count_in(root, "many", "done") == 10000,
       "V-021 one-taker: 8 receivers take 10000 messages, each exactly one time (%d, %d repeats)",
       n, dup);
    for (i = 0; i < n; i++)
        free(names[i]);
    free(names);
}

static void test_lease(void)
{
    mq_box *a, *b;
    char path[4096], path2[4096], body[64];
    int rc;

    make_box("lease", "lease=300\n");
    a = open_box("lease");
    send_text(a, "held\n");
    mq_take(a, path, sizeof path);
    age_file(path, 1);
    b = open_box("lease");
    rc = mq_take(b, path2, sizeof path2);
    ok(rc == MQ_EMPTY, "V-095 lease-held: no message for a second receiver while the lease holds");

    age_file(path, 301);
    send_text(a, "waiting\n");
    rc = mq_take(b, path2, sizeof path2);
    body_of(path2, body, sizeof body);
    ok(rc == MQ_OK && strcmp(body, "held\n") == 0,
       "V-023 crash-recovery: the message from cur, after its lease ended");
    ok(rc == MQ_OK && mq__tries(path2) == 1,
       "V-080 crash-counts-a-try: a try count of 1 after the take from cur");
    ok(mq_finish(a, path) == MQ_ERR,
       "lease: the first receiver can not finish a message that it lost");
    ok(mq_take(a, path, sizeof path) == MQ_OK && (body_of(path, body, sizeof body), 1) &&
       strcmp(body, "waiting\n") == 0, "lease: a re-taken message in cur is not given again");
    mq_close(a);
    mq_close(b);

    /* A poison pill that crashes its receiver each time ends in dead. */
    make_box("crash", "lease=300\ntry_limit=2\n");
    a = open_box("crash");
    send_text(a, "pill\n");
    for (rc = 0; rc < 5; rc++) {
        if (mq_take(a, path, sizeof path) != MQ_OK)
            break;
        age_file(path, 301);        /* the receiver "crashed" */
    }
    ok(rc == 3 && count_in(root, "crash", "dead") == 1 && count_in(root, "crash", "cur") == 0,
       "V-080 crash-counts-a-try: crashes count as tries, and the message goes to dead");
    mq_close(a);
}

static void test_tmp_cleanup(void)
{
    char p[4096];
    mq_box *b;
    struct stat st;
    int old_gone, young_kept;

    mq_close(open_box("clean"));
    snprintf(p, sizeof p, "%s/clean/tmp/old", root);
    write_text(p, "x");
    age_file(p, 37 * 3600);
    snprintf(p, sizeof p, "%s/clean/tmp/young", root);
    write_text(p, "x");
    age_file(p, 3600);
    b = open_box("clean");
    snprintf(p, sizeof p, "%s/clean/tmp/old", root);
    old_gone = stat(p, &st) != 0;
    snprintf(p, sizeof p, "%s/clean/tmp/young", root);
    young_kept = stat(p, &st) == 0;
    ok(old_gone && young_kept, "V-081 tmp-cleanup: the 37 h file is removed, the 1 h file stays");
    mq_close(b);
}

static void test_injection(void)
{
    mq_box *b = open_box("inject");
    mq_headers h;
    int rc;

    memset(&h, 0, sizeof h);
    h.type = "notes.add\nFrom: mq://evil/x";
    rc = mq_send(b, &h, "x\n", 2, NULL, 0);
    ok(rc == MQ_EREFUSED && count_in(root, "inject", "new") == 0,
       "V-087 header-injection: a Type value with a line feed gives MQ_EREFUSED");
    h.type = "a\rb";
    ok(mq_send(b, &h, "x\n", 2, NULL, 0) == MQ_EREFUSED,
       "V-087 header-injection: a carriage return is refused too");
    mq_close(b);
}

/* V-088: a write that fails part of the way. A file system with 4 KiB of
 * free space needs root to make; RLIMIT_FSIZE gives the same short write
 * (EFBIG in place of ENOSPC) on the same code path. */
static void test_disk_full(void)
{
    pid_t pid;
    int status;

    make_box("full", "size_limit=1000000\n");
    pid = fork();
    if (pid == 0) {
        struct rlimit rl;
        mq_box *b = open_box("full");
        char *big = malloc(65536);
        int rc;
        memset(big, 'x', 65536);
        signal(SIGXFSZ, SIG_IGN);
        rl.rlim_cur = rl.rlim_max = 4096;
        setrlimit(RLIMIT_FSIZE, &rl);
        rc = mq_send(b, NULL, big, 65536, NULL, 0);
        _exit(rc == MQ_ERR ? 0 : 1);
    }
    waitpid(pid, &status, 0);
    ok(WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
       count_in(root, "full", "tmp") == 0 && count_in(root, "full", "new") == 0,
       "V-088 disk-full: a short write gives MQ_ERR, and nothing stays in tmp or new");
}

static void test_message_limit(void)
{
    mq_box *b;
    int i, all = 1;

    make_box("limit", "message_limit=100\ndurable=no\n");
    b = open_box("limit");
    for (i = 0; i < 100; i++)
        if (send_text(b, "x\n") != MQ_OK)
            all = 0;
    ok(all && send_text(b, "one more\n") == MQ_EBUSY && count_in(root, "limit", "new") == 100,
       "V-089 message-limit: the 101st message is refused as busy (MQ_EBUSY)");
    mq_close(b);

    /* V-130 busy, V-132 byte-limit, V-131 disk-reserve */
    make_box("busy1", "message_limit=1\ndurable=no\n");
    b = open_box("busy1");
    send_text(b, "first\n");
    ok(send_text(b, "second\n") == MQ_EBUSY, "V-130 busy: a full mailbox gives MQ_EBUSY");
    mq_close(b);
    make_box("bytes", "byte_limit=1000\ndurable=no\n");
    b = open_box("bytes");
    {
        char big[1000];
        int rc1, rc2;
        size_t hdr;
        /* A message is its headers and body; make the first one 900 bytes. */
        mq_send(b, NULL, "", 0, NULL, 0);
        hdr = 0;
        {
            char p2[4096], name[256];
            struct stat st;
            only_in(root, "bytes", "new", name, sizeof name);
            snprintf(p2, sizeof p2, "%s/bytes/new/%s", root, name);
            stat(p2, &st);
            hdr = (size_t)st.st_size;
            unlink(p2);
        }
        memset(big, 'x', sizeof big);
        rc1 = mq_send(b, NULL, big, 900 - hdr, NULL, 0);
        rc2 = mq_send(b, NULL, big, 200 - hdr, NULL, 0);
        ok(rc1 == MQ_OK && rc2 == MQ_EBUSY,
           "V-132 byte-limit: 900 bytes in new, a limit of 1000, and a message of 200 bytes gives MQ_EBUSY");
    }
    mq_close(b);
    make_box("reserved", "reserve=100\ndurable=no\n");
    b = open_box("reserved");
    ok(send_text(b, "x\n") == MQ_EBUSY && count_in(root, "reserved", "tmp") == 0,
       "V-131 disk-reserve: a reserve of 100 %% gives MQ_EBUSY, and nothing in tmp");
    mq_close(b);
}

static struct timespec fake_now;
static int fake_clock(struct timespec *ts)
{
    *ts = fake_now;
    return 0;
}

static void test_clock_step(void)
{
    mq_box *b;
    char path[4096], body[64];
    int first, second;

    /* In one process: the clock goes back 60 s between two sends. */
    make_box("clock", "durable=no\n");
    b = open_box("clock");
    clock_gettime(CLOCK_REALTIME, &fake_now);
    fake_now.tv_sec += 3600;            /* after each name of the other tests */
    mq__clock = fake_clock;
    send_text(b, "first\n");
    fake_now.tv_sec -= 60;
    send_text(b, "second\n");
    mq_take(b, path, sizeof path);
    body_of(path, body, sizeof body);
    first = strcmp(body, "first\n") == 0;
    mq_finish(b, path);
    mq_take(b, path, sizeof path);
    body_of(path, body, sizeof body);
    second = strcmp(body, "second\n") == 0;
    mq_finish(b, path);
    mq_close(b);
    ok(first && second, "V-090 clock-step: the first message before the second, in one process");

    /* After a restart: a message is in new with a name 60 s after the
     * clock. A new handle sends after it. */
    mq__clock = fake_clock;
    fake_now.tv_sec += 7200;
    b = open_box("clock");
    send_text(b, "before the restart\n");
    mq_close(b);
    fake_now.tv_sec -= 60;
    b = open_box("clock");              /* the open reads the newest name */
    send_text(b, "after the restart\n");
    mq_take(b, path, sizeof path);
    body_of(path, body, sizeof body);
    first = strcmp(body, "before the restart\n") == 0;
    mq_finish(b, path);
    mq_take(b, path, sizeof path);
    body_of(path, body, sizeof body);
    second = strcmp(body, "after the restart\n") == 0;
    mq_finish(b, path);
    mq_close(b);
    ok(first && second, "V-090 clock-step: the order stays when the clock goes back across a new open");
}

static int real_clock(struct timespec *ts)
{
    return clock_gettime(CLOCK_REALTIME, ts);
}

/* Crashes at random: 8 receivers take 2000 messages; on 10% of takes a
 * receiver drops its message, as a crash does, so it stays in cur/ until
 * its lease (1 s) ends. Each message must end in done/ one time. */
static void test_chaos(void)
{
    char p[4096], body[64];
    mq_box *b;
    int i, status, dropped = 0, n = 0, bad = 0;
    static char seen[2001];
    DIR *d;
    struct dirent *e;

    make_box("chaos", "lease=1\ntry_limit=100\ndurable=no\n");
    b = open_box("chaos");
    for (i = 1; i <= 2000; i++) {
        snprintf(body, sizeof body, "%d\n", i);
        send_text(b, body);
    }
    mq_close(b);
    for (i = 0; i < 8; i++) {
        if (fork() == 0) {
            unsigned long r = 2463534242UL + (unsigned long)i * 7919;
            char path[4096];
            int drops = 0;
            b = open_box("chaos");
            for (;;) {
                int rc = mq_take(b, path, sizeof path);
                if (rc == MQ_EMPTY) {
                    struct timespec ts = { 0, 100000000L };
                    if (mq_count(b) == 0)
                        break;
                    nanosleep(&ts, NULL);       /* the dropped ones wait for their lease */
                    continue;
                }
                if (rc != MQ_OK)
                    _exit(100);
                r ^= r << 13; r ^= r >> 17; r ^= r << 5; r &= 0xffffffffUL;
                if (r % 10 == 0) {
                    drops++;                    /* "crash": no finish, no return */
                    continue;
                }
                mq_finish(b, path);
            }
            mq_close(b);
            _exit(drops > 99 ? 99 : drops);
        }
    }
    for (i = 0; i < 8; i++) {
        wait(&status);
        if (WIFEXITED(status) && WEXITSTATUS(status) < 100)
            dropped += WEXITSTATUS(status);
        else
            bad++;
    }
    snprintf(p, sizeof p, "%s/chaos/done", root);
    d = opendir(p);
    while (d && (e = readdir(d)) != NULL) {
        char path[4400];
        long v;
        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof path, "%s/%s", p, e->d_name);
        body_of(path, body, sizeof body);
        v = strtol(body, NULL, 10);
        if (v < 1 || v > 2000 || seen[v]++)
            bad++;
        n++;
    }
    if (d)
        closedir(d);
    printf("# chaos: %d drops; %d in done\n", dropped, n);
    ok(bad == 0 && n == 2000 && dropped > 0 && count_in(root, "chaos", "new") == 0 &&
       count_in(root, "chaos", "cur") == 0 && count_in(root, "chaos", "dead") == 0,
       "crashes: with crashes at random, each of 2000 messages is in done one time");
}

/* V-120 to V-123, with a clock of the test. */
static void test_backoff(void)
{
    mq_box *b;
    char path[4096], body[64], name[256], p[4400];
    struct stat st;
    struct timespec t0;
    double waits[4];
    int i, rc;

    clock_gettime(CLOCK_REALTIME, &fake_now);
    fake_now.tv_sec += 20000;
    mq__clock = fake_clock;

    /* V-120: a backoff of 1 s. */
    make_box("retry", "backoff=1\nbackoff_limit=4\ntry_limit=10\ndurable=no\n");
    b = open_box("retry");
    send_text(b, "again\n");
    mq_take(b, path, sizeof path);
    mq_return(b, path);
    t0 = fake_now;
    fake_now.tv_nsec += 500000000L;
    if (fake_now.tv_nsec >= 1000000000L) {
        fake_now.tv_sec++;
        fake_now.tv_nsec -= 1000000000L;
    }
    ok(mq_take(b, path, sizeof path) == MQ_EMPTY, "V-120 backoff: no message 0.5 s after the return");
    fake_now = t0;
    fake_now.tv_sec += 2;
    rc = mq_take(b, path, sizeof path);
    ok(rc == MQ_OK, "V-120 backoff: the message 2 s after the return");

    /* V-121: the backoffs of 4 returns, from the mtimes. */
    for (i = 0; i < 4; i++) {
        if (i > 0) {
            fake_now.tv_sec += 10;
            mq_take(b, path, sizeof path);
        }
        t0 = fake_now;
        mq_return(b, path);
        only_in(root, "retry", "new", name, sizeof name);
        snprintf(p, sizeof p, "%s/retry/new/%s", root, name);
        stat(p, &st);
        waits[i] = (double)(st.st_mtim.tv_sec - t0.tv_sec) + (st.st_mtim.tv_nsec - t0.tv_nsec) / 1e9;
    }
    printf("# backoffs: %.3f %.3f %.3f %.3f s (tries 2 to 5)\n", waits[0], waits[1], waits[2], waits[3]);
    /* The first return was the try count 1 (V-120); these are 2 to 5. */
    ok(waits[0] >= 2.0 && waits[0] <= 2.5 && waits[1] >= 4.0 && waits[1] <= 5.0,
       "V-121 backoff-growth: two times longer for each try");
    ok(waits[2] >= 4.0 && waits[2] <= 5.0 && waits[3] >= 4.0 && waits[3] <= 5.0,
       "V-121 backoff-growth: no more than the backoff limit of 4 s, plus 25 %%");
    mq_close(b);
    {
        /* The first backoff alone: 1 s to 1.25 s. */
        make_box("first", "backoff=1\ndurable=no\n");
        b = open_box("first");
        send_text(b, "x\n");
        mq_take(b, path, sizeof path);
        t0 = fake_now;
        mq_return(b, path);
        only_in(root, "first", "new", name, sizeof name);
        snprintf(p, sizeof p, "%s/first/new/%s", root, name);
        stat(p, &st);
        waits[0] = (double)(st.st_mtim.tv_sec - t0.tv_sec) + (st.st_mtim.tv_nsec - t0.tv_nsec) / 1e9;
        ok(waits[0] >= 1.0 && waits[0] <= 1.25, "V-121 backoff-growth: 1 s to 1.25 s after the first return (%.3f s)",
           waits[0]);
        mq_close(b);
    }

    /* V-122 and V-123: two messages; the first waits. */
    make_box("strict", "backoff=60\ndurable=no\n");
    make_box("skip", "backoff=60\norder=skip\ndurable=no\n");
    b = open_box("strict");
    send_text(b, "one\n");
    send_text(b, "two\n");
    mq_take(b, path, sizeof path);
    mq_return(b, path);
    ok(mq_take(b, path, sizeof path) == MQ_EMPTY, "V-122 order-strict: no message while the first one waits");
    fake_now.tv_sec += 100;
    rc = mq_take(b, path, sizeof path);
    body_of(path, body, sizeof body);
    ok(rc == MQ_OK && strcmp(body, "one\n") == 0, "V-122 order-strict: after its backoff, the first message first");
    mq_close(b);
    b = open_box("skip");
    send_text(b, "one\n");
    send_text(b, "two\n");
    mq_take(b, path, sizeof path);
    mq_return(b, path);
    rc = mq_take(b, path, sizeof path);
    body_of(path, body, sizeof body);
    ok(rc == MQ_OK && strcmp(body, "two\n") == 0, "V-123 order-skip: the second message while the first one waits");
    mq_finish(b, path);
    {
        long wait;
        int ready = mq__ready(b, &wait);
        ok(ready == 0 && wait > 59000 && wait <= 75001,
           "backoff: mq_watch knows when the waiting message is ready (%ld ms)", wait);
    }
    mq_close(b);
    mq__clock = real_clock;
}

static void test_existing(void)
{
    char p[4096];
    struct stat st;
    mq_box *b;
    int rc;

    rc = mq_open(root, "absent", MQ_EXISTING, &b);
    snprintf(p, sizeof p, "%s/absent", root);
    ok(rc == MQ_ERR && errno == ENOENT && stat(p, &st) != 0,
       "MQ_EXISTING: no mailbox is made, and ENOENT");
    mq_close(open_box("present"));
    rc = mq_open(root, "present", MQ_EXISTING, &b);
    ok(rc == MQ_OK, "MQ_EXISTING: a mailbox that is there opens");
    if (rc == MQ_OK)
        mq_close(b);
}

static void test_symlink(void)
{
    char p[4096], q[4096];
    mq_box *b;
    int rc;

    mq_close(open_box("linked"));
    snprintf(p, sizeof p, "%s/linked/new", root);
    snprintf(q, sizeof q, "%s/elsewhere", root);
    mkdir(q, 0700);
    rmdir(p);
    if (symlink(q, p) != 0)
        perror("symlink");
    rc = mq_open(root, "linked", 0, &b);
    ok(rc == MQ_EUNSAFE, "V-060 no-symlinks: a mailbox whose folder new is a link is refused");
    if (rc == MQ_OK)
        mq_close(b);

    snprintf(p, sizeof p, "%s/boxlink", root);
    snprintf(q, sizeof q, "%s/notes", root);
    if (symlink(q, p) != 0)
        perror("symlink");
    rc = mq_open(root, "boxlink", 0, &b);
    ok(rc == MQ_EUNSAFE, "V-060 no-symlinks: a mailbox that is a link is refused");
    if (rc == MQ_OK)
        mq_close(b);
}

/* V-091: a process swaps the folder new for a link 10000 times while a
 * sender sends 10000 messages. No message may reach the outside. */
static void test_race(void)
{
    char newp[4096], real[4096], outside[4096];
    pid_t swapper;
    int i, sent = 0, status;

    make_box("race", "durable=no\n");
    snprintf(newp, sizeof newp, "%s/race/new", root);
    snprintf(real, sizeof real, "%s/race/new.real", root);
    snprintf(outside, sizeof outside, "%s/outside", root);
    mkdir(outside, 0700);

    swapper = fork();
    if (swapper == 0) {
        for (i = 0; i < 10000; i++) {
            if (rename(newp, real) != 0)
                continue;
            if (symlink(outside, newp) == 0)
                unlink(newp);
            rename(real, newp);
        }
        _exit(0);
    }
    for (i = 0; i < 10000; i++) {
        mq_box *b;
        if (mq_open(root, "race", 0, &b) == MQ_OK) {
            if (send_text(b, "r\n") == MQ_OK)
                sent++;
            mq_close(b);
        }
    }
    waitpid(swapper, &status, 0);
    printf("# V-091: %d of 10000 sends went through during the swaps\n", sent);
    ok(count_in(root, "outside", ".") == 0,
       "V-091 no-race: no message outside the mailbox");
}

int main(void)
{
    root = new_root();
    test_create();
    test_ephemeral();
    test_atomic();
    test_unique();
    test_order();
    test_size_limit();
    test_take();
    test_dead();
    test_one_taker();
    test_lease();
    test_tmp_cleanup();
    test_injection();
    test_disk_full();
    test_message_limit();
    test_clock_step();
    mq__clock = real_clock;
    test_chaos();
    test_backoff();
    test_existing();
    test_symlink();
    test_race();
    remove_tree(root);
    free(root);
    return tap_done();
}
