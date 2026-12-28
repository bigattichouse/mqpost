/* For V-093: asks for 2 GiB, 1 MiB at a time; exit 1 when malloc fails.
 * The pointers are kept, so the compiler can not remove the calls. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *volatile keep[2048];

int main(void)
{
    int i;

    for (i = 0; i < 2048; i++) {
        keep[i] = malloc(1 << 20);
        if (keep[i] == NULL) {
            printf("malloc failed after %d MiB\n", i);
            return 1;
        }
        memset(keep[i], 1, 1 << 20);
    }
    printf("got 2048 MiB\n");
    return 0;
}
