/* For V-053: loops for ever. */
int main(void)
{
    volatile unsigned long n = 0;

    for (;;)
        n++;
}
