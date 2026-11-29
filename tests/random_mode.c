/*
 * Prints which random generator obm_port.h selects with these compiler
 * flags: "system" (the C library's arc4random) or "embedded"
 * (obm_random.c).  check_random_source.sh compares that with what the
 * built library really links against.
 */
#include <stdio.h>

#include "../obm_port.h"

int
main(void)
{
	puts(OBM_SYSTEM_ARC4RANDOM ? "system" : "embedded");
	return 0;
}
