/*
 * Finding 2: what happens at Linux's limit on mappings (vm.max_map_count)?
 *   maplimit alloc SIZE   allocate until malloc() returns NULL
 *   maplimit free         reach the limit, then free small blocks
 * Exit 0: NULL, or no limit met.  Exit 1: the library aborted the process.
 */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MANY	200000
#define SMALL	40000

static void *many[MANY], *small[SMALL];
static volatile long count;
static const char *volatile where = "malloc()";

static void
on_abort(int sig)
{
	char b[96];
	int n = snprintf(b, sizeof(b), "ABORTED in %s, call %ld\n", where,
	    (long)count);

	(void)sig;
	if (write(STDOUT_FILENO, b, n) < 0)
		_exit(2);
	_exit(1);
}

static void
fill(size_t size)
{
	for (count = 0; count < MANY; count++) {
		if ((many[count] = malloc(size)) == NULL) {
			printf("NULL after %ld live blocks of %zu\n",
			    (long)count, size);
			fflush(stdout);
			return;
		}
		*(char *)many[count] = 1;
	}
	printf("%d live blocks of %zu: no limit met\n", MANY, size);
	fflush(stdout);
}

int
main(int argc, char **argv)
{
	int i, j;
	void *t;

	signal(SIGABRT, on_abort);
	if (argc == 3 && strcmp(argv[1], "alloc") == 0) {
		fill(strtoul(argv[2], NULL, 0));
		return 0;
	}
	if (argc != 2 || strcmp(argv[1], "free") != 0)
		return 2;
	for (i = 0; i < SMALL; i++)
		if ((small[i] = malloc(2000)) == NULL)
			return 2;
	fill(8000);
	srand(1);
	for (i = SMALL - 1; i > 0; i--) {
		j = rand() % (i + 1);
		t = small[i];
		small[i] = small[j];
		small[j] = t;
	}
	where = "free()";
	for (count = 0; count < SMALL; count++)
		free(small[count]);
	printf("all %d frees ok\n", SMALL);
	return 0;
}
