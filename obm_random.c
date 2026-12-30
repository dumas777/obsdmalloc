/*
 * Copyright (c) 1996, David Mazieres <dm@uun.org>
 * Copyright (c) 2008, Damien Miller <djm@openbsd.org>
 * Copyright (c) 2013, Markus Friedl <markus@openbsd.org>
 * Copyright (c) 2014, Theo de Raadt <deraadt@openbsd.org>
 * Copyright (c) 2026 The obsdmalloc authors
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * obm_random.c: OpenBSD's arc4random(3) -- the ChaCha20 keystream
 * generator the allocator draws its randomness from -- as an internal,
 * hidden part of obsdmalloc, so that it works the same on every system
 * (musl has no arc4random) and never calls malloc.
 *
 * Merged from OpenBSD lib/libc/crypt/: arc4random.c rev 1.58,
 * arc4random_uniform.c rev 1.3 (Copyright (c) 2008, Damien Miller), and
 * chacha_private.h rev 1.3 (D. J. Bernstein's chacha-merged.c, version
 * 20080118, public domain).  The generator itself is unchanged: reseeded
 * from the system after 1 to 2 MiB (a random interval), with the key
 * replaced after every 1 KiB block for backtracking resistance.  The OS
 * glue below replaces OpenBSD's arc4random.h.
 *
 * Two layers:
 *   obm_rng_buf()       one generator per allocator pool, state passed
 *                       in, seeded from the process-wide generator; always
 *                       built.
 *   obm_arc4random*()   the process-wide generator: this file's, or with
 *                       OBM_SYSTEM_ARC4RANDOM=1 the C library's (see
 *                       obm_port.h), in which case that part is not built.
 */

#include "obm_port.h"	/* every system header, <signal.h> too */

#if OBM_THREADS_LATE
/*
 * See obm_threads_ready() (obm_port.h).  Defined here, not in
 * obsdmalloc.c: programs that link only this file (tests/random_test) use
 * it too, through _ARC4_LOCK.
 */
OBM_SELF_TLS int obm_in_self;
_Atomic int obm_threads_up;
#endif

/* ---- The end of the program after an error ---- */

/*
 * poll(2) and send(2) by number, where there is one.  ISO C does not reserve
 * these names: a program's own function called poll() got the library's call,
 * and if that was its event loop, the program did not end (found by review).
 * Darwin calls its syscall() deprecated.
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
static inline int
obm_poll(struct pollfd *p, int ms)
{
#if defined(SYS_poll)
	return (int)syscall(SYS_poll, p, 1, ms);
#elif defined(SYS_ppoll) && defined(__linux__)
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };

	return (int)syscall(SYS_ppoll, p, 1, &ts, NULL, 0);
#elif defined(SYS_pollsys)		/* Solaris, illumos */
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };

	return (int)syscall(SYS_pollsys, p, 1, &ts, NULL);
#else
	return poll(p, 1, ms);
#endif
}

#if OBM_HAVE_SEND
#if defined(MSG_NBIO)		/* NetBSD: send(2) waits without it */
#define OBM_MSG_NOW	(MSG_DONTWAIT | MSG_NBIO | MSG_NOSIGNAL)
#else
#define OBM_MSG_NOW	(MSG_DONTWAIT | MSG_NOSIGNAL)
#endif

static inline ssize_t
obm_send_now(int fd, const char *msg, size_t len)
{
#if defined(SYS_sendto)
	return (ssize_t)syscall(SYS_sendto, fd, msg, len, OBM_MSG_NOW, NULL, 0);
#else
	return send(fd, msg, len, OBM_MSG_NOW);
#endif
}
#endif
#pragma GCC diagnostic pop

/*
 * The message of an error, in one write(2), unless stderr takes nothing for a
 * tenth of a second (a full pipe, a stopped terminal): writing would wait then,
 * for good if nobody reads, while the program's other threads go on (OBM FIX
 * #76).  Still possible: another writer takes the last room in between.
 *
 * Nor if nobody reads any more (POLLHUP; Linux says POLLERR for a pipe): the
 * write()'s SIGPIPE is for the whole process on NetBSD, and ended the program in
 * another thread.  POLLERR without POLLOUT may also be a full socket with
 * something in its error queue: a write() would wait.
 *
 * Returns 1 if it waited, or if the write() failed (SIGPIPE).
 */
static int
obm_error_message(const char *msg, size_t len)
{
	struct pollfd p = { STDERR_FILENO, POLLOUT, 0 };
	int i, r;

	for (i = 0; i <= 10; i++) {	/* a signal may end a step early */
		r = obm_poll(&p, i == 0 ? 0 : 10);
		if (r > 0 && (p.revents & POLLHUP) != 0)
			return i > 0;
#if OBM_HAVE_SEND
		/* a socket in part full: Linux says so from a quarter on */
		if (r == 0 || (r > 0 &&
		    (p.revents & (POLLOUT | POLLNVAL)) == 0)) {
			if (obm_send_now(STDERR_FILENO, msg, len) > 0)
				return i > 0;
			if (r > 0 && errno != ENOTSOCK)
				return 1;
		}
#endif
		/* poll() may not be able to say */
		if (r > 0 || (r == -1 && errno != EINTR)) {
#ifdef OBM_TEST_HOOKS
			(void)obm_test_pthread_call("obm_write");
#endif
			return obm_write(STDERR_FILENO, msg, len) == -1 ||
			    i > 0;
		}
	}
	return 1;
}

/*
 * Signal this thread; returns an error number.  Not with pthread_kill(): in a
 * child made past the C library's fork(), FreeBSD's does nothing and says that
 * it did, and NetBSD's finds no such thread.  musl's raise() uses the ID that
 * it remembers, too, there one of the parent's threads: an error in the child
 * ended the parent.  Hence the system call, where there is one.
 */
static int
obm_raise(int sig)
{
#if defined(OBM_TEST_HOOKS)
	int refused = obm_test_pthread_call("obm_raise");

	if (refused != 0)
		return refused;
#endif
#if defined(SYS_tgkill) && defined(SYS_gettid)
	return syscall(SYS_tgkill, getpid(), (pid_t)syscall(SYS_gettid),
	    sig) == 0 ? 0 : errno;
#else
	int r = raise(sig);

	return r == -1 ? errno : r;	/* some return the error itself */
#endif
}

/*
 * Send SIGABRT, and only then let signals in (after; NULL: all as it is):
 * without a handler it ends the program before any other is looked at.
 *
 * Darwin's kernel refuses to signal a thread with a cancellation request
 * pending (ESRCH, even with cancellation disabled), and its abort() then traps:
 * SIGTRAP, not SIGABRT (cancel_during_error).  Such a thread signals the
 * process instead, and gives another thread time to take the signal: abort()
 * right away trapped first, now and then.  For another error it does not wait:
 * a sandbox may refuse the first signal, or both, and then waiting would only
 * let the other threads go on after an error (OBM FIX #73).
 *
 * But it does if this is the last SIGABRT, with the default action (last != 0),
 * and it was sent: the program is ending then, as soon as the thread that the
 * system chose gets to run.  SIGKILL came first, and there was no core file, as
 * if somebody had killed the program.  Not where that signal cannot end it: the
 * default action was refused, too, or this is process 1 of a container.
 */
static void
obm_send_abort(const sigset_t *after, int last)
{
	struct timespec ts = { 0, 10 * 1000 * 1000 };
	int i, r = obm_raise(SIGABRT);

	if (after != NULL)
		(void)pthread_sigmask(SIG_SETMASK, after, NULL);
	if (r == 0 || kill(getpid(), SIGABRT) != 0)
		return;
	for (i = 0; i < 100 && (r == ESRCH || last); i++)	/* a second */
		(void)nanosleep(&ts, NULL);
}

/*
 * Take the signals that wait, and forget them: one whose handler jumps out
 * would come before the program's handler for SIGABRT.  They do not stay
 * blocked: a crash handler may use alarm() to end itself, or the program have a
 * timer that ends it when it hangs.
 *
 * Without sigtimedwait(), ignoring a signal for a moment does the same (POSIX),
 * with two flaws: Linux does not start an interval timer again whose signal was
 * thrown away like that, and a child that another thread makes in that moment
 * goes on ignoring it.  GNU/Hurd throws it away only when it is let in (and
 * its sigtimedwait() leaves it waiting).  128: no system has more signals.
 *
 * SIGABRT is among them if somebody else sent it: the program's handler would
 * run for that one, and again for the library's.  It is never ignored: another
 * thread may be in abort().
 */
static void
obm_forget_signals(void)
{
	struct sigaction ignore, was;
	sigset_t waiting, one;
	int i;
#if OBM_HAVE_SIGTIMEDWAIT
	struct timespec none = { 0, 0 };
	int r;

	/* as many as may wait in a queue; more keep coming only by intent */
	for (i = 0; i < 10000; i++) {
		(void)sigemptyset(&waiting);
		(void)sigpending(&waiting);
		(void)sigaddset(&waiting, SIGABRT);	/* Solaris: not empty */
#if defined(OBM_TEST_HOOKS)
		if (obm_test_pthread_call("sigtimedwait") != 0)
			break;
#endif
		r = sigtimedwait(&waiting, NULL, &none);
		if (r == -1 && errno == EAGAIN)
			return;
		if (r == -1 && errno != EINTR)
			break;
	}
#endif

	memset(&ignore, 0, sizeof(ignore));
	ignore.sa_handler = SIG_IGN;
	(void)sigemptyset(&ignore.sa_mask);
	(void)sigemptyset(&waiting);
	(void)sigpending(&waiting);
	for (i = 1; i <= 128; i++)
		if (i != SIGABRT && sigismember(&waiting, i) == 1 &&
		    sigaction(i, &ignore, &was) == 0) {
			(void)sigemptyset(&one);
			(void)sigaddset(&one, i);
			(void)pthread_sigmask(SIG_UNBLOCK, &one, NULL);
			(void)pthread_sigmask(SIG_BLOCK, &one, NULL);
			(void)sigaction(i, &was, NULL);
		}
}

/*
 * Whether the program's handler for SIGABRT is to run.  Not if it had SIGABRT
 * or a fault's signal blocked: this may be its crash handler already, for its
 * own abort() or a crash, and called once more it would wait for a lock that it
 * has itself.  (One installed with signal() blocks only the signal that it was
 * called for.)
 */
static int
obm_handler_may_run(const sigset_t *blocked)
{
	struct sigaction sa;
	size_t i;

	if (sigismember(blocked, SIGABRT) == 1)
		return 0;
	for (i = 0; i < OBM_FAULT_SIGNALS; i++)
		if (sigismember(blocked, obm_fault_signals[i]) == 1)
			return 0;
	return sigaction(SIGABRT, NULL, &sa) != 0 ||
	    (sa.sa_handler != SIG_DFL && sa.sa_handler != SIG_IGN);
}

OBM_THREAD_VAR(int, obm_ending);	/* this thread is in obm_abort() */

/*
 * Cancellation must be disabled: the message is written with write(2), a
 * cancellation point, and a request that is pending would end the thread there,
 * with a lock held, not the program.
 *
 * OBM FIX (#76): this does itself what OpenBSD's abort() does, and calls the C
 * library's only if that did not end the program.  POSIX lets abort() write out
 * first what stdio still holds, and FreeBSD's, NetBSD's and Solaris' do.  While
 * nobody took that data (a full pipe), or, on Solaris, another thread or fork()
 * had a lock of stdio's, the program did not end, and its other threads went on
 * after an error in the heap.
 */
void
obm_abort(const char *msg, size_t len)
{
	struct sigaction dfl;
	struct timespec t0, t;
	sigset_t set, old;
	int blocked, last, late, again = obm_tget(obm_ending);
	size_t i;

	if (!obm_threads_ready()) {	/* poll(2) is a cancellation point */
		(void)!obm_write(STDERR_FILENO, msg, len);
		abort();
	}
	obm_tset(obm_ending, 1);
	/*
	 * No signal handler runs from here on until SIGABRT is on its way: it
	 * could jump out of the error, and signals would shorten the wait for
	 * a slow reader.  SIGPIPE neither, if nobody reads.
	 */
	obm_most_signals(&set);
	(void)sigemptyset(&old);
	blocked = pthread_sigmask(SIG_BLOCK, &set, &old) == 0;
	late = clock_gettime(CLOCK_MONOTONIC, &t0) != 0;
#ifdef OBM_TEST_HOOKS
	if (obm_test_pthread_call("obm_abort") != 0)
		t0.tv_sec += 1000;	/* as if no time went by */
#endif
	if (len != 0 && obm_error_message(msg, len))
		late = 1;
	/*
	 * The program's own handler comes first, but only once: one that ran
	 * into an error itself is back here.  The program's other signals are
	 * open again while it runs.  Those that waited are forgotten, but only
	 * if there was time for any (a write() to a busy disk takes long, too):
	 * a sandbox may end this thread, and not the others, for a system call
	 * that it does not expect.
	 */
	if (!again && obm_handler_may_run(&old)) {
		if (late || clock_gettime(CLOCK_MONOTONIC, &t) != 0 ||
		    (t.tv_sec - t0.tv_sec) * 1000000000LL +
		    t.tv_nsec - t0.tv_nsec > 100 * 1000)
			obm_forget_signals();
		obm_send_abort(blocked ? &old : NULL, 0);
	}
	/* no handler, or it returned: now nothing but SIGABRT gets through */
	memset(&dfl, 0, sizeof(dfl));
	dfl.sa_handler = SIG_DFL;
	(void)sigemptyset(&dfl.sa_mask);
	last = sigaction(SIGABRT, &dfl, NULL) == 0 && getpid() != 1;
	(void)sigdelset(&set, SIGABRT);
	obm_send_abort(&set, last);
	/*
	 * Solaris' libc holds signals back while fork handlers run, and once
	 * it did so for one that the program catches, blocks all others.
	 */
	(void)kill(getpid(), SIGKILL);
	/*
	 * Still here: process 1 of a container, to which Linux delivers no
	 * signal of its own.  Only the trap that ends abort() is left; it comes
	 * again and again if the program catches it and returns.
	 */
	for (i = 0; i < OBM_FAULT_SIGNALS; i++)
		(void)sigaction(obm_fault_signals[i], &dfl, NULL);
	abort();
}

/* ---- ChaCha20, keystream only (chacha_private.h) ---- */

typedef unsigned char u8;
typedef unsigned int u32;

typedef struct
{
  u32 input[16]; /* could be compressed */
} chacha_ctx;

#define U8C(v) (v##U)
#define U32C(v) (v##U)

#define U8V(v) ((u8)(v) & U8C(0xFF))
#define U32V(v) ((u32)(v) & U32C(0xFFFFFFFF))

#define ROTL32(v, n) \
  (U32V((v) << (n)) | ((v) >> (32 - (n))))

#define U8TO32_LITTLE(p) \
  (((u32)((p)[0])      ) | \
   ((u32)((p)[1]) <<  8) | \
   ((u32)((p)[2]) << 16) | \
   ((u32)((p)[3]) << 24))

#define U32TO8_LITTLE(p, v) \
  do { \
    (p)[0] = U8V((v)      ); \
    (p)[1] = U8V((v) >>  8); \
    (p)[2] = U8V((v) >> 16); \
    (p)[3] = U8V((v) >> 24); \
  } while (0)

#define ROTATE(v,c) (ROTL32(v,c))
#define XOR(v,w) ((v) ^ (w))
#define PLUS(v,w) (U32V((v) + (w)))
#define PLUSONE(v) (PLUS((v),1))

#define QUARTERROUND(a,b,c,d) \
  a = PLUS(a,b); d = ROTATE(XOR(d,a),16); \
  c = PLUS(c,d); b = ROTATE(XOR(b,c),12); \
  a = PLUS(a,b); d = ROTATE(XOR(d,a), 8); \
  c = PLUS(c,d); b = ROTATE(XOR(b,c), 7);

static const char sigma[16] = "expand 32-byte k";

static void
chacha_keysetup(chacha_ctx *x,const u8 *k,u32 kbits)
{
  const char *constants;

  x->input[4] = U8TO32_LITTLE(k + 0);
  x->input[5] = U8TO32_LITTLE(k + 4);
  x->input[6] = U8TO32_LITTLE(k + 8);
  x->input[7] = U8TO32_LITTLE(k + 12);
  /* 256-bit keys only (the 128-bit variant is not used here) */
  (void)kbits;
  k += 16;
  constants = sigma;
  x->input[8] = U8TO32_LITTLE(k + 0);
  x->input[9] = U8TO32_LITTLE(k + 4);
  x->input[10] = U8TO32_LITTLE(k + 8);
  x->input[11] = U8TO32_LITTLE(k + 12);
  x->input[0] = U8TO32_LITTLE(constants + 0);
  x->input[1] = U8TO32_LITTLE(constants + 4);
  x->input[2] = U8TO32_LITTLE(constants + 8);
  x->input[3] = U8TO32_LITTLE(constants + 12);
}

static void
chacha_ivsetup(chacha_ctx *x,const u8 *iv)
{
  x->input[12] = 0;
  x->input[13] = 0;
  x->input[14] = U8TO32_LITTLE(iv + 0);
  x->input[15] = U8TO32_LITTLE(iv + 4);
}

static __attribute__((__noinline__)) void
chacha_encrypt_blocks(chacha_ctx *x,const u8 *m,u8 *c,u32 bytes)
{
  u32 x0, x1, x2, x3, x4, x5, x6, x7, x8, x9, x10, x11, x12, x13, x14, x15;
  u32 j0, j1, j2, j3, j4, j5, j6, j7, j8, j9, j10, j11, j12, j13, j14, j15;
  u8 *ctarget = NULL;
  u8 tmp[64];
  unsigned int i;

  if (!bytes) return;

  j0 = x->input[0];
  j1 = x->input[1];
  j2 = x->input[2];
  j3 = x->input[3];
  j4 = x->input[4];
  j5 = x->input[5];
  j6 = x->input[6];
  j7 = x->input[7];
  j8 = x->input[8];
  j9 = x->input[9];
  j10 = x->input[10];
  j11 = x->input[11];
  j12 = x->input[12];
  j13 = x->input[13];
  j14 = x->input[14];
  j15 = x->input[15];

  for (;;) {
    if (bytes < 64) {
      for (i = 0;i < bytes;++i) tmp[i] = m[i];
      m = tmp;
      ctarget = c;
      c = tmp;
    }
    x0 = j0;
    x1 = j1;
    x2 = j2;
    x3 = j3;
    x4 = j4;
    x5 = j5;
    x6 = j6;
    x7 = j7;
    x8 = j8;
    x9 = j9;
    x10 = j10;
    x11 = j11;
    x12 = j12;
    x13 = j13;
    x14 = j14;
    x15 = j15;
    for (i = 20;i > 0;i -= 2) {
      QUARTERROUND( x0, x4, x8,x12)
      QUARTERROUND( x1, x5, x9,x13)
      QUARTERROUND( x2, x6,x10,x14)
      QUARTERROUND( x3, x7,x11,x15)
      QUARTERROUND( x0, x5,x10,x15)
      QUARTERROUND( x1, x6,x11,x12)
      QUARTERROUND( x2, x7, x8,x13)
      QUARTERROUND( x3, x4, x9,x14)
    }
    x0 = PLUS(x0,j0);
    x1 = PLUS(x1,j1);
    x2 = PLUS(x2,j2);
    x3 = PLUS(x3,j3);
    x4 = PLUS(x4,j4);
    x5 = PLUS(x5,j5);
    x6 = PLUS(x6,j6);
    x7 = PLUS(x7,j7);
    x8 = PLUS(x8,j8);
    x9 = PLUS(x9,j9);
    x10 = PLUS(x10,j10);
    x11 = PLUS(x11,j11);
    x12 = PLUS(x12,j12);
    x13 = PLUS(x13,j13);
    x14 = PLUS(x14,j14);
    x15 = PLUS(x15,j15);


    j12 = PLUSONE(j12);
    if (!j12) {
      j13 = PLUSONE(j13);
      /* stopping at 2^70 bytes per nonce is user's responsibility */
    }

    U32TO8_LITTLE(c + 0,x0);
    U32TO8_LITTLE(c + 4,x1);
    U32TO8_LITTLE(c + 8,x2);
    U32TO8_LITTLE(c + 12,x3);
    U32TO8_LITTLE(c + 16,x4);
    U32TO8_LITTLE(c + 20,x5);
    U32TO8_LITTLE(c + 24,x6);
    U32TO8_LITTLE(c + 28,x7);
    U32TO8_LITTLE(c + 32,x8);
    U32TO8_LITTLE(c + 36,x9);
    U32TO8_LITTLE(c + 40,x10);
    U32TO8_LITTLE(c + 44,x11);
    U32TO8_LITTLE(c + 48,x12);
    U32TO8_LITTLE(c + 52,x13);
    U32TO8_LITTLE(c + 56,x14);
    U32TO8_LITTLE(c + 60,x15);

    if (bytes <= 64) {
      if (bytes < 64) {
        for (i = 0;i < bytes;++i) ctarget[i] = c[i];
      }
      x->input[12] = j12;
      x->input[13] = j13;
      return;
    }
    bytes -= 64;
    c += 64;
  }
}

/*
 * OBM FIX (#51): the function above leaves the key it was given on the
 * stack, below its caller's frame, and nothing ever cleared it: there it
 * stayed for whoever could read the stack, a fork child, or a core dump,
 * although the state itself is kept from both.  Its own frame is
 * smaller than this; neither function may become part of its caller, or
 * the two would not use the same part of the stack.
 */
static __attribute__((__noinline__)) void
chacha_clear_stack(void)
{
	unsigned char b[1024];

	obm_explicit_bzero(b, sizeof(b));
}

static void
chacha_encrypt_bytes(chacha_ctx *x, const u8 *m, u8 *c, u32 bytes)
{
	chacha_encrypt_blocks(x, m, c, bytes);
	chacha_clear_stack();
}

static void rng_abort(const char *, size_t)
    __attribute__((__noreturn__, __noinline__, __cold__));

static void
rng_abort(const char *msg, size_t len)
{
	(void)obm_disable_cancel();		/* see obm_abort() */
	obm_abort(msg, len);
}
#define RNG_ABORT(msg)	\
	rng_abort("obsdmalloc: " msg "\n", sizeof("obsdmalloc: " msg "\n") - 1)

/*
 * OBM FIX (#52): a generator's count of the bytes left in its buffer is
 * where it reads them, and clears them, and was never checked: overwritten,
 * it made the next draw clear memory anywhere.  There is no way on.
 */
static __attribute__((__noreturn__)) void
rng_corrupt(void)
{
	RNG_ABORT("random generator's state modified");
}

/* ---- the generator (arc4random.c) ---- */

#define minimum(a, b) ((a) < (b) ? (a) : (b))


#define KEYSZ	32
#define IVSZ	8
#define BLOCKSZ	64
#define RSBUFSZ	(16*BLOCKSZ)

#define REKEY_BASE	(1024*1024) /* NB. should be a power of 2 */

/*
 * ---- Per-pool generators (obm_rng_buf) ----
 *
 * The same generator as arc4random below, with its state passed in
 * instead of global, and seeded from obm_arc4random_buf() (this file's
 * generator, or the C library's).  Each allocator pool runs one, used
 * only with that pool's lock held, so pools never contend on a shared
 * lock for their random bytes: they visit the shared generator only to
 * seed, after 1 to 2 MiB (randomised).  As arc4random does, the key is
 * replaced after every block of keystream (backtracking resistance), and
 * bytes are handed out once and cleared.  A zeroed state (fresh, or wiped
 * in a fork child) seeds itself on its next use.
 */
_Static_assert(sizeof(((struct obm_rng *)0)->chacha) == sizeof(chacha_ctx),
    "struct obm_rng: chacha state size");
_Static_assert(OBM_RNG_BUFSZ == RSBUFSZ, "struct obm_rng: buffer size");

static void
rng_init(struct obm_rng *g, const unsigned char *seed)
{
	chacha_ctx *ctx = (chacha_ctx *)g->chacha;

	chacha_keysetup(ctx, seed, KEYSZ * 8);
	chacha_ivsetup(ctx, seed + KEYSZ);
}

static void
rng_rekey(struct obm_rng *g)
{
	/* fill buf with keystream, then take the next key from its start */
	chacha_encrypt_bytes((chacha_ctx *)g->chacha, g->buf, g->buf,
	    sizeof(g->buf));
	rng_init(g, g->buf);
	memset(g->buf, 0, KEYSZ + IVSZ);
	g->have = sizeof(g->buf) - KEYSZ - IVSZ;
}

static void
rng_stir(struct obm_rng *g)
{
	unsigned char rnd[KEYSZ + IVSZ];
	uint32_t rekey_fuzz = 0;

	obm_arc4random_buf(rnd, sizeof(rnd));
	rng_init(g, rnd);
	obm_explicit_bzero(rnd, sizeof(rnd));
	g->have = 0;
	memset(g->buf, 0, sizeof(g->buf));
	/* the reseed interval should not be predictable */
	chacha_encrypt_bytes((chacha_ctx *)g->chacha, (uint8_t *)&rekey_fuzz,
	    (uint8_t *)&rekey_fuzz, sizeof(rekey_fuzz));
	g->count = REKEY_BASE + (rekey_fuzz % REKEY_BASE);
}

int
obm_rng_buf(struct obm_rng *g, void *buf, size_t n)
{
	unsigned char *out = buf, *keystream;
	int seeded = 0;
	size_t m;

	if (g->count <= n) {
		rng_stir(g);
		seeded = 1;
	}
	if (g->count <= n)
		g->count = 0;
	else
		g->count -= n;
	if (g->have > sizeof(g->buf))
		rng_corrupt();
	while (n > 0) {
		if (g->have > 0) {
			m = minimum(n, g->have);
			keystream = g->buf + sizeof(g->buf) - g->have;
			memcpy(out, keystream, m);
			memset(keystream, 0, m);
			out += m;
			n -= m;
			g->have -= m;
		}
		if (g->have == 0)
			rng_rekey(g);
	}
	return seeded;
}

#if !OBM_SYSTEM_ARC4RANDOM
/* ---- the process-wide generator: used when libc's is not ---- */

/* Marked MAP_INHERIT_ZERO, so zero'd out in fork children. */
static struct _rs {
	size_t		rs_have;	/* valid bytes at end of rs_buf */
	size_t		rs_count;	/* bytes till reseed */
} *rs;

/* Maybe be preserved in fork children, if _rs_allocate() decides. */
static struct _rsx {
	chacha_ctx	rs_chacha;	/* chacha context for random keystream */
	unsigned char		rs_buf[RSBUFSZ];	/* keystream blocks */
} *rsx;

/*
 * ---- OS glue (OpenBSD keeps this in arc4random.h) ----
 *
 * Fork safety.  OpenBSD maps the state MAP_INHERIT_ZERO, so a fork child
 * finds it zeroed (rs_count == 0) and reseeds on its next call instead
 * of repeating the parent's stream.  The same exists as
 *   Linux 4.14+:     madvise(MADV_WIPEONFORK)
 *   FreeBSD 12+:     minherit(INHERIT_ZERO)
 *   NetBSD 8+:       minherit(MAP_INHERIT_ZERO)
 *   illumos:         memcntl(MC_INHERIT_ZERO) (OBM FIX #25)
 * and these also cover children that bypass libc's fork (a raw clone
 * system call).  Elsewhere, or when the call fails (older kernels), the
 * state is zeroed by the allocator's fork handler (obm_random_forked(),
 * OBM FIX #26), and by _rs_forkdetect() when getpid() changes (a child
 * that skipped the handler).
 *
 * Locking.  One mutex, OpenBSD's _ARC4_LOCK.  The fork child
 * reinitialises it (obm_random_forked()): another thread may have held it
 * at fork().  Like the allocator's own locks, it is taken only once the
 * threads library can be used (obm_threads_ready(), obm_port.h).  OBM FIX
 * (#21): on MidnightBSD a lock taken while libthr was still setting
 * itself up started that setup again, and its calloc() aborted ("malloc
 * called while it was being set up"), with this generator chosen.
 */
static pthread_mutex_t arc4random_mtx = PTHREAD_MUTEX_INITIALIZER;

/*
 * OBM FIX (#71): this thread is in the generator.  A signal handler that
 * interrupts it there and allocates would wait for ever for the lock, or,
 * without locks yet, use a generator that is half-way.  The pools' locks
 * have the same check.
 */
OBM_THREAD_VAR(int, rs_entered);

static void
arc4_lock(void)
{
	if (obm_tget(rs_entered))
		RNG_ABORT("recursive call (from a signal handler?)");
	obm_tset(rs_entered, 1);
	/* OBM FIX (#70): it can fail */
	if (obm_threads_ready() && pthread_mutex_lock(&arc4random_mtx) != 0)
		RNG_ABORT("cannot take the random generator's lock");
}

static void
arc4_unlock(void)
{
	if (obm_threads_ready())
		pthread_mutex_unlock(&arc4random_mtx);
	obm_tset(rs_entered, 0);
}
#define _ARC4_LOCK()	arc4_lock()
#define _ARC4_UNLOCK()	arc4_unlock()

static int	rs_wipeonfork;		/* the kernel zeroes state in children */
static pid_t	rs_pid;			/* fallback: owner of the state */
static volatile sig_atomic_t rs_forked;	/* fallback: fork handler ran */

/* the state's mapping, a guard page on either side (obm_random_area()) */
static void	*rs_area;
static size_t	rs_area_len;

/*
 * OBM FIX (#52): with a guard page on either side.  OpenBSD's kernel
 * places every mapping at random; others put the program's next one right
 * below this, from where an overflow reached the counters and the key.
 */
static int
_rs_allocate(struct _rs **rsp, struct _rsx **rsxp)
{
	struct rs_state {
		struct _rs rs;
		struct _rsx rsx;
	} *p;
	int flags = MAP_ANON | MAP_PRIVATE;
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	size_t len = (sizeof(*p) + pg - 1) & ~(pg - 1);
	char *area;

#if defined(MAP_NOCORE)
	flags |= MAP_NOCORE;		/* keep the key out of core dumps */
#endif
	area = mmap(NULL, len + 2 * pg, PROT_NONE
#if defined(PROT_MPROTECT)
	    | PROT_MPROTECT(PROT_READ | PROT_WRITE)	/* OBM FIX (#12) */
#endif
	    , flags, -1, 0);
	if (area == MAP_FAILED)
		return (-1);
	if (mprotect(area + pg, len, PROT_READ | PROT_WRITE) != 0) {
		munmap(area, len + 2 * pg);
		return (-1);
	}
	p = (struct rs_state *)(area + pg);
#if defined(MADV_DONTDUMP)
	/* keep the key out of core dumps; best effort (Linux 3.4+) */
	(void)madvise(p, sizeof(*p), MADV_DONTDUMP);
#endif
	rs_wipeonfork = obm_wipe_on_fork(p, sizeof(*p)) == 0;
	rs_pid = getpid();
	rs_forked = 0;

	rs_area = area;
	rs_area_len = len + 2 * pg;
	*rsxp = &p->rsx;
	*rsp = &p->rs;
	return (0);
}

/*
 * Where the state is, guard pages included, and how long that is (NULL: not
 * set up): for obm_seal_guarded().
 */
void *
obm_random_area(size_t *len)
{
	*len = rs_area_len;
	return rs_area;
}

#ifdef OBM_TEST_HOOKS
/* Test hook (hidden): set up another state, and say where; nothing uses it. */
OBM_HIDDEN void	obm_test_random_area(uintptr_t *);

void
obm_test_random_area(uintptr_t *out)
{
	char *area = rs_area;
	size_t len = rs_area_len;
	struct _rs *r;
	struct _rsx *x;

	out[0] = out[1] = 0;
	if (_rs_allocate(&r, &x) == 0) {
		out[0] = (uintptr_t)rs_area;
		out[1] = rs_area_len;
	}
	rs_area = area;
	rs_area_len = len;
}
#endif

/* OBM FIX (#74): fork children may not inherit this, see obm_port.h. */
static void
_rs_nodump_again(void)
{
#if OBM_NODUMP_AGAIN
	int saved_errno = errno;

	(void)madvise((char *)rs_area + sysconf(_SC_PAGESIZE),
	    sizeof(*rs) + sizeof(*rsx), MADV_DONTDUMP);
	errno = saved_errno;
#endif
}

#ifdef OBM_TEST_HOOKS
/* Test hook (hidden): call f once, when the state is half cleared. */
OBM_HIDDEN void	obm_test_random_half_cleared(void (*)(void));
static void (*rs_half_cleared)(void);

void
obm_test_random_half_cleared(void (*f)(void))
{
	rs_half_cleared = f;
}
#endif

/*
 * What MAP_INHERIT_ZERO would have done.  The key and the buffered bytes
 * first, the counts that vouch for them last: if anything could draw in
 * between, and what it left there were then cleared in part, zeros would pass
 * for random bytes the other way round.  Nothing can today: signals are
 * blocked, or a handler that allocates is refused.
 */
static void
_rs_forget(void)
{
	obm_explicit_bzero(rsx, sizeof(*rsx));
#ifdef OBM_TEST_HOOKS
	if (rs_half_cleared != NULL) {
		void (*f)(void) = rs_half_cleared;

		rs_half_cleared = NULL;
		f();
	}
#endif
	obm_explicit_bzero(rs, sizeof(*rs));
}

static void
_rs_forkdetect(void)
{
	pid_t pid;

	if (rs_wipeonfork || rs == NULL)
		return;
	pid = getpid();
	if (rs_forked || pid != rs_pid) {
		rs_forked = 0;
		rs_pid = pid;
		_rs_forget();
		_rs_nodump_again();
	}
}

/*
 * In a fork child, from the allocator's fork handler.  A half set-up
 * state (another thread was mapping it when we forked: rs without rsx)
 * is forgotten; the next call maps a new one.
 *
 * OBM FIX (#26): a whole one is zeroed here and now, as the kernel's wipe
 * would have done, not at the child's first draw (_rs_forkdetect(), which
 * still runs, for children that skip this handler).  Where the kernel
 * cannot wipe (Solaris), every fork child used to hold its parent's key
 * and buffered keystream until then, from which the parent's next output
 * follows.
 */
void
obm_random_forked(void)
{
	rs_forked = 1;
	if (rs == NULL || rsx == NULL) {
		rs = NULL;
		rsx = NULL;
	} else {
		_rs_forget();
		_rs_nodump_again();
	}
	/* before the threads library is ready, nobody has used the lock */
	if (obm_threads_ready() &&
	    pthread_mutex_init(&arc4random_mtx, NULL) != 0)
		RNG_ABORT("cannot make the random generator's lock");
}

static inline void _rs_rekey(unsigned char *dat, size_t datlen);

static inline void
_rs_init(unsigned char *buf, size_t n)
{
	if (n < KEYSZ + IVSZ)
		return;

	if (rs == NULL) {
		if (_rs_allocate(&rs, &rsx) == -1)
			/* upstream: _exit(1), silently */
			RNG_ABORT("no memory for the random generator");
	}

	chacha_keysetup(&rsx->rs_chacha, buf, KEYSZ * 8);
	chacha_ivsetup(&rsx->rs_chacha, buf + KEYSZ);
}

/*
 * n bytes from the system.
 *
 * OBM FIX (#28): on GNU/Hurd, read the random device directly.  glibc's
 * getentropy() there reads it with a lock held, which fork children
 * inherit held when another thread was in it (in the program's own
 * arc4random(), say), and never reset: the child then hung for good at its
 * first malloc(), or in fork() itself.  This does what getentropy() does,
 * without the lock: the same device, looked up and read by the Hurd's own
 * calls.  Not open(): that needs a free file descriptor, and is a
 * cancellation point.  If the device is not there (a chroot), getentropy()
 * may still have it open from before.
 */
static int
_rs_entropy(unsigned char *buf, size_t n)
{
#if OBM_HAVE_HURD_IO
	int saved_errno = errno;
	file_t dev = file_name_lookup("/dev/urandom", O_RDONLY, 0);
	size_t have = 0;

	while (MACH_PORT_VALID(dev) && have < n) {
		char *p = (char *)buf + have;
		mach_msg_type_number_t got = (mach_msg_type_number_t)(n - have);
		error_t err = io_read(dev, &p, &got, -1, n - have);

		if (err == EINTR)
			continue;
		if (err != 0 || got == 0)
			break;
		if (p != (char *)buf + have) {	/* sent as pages of its own */
			if (got <= n - have)
				memcpy(buf + have, p, got);
			obm_explicit_bzero(p, got);
			vm_deallocate(mach_task_self(), (vm_address_t)p, got);
		}
		if (got > n - have)
			break;
		have += got;
	}
	if (MACH_PORT_VALID(dev))
		mach_port_deallocate(mach_task_self(), dev);
	errno = saved_errno;
	if (have == n)
		return (0);
#endif
	return (getentropy(buf, n));
}

static void
_rs_stir(void)
{
	unsigned char rnd[KEYSZ + IVSZ];
	uint32_t rekey_fuzz = 0;

	/*
	 * There is no safe way on.  Upstream: raise(SIGKILL), without a word,
	 * and with musl that ended the parent of a child made by a bare
	 * clone(2), as in obm_raise() (found by review).
	 */
	if (
#ifdef OBM_TEST_HOOKS
	    (obm_threads_ready() && obm_test_pthread_call("getentropy") != 0) ||
#endif
	    _rs_entropy(rnd, sizeof rnd) == -1)
		RNG_ABORT("the system gives no random bytes");

	if (!rs)
		_rs_init(rnd, sizeof(rnd));
	else
		_rs_rekey(rnd, sizeof(rnd));
	obm_explicit_bzero(rnd, sizeof(rnd));	/* discard source seed */

	/* invalidate rs_buf */
	rs->rs_have = 0;
	memset(rsx->rs_buf, 0, sizeof(rsx->rs_buf));

	/* rekey interval should not be predictable */
	chacha_encrypt_bytes(&rsx->rs_chacha, (uint8_t *)&rekey_fuzz,
	    (uint8_t *)&rekey_fuzz, sizeof(rekey_fuzz));
	rs->rs_count = REKEY_BASE + (rekey_fuzz % REKEY_BASE);
}

static inline void
_rs_stir_if_needed(size_t len)
{
	_rs_forkdetect();
	if (!rs || rs->rs_count <= len)
		_rs_stir();
	if (rs->rs_count <= len)
		rs->rs_count = 0;
	else
		rs->rs_count -= len;
}

static inline void
_rs_rekey(unsigned char *dat, size_t datlen)
{
	/* fill rs_buf with the keystream */
	chacha_encrypt_bytes(&rsx->rs_chacha, rsx->rs_buf,
	    rsx->rs_buf, sizeof(rsx->rs_buf));
	/* mix in optional user provided data */
	if (dat) {
		size_t i, m;

		m = minimum(datlen, KEYSZ + IVSZ);
		for (i = 0; i < m; i++)
			rsx->rs_buf[i] ^= dat[i];
	}
	/* immediately reinit for backtracking resistance */
	_rs_init(rsx->rs_buf, KEYSZ + IVSZ);
	memset(rsx->rs_buf, 0, KEYSZ + IVSZ);
	rs->rs_have = sizeof(rsx->rs_buf) - KEYSZ - IVSZ;
}

static inline void
_rs_random_buf(void *_buf, size_t n)
{
	unsigned char *buf = (unsigned char *)_buf;
	unsigned char *keystream;
	size_t m;

	_rs_stir_if_needed(n);
	if (rs->rs_have > sizeof(rsx->rs_buf))
		rng_corrupt();
	while (n > 0) {
		if (rs->rs_have > 0) {
			m = minimum(n, rs->rs_have);
			keystream = rsx->rs_buf + sizeof(rsx->rs_buf)
			    - rs->rs_have;
			memcpy(buf, keystream, m);
			memset(keystream, 0, m);
			buf += m;
			n -= m;
			rs->rs_have -= m;
		}
		if (rs->rs_have == 0)
			_rs_rekey(NULL, 0);
	}
}

static inline void
_rs_random_u32(uint32_t *val)
{
	unsigned char *keystream;

	_rs_stir_if_needed(sizeof(*val));
	if (rs->rs_have > sizeof(rsx->rs_buf))
		rng_corrupt();
	if (rs->rs_have < sizeof(*val))
		_rs_rekey(NULL, 0);
	keystream = rsx->rs_buf + sizeof(rsx->rs_buf) - rs->rs_have;
	memcpy(val, keystream, sizeof(*val));
	memset(keystream, 0, sizeof(*val));
	rs->rs_have -= sizeof(*val);
}

uint32_t
obm_arc4random(void)
{
	uint32_t val;

	_ARC4_LOCK();
	_rs_random_u32(&val);
	_ARC4_UNLOCK();
	return val;
}

void
obm_arc4random_buf(void *buf, size_t n)
{
	_ARC4_LOCK();
	_rs_random_buf(buf, n);
	_ARC4_UNLOCK();
}

/* ---- arc4random_uniform.c ---- */

/*
 * Calculate a uniformly distributed random number less than upper_bound
 * avoiding "modulo bias".
 *
 * Uniformity is achieved by generating new random numbers until the one
 * returned is outside the range [0, 2**32 % upper_bound).  This
 * guarantees the selected random number will be inside
 * [2**32 % upper_bound, 2**32) which maps back to [0, upper_bound)
 * after reduction modulo upper_bound.
 */
uint32_t
obm_arc4random_uniform(uint32_t upper_bound)
{
	uint32_t r, min;

	if (upper_bound < 2)
		return 0;

	/* 2**32 % x == (2**32 - x) % x */
	min = -upper_bound % upper_bound;

	/*
	 * This could theoretically loop forever but each retry has
	 * p > 0.5 (worst case, usually far better) of selecting a
	 * number inside the range we need, so it should rarely need
	 * to re-roll.
	 */
	for (;;) {
		r = obm_arc4random();
		if (r >= min)
			break;
	}

	return r % upper_bound;
}

#ifdef OBM_TEST_HOOKS
/*
 * Test hook (hidden): where the process-wide generator keeps its state,
 * out[0..3]: rs and its size, rsx and its size (the pointers are 0 until
 * its first use).
 */
OBM_HIDDEN void	obm_test_random_state(uintptr_t *);

void
obm_test_random_state(uintptr_t *out)
{
	out[0] = (uintptr_t)rs;
	out[1] = sizeof(*rs);
	out[2] = (uintptr_t)rsx;
	out[3] = sizeof(*rsx);
}
#endif

#elif defined(OBM_TEST_HOOKS)
/* Test hook (hidden): libc's generator is used; no state of ours (0s). */
OBM_HIDDEN void	obm_test_random_state(uintptr_t *);

void
obm_test_random_state(uintptr_t *out)
{
	out[0] = out[1] = out[2] = out[3] = 0;
}

OBM_HIDDEN void	obm_test_random_half_cleared(void (*)(void));

void
obm_test_random_half_cleared(void (*f)(void))
{
	(void)f;
}
#endif /* !OBM_SYSTEM_ARC4RANDOM */
