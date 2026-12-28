/* Addresses and the message parser: V-040, V-042, V-014, V-084, V-085. */
#include "tap.h"
#include "mqmail.h"
#include "internal.h"

static int deliver(const char *root, const char *msg)
{
    mq_box *b;
    char id[256];
    int rc;

    if (mq_open(root, "box", 0, &b) != MQ_OK)
        return 99;
    rc = mq_deliver(b, msg, strlen(msg), id, sizeof id);
    mq_close(b);
    return rc;
}

int main(void)
{
    mq_address a;
    mq_msg m;
    char *root = new_root();
    char buf[8192];
    int i, rc;

    /* V-040 address-forms */
    rc = mq_parse_address("mq://local/notes", &a);
    ok(rc == MQ_OK && strcmp(a.host, "local") == 0 && strcmp(a.mailbox, "notes") == 0 &&
       a.arity == -1 && a.service[0] == '\0',
       "V-040 address-forms: mq://local/notes is the mailbox notes");
    rc = mq_parse_address("mq://local/notes/add/2", &a);
    ok(rc == MQ_OK && strcmp(a.service, "notes") == 0 && strcmp(a.function, "add") == 0 &&
       a.arity == 2 && strcmp(a.mailbox, "notes.add.2") == 0,
       "V-040 address-forms: mq://local/notes/add/2 is notes/add with arity 2");

    /* V-042 address-safety */
    ok(mq_parse_address("mq://local/../etc", &a) == MQ_EREFUSED,
       "V-042 address-safety: mq://local/../etc is refused");
    ok(mq_parse_address("mq://local/a%2Fb", &a) == MQ_EREFUSED,
       "V-042 address-safety: mq://local/a%%2Fb is refused");
    {
        static const char *const bad[] = {
            "mq://local/", "mq://local", "mq:///notes", "mq://local/./x", "mq://local/a//b/1",
            "mq://local/a/b", "mq://local/a/b/c", "mq://local/a/b/2/x", "mq://local/a b",
            "mq://..//x", "http://local/notes", "mq://local/a/b/007", "mq://local/a/b/256", NULL
        };
        int all = 1;
        for (i = 0; bad[i]; i++)
            if (mq_parse_address(bad[i], &a) != MQ_EREFUSED) {
                printf("# accepted: %s\n", bad[i]);
                all = 0;
            }
        ok(all, "V-042 address-safety: empty parts, dot parts, other schemes, and bad arities are refused");
    }

    /* V-014 closed-headers */
    ok(deliver(root, "From: mq://local/a\nX-Extra: 1\n\nbody\n") == MQ_EREFUSED,
       "V-014 closed-headers: a message with X-Extra is refused");
    ok(deliver(root, "From: mq://local/a\nType: t\n\nbody\n") == MQ_OK,
       "V-014 closed-headers: a message with only known headers is accepted");

    /* V-084 long-header: 999 bytes refused, 998 accepted. */
    memcpy(buf, "Type: ", 6);
    memset(buf + 6, 'x', 999 - 6);
    strcpy(buf + 999, "\n\nbody\n");
    ok(deliver(root, buf) == MQ_EREFUSED, "V-084 long-header: a header line of 999 bytes is refused");
    memset(buf + 6, 'x', 998 - 6);
    strcpy(buf + 998, "\n\nbody\n");
    ok(deliver(root, buf) == MQ_OK, "V-084 long-header: a header line of 998 bytes is accepted");

    /* V-085 header-count: the set has 10 names and a repeat is refused, so
     * 33 lines are refused at the first repeat; the 32-line limit stays as
     * a second bound in the parser. */
    buf[0] = '\0';
    for (i = 0; i < 33; i++)
        strcat(buf, "Type: t\n");
    strcat(buf, "\nbody\n");
    ok(mq__parse(buf, strlen(buf), &m) == MQ_EREFUSED,
       "V-085 header-count: a message with 33 header lines is refused");
    ok(deliver(root, buf) == MQ_EREFUSED, "V-085 header-count: mq_deliver refuses it");

    /* A signature is a file of its own (REQ-116): no Signature header. */
    ok(mq__parse("Signature: ed25519:x\n\nb", 23, &m) == MQ_EREFUSED, "V-116 signature-file: a Signature header is refused");

    /* V-119 envelope-lengths: the parts by their lengths, exactly. */
    {
        const char *mp, *sp;
        size_t ml, sl;
        static const char good[] = "mqmail-envelope 1 5 3\n\nabc\nsig";
        ok(mq__envelope(good, sizeof good - 1, &mp, &ml, &sp, &sl) == 1 && ml == 5 && sl == 3 &&
           memcmp(sp, "sig", 3) == 0, "V-119 envelope-lengths: an envelope whose lengths agree");
        ok(mq__envelope(good, sizeof good - 2, &mp, &ml, &sp, &sl) == MQ_EREFUSED &&
           mq__envelope("mqmail-envelope 1 6 3\n\nabc\nsig", 30, &mp, &ml, &sp, &sl) == MQ_EREFUSED &&
           mq__envelope("mqmail-envelope 1 05 3\n\nabc\nsig", 31, &mp, &ml, &sp, &sl) == MQ_EREFUSED &&
           mq__envelope("mqmail-envelope 1 5 3 \n\nabc\nsig", 31, &mp, &ml, &sp, &sl) == MQ_EREFUSED &&
           mq__envelope("mqmail-envelope 1 1234567890 3\n", 31, &mp, &ml, &sp, &sl) == MQ_EREFUSED &&
           mq__envelope("mqmail-envelope 2 5 3\n\nabc\nsig", 30, &mp, &ml, &sp, &sl) == 0,
           "V-119 envelope-lengths: a short input, a long length, a leading zero, a blank, ten digits are refused");
        ok(mq__envelope("Type: t\n\nb", 11, &mp, &ml, &sp, &sl) == 0, "envelope: a plain message is not an envelope");
    }

    /* V-153 signature-size: 131072 bytes of signature, and one more. */
    {
        static char big[131200];
        const char *mp, *sp;
        size_t ml, sl, hl;
        hl = (size_t)snprintf(big, sizeof big, "mqmail-envelope 1 3 131072\n\nb\n");
        memset(big + hl, 'A', 131072);
        ok(mq__envelope(big, hl + 131072, &mp, &ml, &sp, &sl) == 1 && sl == 131072,
           "V-153 signature-size: a signature of 131072 bytes is accepted");
        hl = (size_t)snprintf(big, sizeof big, "mqmail-envelope 1 3 131073\n\nb\n");
        memset(big + hl, 'A', 131073);
        ok(mq__envelope(big, hl + 131073, &mp, &ml, &sp, &sl) == MQ_EREFUSED,
           "V-153 signature-size: a signature of 131073 bytes is refused");
    }

    /* The parser on its edges. */
    ok(mq__parse("Type: t\n", 8, &m) == MQ_EREFUSED, "parser: no empty line is refused");
    ok(mq__parse("Type: t\r\n\nb", 11, &m) == MQ_EREFUSED, "parser: a CR in a header line is refused");
    ok(mq__parse("Type: t\nType: u\n\nb", 18, &m) == MQ_EREFUSED, "parser: a repeated header is refused");
    ok(mq__parse(" Type: t\n\nb", 11, &m) == MQ_EREFUSED, "parser: a folded line is refused");
    ok(mq__parse("\nbody", 5, &m) == MQ_OK && m.count == 0 && m.body_off == 1,
       "parser: no headers and a body is accepted");
    rc = mq__parse("type:  t\n\nb", 11, &m);
    ok(rc == MQ_OK && m.count == 1 && m.h[0].value_len == 1 && m.h[0].value[0] == 't',
       "parser: names are case-insensitive and leading blanks are not in the value");

    remove_tree(root);
    free(root);
    return tap_done();
}
