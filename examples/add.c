/* An example function: mq://HOST/math/add/2. A WASI command: the
 * arguments of the message are its argv, and what it writes to stdout is
 * the result. Build: make wasm WASI_SDK=/path/to/wasi-sdk. */
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    printf("%ld\n", strtol(argv[1], NULL, 10) + strtol(argv[2], NULL, 10));
    return 0;
}
