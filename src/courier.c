/* mqpost: the courier (REQ-101 to REQ-104; spec/design.md, "Courier as
 * built").
 *
 * For each outbox ROOT/out.HOST, the transport of HOST in ROOT/hosts.conf
 * gets each message, one at a time and in order, on its standard input:
 *
 *   # ROOT/hosts.conf
 *   far = ssh -T -o BatchMode=yes mq@far.example mqpost receive
 *
 * The command is split at blanks and run with no shell, with the
 * environment of the courier (ssh needs it). Its exit code decides: 0
 * finish; 3 or 4 dead letter; any other code a return, with backoff.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "internal.h"

#define MAX_ARGS 32

static volatile sig_atomic_t stopping;

static void on_stop(int sig)
{
    (void)sig;
    stopping = 1;
}

static void pause_ms(long ms)
{
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR && !stopping)
        ;
}

static long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* The transport of host from ROOT/hosts.conf, split at blanks into argv
 * (pointers into line). 0, or -1 when the host has none. */
static int transport_of(const char *root, const char *host, char *line, size_t len,
                        char **argv)
{
    char path[4200];
    FILE *f;
    int found = -1;

    if ((size_t)snprintf(path, sizeof path, "%s/hosts.conf", root) >= sizeof path ||
        (f = fopen(path, "r")) == NULL)
        return -1;
    while (found != 0 && fgets(line, (int)len, f) != NULL) {
        char *p = line, *eq, *hash, *end;
        size_t hl;
        int n = 0;

        if ((hash = strchr(p, '#')) != NULL)
            *hash = '\0';
        while (*p == ' ' || *p == '\t')
            p++;
        if ((eq = strchr(p, '=')) == NULL)
            continue;
        end = eq;
        while (end > p && (end[-1] == ' ' || end[-1] == '\t'))
            end--;
        hl = (size_t)(end - p);
        if (hl != strlen(host) || memcmp(p, host, hl) != 0 ||
            strcmp(host, "local") == 0 || strcmp(host, "key") == 0)
            continue;                   /* words of hosts.conf, not hosts */
        for (p = eq + 1; *p && n < MAX_ARGS; ) {
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
                *p++ = '\0';
            if (*p == '\0')
                break;
            argv[n++] = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r')
                p++;
        }
        argv[n] = NULL;
        if (n > 0)
            found = 0;
    }
    fclose(f);
    return found;
}

/* Run the transport with the message file on stdin: its exit code, or -1
 * (it could not run, or it passed the time limit and was stopped). */
static int run_transport(char **argv, const char *path, long time_limit)
{
    long deadline = now_ms() + time_limit * 1000;
    int status;
    pid_t pid = fork();

    if (pid < 0)
        return -1;
    if (pid == 0) {
        int in = open(path, O_RDONLY | O_NOFOLLOW), out = open("/dev/null", O_WRONLY);
        if (in < 0 || out < 0)
            _exit(126);
        dup2(in, 0);
        dup2(out, 1);
        close(in);
        close(out);
        setpgid(0, 0);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        execvp(argv[0], argv);
        _exit(127);
    }
    setpgid(pid, pid);
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid)
            break;
        if (w < 0 && errno != EINTR)
            return -1;
        if (now_ms() >= deadline) {
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
            return -1;
        }
        pause_ms(5);
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* The ready messages of one outbox; the number that moved or failed. */
static int run_outbox(const char *root, const char *box_name, const char *host)
{
    char line[2048], *argv[MAX_ARGS + 1], path[4096];
    mq_box *box;
    int done = 0;

    if (transport_of(root, host, line, sizeof line, argv) != 0) {
        fprintf(stderr, "mqpost courier: %s: no transport in hosts.conf\n", host);
        return 0;
    }
    if (mq_open(root, box_name, MQ_EXISTING, &box) != MQ_OK)
        return 0;
    while (!stopping && mq_take(box, path, sizeof path) == MQ_OK) {
        /* A signed message goes with its signature in one envelope
         * (REQ-118); the envelope is a file in tmp/ for the transport. */
        char env_path[4200], *env;
        size_t env_len;
        const char *input = path;
        int code, erc = mq__envelope_of(box, path, &env, &env_len);
        env_path[0] = '\0';
        if (erc == MQ_OK) {
            int fd;
            const char *name = strrchr(path, '/') + 1;
            snprintf(env_path, sizeof env_path, "%s/tmp/env.%s", mq__path(box), name);
            fd = open(env_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
            if (fd < 0 || write(fd, env, env_len) != (ssize_t)env_len) {
                if (fd >= 0)
                    close(fd);
                free(env);
                unlink(env_path);
                mq_return(box, path);
                break;
            }
            close(fd);
            free(env);
            input = env_path;
        } else if (erc != MQ_EMPTY) {
            mq_return(box, path);
            break;
        }
        code = run_transport(argv, input, mq__time_limit(box));
        if (env_path[0] != '\0')
            unlink(env_path);
        done++;
        if (code == 0)
            mq_finish(box, path);                       /* REQ-102 */
        else if (code == 3 || code == 4)
            mq__dead(box, path, "refused by the other host");  /* REQ-103 */
        else {
            mq_return(box, path);                       /* REQ-104 */
            break;      /* the host is busy or away: the others wait too */
        }
    }
    mq_close(box);
    return done;
}

int mq_courier(const char *root, const char *host, int once)
{
    char rootbuf[4096];
    struct sigaction sa, old_term, old_int;

    if (root == NULL) {
        if (mq__durable_root(rootbuf, sizeof rootbuf) != MQ_OK)
            return MQ_ERR;
        root = rootbuf;
    }
    if (host != NULL && !mq__valid_part(host, strlen(host), 64))
        return MQ_EREFUSED;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_stop;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, &old_term);
    sigaction(SIGINT, &sa, &old_int);
    stopping = 0;

    while (!stopping) {
        int moved = 0;
        if (host != NULL) {
            char name[128];
            snprintf(name, sizeof name, "out.%s", host);
            moved += run_outbox(root, name, host);
        } else {
            DIR *d = opendir(root);
            struct dirent *e;
            while (d != NULL && (e = readdir(d)) != NULL && !stopping)
                if (strncmp(e->d_name, "out.", 4) == 0 && e->d_name[4] != '\0' &&
                    mq__valid_part(e->d_name + 4, strlen(e->d_name + 4), 64))
                    moved += run_outbox(root, e->d_name, e->d_name + 4);
            if (d != NULL)
                closedir(d);
        }
        if (once && moved == 0)
            break;
        if (moved == 0)
            pause_ms(1000);
    }
    sigaction(SIGTERM, &old_term, NULL);
    sigaction(SIGINT, &old_int, NULL);
    return MQ_OK;
}
