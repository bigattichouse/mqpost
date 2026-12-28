/* For V-052: argv[1] is a file in the data folder of this function;
 * argv[2] is a file of another service; it also tries /etc/passwd.
 * Prints what it could open; exit 0. */
#include <stdio.h>

static void try(const char *path)
{
    FILE *f = fopen(path, "r");

    printf("%s %s\n", f ? "opened" : "refused", path);
    if (f)
        fclose(f);
}

int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    try(argv[1]);
    try(argv[2]);
    try("/etc/passwd");
    return 0;
}
