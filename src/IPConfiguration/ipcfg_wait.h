/*
 * ipcfg_wait.h — how ipconfigd's service threads wait (nextbsd/nextbsd#1121).
 *
 * Every wait in a service thread ends at a deadline (T1, T2, a lease's
 * expiry, a retry time) or when something it depends on changes: its stop
 * or renew flag, an address conflict, another worker letting a service ID
 * go, the daemon shutting down. Darwin's IPConfiguration arms a one-shot
 * timer for the deadline and is called back for the events. These threads
 * do the same with one condition variable: each wait sleeps until its
 * deadline, and whoever changes one of those flags calls ipcfg_wake(),
 * which wakes every waiter to look again. Nothing ticks; an idle bound
 * service sleeps until T1.
 *
 * The generation number closes the race between checking a flag and
 * going to sleep: take it with ipcfg_wake_gen() before the check, pass it
 * to ipcfg_wait(), and a wake that happened in between returns at once.
 *
 *	for (;;) {
 *		uint64_t gen = ipcfg_wake_gen();
 *
 *		if (got_term || *stop || ...)
 *			break;
 *		ipcfg_wait(gen, deadline);
 *	}
 */
#ifndef _IPCFG_WAIT_H_
#define _IPCFG_WAIT_H_

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* Wake every waiting service thread to re-check its conditions. */
void		ipcfg_wake(void);

/* The current wake generation, for ipcfg_wait(). */
uint64_t	ipcfg_wake_gen(void);

/*
 * Sleep until CLOCK_MONOTONIC second `deadline` (0: no deadline) or until
 * ipcfg_wake() moves the generation past `gen`, whichever comes first.
 */
void		ipcfg_wait(uint64_t gen, time_t deadline);

/* The same with a millisecond deadline from ipcfg_now_ms() (0: none). */
void		ipcfg_wait_ms(uint64_t gen, uint64_t deadline_ms);

/* CLOCK_MONOTONIC in seconds and in milliseconds. */
time_t		ipcfg_now(void);
uint64_t	ipcfg_now_ms(void);

/*
 * Wait until `deadline` (0: forever), returning early once the daemon is
 * shutting down or `*stop` (may be NULL) is set. True when the deadline
 * was reached with neither.
 */
bool		ipcfg_sleep_until(time_t deadline,
		    volatile sig_atomic_t *stop);

#endif /* _IPCFG_WAIT_H_ */
