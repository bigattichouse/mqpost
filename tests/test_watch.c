/* V-030 watch-latency, or V-031 poll-fallback when built with
 * -DMQ_POLL_ONLY: a receiver watches an empty mailbox; a sender sends one
 * message; the receiver must wake in the time of the Verify block. */
#include <sys/wait.h>
#include <time.h>
#include "tap.h"
#include "mqpost.h"

#ifdef MQ_POLL_ONLY
#define LIMIT_MS 2000
#define ID "V-031 poll-fallback"
#else
#define LIMIT_MS 200
#define ID "V-030 watch-latency"
#endif

static long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main(void)
{
    char *root = new_root();
    int ready[2], woke[2], status, rc;
    long sent, wake = -1;
    mq_box *b;
    pid_t pid;
    struct timespec pause = { 0, 300000000L };
    long t0;

    if (mq_open(root, "watched", 0, &b) != MQ_OK)
        return 2;
    mq_close(b);
    if (pipe(ready) != 0 || pipe(woke) != 0)
        return 2;
    pid = fork();
    if (pid == 0) {
        long t;
        mq_open(root, "watched", 0, &b);
        if (write(ready[1], "r", 1) != 1)
            _exit(1);
        rc = mq_watch(b, 10000);
        t = rc == MQ_OK ? now_ms() : -1;
        if (write(woke[1], &t, sizeof t) != (ssize_t)sizeof t)
            _exit(1);
        mq_close(b);
        _exit(0);
    }
    {
        char c;
        if (read(ready[0], &c, 1) != 1)
            return 2;
    }
    nanosleep(&pause, NULL);            /* the receiver is in its wait */
    mq_open(root, "watched", 0, &b);
    sent = now_ms();
    mq_send(b, NULL, "wake\n", 5, NULL, 0);
    if (read(woke[0], &wake, sizeof wake) != (ssize_t)sizeof wake)
        wake = -1;
    waitpid(pid, &status, 0);
    printf("# woke %ld ms after the send\n", wake - sent);
    ok(wake >= 0 && wake - sent >= 0 && wake - sent <= LIMIT_MS,
       ID ": the receiver is awake in 0 to %d ms after the send", LIMIT_MS);

    /* A message already in new/: no wait. */
    t0 = now_ms();
    rc = mq_watch(b, 5000);
    ok(rc == MQ_OK && now_ms() - t0 < 100, ID ": no wait when a message is in new already");

    /* An empty mailbox and a timeout. */
    {
        char path[4096];
        mq_take(b, path, sizeof path);
        mq_finish(b, path);
    }
    t0 = now_ms();
    rc = mq_watch(b, 300);
    ok(rc == MQ_EMPTY && now_ms() - t0 >= 290 && now_ms() - t0 < 1500,
       ID ": MQ_EMPTY after the timeout of 300 ms");
    mq_close(b);

    /* A message that waits for its backoff wakes the watch when it ends,
     * with no change in new/. */
    {
        char p[4096], path[4096];
        long took;
        snprintf(p, sizeof p, "%s/later", root);
        if (mq_open(root, "later", 0, &b) != MQ_OK)
            return 2;
        mq_close(b);
        snprintf(p, sizeof p, "%s/later/box.conf", root);
        write_text(p, "backoff=1\ndurable=no\n");
        mq_open(root, "later", 0, &b);
        mq_send(b, NULL, "x\n", 2, NULL, 0);
        mq_take(b, path, sizeof path);
        mq_return(b, path);
        t0 = now_ms();
        rc = mq_watch(b, 5000);
        took = now_ms() - t0;
        printf("# woke %ld ms after the return\n", took);
        ok(rc == MQ_OK && took >= 900 && took <= LIMIT_MS + 1300,
           ID ": a watch wakes when the backoff of a message ends (%ld ms)", took);
        mq_close(b);
    }
    remove_tree(root);
    free(root);
    return tap_done();
}
