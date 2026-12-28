/* For V-070: take one message with the library and print its body. */
#include <stdio.h>
#include <stdlib.h>
#include "mqmail.h"

int main(int argc, char **argv)
{
    mq_box *b;
    char path[4096];
    char *body;
    size_t len;

    if (argc != 3 || mq_open(argv[1], argv[2], 0, &b) != MQ_OK)
        return 2;
    if (mq_take(b, path, sizeof path) != MQ_OK || mq_body(path, &body, &len) != MQ_OK)
        return 1;
    fwrite(body, 1, len, stdout);
    free(body);
    mq_finish(b, path);
    mq_close(b);
    return 0;
}
