/*
 * Finding 3: does freezero() clear a block in a fork child whose pool was
 * busy at the fork?   freezero_fork [THREADS [FORKS]]
 * Exit 0: always cleared (or unmapped).  Exit 1: the secret was readable.
 * Depends on timing: more busy threads than CPUs make it likely.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

void	 freezero(void *, size_t);

#define SECRET	"TOPSECRETTOPSECRET"
#define SIZE	4000

static void *
busy(void *arg)
{
	size_t n = 200000 + ((size_t)arg << 14);

	for (;;) {
		char *p = malloc(n);

		if (p != NULL)
			*p = 1;
		free(p);
	}
	return NULL;
}

/* 1 if p still holds the secret; a pipe, so that an unmapped p is no crash */
static int
still_there(const char *p)
{
	char b[sizeof(SECRET)] = "";
	int fd[2];

	if (pipe(fd) != 0)
		_exit(2);
	return write(fd[1], p, sizeof(b)) == (ssize_t)sizeof(b) &&
	    read(fd[0], b, sizeof(b)) == (ssize_t)sizeof(b) &&
	    memcmp(b, SECRET, sizeof(b)) == 0;
}

int
main(int argc, char **argv)
{
	long threads = argc > 1 ? atol(argv[1]) : 16, i;
	int forks = argc > 2 ? atoi(argv[2]) : 60, f, st, left = 0;
	pthread_t t;

	for (i = 0; i < threads; i++)
		if (pthread_create(&t, NULL, busy, (void *)i) != 0)
			return 2;
	usleep(20000);
	for (f = 0; f < forks; f++) {
		char *s = malloc(SIZE);
		pid_t pid;

		if (s == NULL)
			return 2;
		memcpy(s, SECRET, sizeof(SECRET));
		if ((pid = fork()) == 0) {
			freezero(s, SIZE);
			_exit(still_there(s));
		}
		if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) ||
		    WEXITSTATUS(st) > 1)
			return 2;
		left += WEXITSTATUS(st);
		free(s);
	}
	printf("secret readable after freezero() in %d of %d fork children\n",
	    left, forks);
	fflush(stdout);
	_exit(left != 0);
}
