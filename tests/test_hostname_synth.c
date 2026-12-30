/*
 * test_hostname_synth.c — golden cases for the shared SMBIOS hostname
 * synthesis (src/launchd/freebsd-shims/nextbsd_hostname_synth.h) used by
 * both launchd early-init and hostnamed (nextbsd/nextbsd#325).
 *
 * Host-runnable; the pure nbhs_synthesize_from() needs no kenv:
 *   cc -I src/launchd/freebsd-shims -o /tmp/t tests/test_hostname_synth.c && /tmp/t
 *
 * The (version, product) pairs are what these machines' firmware reports.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <nextbsd_hostname_synth.h>

static void
check_board(const char *version, const char *product, const char *fdt,
    const char *compatible, const char *want)
{
	char got[NBHS_NAME_MAX + 1];

	nbhs_synthesize_from(version, product, fdt, compatible, got,
	    sizeof(got));
	if (strcmp(got, want) != 0) {
		printf("HOSTNAME-SYNTH-FAIL: (%s, %s) -> '%s', want '%s'\n",
		    version ? version : "NULL", product ? product : "NULL",
		    got, want);
		assert(0);
	}
}

static void
check_fdt(const char *version, const char *product, const char *fdt,
    const char *want)
{
	check_board(version, product, fdt, NULL, want);
}

static void
check_computer(const char *version, const char *product, const char *fdt,
    const char *want)
{
	char got[NBHS_NAME_MAX + 1];

	nbhs_computer_name_from(version, product, fdt, got, sizeof(got));
	if (strcmp(got, want) != 0) {
		printf("COMPUTER-NAME-FAIL: (%s, %s, %s) -> '%s', want '%s'\n",
		    version ? version : "NULL", product ? product : "NULL",
		    fdt ? fdt : "NULL", got, want);
		assert(0);
	}
}

static void
check(const char *version, const char *product, const char *want)
{
	check_fdt(version, product, NULL, want);
}

int
main(void)
{
	/* Device tree boards have no SMBIOS: name from hw.fdt.model. */
	check_fdt(NULL, NULL, "Raspberry Pi Zero 2 W Rev 1.0",
	    "RaspberryPiZero2");
	check_fdt(NULL, NULL, "Raspberry Pi 4 Model B Rev 1.1",
	    "RaspberryPi4");
	check_fdt(NULL, NULL, "Raspberry Pi 500 Rev 1.0", "RaspberryPi500");
	check_fdt(NULL, NULL, "Raspberry Pi 5 Model B Rev 1.0",
	    "RaspberryPi5");
	check_fdt(NULL, NULL, "Raspberry Pi 3 Model B Plus Rev 1.3",
	    "RaspberryPi3");
	check_fdt(NULL, NULL, "Raspberry Pi Zero W Rev 1.1",
	    "RaspberryPiZeroW");
	/*
	 * A first word that only repeats the compatible vendor prefix is the
	 * maker, not the model.
	 */
	check_board(NULL, NULL, "Pine64 PINE A64+",
	    "pine64,pine64-plus allwinner,sun50i-a64", "PINEA64");
	check_board(NULL, NULL, "Pine64 RockPro64 v2.1", "pine64,rockpro64-v2.1",
	    "RockPro64");
	check_board(NULL, NULL, "Pine64 Pinebook Pro", "pine64,pinebook-pro",
	    "PinebookPro");
	check_board(NULL, NULL, "Radxa ROCK 5B", "radxa,rock-5b", "ROCK5B");
	check_board(NULL, NULL, "Raspberry Pi 5 Model B Rev 1.0",
	    "raspberrypi,5-model-b", "RaspberryPi5");
	check_board(NULL, NULL, "FriendlyElec NanoPi R4S",
	    "friendlyarm,nanopi-r4s", "FriendlyElecNanoPiR4S");
	/* Nothing would be left without the maker, so it stays. */
	check_board(NULL, NULL, "Pine64+", "pine64,pine64-plus", "Pine64");
	/* Non-ASCII separates words; a host label is ASCII. */
	check_fdt(NULL, NULL, "B\xc3\xb6""ard 7", "Bard7");
	/* An 80-character model stays within the limit. */
	check_fdt(NULL, NULL, "Abcdefghij Abcdefghij Abcdefghij Abcdefghij "
	    "Abcdefghij Abcdefghij Abcdefghij Abc",
	    "AbcdefghijAbcdefghijAbcdefghijAbcdefghij");
	check_fdt(NULL, NULL, "", "NextBSD");
	/* Firmware template text names nothing, whatever the maker put next. */
	check(NULL, "To Be Filled By O.E.M.", "NextBSD");
	check("Rev X.0x", "System Product Name", "NextBSD");
	check("Default string", "Default string", "NextBSD");
	check(NULL, "To be filled by O.E.M.", "NextBSD");
	check("System Version", "Not Applicable", "NextBSD");
	check(NULL, "VMware Virtual Platform", "VMware-Virtual-Platform");
	check_fdt(NULL, "Default string", "Radxa ROCK 5B", "RadxaROCK5B");

	/* The ComputerName is the model as people read it. */
	check_computer(NULL, NULL, "Pine64 PINE A64+", "Pine64 PINE A64+");
	check_computer(NULL, NULL, "Raspberry Pi 5 Model B Rev 1.0",
	    "Raspberry Pi 5 Model B");
	check_computer(NULL, NULL, "Raspberry Pi Zero 2 W Rev 1.0",
	    "Raspberry Pi Zero 2 W");
	check_computer("ThinkPad T460s", "20F9CTO1WW", NULL, "ThinkPad T460s");
	check_computer("pc-q35-10.0", "Standard PC (Q35 + ICH9, 2009)", NULL,
	    "Standard PC (Q35 + ICH9, 2009)");
	check_computer(NULL, "  VMware Virtual Platform  ", NULL,
	    "VMware Virtual Platform");
	check_computer(NULL, "To Be Filled By O.E.M.", NULL, "");
	check_computer(NULL, NULL, NULL, "");
	check_computer(NULL, NULL, "", "");
	/* At most 63 bytes, never ending in half a UTF-8 character. */
	check_computer(NULL, NULL,
	    "0123456789012345678901234567890123456789012345678901234567890"
	    "A\xc3\xb6 tail",
	    "0123456789012345678901234567890123456789012345678901234567890"
	    "A");

	/* A conflict rename of the last-resort name is not a user's choice. */
	assert(nbhs_is_machine_rename("NextBSD-2"));
	assert(nbhs_is_machine_rename("NextBSD-13"));
	assert(!nbhs_is_machine_rename("NextBSD"));
	assert(!nbhs_is_machine_rename("NextBSD-"));
	assert(!nbhs_is_machine_rename("NextBSD-2a"));
	assert(!nbhs_is_machine_rename("kitchen-2"));
	assert(!nbhs_is_machine_rename(NULL));

	/* SMBIOS wins when both exist. */
	check_fdt(NULL, "Raspberry Pi 500 Rev 1.0", "Raspberry Pi 4 Model B",
	    "Raspberry-Pi-500");
	check_fdt(NULL, NULL, NULL, "NextBSD");
	/* Stop at the model number; the board revision is not part of it. */
	check(NULL, "Raspberry Pi 500 Rev 1.0", "Raspberry-Pi-500");
	check(NULL, "Raspberry Pi 5 Model B Rev 1.0", "Raspberry-Pi-5");
	/* A screen size before the model number is skipped. */
	check("", "XPS 13 9320", "XPS-9320");
	check("Not Specified", "Latitude 7420", "Latitude-7420");
	check(NULL, "HP EliteBook 840 G8 Notebook PC", "HP-EliteBook-840");
	check("1.0", "MacBookPro15,1", "MacBookPro15");
	check(NULL, "Laptop 13 (AMD Ryzen 7040Series)", "Laptop-13");
	/* A product that is only a part number: the version names it. */
	check("ThinkPad T460s", "20F9CTO1WW", "ThinkPad-T460s");
	check("ThinkPad X1 Carbon Gen 9", "20XWCTO1WW", "ThinkPad-X1");
	/* Virtual machines: the product, not the machine type in version. */
	check("virt-10.0", "QEMU Virtual Machine", "QEMU-Virtual-Machine");
	check("pc-q35-10.0", "Standard PC (Q35 + ICH9, 2009)",
	    "Standard-PC-Q35");
	check("1.2", "VirtualBox", "VirtualBox");
	/* No number: at most three words. */
	check(NULL, "A Very Long Product Name", "A-Very-Long");
	/* Nothing usable. */
	check("1.0", "1.0", "NextBSD");
	check("", "  ", "NextBSD");
	check(NULL, NULL, "NextBSD");
	/* Capped at NBHS_SLUG_MAX. */
	check(NULL, "Supercalifragilisticexpialidociousmachineworks 1",
	    "NextBSD");
	/* Tiny output buffer is truncated, never overrun. */
	{
		char small[6];

		nbhs_synthesize_from("1.2", "VirtualBox", NULL, NULL, small,
		    sizeof(small));
		assert(strcmp(small, "Virtu") == 0);
	}
	puts("HOSTNAME-SYNTH-OK: early-init and hostnamed share one synthesis");
	return (0);
}
