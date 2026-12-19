/*
 * no_core(): this process and its children leave no core dumps behind.
 *
 * The tests abort on purpose, many times.  A core size limit of 0 stops a
 * core file, but Linux still starts the program that core_pattern pipes
 * cores to (Ubuntu's apport took 3 to 5 s for each abort, and tests with
 * many of them ran out of time).  Linux skips it for a limit of exactly 1
 * byte.  Only there: elsewhere 1 may leave an empty core file.
 */
#ifndef OBM_NO_CORE_H
#define OBM_NO_CORE_H

#include <sys/resource.h>
#include <fcntl.h>
#include <unistd.h>

static inline void
no_core(void)
{
	struct rlimit rl;
	char c = 0;
	int fd = open("/proc/sys/kernel/core_pattern", O_RDONLY);

	if (fd != -1) {
		if (read(fd, &c, 1) != 1)
			c = 0;
		close(fd);
	}
	rl.rlim_cur = rl.rlim_max = c == '|' ? 1 : 0;
	if (setrlimit(RLIMIT_CORE, &rl) != 0) {
		rl.rlim_cur = rl.rlim_max = 0;	/* a hard limit of 0 */
		(void)setrlimit(RLIMIT_CORE, &rl);
	}
}

#endif
