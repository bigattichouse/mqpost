/* mqmail tests: a small TAP producer and helpers. Each test name starts
 * with the V- id of its Verify block (spec/requirements.req). */
#ifndef MQMAIL_TAP_H
#define MQMAIL_TAP_H

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int tap_n, tap_failed;

static inline void ok(int cond, const char *fmt, ...)
{
    va_list ap;

    tap_n++;
    if (!cond)
        tap_failed++;
    printf("%sok %d - ", cond ? "" : "not ", tap_n);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static inline void skip(const char *why, const char *fmt, ...)
{
    va_list ap;

    tap_n++;
    printf("ok %d - ", tap_n);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf(" # SKIP %s\n", why);
    fflush(stdout);
}

static inline int tap_done(void)
{
    printf("1..%d\n", tap_n);
    return tap_failed ? 1 : 0;
}

/* A new empty directory for one test. */
static inline char *new_root(void)
{
    const char *t = getenv("TMPDIR");
    char tmpl[4096];
    char *r;

    snprintf(tmpl, sizeof tmpl, "%s/mqmail-test-XXXXXX", t && *t ? t : "/tmp");
    r = mkdtemp(tmpl);
    if (r == NULL) {
        perror("mkdtemp");
        exit(2);
    }
    return strdup(r);
}

static inline void remove_tree(const char *path)
{
    char cmd[4200];

    snprintf(cmd, sizeof cmd, "rm -rf '%s'", path);
    if (system(cmd) != 0)
        fprintf(stderr, "# could not remove %s\n", path);
}

/* The number of entries (no dot names) in ROOT/BOX/FOLDER; -1 if none. */
static inline int count_in(const char *root, const char *box, const char *folder)
{
    char p[4096];
    DIR *d;
    struct dirent *e;
    int n = 0;

    snprintf(p, sizeof p, "%s/%s/%s", root, box, folder);
    d = opendir(p);
    if (d == NULL)
        return -1;
    while ((e = readdir(d)) != NULL)
        if (e->d_name[0] != '.')
            n++;
    closedir(d);
    return n;
}

/* The one entry name in ROOT/BOX/FOLDER, into out; 0 if not exactly one. */
static inline int only_in(const char *root, const char *box, const char *folder, char *out, size_t len)
{
    char p[4096];
    DIR *d;
    struct dirent *e;
    int n = 0;

    snprintf(p, sizeof p, "%s/%s/%s", root, box, folder);
    d = opendir(p);
    if (d == NULL)
        return 0;
    while ((e = readdir(d)) != NULL)
        if (e->d_name[0] != '.') {
            n++;
            snprintf(out, len, "%s", e->d_name);
        }
    closedir(d);
    return n == 1;
}

static inline void write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");

    if (f == NULL) {
        perror(path);
        exit(2);
    }
    fputs(text, f);
    fclose(f);
}

#endif
