/*
 * nextbsd_hostname_synth.h — the single SMBIOS hostname synthesis used by
 * both launchd (PID 1 early-init, launchd_early.c) and hostnamed
 * (freebsd_synthesize_hostname, shim.c).
 *
 * Header-only, libc-only (static inline) on purpose: PID 1 must not pick up
 * another shared library just for this, and hostnamed builds in a different
 * link context. Both already have src/launchd/freebsd-shims on their include
 * path. Keeping one copy is what keeps the early hostname (the one getty's
 * first login banner caches) identical to the one hostnamed publishes later.
 * The two used to be duplicated and drifted (nextbsd/nextbsd#325).
 *
 * Algorithm (no table of vendors or machines; every rule is about the shape
 * of the value the firmware reports):
 *   1. Use smbios.system.product, unless it has no plain word in it -- only a
 *      part number such as Lenovo's "20F9CTO1WW" -- and then use
 *      smbios.system.version ("ThinkPad T460s").
 *   2. Split it into words and keep them up to and including the first
 *      model number (a word with a digit in it), then stop: "Raspberry Pi
 *      500 Rev 1.0" is "Raspberry-Pi-500". A short bare number followed by a
 *      longer model number is a size, not the model, so "XPS 13 9320" is
 *      "XPS-9320". A name with no number keeps at most NBHS_WORDS_MAX words.
 *   3. The firmware's capitalisation is kept and nothing is appended: two
 *      machines of one model on a network are told apart by mDNSResponder's
 *      own conflict renaming, as on macOS.
 *   4. No SMBIOS (ARM boards boot from a device tree): use the device tree
 *      model (sysctl hw.fdt.model, the string About This Computer shows),
 *      without its " Rev x.y" tail, cut after the model number and joined
 *      without separators: "Raspberry Pi Zero 2 W Rev 1.0" is
 *      "RaspberryPiZero2". No word limit there, or "Zero 2" would lose its
 *      2. A first word that is only the vendor prefix of the compatible
 *      string is dropped, or its digits would be taken for the model
 *      number: "Pine64 PINE A64+" is "PINEA64", not "Pine64". Signs such as
 *      "+" separate words like any other punctuation.
 *   5. Template text that board makers leave in SMBIOS ("To Be Filled By
 *      O.E.M.") counts as no value.
 *   6. No usable value at all: "NextBSD".
 *
 * The ComputerName of an unnamed machine is the same source as people read
 * it: the whole model, without the revision.
 */
#ifndef _NEXTBSD_HOSTNAME_SYNTH_H_
#define _NEXTBSD_HOSTNAME_SYNTH_H_

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#ifdef __FreeBSD__
#include <kenv.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#endif

#define NBHS_SLUG_MAX		40
#define NBHS_NAME_MAX		63	/* DNS label limit, excluding NUL */
#define NBHS_WORDS_MAX		3
#define NBHS_WORDS_SCAN		16
#define NBHS_WORDS_UNLIMITED	NBHS_WORDS_SCAN
#define NBHS_LAST_RESORT	"NextBSD"

/* A word: a run of letters and digits. */
struct nbhs_word {
	const char	*p;
	size_t		 len;
	int		 letters;
	int		 digits;
};

static inline size_t
nbhs_split(const char *raw, struct nbhs_word *w, size_t max)
{
	size_t n = 0, i;

	if (raw == NULL)
		return (0);
	while (*raw != '\0' && n < max) {
		if (!isalnum((unsigned char)*raw)) {
			raw++;
			continue;
		}
		w[n].p = raw;
		w[n].letters = w[n].digits = 0;
		for (i = 0; isalnum((unsigned char)raw[i]); i++) {
			if (isdigit((unsigned char)raw[i]))
				w[n].digits++;
			else
				w[n].letters++;
		}
		w[n].len = i;
		raw += i;
		n++;
	}
	return (n);
}

/* Has a plain word (letters only), so it names something. */
static inline int
nbhs_has_word(const struct nbhs_word *w, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (w[i].letters > 0 && w[i].digits == 0)
			return (1);
	return (0);
}

/*
 * Build the name from one firmware value. Returns its length, 0 when the
 * value has no letters at all: VirtualBox reports the bare table revision
 * "1.2" as its version, which names nothing.
 */
static inline size_t
nbhs_name_build(const char *raw, char *out, size_t outsz, size_t words_max,
    int separator)
{
	struct nbhs_word w[NBHS_WORDS_SCAN];
	size_t n, i, len = 0, kept = 0;

	if (outsz == 0)
		return (0);
	out[0] = '\0';
	n = nbhs_split(raw, w, NBHS_WORDS_SCAN);
	for (i = 0; i < n && w[i].letters == 0; i++)
		;
	if (i == n)
		return (0);
	for (i = 0; i < n; i++) {
		int model = w[i].digits > 0;

		/*
		 * A bare number of one or two digits right before a longer
		 * model number ("13" in "XPS 13 9320") is a size: skip it.
		 */
		if (model && w[i].letters == 0 && w[i].len <= 2 &&
		    i + 1 < n && w[i + 1].digits > 0 &&
		    w[i + 1].len > w[i].len)
			continue;
		if (len + (len > 0 && separator) + w[i].len > NBHS_SLUG_MAX ||
		    len + (len > 0 && separator) + w[i].len >= outsz)
			break;
		if (len > 0 && separator)
			out[len++] = separator;
		(void)memcpy(out + len, w[i].p, w[i].len);
		len += w[i].len;
		out[len] = '\0';
		if (model || ++kept == words_max)
			break;
	}
	return (len);
}

static inline size_t
nbhs_name_from(const char *raw, char *out, size_t outsz)
{
	return (nbhs_name_build(raw, out, outsz, NBHS_WORDS_MAX, '-'));
}

/* Whether a firmware value is template text rather than a name. */
static inline int
nbhs_is_placeholder(const char *raw)
{
	/* Compared as lower-case letters and digits only, as spelling varies. */
	static const char *const templates[] = {
		"allseries", "defaultstring", "none", "notapplicable",
		"notspecified", "oem", "productname", "systemname",
		"systemproductname", "systemversion", "tobefilledbyoem",
		"type1productconfigid", "unknown"
	};
	char key[64];
	size_t i, len = 0;

	if (raw == NULL) {
		return (0);
	}
	for (i = 0; raw[i] != '\0' && len < sizeof(key) - 1; i++) {
		if (isalnum((unsigned char)raw[i])) {
			key[len++] = (char)tolower((unsigned char)raw[i]);
		}
	}
	key[len] = '\0';
	for (i = 0; i < sizeof(templates) / sizeof(templates[0]); i++) {
		if (strcmp(key, templates[i]) == 0) {
			return (1);
		}
	}
	return (0);
}

/* Copy a model without its board revision, which is not part of the name. */
static inline void
nbhs_strip_revision(const char *raw, char *out, size_t outsz)
{
	char *rev;

	(void)snprintf(out, outsz, "%s", raw != NULL ? raw : "");
	rev = strstr(out, " Rev ");
	if (rev != NULL) {
		*rev = '\0';
	}
}

/*
 * Name from a device tree model. compatible is the root node's list, whose
 * first entry is "vendor,board"; it may be NULL.
 */
static inline size_t
nbhs_name_from_fdt(const char *raw, const char *compatible, char *out,
    size_t outsz)
{
	struct nbhs_word w[1];
	char model[256];
	size_t vendor, len;

	if (outsz == 0) {
		return (0);
	}
	out[0] = '\0';
	nbhs_strip_revision(raw, model, sizeof(model));
	vendor = compatible != NULL ? strcspn(compatible, ",") : 0;
	if (nbhs_split(model, w, 1) == 1 && w[0].len == vendor &&
	    strncasecmp(w[0].p, compatible, vendor) == 0) {
		len = nbhs_name_build(w[0].p + w[0].len, out, outsz,
		    NBHS_WORDS_UNLIMITED, 0);
		if (len > 0) {
			return (len);
		}
	}
	return (nbhs_name_build(model, out, outsz, NBHS_WORDS_UNLIMITED, 0));
}

/*
 * The SMBIOS value that names this machine, NULL when neither does. The
 * version stands in for a product that is only a part number, but not for a
 * template product: what such firmware puts in the version is no name either.
 */
static inline const char *
nbhs_smbios_value(const char *version, const char *product)
{
	struct nbhs_word w[NBHS_WORDS_SCAN];
	char name[NBHS_NAME_MAX + 1];
	const char *pick = product, *other;

	if (nbhs_is_placeholder(product)) {
		return (NULL);
	}
	if (nbhs_is_placeholder(version)) {
		version = NULL;
	}
	if (!nbhs_has_word(w, nbhs_split(product, w, NBHS_WORDS_SCAN)) &&
	    nbhs_has_word(w, nbhs_split(version, w, NBHS_WORDS_SCAN))) {
		pick = version;
	}
	other = pick == product ? version : product;
	if (nbhs_name_from(pick, name, sizeof(name)) != 0) {
		return (pick);
	}
	if (nbhs_name_from(other, name, sizeof(name)) != 0) {
		return (other);
	}
	return (NULL);
}

/*
 * Pure synthesis from the firmware values (any may be NULL). Writes a
 * NUL-terminated hostname of at most NBHS_NAME_MAX characters into out.
 * Kept free of kenv so it can be unit-tested off-target
 * (tests/test_hostname_synth.c).
 */
static inline void
nbhs_synthesize_from(const char *version, const char *product,
    const char *fdt_model, const char *compatible, char *out, size_t outsz)
{
	char name[NBHS_NAME_MAX + 1];
	const char *smbios;

	if (out == NULL || outsz == 0) {
		return;
	}
	smbios = nbhs_smbios_value(version, product);
	if (smbios != NULL) {
		(void)nbhs_name_from(smbios, name, sizeof(name));
	} else if (nbhs_name_from_fdt(fdt_model, compatible, name,
	    sizeof(name)) == 0) {
		(void)snprintf(name, sizeof(name), "%s", NBHS_LAST_RESORT);
	}
	(void)snprintf(out, outsz, "%s", name);
}

/*
 * The ComputerName of an unnamed machine: the model as people read it, at
 * most NBHS_NAME_MAX bytes (the limit of a Bonjour service name). Empty when
 * the firmware names no model.
 */
static inline void
nbhs_computer_name_from(const char *version, const char *product,
    const char *fdt_model, char *out, size_t outsz)
{
	char model[256];
	const char *raw;
	size_t i, len = 0, max;

	if (out == NULL || outsz == 0) {
		return;
	}
	out[0] = '\0';
	raw = nbhs_smbios_value(version, product);
	nbhs_strip_revision(raw != NULL ? raw : fdt_model, model,
	    sizeof(model));
	max = outsz - 1 < NBHS_NAME_MAX ? outsz - 1 : NBHS_NAME_MAX;
	for (i = 0; model[i] != '\0' && len < max; i++) {
		/* Control characters and runs of blanks are firmware noise. */
		if ((unsigned char)model[i] <= ' ' || model[i] == 0x7f) {
			if (len > 0 && out[len - 1] != ' ') {
				out[len++] = ' ';
			}
			continue;
		}
		out[len++] = model[i];
	}
	/* Cut between UTF-8 characters, never inside one. */
	if (((unsigned char)model[i] & 0xc0) == 0x80) {
		while (len > 0 && ((unsigned char)out[len - 1] & 0xc0) == 0x80) {
			len--;
		}
		if (len > 0) {
			len--;
		}
	}
	while (len > 0 && out[len - 1] == ' ') {
		len--;
	}
	out[len] = '\0';
}

/*
 * Whether a stored ComputerName is the Bonjour conflict rename of the
 * last-resort name ("NextBSD-2"), which hostnamed used to save as if the
 * user had chosen it.
 */
static inline int
nbhs_is_machine_rename(const char *name)
{
	const size_t stem = sizeof(NBHS_LAST_RESORT "-") - 1;
	size_t digits;

	if (name == NULL || strncmp(name, NBHS_LAST_RESORT "-", stem) != 0) {
		return (0);
	}
	digits = strspn(name + stem, "0123456789");
	return (digits > 0 && name[stem + digits] == '\0');
}

#ifdef __FreeBSD__
static inline const char *
nbhs_read_kenv(const char *key, char *buf, size_t bufsz)
{
	int n;

	if (bufsz == 0 || bufsz > INT_MAX)
		return (NULL);
	n = kenv(KENV_GET, key, buf, (int)bufsz);
	if (n <= 0)
		return (NULL);
	buf[bufsz - 1] = '\0';
	return (buf);
}

static inline const char *
nbhs_read_sysctl(const char *name, char *buf, size_t bufsz)
{
	size_t len = bufsz - 1;

	if (sysctlbyname(name, buf, &len, NULL, 0) != 0 || len == 0) {
		return (NULL);
	}
	buf[len] = '\0';
	return (buf);
}

/* Synthesize the hostname from this machine's SMBIOS kenv values, or from
 * the device tree where there is no SMBIOS. */
static inline void
nbhs_synthesize(char *out, size_t outsz)
{
	char version[256], product[256], fdt[256], compatible[256];

	nbhs_synthesize_from(
	    nbhs_read_kenv("smbios.system.version", version, sizeof(version)),
	    nbhs_read_kenv("smbios.system.product", product, sizeof(product)),
	    nbhs_read_sysctl("hw.fdt.model", fdt, sizeof(fdt)),
	    nbhs_read_sysctl("hw.fdt.compatible", compatible,
	    sizeof(compatible)), out, outsz);
}

/* This machine's default ComputerName, empty when it has no model. */
static inline void
nbhs_computer_name(char *out, size_t outsz)
{
	char version[256], product[256], fdt[256];

	nbhs_computer_name_from(
	    nbhs_read_kenv("smbios.system.version", version, sizeof(version)),
	    nbhs_read_kenv("smbios.system.product", product, sizeof(product)),
	    nbhs_read_sysctl("hw.fdt.model", fdt, sizeof(fdt)), out, outsz);
}
#endif /* __FreeBSD__ */

#endif /* _NEXTBSD_HOSTNAME_SYNTH_H_ */
