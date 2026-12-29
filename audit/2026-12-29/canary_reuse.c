/*
 * Finding 4: can a block's next owner read the canary its last one left,
 * and is it valid again later?   canary_reuse REQUEST SLOT
 * REQUEST and SLOT must be served from the same size of slot.
 * Exit 0: not readable.  Exit 1: readable, and an overflow that writes it
 * back is not detected.  Exit 3: the slot was not handed out again (chance:
 * run it again).  An abort means the overflow was caught.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KEEP	600
#define TRIES	60000

static void *keep[KEEP];
static unsigned char *got[TRIES];

/* allocate until the block at address "at" comes back; its index or -1 */
static int
grab(size_t size, uintptr_t at)
{
	int i;

	for (i = 0; i < TRIES; i++)
		if ((uintptr_t)(got[i] = malloc(size)) == at)
			return i;
	return -1;
}

/* push freed chunks out of the delayed-free list */
static void
churn(size_t size)
{
	int i;

	for (i = 0; i < 400; i++)
		free(malloc(size));
}

int
main(int argc, char **argv)
{
	unsigned char canary[32], seen[32], *p;
	size_t req, slot, len, n = 0;
	uintptr_t at;
	int i, h;

	if (argc != 3)
		return 2;
	req = strtoul(argv[1], NULL, 0);
	slot = strtoul(argv[2], NULL, 0);
	len = slot - req > sizeof(canary) ? sizeof(canary) : slot - req;
	for (i = 0; i < KEEP; i++)
		keep[i] = malloc(slot);
	p = malloc(req);
	at = (uintptr_t)p;
	memcpy(canary, p + req, len);	/* only to compare with, below */
	memset(p, 'A', req);
	free(p);
	churn(req);

	/* the next owner reads its own, uninitialised block */
	if ((h = grab(slot, at)) < 0)
		return 3;
	memcpy(seen, got[h] + req, len);
	while (n < len && seen[n] == canary[n])
		n++;
	printf("%zu of %zu canary bytes readable; ", n, len);
	fflush(stdout);
	if (n == 0) {
		printf("ok\n");
		return 0;
	}
	for (i = 0; i <= h; i++)
		free(got[i]);
	churn(slot);

	/* a later owner of the slot overflows with what was read */
	if ((h = grab(req, at)) < 0)
		return 3;
	memcpy(got[h] + req, seen, n);
	free(got[h]);
	churn(req);
	printf("overflow of %zu bytes NOT detected\n", n);
	return 1;
}
