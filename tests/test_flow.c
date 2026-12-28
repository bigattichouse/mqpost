/* Functions' arity, stale messages, bounces, duplicates, and clean.
 * V-026 V-041 V-082 V-083, and the bounce of a dead letter. */
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include "tap.h"
#include "mqpost.h"
#include "internal.h"

static char *root;
static struct timespec fake_now;

static int fake_clock(struct timespec *ts)
{
    *ts = fake_now;
    return 0;
}

static int real_clock(struct timespec *ts)
{
    return clock_gettime(CLOCK_REALTIME, ts);
}

static mq_box *open_box(const char *name)
{
    mq_box *b = NULL;

    if (mq_open(root, name, 0, &b) != MQ_OK) {
        printf("# mq_open %s failed: %s\n", name, strerror(errno));
        exit(2);
    }
    return b;
}

static void make_box(const char *name, const char *conf)
{
    char p[4096];

    mq_close(open_box(name));
    snprintf(p, sizeof p, "%s/%s/box.conf", root, name);
    write_text(p, conf);
}

/* The path of the one message in ROOT/BOX/FOLDER, into out. */
static int one_message(const char *box, const char *folder, char *out, size_t len)
{
    char name[512];

    if (!only_in(root, box, folder, name, sizeof name))
        return 0;
    snprintf(out, len, "%s/%s/%s/%s", root, box, folder, name);
    return 1;
}

static int header_is(const char *path, const char *name, const char *want)
{
    char v[1024];

    return mq_header(path, name, v, sizeof v) == MQ_OK && strcmp(v, want) == 0;
}

static void test_arity(void)
{
    mq_box *b;
    char path[4096], id[256];
    int rc;

    rc = mq_open_address(root, "mq://local/notes/add/2", 0, &b);
    ok(rc == MQ_OK, "mq_open_address: the mailbox of notes/add/2");
    if (rc != MQ_OK)
        return;
    ok(mq_send(b, NULL, "1\n2\n3\n", 6, NULL, 0) == MQ_EREFUSED && count_in(root, "notes.add.2", "new") == 0,
       "V-041 arity-check: three arguments to notes/add/2 are refused");
    ok(mq_send(b, NULL, "1\n", 2, NULL, 0) == MQ_EREFUSED, "V-041 arity-check: one argument is refused");
    rc = mq_send(b, NULL, "2\n3\n", 4, id, sizeof id);
    ok(rc == MQ_OK && one_message("notes.add.2", "new", path, sizeof path) && header_is(path, "Args", "2"),
       "V-041 arity-check: two arguments are accepted, with Args: 2");
    ok(mq_deliver(b, "Args: 3\n\n1\n2\n3\n", 15, NULL, 0) == MQ_EREFUSED,
       "V-041 arity-check: a whole message with Args: 3 is refused");
    ok(mq_deliver(b, "Args: 2\n\n1\n2\n3\n", 15, NULL, 0) == MQ_EREFUSED,
       "V-041 arity-check: Args: 2 with three lines is refused");
    ok(mq_deliver(b, "\n1\n2\n", 5, NULL, 0) == MQ_EREFUSED,
       "V-041 arity-check: a whole message with no Args is refused");
    mq_close(b);

    rc = mq_open_address(root, "mq://elsewhere/notes", 0, &b);
    ok(rc == MQ_OK && mq_send(b, NULL, "x\n", 2, NULL, 0) == MQ_OK && count_in(root, "out.elsewhere", "new") == 1,
       "V-100 outbox: mq_open_address of another host opens its outbox");
    if (rc == MQ_OK)
        mq_close(b);
    ok(mq_open_address(root, "mq://local/out/f/1", 0, &b) == MQ_EREFUSED,
       "outbox: a function of the service out is refused (out.* are outboxes)");

    /* V-097: the same mailbox by its name. */
    b = open_box("notes.add.2");
    ok(mq_send(b, NULL, "1\n2\n3\n", 6, NULL, 0) == MQ_EREFUSED &&
       mq_deliver(b, "Args: 3\n\n1\n2\n3\n", 15, NULL, 0) == MQ_EREFUSED,
       "V-097 arity-by-name: three arguments to notes.add.2 by its name are refused");
    ok(mq_send(b, NULL, "4\n5\n", 4, NULL, 0) == MQ_OK, "V-097 arity-by-name: two arguments are accepted");
    mq_close(b);
    b = open_box("notes.v1.x");
    ok(mq_send(b, NULL, "1\n2\n3\n", 6, NULL, 0) == MQ_OK,
       "V-097 arity-by-name: a name whose last part is not a number is a plain mailbox");
    mq_close(b);

    /* V-096: reserved names. */
    ok(mq_open(root, "functions", 0, &b) == MQ_EREFUSED && mq_open(root, "data", 0, &b) == MQ_EREFUSED &&
       mq_open_address(root, "mq://local/data", 0, &b) == MQ_EREFUSED,
       "V-096 reserved-names: the mailboxes functions and data are refused");
}

static void test_expiry(void)
{
    mq_box *b;
    mq_headers h;
    char id[256], path[4096], bounce[4096];
    int rc;

    clock_gettime(CLOCK_REALTIME, &fake_now);
    fake_now.tv_sec += 86400;
    mq__clock = fake_clock;

    make_box("inbox", "durable=no\n");
    b = open_box("inbox");
    memset(&h, 0, sizeof h);
    h.from = "mq://local/sender";
    h.expires_in = 1;
    rc = mq_send(b, &h, "soon\n", 5, id, sizeof id);
    fake_now.tv_sec += 2;              /* 2 s go by with no receiver */
    rc = rc == MQ_OK ? mq_take(b, path, sizeof path) : rc;
    ok(rc == MQ_EMPTY && count_in(root, "inbox", "dead") == 1,
       "V-026 expiry-bounce: the old message is not given, and is in dead");
    ok(one_message("sender", "new", bounce, sizeof bounce) && header_is(bounce, "Type", "mqpost.bounce"),
       "V-026 expiry-bounce: a bounce in the mailbox of the sender");
    ok(header_is(bounce, "In-Reply-To", id),
       "V-026 expiry-bounce: the Message-ID of the old message in In-Reply-To");

    /* Before its Expires, the message is given. */
    mq_send(b, &h, "in time\n", 8, NULL, 0);
    ok(mq_take(b, path, sizeof path) == MQ_OK, "V-026 expiry-bounce: a message before its Expires is given");
    mq_finish(b, path);
    mq_close(b);

    /* Reply-To goes before From; a bounce gets no bounce. */
    b = open_box("inbox");
    h.reply_to = "mq://local/replies";
    mq_send(b, &h, "late\n", 5, NULL, 0);
    fake_now.tv_sec += 2;
    mq_take(b, path, sizeof path);
    ok(count_in(root, "replies", "new") == 1, "bounce: to Reply-To when the message has one");
    memset(&h, 0, sizeof h);
    h.from = "mq://local/sender";
    h.type = "mqpost.bounce";
    h.expires_in = 1;
    mq_send(b, &h, "a bounce\n", 9, NULL, 0);
    fake_now.tv_sec += 2;
    mq_take(b, path, sizeof path);
    ok(count_in(root, "sender", "new") == 1, "bounce: a bounce that expires gets no bounce");
    mq_close(b);
}

static void test_max_age(void)
{
    mq_box *b;
    mq_headers h;
    char path[4096];
    int rc;

    make_box("stale", "max_age=60\ndurable=no\n");
    b = open_box("stale");
    memset(&h, 0, sizeof h);
    h.from = "mq://local/oven";
    mq_send(b, &h, "turn the oven on\n", 17, NULL, 0);
    fake_now.tv_sec += 61;
    rc = mq_take(b, path, sizeof path);
    ok(rc == MQ_EMPTY && count_in(root, "stale", "dead") == 1,
       "V-083 max-age: a message 61 s old is in dead");
    ok(count_in(root, "oven", "new") == 1, "V-083 max-age: a bounce to the sender");
    mq_send(b, &h, "fresh\n", 6, NULL, 0);
    fake_now.tv_sec += 59;
    ok(mq_take(b, path, sizeof path) == MQ_OK, "V-083 max-age: a message 59 s old is given");
    mq_finish(b, path);
    mq_close(b);
}

static void test_dead_bounce(void)
{
    mq_box *b;
    mq_headers h;
    char path[4096];
    int i;

    make_box("fails", "try_limit=1\nbackoff=0\ndurable=no\n");
    b = open_box("fails");
    memset(&h, 0, sizeof h);
    h.from = "mq://local/caller";
    mq_send(b, &h, "x\n", 2, NULL, 0);
    for (i = 0; i < 2 && mq_take(b, path, sizeof path) == MQ_OK; i++)
        mq_return(b, path);
    ok(count_in(root, "fails", "dead") == 1 && count_in(root, "caller", "new") == 1,
       "bounce: a message over the try limit is in dead, with a bounce to the sender");
    mq_close(b);
}

static void test_duplicate(void)
{
    static const char msg[] = "Message-ID: <copy-1@far>\nDate: Sun, 27 Dec 2026 18:40:00 +0000\n\nonce\n";
    mq_box *b;
    char path[4096], id[256];
    int rc;

    mq__clock = real_clock;
    make_box("dedupe", "durable=no\n");
    b = open_box("dedupe");
    rc = mq_deliver(b, msg, sizeof msg - 1, id, sizeof id);
    ok(rc == MQ_OK && strcmp(id, "<copy-1@far>") == 0, "mq_deliver: a message keeps its own Message-ID");
    mq_take(b, path, sizeof path);
    mq_finish(b, path);
    mq_deliver(b, msg, sizeof msg - 1, NULL, 0);    /* the copy */
    rc = mq_take(b, path, sizeof path);
    ok(rc == MQ_EMPTY, "V-082 duplicate-drop: no delivery of the copy");
    ok(count_in(root, "dedupe", "done") == 2 && count_in(root, "dedupe", "new") == 0 &&
       count_in(root, "dedupe", "cur") == 0, "V-082 duplicate-drop: the copy is in done");
    mq_send(b, NULL, "other\n", 6, NULL, 0);
    ok(mq_take(b, path, sizeof path) == MQ_OK, "V-082 duplicate-drop: a message with a new ID is given");
    mq_finish(b, path);

    /* clean: old files in done/ go; the ID index goes with them. */
    {
        char p[4096];
        struct timespec t[2];
        DIR *d;
        struct dirent *e;
        snprintf(p, sizeof p, "%s/dedupe/done", root);
        clock_gettime(CLOCK_REALTIME, &t[0]);
        t[0].tv_sec -= 7200;
        t[1] = t[0];
        d = opendir(p);
        while (d && (e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
                utimensat(dirfd(d), e->d_name, t, 0);
        }
        if (d)
            closedir(d);
        ok(mq_clean(b, 3600) == 3 && count_in(root, "dedupe", "done") == 0,
           "clean: the files in done older than the limit are removed");
        mq_deliver(b, msg, sizeof msg - 1, NULL, 0);
        ok(mq_take(b, path, sizeof path) == MQ_OK, "clean: after a clean, the old ID is forgotten");
    }
    mq_close(b);
}

/* box.conf types=: the only Type values that the mailbox accepts. */
static void test_types(void)
{
    mq_box *b;
    mq_headers h;

    make_box("typed", "types=notes.add,notes.del\ndurable=no\n");
    b = open_box("typed");
    memset(&h, 0, sizeof h);
    h.type = "notes.add";
    ok(mq_send(b, &h, "x\n", 2, NULL, 0) == MQ_OK, "types: a listed Type is accepted");
    h.type = "notes.del";
    ok(mq_send(b, &h, "x\n", 2, NULL, 0) == MQ_OK, "types: the last listed Type is accepted");
    h.type = "notes.ad";
    ok(mq_send(b, &h, "x\n", 2, NULL, 0) == MQ_EREFUSED, "types: a part of a listed Type is refused");
    h.type = NULL;
    ok(mq_send(b, &h, "x\n", 2, NULL, 0) == MQ_EREFUSED, "types: a message with no Type is refused");
    ok(mq_deliver(b, "Type: other\n\nx\n", 15, NULL, 0) == MQ_EREFUSED &&
       mq_deliver(b, "Type: notes.del\n\nx\n", 19, NULL, 0) == MQ_OK,
       "types: mq_deliver checks the Type too");
    ok(count_in(root, "typed", "new") == 3, "types: only the accepted messages are in new");
    mq_close(b);
}

static void test_dates(void)
{
    time_t t;
    char buf[64];

    ok(mq__parse_date("Sun, 27 Dec 2026 18:40:00 +0000", 31, &t) == 0 && t == 1798396800L,
       "date: Sun, 27 Dec 2026 18:40:00 +0000 is 1798396800");
    ok(mq__parse_date("27 Dec 2026 19:40 +0100", 23, &t) == 0 && t == 1798396800L,
       "date: no day name, no seconds, and a zone");
    ok(mq__parse_date("Sun, 27 Foo 2026 18:40:00 +0000", 31, &t) != 0 &&
       mq__parse_date("Sun, 27 Dec 2026 18:40:00", 25, &t) != 0 &&
       mq__parse_date("", 0, &t) != 0, "date: a bad month, no zone, and empty are refused");
    mq__date(1798396800L, buf, sizeof buf);
    ok(strcmp(buf, "Sun, 27 Dec 2026 18:40:00 +0000") == 0 &&
       mq__parse_date(buf, strlen(buf), &t) == 0 && t == 1798396800L, "date: write and parse agree");
}

int main(void)
{
    root = new_root();
    test_dates();
    test_types();
    test_arity();
    test_expiry();
    test_max_age();
    test_dead_bounce();
    test_duplicate();
    remove_tree(root);
    free(root);
    return tap_done();
}
