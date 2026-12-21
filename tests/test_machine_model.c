/*
 * Copyright (c) 2026 Simon Peter
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * test_machine_model.c - golden cases for the announced machine model
 * (src/launchd/freebsd-shims/nextbsd_machine_model.h).
 *
 * Host-runnable; the pure nbmm_model_from() needs no kenv or sysctl:
 *   cc -I src/launchd/freebsd-shims -o /tmp/t tests/test_machine_model.c && /tmp/t
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "nextbsd_machine_model.h"

static void
expect(const char *product, const char *fdt, const char *cpu, const char *want)
{
	char out[256];

	nbmm_model_from(product, fdt, cpu, out, sizeof(out));
	if (strcmp(out, want) != 0) {
		fprintf(stderr, "FAIL: (%s, %s, %s) -> \"%s\", want \"%s\"\n",
		    product ? product : "NULL", fdt ? fdt : "NULL",
		    cpu ? cpu : "NULL", out, want);
		assert(0);
	}
}

int
main(void)
{
	expect(NULL, "Raspberry Pi Zero 2 W Rev 1.0", "ARM Cortex-A53 r0p4",
	    "Raspberry Pi Zero 2 W");
	expect("None", "Raspberry Pi 4 Model B Rev 1.1", "ARM Cortex-A72 r0p3",
	    "Raspberry Pi 4 Model B");
	expect(NULL, "Raspberry Pi 5 Model B Rev 1.0", NULL,
	    "Raspberry Pi 5 Model B");
	expect("MacBookPro15,1", NULL, "Intel(R) Core(TM) i7", "MacBookPro15,1");
	expect("Raspberry Pi 500", "Raspberry Pi 500 Rev 1.0", NULL,
	    "Raspberry Pi 500");
	expect("", NULL, "ARM Cortex-A72 r0p3", "ARM Cortex-A72 r0p3");
	expect(NULL, NULL, NULL, "NextBSD");
	puts("MACHINE-MODEL-OK");
	return (0);
}
