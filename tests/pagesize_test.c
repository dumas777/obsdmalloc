/*
 * Run with LD_PRELOAD set to a copy of the library built for the wrong
 * page size; see check_pagesize.sh.  The first allocation must abort.
 */
#include <stdio.h>
#include <stdlib.h>

int
main(void)
{
	char *p;

	p = malloc(100);
	free(p);
	printf("library started despite the wrong page size\n");
	return 0;
}
