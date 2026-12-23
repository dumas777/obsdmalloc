/*
 * raw_fork(): a child made by the system call itself, past libc's fork(),
 * so no fork handler runs in it.  Defines HAVE_RAW_FORK where there is
 * such a call: Linux's clone(2), fork's own number (the BSDs), or
 * forksys, whose subcode 0 is fork (Solaris, illumos).  Not on
 * Darwin, whose libc would keep the parent's process ID.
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
#endif

#endif
