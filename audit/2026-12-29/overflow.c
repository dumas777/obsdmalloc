/* Finding 5: a one-byte overflow, which option C catches (SIGABRT). */
#include <stdio.h>
#include <stdlib.h>

int
main(void)
{
	volatile char *p = malloc(24);

	p[24] ^= 0x5a;
	free((void *)p);
	printf("overflow not detected: C is not in effect\n");
	return 1;
}
