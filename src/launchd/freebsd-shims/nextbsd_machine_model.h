/*
 * Copyright (c) 2026 Simon Peter
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * nextbsd_machine_model.h - the machine model a NextBSD host announces on
 * the network: the "model=" TXT of mDNSResponder's _device-info record and
 * of _nextbsd-admin (sshd-mdns-register), and serveradmin's status.
 *
 * Header-only and libc-only (static inline) for the same reason as
 * nextbsd_hostname_synth.h: the three users build in different link
 * contexts, and one copy keeps them saying the same thing.
 *
 * Order:
 *   1. smbios.system.product, as macOS announces its hardware model (the
 *      Mac model identifier on Apple hardware, "Latitude 7420" on a PC).
 *      Firmware that has no product fills in template text ("None").
 *   2. The device tree model (sysctl hw.fdt.model), which ARM boards such
 *      as the Raspberry Pi have instead of SMBIOS, without its " Rev x.y"
 *      tail: the board revision says nothing a browser can use, and the
 *      same model would otherwise show up as several kinds of machine.
 *      "Raspberry Pi Zero 2 W Rev 1.0" is "Raspberry Pi Zero 2 W".
 *   3. hw.model, the CPU name: still better than nothing on a board that
 *      has neither.
 *   4. "NextBSD".
 */
#ifndef _NEXTBSD_MACHINE_MODEL_H_
#define _NEXTBSD_MACHINE_MODEL_H_

#include <stdio.h>
#include <string.h>

#include "nextbsd_hostname_synth.h"

#ifdef __FreeBSD__
#include <sys/types.h>
#include <sys/sysctl.h>
#include <kenv.h>
#endif

#define NBMM_LAST_RESORT "NextBSD"

/* Pure choice between the values (any may be NULL); unit-testable. */
static inline void
nbmm_model_from(const char *product, const char *fdt_model,
    const char *cpu_model, char *out, size_t outsz)
{
	char *rev;

	if (out == NULL || outsz == 0) {
		return;
	}
	if (product != NULL && product[0] != '\0' &&
	    !nbhs_is_placeholder(product)) {
		(void)snprintf(out, outsz, "%s", product);
	} else if (fdt_model != NULL && fdt_model[0] != '\0') {
		(void)snprintf(out, outsz, "%s", fdt_model);
		rev = strstr(out, " Rev ");
		if (rev != NULL) {
			*rev = '\0';
		}
	} else if (cpu_model != NULL && cpu_model[0] != '\0') {
		(void)snprintf(out, outsz, "%s", cpu_model);
	} else {
		(void)snprintf(out, outsz, "%s", NBMM_LAST_RESORT);
	}
}

#ifdef __FreeBSD__
static inline const char *
nbmm_sysctl_string(const char *name, char *buf, size_t bufsz)
{
	size_t len = bufsz - 1;

	if (bufsz < 2 || sysctlbyname(name, buf, &len, NULL, 0) != 0 ||
	    len == 0) {
		return (NULL);
	}
	buf[len] = '\0';
	return (buf);
}

/* This machine's model, per the order above. */
static inline void
nbmm_model(char *out, size_t outsz)
{
	char product[256], fdt[256], cpu[256];
	const char *productp = NULL;

	if (kenv(KENV_GET, "smbios.system.product", product,
	    (int)sizeof(product)) > 0) {
		product[sizeof(product) - 1] = '\0';
		productp = product;
	}
	nbmm_model_from(productp,
	    nbmm_sysctl_string("hw.fdt.model", fdt, sizeof(fdt)),
	    nbmm_sysctl_string("hw.model", cpu, sizeof(cpu)), out, outsz);
}
#endif /* __FreeBSD__ */

#endif /* _NEXTBSD_MACHINE_MODEL_H_ */
