/* mqpost: watch a mailbox (REQ-030, REQ-031; spec/design.md, "Watching").
 *
 * The one place for the file change notices of the system: inotify on
 * Linux, kqueue on the BSDs and macOS. With neither, or with
 * -DMQ_POLL_ONLY, a check of new/ each 1 s.
 *
 * Each backend first sets its watch and then looks in new/, so a message
 * that arrives between the two is not missed. A message that waits for its
 * backoff (REQ-120) is not ready; the wait ends when it is.
 */
#if !defined(MQ_POLL_ONLY) && (defined(__APPLE__) || defined(__FreeBSD__) || \
    defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__))
#define MQ_WATCH_KQUEUE 1
#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1      /* sys/event.h under strict POSIX */
#endif
#elif !defined(MQ_POLL_ONLY) && defined(__linux__)
#define MQ_WATCH_INOTIFY 1
#endif

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include "internal.h"

#if defined(MQ_WATCH_INOTIFY)
#include <sys/inotify.h>
#elif defined(MQ_WATCH_KQUEUE)
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#endif

#define POLL_INTERVAL_MS 1000

static long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* The time to wait for, in ms, until the deadline; -1: no limit. */
static int remaining(long deadline)
{
    long r;

    if (deadline < 0)
        return -1;
    r = deadline - now_ms();
    return r < 0 ? 0 : (int)r;
}

#if defined(MQ_WATCH_INOTIFY)

int mq_watch(mq_box *box, int timeout_ms)
{
    long deadline = timeout_ms < 0 ? -1 : now_ms() + timeout_ms;
    char path[4200];
    int fd, rc = MQ_EMPTY;

    fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0)
        return MQ_ERR;
    /* Watch the folder of the descriptor, not a path that can change. */
    snprintf(path, sizeof path, "/proc/self/fd/%d", mq__new_fd(box));
    if (inotify_add_watch(fd, path, IN_MOVED_TO | IN_CREATE | IN_ONLYDIR) < 0) {
        snprintf(path, sizeof path, "%s/new", mq__path(box));
        if (inotify_add_watch(fd, path, IN_MOVED_TO | IN_CREATE | IN_ONLYDIR | IN_DONT_FOLLOW) < 0) {
            close(fd);
            return MQ_ERR;
        }
    }
    for (;;) {
        struct pollfd p;
        char buf[4096];
        int r, wait;

        long next;

        if (mq__ready(box, &next)) {
            rc = MQ_OK;
            break;
        }
        wait = remaining(deadline);
        if (wait == 0)
            break;
        /* A message that waits for its backoff is ready at a known time. */
        if (next >= 0 && (wait < 0 || next < wait))
            wait = (int)(next > 2000000000L ? 2000000000L : next);
        p.fd = fd;
        p.events = POLLIN;
        r = poll(&p, 1, wait);
        if (r < 0 && errno != EINTR) {
            rc = MQ_ERR;
            break;
        }
        while (read(fd, buf, sizeof buf) > 0)
            ;                   /* the events say only "look again" */
    }
    close(fd);
    return rc;
}

#elif defined(MQ_WATCH_KQUEUE)

int mq_watch(mq_box *box, int timeout_ms)
{
    long deadline = timeout_ms < 0 ? -1 : now_ms() + timeout_ms;
    struct kevent ev;
    int kq, rc = MQ_EMPTY;

    kq = kqueue();
    if (kq < 0)
        return MQ_ERR;
    EV_SET(&ev, mq__new_fd(box), EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE, 0, 0);
    if (kevent(kq, &ev, 1, NULL, 0, NULL) < 0) {
        close(kq);
        return MQ_ERR;
    }
    for (;;) {
        struct kevent got;
        struct timespec ts, *tsp = NULL;
        int r, wait;

        long next;

        if (mq__ready(box, &next)) {
            rc = MQ_OK;
            break;
        }
        wait = remaining(deadline);
        if (wait == 0)
            break;
        /* A message that waits for its backoff is ready at a known time. */
        if (next >= 0 && (wait < 0 || next < wait))
            wait = (int)(next > 2000000000L ? 2000000000L : next);
        if (wait > 0) {
            ts.tv_sec = wait / 1000;
            ts.tv_nsec = (long)(wait % 1000) * 1000000;
            tsp = &ts;
        }
        r = kevent(kq, NULL, 0, &got, 1, tsp);
        if (r < 0 && errno != EINTR) {
            rc = MQ_ERR;
            break;
        }
    }
    close(kq);
    return rc;
}

#else

int mq_watch(mq_box *box, int timeout_ms)
{
    long deadline = timeout_ms < 0 ? -1 : now_ms() + timeout_ms;

    for (;;) {
        struct timespec ts;
        int wait;

        long next;

        if (mq__ready(box, &next))
            return MQ_OK;
        wait = remaining(deadline);
        if (wait == 0)
            return MQ_EMPTY;
        if (wait < 0 || wait > POLL_INTERVAL_MS)
            wait = POLL_INTERVAL_MS;
        if (next >= 0 && next < wait)
            wait = (int)next;
        ts.tv_sec = wait / 1000;
        ts.tv_nsec = (long)(wait % 1000) * 1000000;
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
            ;
    }
}

#endif
