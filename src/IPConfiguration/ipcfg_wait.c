/*
 * ipcfg_wait.c — one-shot waits for ipconfigd's service threads
 * (nextbsd/nextbsd#1121). See ipcfg_wait.h.
 */
#include "ipcfg_wait.h"

#include <errno.h>
#include <pthread.h>

extern volatile sig_atomic_t got_term;

static pthread_once_t	g_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t	g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t	g_cond;
static uint64_t		g_gen;

static void
wait_init(void)
{
	pthread_condattr_t ca;

	(void)pthread_condattr_init(&ca);
	(void)pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	(void)pthread_cond_init(&g_cond, &ca);
	(void)pthread_condattr_destroy(&ca);
}

time_t
ipcfg_now(void)
{
	struct timespec ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec);
}

uint64_t
ipcfg_now_ms(void)
{
	struct timespec ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

void
ipcfg_wake(void)
{
	(void)pthread_once(&g_once, wait_init);
	(void)pthread_mutex_lock(&g_lock);
	g_gen++;
	(void)pthread_cond_broadcast(&g_cond);
	(void)pthread_mutex_unlock(&g_lock);
}

uint64_t
ipcfg_wake_gen(void)
{
	uint64_t gen;

	(void)pthread_once(&g_once, wait_init);
	(void)pthread_mutex_lock(&g_lock);
	gen = g_gen;
	(void)pthread_mutex_unlock(&g_lock);
	return (gen);
}

void
ipcfg_wait_ms(uint64_t gen, uint64_t deadline_ms)
{
	struct timespec ts;

	(void)pthread_once(&g_once, wait_init);
	ts.tv_sec = (time_t)(deadline_ms / 1000);
	ts.tv_nsec = (long)(deadline_ms % 1000) * 1000000L;
	(void)pthread_mutex_lock(&g_lock);
	while (g_gen == gen) {
		if (deadline_ms == 0) {
			(void)pthread_cond_wait(&g_cond, &g_lock);
		} else if (pthread_cond_timedwait(&g_cond, &g_lock, &ts) ==
		    ETIMEDOUT) {
			break;
		}
	}
	(void)pthread_mutex_unlock(&g_lock);
}

void
ipcfg_wait(uint64_t gen, time_t deadline)
{
	ipcfg_wait_ms(gen, deadline == 0 ? 0 : (uint64_t)deadline * 1000);
}

bool
ipcfg_sleep_until(time_t deadline, volatile sig_atomic_t *stop)
{
	for (;;) {
		uint64_t gen = ipcfg_wake_gen();

		if (got_term || (stop != NULL && *stop))
			return (false);
		if (deadline != 0 && ipcfg_now() >= deadline)
			return (true);
		ipcfg_wait(gen, deadline);
	}
}
