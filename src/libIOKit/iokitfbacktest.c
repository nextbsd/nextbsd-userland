/*
 * iokitfbacktest: IOServiceAcknowledgeNotification round trip on an
 * IOFramebuffer (nextbsd/nextbsd#1066, E93).
 *
 * An IOFramebuffer's connect counter sends one kIOMessageServiceIsSuspended
 * (argument[0] = 1, argument[1] = the count, its reference) per display
 * change and holds further ones until a client acknowledges that reference.
 * This test watches IOBootFramebuffer with kIOGeneralInterest, counts
 * changes with the kernel's hw.iokit.framebuffer.test_connect_change
 * affordance, and checks:
 *   - one change gives one message;
 *   - more changes while it is outstanding give no message;
 *   - IOServiceAcknowledgeNotification with a stale reference is refused;
 *   - acknowledging the outstanding one brings exactly one follow-up with
 *     the newest count;
 *   - acknowledging that leaves nothing pending.
 *
 * Emits exactly one marker:
 *   IOFBACK-OK    the round trip behaved as above
 *   IOFBACK-FAIL  something didn't
 *   IOFBACK-SKIP  no IOBootFramebuffer or no test sysctl (a kernel without
 *                 nextbsd-kernel#502, or a machine with no console
 *                 framebuffer, such as arm64 virt), or no IOREGIOCACK
 *
 * Needs root (the sysctl is root only). Each wait is bounded by a dispatch
 * semaphore timeout so a broken kernel can't hang the boot test.
 */
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>

#include <sys/types.h>
#include <sys/sysctl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define	WAIT_NS		(3 * NSEC_PER_SEC)
#define	QUIET_NS	(500 * NSEC_PER_MSEC)

static dispatch_semaphore_t g_sem;
static _Atomic uint64_t g_ref;
static atomic_int g_msgs;

static void
fb_interest(void *refcon __unused, io_service_t service __unused,
    uint32_t type, void *arg)
{
	IOServiceInterestMessageArgument *a = arg;

	if (type != kIOMessageServiceIsSuspended || a == NULL)
		return;
	if (a->argument[0] != 1)
		return;
	atomic_store(&g_ref, a->argument[1]);
	atomic_fetch_add(&g_msgs, 1);
	dispatch_semaphore_signal(g_sem);
}

static int
count_change(uint64_t id)
{
	return (sysctlbyname("hw.iokit.framebuffer.test_connect_change", NULL,
	    NULL, &id, sizeof(id)));
}

static bool
wait_msg(int64_t ns)
{
	return (dispatch_semaphore_wait(g_sem,
	    dispatch_time(DISPATCH_TIME_NOW, ns)) == 0);
}

/* The IOFramebuffer whose registry id is `id', IOBootFramebuffer. */
static io_service_t
boot_fb(uint64_t id)
{
	io_iterator_t it;
	io_service_t s, found;
	uint64_t sid;

	if (IOServiceGetMatchingServices(kIOMainPortDefault,
	    IOServiceMatching("IOFramebuffer"), &it) != KERN_SUCCESS)
		return (IO_OBJECT_NULL);
	found = IO_OBJECT_NULL;
	while ((s = IOIteratorNext(it)) != IO_OBJECT_NULL) {
		if (found == IO_OBJECT_NULL &&
		    IORegistryEntryGetRegistryEntryID(s, &sid) == KERN_SUCCESS &&
		    sid == id) {
			found = s;
			continue;
		}
		IOObjectRelease(s);
	}
	IOObjectRelease(it);
	return (found);
}

#define	FAIL(...) do {							\
	printf("IOFBACK-FAIL: " __VA_ARGS__);				\
	printf("\n");							\
	return (1);							\
} while (0)

int
main(void)
{
	IONotificationPortRef port;
	io_service_t fb;
	io_object_t note;
	dispatch_queue_t q;
	uint64_t id, ref1, ref2;
	size_t len;
	kern_return_t kr;
	int i;

	id = 0;
	len = sizeof(id);
	if (sysctlbyname("hw.iokit.framebuffer.boot", &id, &len, NULL, 0) != 0 ||
	    id == 0) {
		printf("IOFBACK-SKIP: no IOBootFramebuffer on this kernel or "
		    "machine\n");
		return (0);
	}
	fb = boot_fb(id);
	if (fb == IO_OBJECT_NULL)
		FAIL("hw.iokit.framebuffer.boot is %ju but no IOBootFramebuffer "
		    "matches", (uintmax_t)id);

	g_sem = dispatch_semaphore_create(0);
	port = IONotificationPortCreate(kIOMainPortDefault);
	q = dispatch_queue_create("org.nextbsd.iokitfbacktest", NULL);
	if (port == NULL || q == NULL)
		FAIL("IONotificationPortCreate");
	IONotificationPortSetDispatchQueue(port, q);
	kr = IOServiceAddInterestNotification(port, fb, kIOGeneralInterest,
	    fb_interest, NULL, &note);
	if (kr == kIOReturnUnsupported) {
		printf("IOFBACK-SKIP: no interest notifications on this "
		    "kernel\n");
		return (0);
	}
	if (kr != KERN_SUCCESS)
		FAIL("IOServiceAddInterestNotification: 0x%x", kr);

	/*
	 * A change counted before this watch existed is taken as seen, so
	 * the first message here is ours. Another client may hold one
	 * outstanding already (nothing ships one for IOBootFramebuffer);
	 * then our first change brings nothing until it answers.
	 */
	if (count_change(id) != 0) {
		printf("IOFBACK-SKIP: no hw.iokit.framebuffer."
		    "test_connect_change\n");
		return (0);
	}
	if (!wait_msg(WAIT_NS))
		FAIL("no kIOMessageServiceIsSuspended after one change");
	ref1 = atomic_load(&g_ref);

	kr = IOServiceAcknowledgeNotification(fb, ref1 + 1000);
	if (kr == kIOReturnUnsupported) {
		printf("IOFBACK-SKIP: kernel without IOREGIOCACK\n");
		return (0);
	}
	if (kr != kIOReturnBadArgument)
		FAIL("ack of a wrong reference gave 0x%x, want "
		    "kIOReturnBadArgument", kr);

	for (i = 0; i < 3; i++)
		if (count_change(id) != 0)
			FAIL("test_connect_change");
	if (wait_msg(QUIET_NS))
		FAIL("a second message while the first is outstanding");

	if ((kr = IOServiceAcknowledgeNotification(fb, ref1)) != KERN_SUCCESS)
		FAIL("ack(%ju) gave 0x%x", (uintmax_t)ref1, kr);
	if (!wait_msg(WAIT_NS))
		FAIL("no follow-up after the acknowledgement");
	ref2 = atomic_load(&g_ref);
	if (ref2 != ref1 + 3)
		FAIL("follow-up carries %ju, want %ju", (uintmax_t)ref2,
		    (uintmax_t)(ref1 + 3));
	if ((kr = IOServiceAcknowledgeNotification(fb, ref2)) != KERN_SUCCESS)
		FAIL("ack(%ju) gave 0x%x", (uintmax_t)ref2, kr);
	if (wait_msg(QUIET_NS))
		FAIL("a message after the last acknowledgement");
	if ((kr = IOServiceAcknowledgeNotification(fb, ref2)) !=
	    kIOReturnBadArgument)
		FAIL("ack with nothing outstanding gave 0x%x", kr);

	printf("IOFBACK-OK: kIOMessageServiceIsSuspended(1, %ju), flaps "
	    "collapsed into (1, %ju), both acknowledged (%d messages)\n",
	    (uintmax_t)ref1, (uintmax_t)ref2, atomic_load(&g_msgs));
	IOObjectRelease(note);
	IOObjectRelease(fb);
	IONotificationPortDestroy(port);
	return (0);
}
