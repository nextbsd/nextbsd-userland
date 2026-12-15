/*
 * Copyright (c) 2026 Simon Peter
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * fand: steps the Raspberry Pi 5 Active Cooler by SoC temperature, the way
 * Linux does (nextbsd/nextbsd-kernel#112).
 *
 * Linux reads the trip points and fan levels from the board's device tree
 * (cpu-thermal trips, cooling_fan cooling-levels) and a step_wise governor
 * raises the fan one level whenever a trip is reached and lowers it once the
 * temperature is hysteresis below that trip. Neither belongs in the kernel
 * here, so the same numbers are compiled in.
 *
 * The fan is PWM channel 3 of the RP1's second PWM block, an inverted 24 kHz
 * signal (the board drives the fan input through a transistor). A PWM that
 * is merely disabled does not mean full speed: once the pin belongs to the
 * PWM block, a disabled channel stops the fan. So everything that goes wrong
 * here (no temperature reading, a termination signal) ends with the channel
 * left running at full duty, never stopped.
 */

#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>

#include <stdbool.h>

#include <dev/pwm/pwmc.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define	FAN_DEVICE	"/dev/pwm/pwmc0.3"
#define	FAN_PERIOD_NS	41566		/* ~24 kHz, from the board's device tree */
#define	FAN_MAX_DUTY	255		/* cooling-levels are out of 255 */
#define	POLL_SECONDS	2
#define	TEMP_FAILURES	3		/* unreadable this often: full speed */

#define	NLEVELS		5
#define	NTRIPS		(NLEVELS - 1)

/* cpu-tepid, cpu-warm, cpu-hot, cpu-vhot of the Pi 5 device tree, in m°C. */
static const int trip_mC[NTRIPS] = { 50000, 60000, 67500, 75000 };
#define	HYSTERESIS_MC	5000
/* cooling-levels: level 0 is off, level n is reached at trip n - 1. */
static const int level_duty[NLEVELS] = { 0, 75, 125, 175, 250 };

static volatile sig_atomic_t quit;

static void
on_signal(int sig)
{

	(void)sig;
	quit = 1;
}

static bool
board_has_fan(void)
{
	char compat[256];
	size_t len = sizeof(compat);

	/* The Pi 5 B has the header; the Pi 500 and CM5 do not. */
	if (sysctlbyname("hw.fdt.compatible", compat, &len, NULL, 0) != 0)
		return (false);
	return (strstr(compat, "raspberrypi,5-model-b") != NULL);
}

/*
 * The SoC temperature in m°C, or -1. The firmware's sysctl is an integer in
 * tenths of a kelvin (what sysctl(8) prints as "55.9C").
 */
static int
read_temperature(void)
{
	int deci_kelvin;
	size_t len = sizeof(deci_kelvin);

	if (sysctlbyname("dev.bcm2835_firmware.0.temperature", &deci_kelvin,
	    &len, NULL, 0) != 0 || len != sizeof(deci_kelvin))
		return (-1);
	return (deci_kelvin * 100 - 273150);
}

static int
fan_set(int fd, int duty)
{
	struct pwm_state st;

	memset(&st, 0, sizeof(st));
	st.period = FAN_PERIOD_NS;
	st.duty = (u_int)((uint64_t)FAN_PERIOD_NS * duty / FAN_MAX_DUTY);
	st.flags = PWM_POLARITY_INVERTED;
	st.enable = true;
	return (ioctl(fd, PWMSETSTATE, &st));
}

/* Full duty: what the fan gets when nothing is controlling it. */
static void
fan_full(int fd)
{

	(void)fan_set(fd, FAN_MAX_DUTY);
}

/* step_wise: up past a trip, down once hysteresis below the trip under. */
static int
next_level(int level, int temp_mC)
{

	while (level < NLEVELS - 1 && temp_mC >= trip_mC[level])
		level++;
	while (level > 0 && temp_mC < trip_mC[level - 1] - HYSTERESIS_MC)
		level--;
	return (level);
}

int
main(int argc, char **argv __unused)
{
	struct sigaction sa;
	int failures, fd, level, shown, temp;

	if (argc != 1) {
		fprintf(stderr, "usage: fand\n");
		return (2);
	}

	/* Nothing to do is not a failure: launchd must not restart it. */
	if (!board_has_fan())
		return (0);
	fd = open(FAN_DEVICE, O_RDWR);
	if (fd < 0) {
		/*
		 * A kernel without the fan's PWM channel has nothing for fand
		 * to do; failing here would have launchd restart it forever.
		 */
		if (errno == ENOENT) {
			warnx("%s: no fan channel in this kernel", FAN_DEVICE);
			return (0);
		}
		err(1, "%s", FAN_DEVICE);
	}

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	level = 0;
	shown = -1;
	failures = 0;
	while (!quit) {
		temp = read_temperature();
		if (temp < 0) {
			if (++failures == TEMP_FAILURES) {
				warnx("temperature unreadable, fan at full speed");
				fan_full(fd);
				shown = -1;
			}
		} else {
			failures = 0;
			level = next_level(level, temp);
			if (level != shown) {
				if (fan_set(fd, level_duty[level]) != 0) {
					warn("%s", FAN_DEVICE);
					fan_full(fd);
					return (1);
				}
				printf("%d.%dC: fan level %d (%d/%d)\n",
				    temp / 1000, (temp % 1000) / 100, level,
				    level_duty[level], FAN_MAX_DUTY);
				fflush(stdout);
				shown = level;
			}
		}
		sleep(POLL_SECONDS);
	}
	fan_full(fd);
	close(fd);
	return (0);
}
