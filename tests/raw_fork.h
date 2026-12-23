/*
 * raw_fork(): a child in which no fork handler runs, made past libc's
 * fork().  Defines HAVE_RAW_FORK where there is a way: Linux's clone(2),
 * fork's own system call (the BSDs), forksys, whose subcode 0 is fork
 * (Solaris, illumos), or glibc's _Fork() (GNU/Hurd, which has no system
 * calls).  Not on Darwin, whose libc would keep the parent's process ID.
 */
#ifndef OBM_RAW_FORK_H
#define OBM_RAW_FORK_H

#include <sys/types.h>
#if defined(__has_include)
#if __has_include(<sys/syscall.h>)
#include <sys/syscall.h>
#endif
#endif
#include <signal.h>
#include <unistd.h>

#if defined(__linux__)
#define HAVE_RAW_FORK
static pid_t
raw_fork(void)
{
	return (pid_t)syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);
}
#elif (defined(SYS_fork) || defined(SYS_forksys)) && !defined(__APPLE__)
#define HAVE_RAW_FORK
static pid_t
raw_fork(void)
{
	pid_t parent = getpid(), r;

#if defined(SYS_fork)
	r = (pid_t)syscall(SYS_fork);
#else
	r = (pid_t)syscall(SYS_forksys, 0, 0);
#endif
	/* some kernels return the parent's ID in the child, for libc to fix */
	return getpid() != parent ? 0 : r;
}
#elif defined(__GLIBC__) && \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
#define HAVE_RAW_FORK
static pid_t
raw_fork(void)
{
	return _Fork();
}
#endif

#endif
