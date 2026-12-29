/*
 * Is the library built with the CPU's branch protection?  Run by
 * tests/check_branch.sh, preloaded with the library and compiled with the
 * same flags.
 *
 * 1. Every public function starts with an instruction that an indirect
 *    branch may land on (x86_64: endbr64; aarch64: bti, or the signing of
 *    the return address, which counts as one).  A processor that enforces
 *    it refuses to land anywhere else, so corrupted function pointers
 *    cannot reach the middle of a function.
 * 2. The loader turns the CPU's feature on only for files marked for it
 *    (x86_64's shadow stack: only if every file in the process is).  The
 *    linker marks a file only if all of its parts are, the C library's
 *    start-up files included, which not every system's are.  This program
 *    is the control: whatever mark it has, the library must have too.
 *
 * Exit: 0 yes; 1 no; 3 yes, but the control has no mark, so there is none
 * to expect; 77 this test does not know the processor; 78 the compiler took
 * the flag, but gave this program's own functions no landing pads either
 * (NetBSD 11.1's gcc 12.5).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#if defined(__has_include)
#if __has_include(<link.h>)
#include <link.h>
#define HAVE_PHDR
#endif
#endif

#ifndef PT_GNU_PROPERTY
#define PT_GNU_PROPERTY	0x6474e553
#endif

/* as in tests/check_exports.sh, without the variable malloc_options */
static const char *const api[] = {
	"aligned_alloc", "calloc", "calloc_conceal", "free",
	"free_aligned_sized", "free_sized", "freezero", "malloc",
	"malloc_conceal", "malloc_usable_size", "memalign",
	"posix_memalign", "pvalloc", "realloc", "reallocarray",
	"recallocarray", "valloc",
};

/* 1: a branch may land on this instruction; 0: no; -1: unknown CPU */
static int
is_landing_pad(const void *p)
{
	const unsigned char *b = p;
	/* little-endian on both, on big-endian aarch64 too */
	uint32_t insn = b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 |
	    (uint32_t)b[3] << 24;

	(void)insn;
#if defined(__x86_64__)
	return insn == 0xfa1e0ff3;		/* endbr64 */
#elif defined(__aarch64__)
	return insn == 0xd503245f ||		/* bti c */
	    insn == 0xd50324df ||		/* bti jc */
	    insn == 0xd503233f ||		/* paciasp */
	    insn == 0xd503237f;			/* pacibsp */
#else
	return -1;
#endif
}

/* what this compiler makes of the flag; its address is taken in main() */
int control(int);

__attribute__((__noinline__)) int
control(int x)
{
	return x + 1;
}

#ifdef HAVE_PHDR
#if defined(__x86_64__)
#define FEATURE_1_AND	0xc0000002U	/* bit 0: IBT, 1: shadow stack */
#else
#define FEATURE_1_AND	0xc0000000U	/* aarch64: bit 0: BTI, 1: PAC */
#endif

struct marks {
	uintptr_t	addr;		/* in: an address in the object */
	uint32_t	bits;		/* out: its marks */
	int		found;
};

/* the feature bits in a .note.gnu.property at p, n bytes long */
static uint32_t
property_bits(const unsigned char *p, size_t n)
{
	uint32_t w[4], len, bits = 0;
	size_t at = 16;			/* name size, size, type, "GNU" */

	if (n < 16)
		return 0;
	memcpy(w, p, sizeof(w));
	if (w[0] != 4 || w[2] != 5 || memcmp(p + 12, "GNU", 4) != 0)
		return 0;
	if (w[1] + (size_t)16 < n)
		n = w[1] + (size_t)16;
	while (at + 12 <= n) {
		memcpy(w, p + at, 12);
		len = w[1];
		if (w[0] == FEATURE_1_AND && len == 4)
			bits = w[2];
		at += 8 + (((size_t)len + 7) & ~(size_t)7);
	}
	return bits;
}

static int
get_marks(struct dl_phdr_info *info, size_t size, void *arg)
{
	struct marks *m = arg;
	uintptr_t lo;
	uint32_t bits = 0;
	int i, mine = 0;

	(void)size;
	for (i = 0; i < info->dlpi_phnum; i++) {
		lo = info->dlpi_addr + info->dlpi_phdr[i].p_vaddr;
		if (info->dlpi_phdr[i].p_type == PT_LOAD && m->addr >= lo &&
		    m->addr < lo + info->dlpi_phdr[i].p_memsz)
			mine = 1;
		if (info->dlpi_phdr[i].p_type == PT_GNU_PROPERTY)
			bits = property_bits((const unsigned char *)lo,
			    info->dlpi_phdr[i].p_memsz);
	}
	if (!mine)
		return 0;
	m->bits = bits;
	m->found = 1;
	return 1;
}
#endif

int
main(void)
{
	size_t i;
	int bad = 0, pad;
	void *f = NULL;

	for (i = 0; i < sizeof(api) / sizeof(api[0]); i++) {
		f = dlsym(RTLD_DEFAULT, api[i]);
		if (f == NULL) {
			printf("    no %s: is the library preloaded?\n",
			    api[i]);
			return 1;
		}
		pad = is_landing_pad(f);
		if (pad < 0)
			return 77;
		if (!pad) {
			printf("    %s() does not start with a landing pad\n",
			    api[i]);
			bad = 1;
		}
	}
	if (bad) {
		int (*volatile c)(int) = control;

		return is_landing_pad((const void *)(uintptr_t)c) ? 1 : 78;
	}
#ifdef HAVE_PHDR
	{
		struct marks lib = { (uintptr_t)f, 0, 0 };
		struct marks me = { (uintptr_t)&api, 0, 0 };

		dl_iterate_phdr(get_marks, &lib);
		dl_iterate_phdr(get_marks, &me);
		if (!lib.found || !me.found) {
			printf("    cannot find the library or the program\n");
			return 1;
		}
		if ((lib.bits & me.bits) != me.bits) {
			printf("    the library's CPU feature marks are %#x, "
			    "this program's %#x\n", (unsigned)lib.bits,
			    (unsigned)me.bits);
			return 1;
		}
		return me.bits != 0 ? 0 : 3;
	}
#else
	return 3;
#endif
}
