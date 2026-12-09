/*
 * SCNetworkInterface.c — the SCNetworkInterface object (freebsd-launchd-
 * mach port of Apple's SystemConfiguration.fproj SCNetworkInterface.c).
 *
 * An SCNetworkInterface is a CoreFoundation-typed handle to a network
 * interface — its type (Ethernet, Wi-Fi, ...), BSD name, hardware (MAC)
 * address, and the protocols that can be configured on it.
 *
 * Apple's SCNetworkInterface.c enumerates the hardware by walking the
 * IORegistry (IONetworkInterface nodes, USB / PCI / Thunderbolt device
 * matching) — there is no IOKit on FreeBSD, so SCNetworkInterfaceCopyAll
 * here is a native reimplementation over getifaddrs(3): each AF_LINK
 * record is one interface, and its sockaddr_dl carries the link-layer
 * type and address. Layered (virtual) interfaces — Bond / Bridge / VLAN
 * and the PPP family — are a later iteration; iter 2 covers the leaf
 * hardware interfaces and their accessors.
 *
 * The configuration and "active interface" SPI at the end of the file
 * follows configd-596.15. Modem, serial, Bluetooth, PPP and VPN
 * interfaces, extended configurations and passwords are not ported.
 */

#include "SCNetworkConfigurationInternal.h"
#include "SCInternal.h"

#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_types.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <unistd.h>


#pragma mark -
#pragma mark CoreFoundation runtime type

static CFTypeID	__kSCNetworkInterfaceTypeID	= _kCFRuntimeNotATypeID;

/* The pseudo interfaces; filled in with the type's registration below. */
static SCNetworkInterfacePrivate	__kSCNetworkInterfaceIPv4;
static SCNetworkInterfacePrivate	__kSCNetworkInterfaceLoopback;

const SCNetworkInterfaceRef kSCNetworkInterfaceIPv4 =
	(SCNetworkInterfaceRef)&__kSCNetworkInterfaceIPv4;
const SCNetworkInterfaceRef kSCNetworkInterfaceLoopback =
	(SCNetworkInterfaceRef)&__kSCNetworkInterfaceLoopback;

static void
__SCNetworkInterfaceDeallocate(CFTypeRef cf)
{
	SCNetworkInterfacePrivateRef	ip	= (SCNetworkInterfacePrivateRef)cf;

	if (ip->interface_type != NULL)		CFRelease(ip->interface_type);
	if (ip->entity_device != NULL)		CFRelease(ip->entity_device);
	if (ip->name != NULL)			CFRelease(ip->name);
	if (ip->localized_name != NULL)		CFRelease(ip->localized_name);
	if (ip->address != NULL)		CFRelease(ip->address);
	if (ip->addressString != NULL)		CFRelease(ip->addressString);
	if (ip->interface != NULL)		CFRelease(ip->interface);
	if (ip->prefs != NULL)			CFRelease(ip->prefs);
	if (ip->store != NULL)			CFRelease(ip->store);
	if (ip->serviceID != NULL)		CFRelease(ip->serviceID);
	if (ip->entity_type != NULL)		CFRelease(ip->entity_type);
	if (ip->entity_subtype != NULL)		CFRelease(ip->entity_subtype);
	if (ip->supported_interface_types != NULL)
		CFRelease(ip->supported_interface_types);
	if (ip->supported_protocol_types != NULL)
		CFRelease(ip->supported_protocol_types);
	if (ip->member_interfaces != NULL)	CFRelease(ip->member_interfaces);
	if (ip->vlan_physical != NULL)		CFRelease(ip->vlan_physical);
	if (ip->vlan_tag != NULL)		CFRelease(ip->vlan_tag);
	if (ip->bond_mode != NULL)		CFRelease(ip->bond_mode);
	if (ip->virtual_options != NULL)	CFRelease(ip->virtual_options);
}

/*
 * Two interfaces are equal iff they are the same type, the same BSD
 * device, and the same layering — so an SCNetworkInterface read back
 * from a service compares equal to the enumerated hardware interface.
 */
static Boolean
__SCNetworkInterfaceEqual(CFTypeRef cf1, CFTypeRef cf2)
{
	SCNetworkInterfacePrivateRef	if1	= (SCNetworkInterfacePrivateRef)cf1;
	SCNetworkInterfacePrivateRef	if2	= (SCNetworkInterfacePrivateRef)cf2;

	if (if1 == if2) {
		return TRUE;
	}
	if (!_SC_CFEqual(if1->interface_type, if2->interface_type)) {
		return FALSE;
	}
	if (!_SC_CFEqual(if1->entity_device, if2->entity_device)) {
		return FALSE;
	}
	if (!_SC_CFEqual(if1->interface, if2->interface)) {
		return FALSE;
	}
	return TRUE;
}

static CFHashCode
__SCNetworkInterfaceHash(CFTypeRef cf)
{
	SCNetworkInterfacePrivateRef	ip	= (SCNetworkInterfacePrivateRef)cf;

	return (ip->entity_device != NULL) ? CFHash(ip->entity_device) : 0;
}

static CFStringRef
__SCNetworkInterfaceCopyDescription(CFTypeRef cf)
{
	SCNetworkInterfacePrivateRef	ip	= (SCNetworkInterfacePrivateRef)cf;

	return CFStringCreateWithFormat(NULL, NULL,
			CFSTR("<SCNetworkInterface %@ (%@)>"),
			(ip->entity_device != NULL)
				? ip->entity_device : CFSTR("?"),
			(ip->interface_type != NULL)
				? ip->interface_type : CFSTR("?"));
}

static const CFRuntimeClass __SCNetworkInterfaceClass = {
	.version	= 0,
	.className	= "SCNetworkInterface",
	.finalize	= __SCNetworkInterfaceDeallocate,
	.equal		= __SCNetworkInterfaceEqual,
	.hash		= __SCNetworkInterfaceHash,
	.copyDebugDesc	= __SCNetworkInterfaceCopyDescription,
};

static void
__SCNetworkInterfaceClassInitialize(void)
{
	const void	*protos[2];

	__kSCNetworkInterfaceTypeID =
		_CFRuntimeRegisterClass(&__SCNetworkInterfaceClass);

	_CFRuntimeInitStaticInstance(&__kSCNetworkInterfaceIPv4,
				     __kSCNetworkInterfaceTypeID);
	__kSCNetworkInterfaceIPv4.interface_type = kSCNetworkInterfaceTypeIPv4;

	_CFRuntimeInitStaticInstance(&__kSCNetworkInterfaceLoopback,
				     __kSCNetworkInterfaceTypeID);
	__kSCNetworkInterfaceLoopback.interface_type =
		kSCNetworkInterfaceTypeLoopback;
	__kSCNetworkInterfaceLoopback.entity_device  = CFSTR("lo0");
	__kSCNetworkInterfaceLoopback.entity_type    =
		kSCValNetInterfaceTypeLoopback;
	__kSCNetworkInterfaceLoopback.localized_name = CFSTR("Loopback");
	__kSCNetworkInterfaceLoopback.name           = CFSTR("Loopback");

	/* Apple's table: only IPv4 and IPv6 are configurable on loopback */
	protos[0] = kSCNetworkProtocolTypeIPv4;
	protos[1] = kSCNetworkProtocolTypeIPv6;
	__kSCNetworkInterfaceLoopback.supported_protocol_types =
		CFArrayCreate(NULL, protos, 2, &kCFTypeArrayCallBacks);
}

CFTypeID
SCNetworkInterfaceGetTypeID(void)
{
	static pthread_once_t	once	= PTHREAD_ONCE_INIT;

	(void) pthread_once(&once, __SCNetworkInterfaceClassInitialize);
	return __kSCNetworkInterfaceTypeID;
}

/* isA_SCNetworkInterface() is a shared inline in the internal header. */

SCNetworkInterfacePrivateRef
__SCNetworkInterfaceCreatePrivate(CFAllocatorRef allocator)
{
	SCNetworkInterfacePrivateRef	ip;
	CFIndex				extra;

	extra = sizeof(SCNetworkInterfacePrivate) - sizeof(CFRuntimeBase);
	ip = (SCNetworkInterfacePrivateRef)
	     _CFRuntimeCreateInstance(allocator,
				      SCNetworkInterfaceGetTypeID(),
				      extra, NULL);
	if (ip == NULL) {
		_SCErrorSet(kSCStatusFailed);
		return NULL;
	}

	ip->interface_type		= NULL;
	ip->entity_device		= NULL;
	ip->name			= NULL;
	ip->localized_name		= NULL;
	ip->address			= NULL;
	ip->addressString		= NULL;
	ip->builtin			= FALSE;
	ip->interface			= NULL;
	ip->prefs			= NULL;
	ip->store			= NULL;
	ip->serviceID			= NULL;
	ip->entity_type			= NULL;
	ip->entity_subtype		= NULL;
	ip->supported_interface_types	= NULL;
	ip->supported_protocol_types	= NULL;
	ip->member_interfaces		= NULL;
	ip->vlan_physical		= NULL;
	ip->vlan_tag			= NULL;
	ip->bond_mode			= NULL;
	ip->virtual_options		= NULL;
	return ip;
}


#pragma mark -
#pragma mark Hardware enumeration (getifaddrs)

/*
 * BSD-name prefixes of the pseudo / virtual interfaces the kernel
 * exposes alongside real hardware. SCNetworkInterfaceCopyAll skips
 * them; the layered (Bond / Bridge / VLAN) interfaces are modelled
 * separately in a later iteration. "wlan" is deliberately absent — a
 * FreeBSD Wi-Fi interface is a wlanN clone and is a real interface.
 */
static const char * const __virtualInterfacePrefixes[] = {
	"lo", "bridge", "vlan", "tap", "tun", "gif", "gre", "epair",
	"pflog", "pfsync", "ipfw", "stf", "faith", "enc", "ng", "ovpn",
	"wg", "ipsec", "disc", "vmnet",
};

#define	N_VIRTUAL_PREFIXES \
	(sizeof(__virtualInterfacePrefixes) / sizeof(__virtualInterfacePrefixes[0]))

/*
 * A renamed clone keeps its driver's interface group: Server.app's jails
 * rename their epair ends sjXXXXXXXXa/b (serveradmin/jail.c), and they
 * are in the "epair" group whatever they are called
 * (nextbsd/nextbsd#875).
 */
static Boolean
__SCNetworkInterfaceInVirtualGroup(const char *name)
{
	struct ifgroupreq	ifgr;
	struct ifg_req		*g;
	Boolean			virtual	= FALSE;
	size_t			len, i;
	int			s;

	s = socket(AF_LOCAL, SOCK_DGRAM, 0);
	if (s == -1) {
		return FALSE;
	}
	memset(&ifgr, 0, sizeof(ifgr));
	strlcpy(ifgr.ifgr_name, name, sizeof(ifgr.ifgr_name));
	if (ioctl(s, SIOCGIFGROUP, &ifgr) == -1 || ifgr.ifgr_len == 0) {
		close(s);
		return FALSE;
	}
	len = ifgr.ifgr_len;
	ifgr.ifgr_groups = calloc(1, len);
	if (ifgr.ifgr_groups == NULL) {
		close(s);
		return FALSE;
	}
	if (ioctl(s, SIOCGIFGROUP, &ifgr) == 0) {
		for (g = ifgr.ifgr_groups;
		     !virtual && len >= sizeof(*g); g++, len -= sizeof(*g)) {
			for (i = 0; i < N_VIRTUAL_PREFIXES; i++) {
				if (strcmp(g->ifgrq_group,
				    __virtualInterfacePrefixes[i]) == 0) {
					virtual = TRUE;
					break;
				}
			}
		}
	}
	free(ifgr.ifgr_groups);
	close(s);
	return virtual;
}

static Boolean
__SCNetworkInterfaceIsVirtual(const char *name)
{
	size_t	i;

	for (i = 0; i < N_VIRTUAL_PREFIXES; i++) {
		const char	*prefix	= __virtualInterfacePrefixes[i];

		if (strncmp(name, prefix, strlen(prefix)) == 0) {
			return TRUE;
		}
	}
	return __SCNetworkInterfaceInVirtualGroup(name);
}

/*
 * Map a BSD interface to an SCNetworkInterface type, or NULL if it is
 * not a kind iter 2 models. FreeBSD presents 802.11 with Ethernet
 * framing, so a wlanN clone reports IFT_ETHER — the name prefix is the
 * reliable Wi-Fi tell.
 */
static CFStringRef
__SCNetworkInterfaceTypeForLink(const char *name, int sdl_type)
{
	if (strncmp(name, "wlan", 4) == 0) {
		return kSCNetworkInterfaceTypeIEEE80211;
	}
	switch (sdl_type) {
	case IFT_ETHER :
		return kSCNetworkInterfaceTypeEthernet;
	case IFT_IEEE80211 :
		return kSCNetworkInterfaceTypeIEEE80211;
	case IFT_IEEE1394 :
		return kSCNetworkInterfaceTypeFireWire;
	default :
		return NULL;
	}
}

/* "xx:xx:xx:xx:xx:xx" for a link-layer address (lowercase hex). */
static CFStringRef
__SCNetworkInterfaceAddressString(const uint8_t *bytes, int len)
{
	CFMutableStringRef	s;
	int			i;

	if ((bytes == NULL) || (len <= 0)) {
		return NULL;
	}
	s = CFStringCreateMutable(NULL, 0);
	for (i = 0; i < len; i++) {
		CFStringAppendFormat(s, NULL, CFSTR("%s%02x"),
				     (i == 0) ? "" : ":", bytes[i]);
	}
	return s;
}

/* a human-readable name for an interface type */
static CFStringRef
__SCNetworkInterfaceLocalizedName(CFStringRef type)
{
	const char	*s	= "Network";

	if (CFEqual(type, kSCNetworkInterfaceTypeEthernet)) {
		s = "Ethernet";
	} else if (CFEqual(type, kSCNetworkInterfaceTypeIEEE80211)) {
		/* "WLAN", not the trademark (nextbsd/nextbsd#861): the
		   name a new wireless service is given. */
		s = "WLAN";
	} else if (CFEqual(type, kSCNetworkInterfaceTypeFireWire)) {
		s = "FireWire";
	} else if (CFEqual(type, kSCNetworkInterfaceTypeLoopback)) {
		s = "Loopback";
	}
	return CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8);
}

/* the protocol types configurable on a network interface */
CFArrayRef
__SCNetworkInterfaceCopyProtocolTypes(void)
{
	const void	*protos[5];

	protos[0] = kSCNetworkProtocolTypeIPv4;
	protos[1] = kSCNetworkProtocolTypeIPv6;
	protos[2] = kSCNetworkProtocolTypeDNS;
	protos[3] = kSCNetworkProtocolTypeProxies;
	protos[4] = kSCNetworkProtocolTypeSMB;
	return CFArrayCreate(NULL, protos, 5, &kCFTypeArrayCallBacks);
}

/* build an interface object from one getifaddrs AF_LINK record */
static SCNetworkInterfaceRef
__SCNetworkInterfaceCreateForLink(const char *name,
				  const struct sockaddr_dl *sdl)
{
	CFStringRef			type;
	SCNetworkInterfacePrivateRef	ip;

	type = __SCNetworkInterfaceTypeForLink(name, sdl->sdl_type);
	if (type == NULL) {
		/* not a hardware interface kind iter 2 models */
		return NULL;
	}

	ip = __SCNetworkInterfaceCreatePrivate(NULL);
	if (ip == NULL) {
		return NULL;
	}

	ip->interface_type = (CFStringRef)CFRetain(type);
	ip->entity_device  = CFStringCreateWithCString(NULL, name,
						       kCFStringEncodingUTF8);
	ip->builtin        = TRUE;

	/* link-layer (hardware) address */
	if (sdl->sdl_alen > 0) {
		const uint8_t	*lladdr	= (const uint8_t *)LLADDR(sdl);

		ip->address       = CFDataCreate(NULL, lladdr, sdl->sdl_alen);
		ip->addressString = __SCNetworkInterfaceAddressString(lladdr,
							       sdl->sdl_alen);
	}

	/* display names */
	ip->localized_name = __SCNetworkInterfaceLocalizedName(type);
	ip->name           = (CFStringRef)CFRetain(ip->localized_name);

	/* the protocols configurable on a hardware interface */
	ip->supported_protocol_types = __SCNetworkInterfaceCopyProtocolTypes();

	return (SCNetworkInterfaceRef)ip;
}

CFArrayRef
SCNetworkInterfaceCopyAll(void)
{
	CFMutableArrayRef	all;
	struct ifaddrs		*ifap	= NULL;
	struct ifaddrs		*ifa;

	all = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
	if (all == NULL) {
		_SCErrorSet(kSCStatusFailed);
		return NULL;
	}
	if (getifaddrs(&ifap) != 0) {
		/* nothing visible — an empty list is still a valid answer */
		return all;
	}

	for (ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
		struct sockaddr_dl	*sdl;
		SCNetworkInterfaceRef	interface;

		/* one AF_LINK record carries the link-layer info per device */
		if ((ifa->ifa_addr == NULL) ||
		    (ifa->ifa_addr->sa_family != AF_LINK)) {
			continue;
		}
		if ((ifa->ifa_flags & IFF_LOOPBACK) != 0) {
			continue;
		}
		if (__SCNetworkInterfaceIsVirtual(ifa->ifa_name)) {
			continue;
		}

		sdl = (struct sockaddr_dl *)(void *)ifa->ifa_addr;
		interface = __SCNetworkInterfaceCreateForLink(ifa->ifa_name,
							      sdl);
		if (interface != NULL) {
			CFArrayAppendValue(all, interface);
			CFRelease(interface);
		}
	}

	freeifaddrs(ifap);
	return all;
}


#pragma mark -
#pragma mark Accessors

CFStringRef
SCNetworkInterfaceGetBSDName(SCNetworkInterfaceRef interface)
{
	if (!isA_SCNetworkInterface(interface)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return NULL;
	}
	return ((SCNetworkInterfacePrivateRef)interface)->entity_device;
}

CFStringRef
SCNetworkInterfaceGetInterfaceType(SCNetworkInterfaceRef interface)
{
	if (!isA_SCNetworkInterface(interface)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return NULL;
	}
	return ((SCNetworkInterfacePrivateRef)interface)->interface_type;
}

CFStringRef
SCNetworkInterfaceGetHardwareAddressString(SCNetworkInterfaceRef interface)
{
	if (!isA_SCNetworkInterface(interface)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return NULL;
	}
	return ((SCNetworkInterfacePrivateRef)interface)->addressString;
}

CFStringRef
SCNetworkInterfaceGetLocalizedDisplayName(SCNetworkInterfaceRef interface)
{
	if (!isA_SCNetworkInterface(interface)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return NULL;
	}
	return ((SCNetworkInterfacePrivateRef)interface)->localized_name;
}

SCNetworkInterfaceRef
SCNetworkInterfaceGetInterface(SCNetworkInterfaceRef interface)
{
	if (!isA_SCNetworkInterface(interface)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return NULL;
	}
	return ((SCNetworkInterfacePrivateRef)interface)->interface;
}

CFArrayRef
SCNetworkInterfaceGetSupportedInterfaceTypes(SCNetworkInterfaceRef interface)
{
	if (!isA_SCNetworkInterface(interface)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return NULL;
	}
	return ((SCNetworkInterfacePrivateRef)interface)->supported_interface_types;
}

CFArrayRef
SCNetworkInterfaceGetSupportedProtocolTypes(SCNetworkInterfaceRef interface)
{
	if (!isA_SCNetworkInterface(interface)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return NULL;
	}
	return ((SCNetworkInterfacePrivateRef)interface)->supported_protocol_types;
}


#pragma mark -
#pragma mark Preferences entity bridge

/*
 * Serialize an interface into the dictionary stored at a service's
 * "Interface" path. A hardware interface needs only its type and BSD
 * device name; the localized name is kept so a removed interface still
 * has a readable label. (Apple's entity also carries IORegistry detail
 * — irrelevant without IOKit.) Wi-Fi is Type Ethernet, Hardware AirPort
 * (Apple's configurations[] table), which is what a reader of the
 * entity gets to see of it.
 */
CFDictionaryRef
__SCNetworkInterfaceCopyInterfaceEntity(SCNetworkInterfaceRef interface)
{
	SCNetworkInterfacePrivateRef	ip	= (SCNetworkInterfacePrivateRef)interface;
	CFMutableDictionaryRef		entity;

	entity = CFDictionaryCreateMutable(NULL, 0,
					   &kCFTypeDictionaryKeyCallBacks,
					   &kCFTypeDictionaryValueCallBacks);
	if (ip->interface_type != NULL) {
		Boolean	wifi = CFEqual(ip->interface_type,
				       kSCNetworkInterfaceTypeIEEE80211);

		CFDictionarySetValue(entity, kSCPropNetInterfaceType,
				     wifi ? kSCEntNetEthernet
					  : ip->interface_type);
		CFDictionarySetValue(entity, kSCPropNetInterfaceHardware,
				     wifi ? kSCEntNetAirPort
					  : ip->interface_type);
	}
	if (ip->entity_device != NULL) {
		CFDictionarySetValue(entity, kSCPropNetInterfaceDeviceName,
				     ip->entity_device);
	}
	if (ip->localized_name != NULL) {
		CFDictionarySetValue(entity, kSCPropUserDefinedName,
				     ip->localized_name);
	}
	return entity;
}

/*
 * Rebuild an interface from the dictionary stored at a service's
 * "Interface" path. The reconstructed interface has no hardware address
 * (the entity does not store one — it is matched live against the
 * enumerated hardware). `service`, when non-NULL, binds the interface
 * to its preferences session.
 */
SCNetworkInterfaceRef
_SCNetworkInterfaceCreateWithEntity(CFAllocatorRef allocator,
				    CFDictionaryRef entity,
				    SCNetworkServiceRef service)
{
	SCNetworkInterfacePrivateRef	ip;
	CFStringRef			type;
	CFStringRef			device;

	if ((entity == NULL) ||
	    (CFGetTypeID(entity) != CFDictionaryGetTypeID())) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return NULL;
	}
	type   = CFDictionaryGetValue(entity, kSCPropNetInterfaceType);
	device = CFDictionaryGetValue(entity, kSCPropNetInterfaceDeviceName);

	ip = __SCNetworkInterfaceCreatePrivate(allocator);
	if (ip == NULL) {
		return NULL;
	}

	if ((type != NULL) && (CFGetTypeID(type) == CFStringGetTypeID())) {
		CFStringRef	hardware;

		hardware = CFDictionaryGetValue(entity,
						kSCPropNetInterfaceHardware);
		if (CFEqual(type, kSCEntNetEthernet) && (hardware != NULL) &&
		    (CFGetTypeID(hardware) == CFStringGetTypeID()) &&
		    CFEqual(hardware, kSCEntNetAirPort)) {
			/* Type Ethernet, Hardware AirPort: Wi-Fi */
			ip->interface_type = (CFStringRef)CFRetain(
				kSCNetworkInterfaceTypeIEEE80211);
		} else {
			ip->interface_type = (CFStringRef)CFRetain(type);
		}
	} else {
		ip->interface_type =
			(CFStringRef)CFRetain(kSCNetworkInterfaceTypeEthernet);
	}
	if ((device != NULL) && (CFGetTypeID(device) == CFStringGetTypeID())) {
		ip->entity_device = (CFStringRef)CFRetain(device);
	}
	ip->builtin		= TRUE;
	ip->localized_name	= __SCNetworkInterfaceLocalizedName(ip->interface_type);
	ip->name		= (CFStringRef)CFRetain(ip->localized_name);
	ip->supported_protocol_types = __SCNetworkInterfaceCopyProtocolTypes();

	if (service != NULL) {
		SCNetworkServicePrivateRef	sp =
			(SCNetworkServicePrivateRef)service;

		if (sp->prefs != NULL) {
			ip->prefs = (SCPreferencesRef)CFRetain(sp->prefs);
		}
		if (sp->serviceID != NULL) {
			ip->serviceID = (CFStringRef)CFRetain(sp->serviceID);
		}
	}
	return (SCNetworkInterfaceRef)ip;
}

/*
 * Synthesize an Ethernet interface for a BSD name. A stored virtual
 * interface records only the BSD name of its physical / member
 * interfaces; this rebuilds an interface object for one. There is no
 * hardware address — the synthetic interface is a configuration handle,
 * matched against the live hardware by BSD name when needed.
 */
SCNetworkInterfaceRef
__SCNetworkInterfaceCreateWithBSDName(CFAllocatorRef allocator,
				      CFStringRef bsdName)
{
	SCNetworkInterfacePrivateRef	ip;

	if ((bsdName == NULL) ||
	    (CFGetTypeID(bsdName) != CFStringGetTypeID())) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return NULL;
	}
	ip = __SCNetworkInterfaceCreatePrivate(allocator);
	if (ip == NULL) {
		return NULL;
	}
	ip->interface_type =
		(CFStringRef)CFRetain(kSCNetworkInterfaceTypeEthernet);
	ip->entity_device  = CFStringCreateCopy(NULL, bsdName);
	ip->builtin        = TRUE;
	ip->localized_name = __SCNetworkInterfaceLocalizedName(ip->interface_type);
	ip->name           = (CFStringRef)CFRetain(ip->localized_name);
	ip->supported_protocol_types = __SCNetworkInterfaceCopyProtocolTypes();
	return (SCNetworkInterfaceRef)ip;
}


#pragma mark -
#pragma mark SCNetworkInterface configuration refresh

#ifndef kSCEntNetRefreshConfiguration
#define kSCEntNetRefreshConfiguration	CFSTR("RefreshConfiguration")
#endif	// kSCEntNetRefreshConfiguration

/*
 * Ask the configuration agent to renew `ifName`'s configuration: a
 * notify-only change on State:/Network/Interface/<if>/RefreshConfiguration,
 * which ipconfigd watches. Apple's passes a NULL store and relies on its
 * null-session; ours opens a temporary session, since
 * SCDynamicStoreNotifyValue here needs a real one.
 */
Boolean
_SCNetworkInterfaceForceConfigurationRefresh(CFStringRef ifName)
{
	CFStringRef		key;
	Boolean			ok	= FALSE;
	SCDynamicStoreRef	store;

	if ((ifName == NULL) ||
	    (CFGetTypeID(ifName) != CFStringGetTypeID())) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return FALSE;
	}

	store = SCDynamicStoreCreate(NULL,
				     CFSTR("SCNetworkInterfaceForceConfigurationRefresh"),
				     NULL,
				     NULL);
	if (store == NULL) {
		return FALSE;
	}

	key = SCDynamicStoreKeyCreateNetworkInterfaceEntity(NULL,
							    kSCDynamicStoreDomainState,
							    ifName,
							    kSCEntNetRefreshConfiguration);
	ok = SCDynamicStoreNotifyValue(store, key);
	CFRelease(key);
	CFRelease(store);
	return ok;
}

Boolean
SCNetworkInterfaceForceConfigurationRefresh(SCNetworkInterfaceRef interface)
{
	CFStringRef	ifName;

	if (!isA_SCNetworkInterface(interface)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return FALSE;
	}

	ifName = SCNetworkInterfaceGetBSDName(interface);
	if (ifName == NULL) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return FALSE;
	}

	/* NextBSD: no SCHelper path; the caller's own access applies. */
	return _SCNetworkInterfaceForceConfigurationRefresh(ifName);
}


/*
 * A copy of `interface` bound to a service, so that its configuration
 * can be read and written (Apple's __SCNetworkInterfaceCreateCopy).
 */
SCNetworkInterfaceRef
__SCNetworkInterfaceCreateCopy(CFAllocatorRef allocator,
			       SCNetworkInterfaceRef interface,
			       SCPreferencesRef prefs,
			       CFStringRef serviceID)
{
	SCNetworkInterfacePrivateRef	old	= (SCNetworkInterfacePrivateRef)interface;
	SCNetworkInterfacePrivateRef	ip;

	ip = __SCNetworkInterfaceCreatePrivate(allocator);
	if (ip == NULL) {
		return NULL;
	}

#define	COPY_FIELD(f)	\
	ip->f = (old->f != NULL) ? CFRetain(old->f) : NULL

	COPY_FIELD(interface_type);
	COPY_FIELD(entity_device);
	COPY_FIELD(name);
	COPY_FIELD(localized_name);
	COPY_FIELD(address);
	COPY_FIELD(addressString);
	COPY_FIELD(interface);
	COPY_FIELD(entity_type);
	COPY_FIELD(entity_subtype);
	COPY_FIELD(supported_interface_types);
	COPY_FIELD(supported_protocol_types);
	COPY_FIELD(member_interfaces);
	COPY_FIELD(vlan_physical);
	COPY_FIELD(vlan_tag);
	COPY_FIELD(bond_mode);
	COPY_FIELD(virtual_options);

#undef	COPY_FIELD

	ip->builtin = old->builtin;
	if (prefs != NULL) {
		ip->prefs = (SCPreferencesRef)CFRetain(prefs);
	}
	if (serviceID != NULL) {
		ip->serviceID = CFStringCreateCopy(NULL, serviceID);
	}
	return (SCNetworkInterfaceRef)ip;
}


#pragma mark -
#pragma mark Interface configuration

/*
 * Where each interface type's configuration lives (Apple's
 * configurations[] table, for the types NextBSD has). entity_hardware
 * is the preferences entity; per_interface_config means it is stored
 * under each set's /Network/Interface/<device>, not under the service.
 */
static const struct {
	const CFStringRef	*interface_type;
	CFStringRef		entity_hardware;
	Boolean			per_interface_config;
} configurations[] = {
	{ &kSCNetworkInterfaceTypeBond,		kSCEntNetEthernet,	TRUE	},
	{ &kSCNetworkInterfaceTypeBridge,	kSCEntNetEthernet,	TRUE	},
	{ &kSCNetworkInterfaceTypeEthernet,	kSCEntNetEthernet,	TRUE	},
	{ &kSCNetworkInterfaceTypeFireWire,	kSCEntNetFireWire,	TRUE	},
	{ &kSCNetworkInterfaceTypeIEEE80211,	kSCEntNetAirPort,	TRUE	},
	{ &kSCNetworkInterfaceTypeVLAN,		kSCEntNetEthernet,	TRUE	},
	{ &kSCNetworkInterfaceTypeLoopback,	NULL,			TRUE	},
	{ &kSCNetworkInterfaceTypeIPv4,		NULL,			FALSE	},
};

static CFIndex
findConfiguration(CFStringRef interface_type)
{
	CFIndex	i;

	for (i = 0; i < sizeof(configurations)/sizeof(configurations[0]); i++) {
		if (CFEqual(interface_type, *configurations[i].interface_type)) {
			return i;
		}
	}

	return kCFNotFound;
}

static CFStringRef
__SCNetworkInterfaceGetDefaultConfigurationType(SCNetworkInterfaceRef interface)
{
	CFIndex				interfaceIndex;
	SCNetworkInterfacePrivateRef	ip	= (SCNetworkInterfacePrivateRef)interface;

	if (ip->serviceID == NULL) {
		// if not associated with a service (yet)
		_SCErrorSet(kSCStatusInvalidArgument);
		return NULL;
	}

	interfaceIndex = findConfiguration(ip->interface_type);
	if (interfaceIndex == kCFNotFound) {
		// unknown interface type, use per-service configuration preferences
		return ip->interface_type;	// entity
	}

	if (configurations[interfaceIndex].entity_hardware != NULL) {
		// if configuration information can be associated with this interface type
		return configurations[interfaceIndex].entity_hardware;
	}

	_SCErrorSet(kSCStatusInvalidArgument);
	return NULL;
}

/* "/Sets/<setID>/Network/Interface/<device>/<entity>" */
static CFStringRef
__setInterfaceEntityPath(CFStringRef setID, CFStringRef device, CFStringRef entity)
{
	return CFStringCreateWithFormat(NULL, NULL, CFSTR("/%@/%@/%@/%@/%@/%@"),
					kSCPrefSets, setID,
					kSCCompNetwork, kSCCompInterface,
					device, entity);
}

static CFArrayRef
copyConfigurationPaths(SCNetworkInterfacePrivateRef ip, CFStringRef extendedType)
{
	CFMutableArrayRef	array;
	CFIndex			i;
	CFIndex			interfaceIndex;
	CFIndex			n;
	CFStringRef		path;
	SCNetworkServiceRef	service;
	CFArrayRef		sets;

	array = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);

	interfaceIndex = findConfiguration(ip->interface_type);
	if ((interfaceIndex == kCFNotFound) ||
	    !configurations[interfaceIndex].per_interface_config) {
		// per-service configuration preferences
		path = __SCNetworkServiceEntityPath(ip->serviceID, extendedType);
		CFArrayAppendValue(array, path);
		CFRelease(path);
		return array;
	}

	// known interface type, per-interface configuration preferences
	//
	// 1. look for all sets which contain the associated service
	// 2. add a per-set path for the interface configuration for
	//    each set.

	service = (SCNetworkServiceRef)__SCNetworkServiceCreatePrivate(NULL,
								       ip->prefs,
								       ip->serviceID,
								       (SCNetworkInterfaceRef)ip);

	sets = SCNetworkSetCopyAll(ip->prefs);
	n = (sets != NULL) ? CFArrayGetCount(sets) : 0;

	for (i = 0; i < n; i++) {
		CFArrayRef	services;
		SCNetworkSetRef	set;

		set = CFArrayGetValueAtIndex(sets, i);
		services = SCNetworkSetCopyServices(set);
		if ((services != NULL) &&
		    CFArrayContainsValue(services,
					 CFRangeMake(0, CFArrayGetCount(services)),
					 service)) {
			path = __setInterfaceEntityPath(SCNetworkSetGetSetID(set),
							ip->entity_device,
							extendedType);
			CFArrayAppendValue(array, path);
			CFRelease(path);
		}
		if (services != NULL) CFRelease(services);
	}

	if (CFArrayGetCount(array) == 0) {
		CFRelease(array);
		array = NULL;
	}

	CFRelease(service);
	if (sets != NULL) CFRelease(sets);
	return array;
}

CFDictionaryRef
SCNetworkInterfaceGetConfiguration(SCNetworkInterfaceRef interface)
{
	CFDictionaryRef			config		= NULL;
	CFStringRef			defaultType;
	SCNetworkInterfacePrivateRef	ip		= (SCNetworkInterfacePrivateRef)interface;
	CFArrayRef			paths;

	if (!isA_SCNetworkInterface(interface)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return NULL;
	}

	defaultType = __SCNetworkInterfaceGetDefaultConfigurationType(interface);
	if (defaultType == NULL) {
		return NULL;
	}

	paths = copyConfigurationPaths(ip, defaultType);
	if (paths != NULL) {
		config = __getPrefsConfiguration(ip->prefs,
						 CFArrayGetValueAtIndex(paths, 0));
		CFRelease(paths);
	}

	if ((config == NULL) && CFEqual(defaultType, kSCEntNetAirPort)) {
		CFStringRef	path;

		// if AirPort interface, check for a per-service config
		path = __SCNetworkServiceEntityPath(ip->serviceID, kSCEntNetAirPort);
		config = __getPrefsConfiguration(ip->prefs, path);
		CFRelease(path);
	}
	if (config == NULL) {
		_SCErrorSet(kSCStatusOK);
	}

	return config;
}

Boolean
SCNetworkInterfaceSetConfiguration(SCNetworkInterfaceRef interface, CFDictionaryRef config)
{
	CFStringRef			defaultType;
	SCNetworkInterfacePrivateRef	ip	= (SCNetworkInterfacePrivateRef)interface;
	Boolean				ok	= FALSE;
	CFArrayRef			paths;

	if (!isA_SCNetworkInterface(interface)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return FALSE;
	}

	defaultType = __SCNetworkInterfaceGetDefaultConfigurationType(interface);
	if (defaultType == NULL) {
		return FALSE;
	}

	if (isA_CFDictionary(config) && (CFDictionaryGetCount(config) == 0)) {
		config = NULL;
	}

	paths = copyConfigurationPaths(ip, defaultType);
	if (paths != NULL) {
		CFIndex	i;
		CFIndex	n;

		n = CFArrayGetCount(paths);
		for (i = 0; i < n; i++) {
			ok = __setPrefsConfiguration(ip->prefs,
						     CFArrayGetValueAtIndex(paths, i),
						     config,
						     FALSE);
			if (!ok) {
				break;
			}
		}
		CFRelease(paths);
	} else {
		_SCErrorSet(kSCStatusNoKey);
	}

	return ok;
}


#pragma mark -
#pragma mark Ordering and SPI

/* Apple's sort order, for the interface types NextBSD has */
enum {
	kSortEthernet,
	kSortFireWire,
	kSortAirPort,
	kSortBond,
	kSortBridge,
	kSortVLAN,
	kSortUnknown
};

int
__SCNetworkInterfaceOrder(SCNetworkInterfaceRef interface)
{
	CFStringRef	type;

	type = ((SCNetworkInterfacePrivateRef)interface)->interface_type;
	if (type == NULL) {
		return kSortUnknown;
	}
	if (CFEqual(type, kSCNetworkInterfaceTypeEthernet))	return kSortEthernet;
	if (CFEqual(type, kSCNetworkInterfaceTypeFireWire))	return kSortFireWire;
	if (CFEqual(type, kSCNetworkInterfaceTypeIEEE80211))	return kSortAirPort;
	if (CFEqual(type, kSCNetworkInterfaceTypeBond))		return kSortBond;
	if (CFEqual(type, kSCNetworkInterfaceTypeBridge))	return kSortBridge;
	if (CFEqual(type, kSCNetworkInterfaceTypeVLAN))		return kSortVLAN;
	return kSortUnknown;
}

/*
 * By type, then by device so that em2 comes before em10. Apple's
 * comparison also uses the built-in flag and IORegistry location, which
 * mean nothing here.
 */
static CFComparisonResult
__compareInterfaces(const void *val1, const void *val2, void *context)
{
	SCNetworkInterfacePrivateRef	if1	= (SCNetworkInterfacePrivateRef)val1;
	SCNetworkInterfacePrivateRef	if2	= (SCNetworkInterfacePrivateRef)val2;
	int				order1;
	int				order2;

	(void)context;

	order1 = __SCNetworkInterfaceOrder((SCNetworkInterfaceRef)val1);
	order2 = __SCNetworkInterfaceOrder((SCNetworkInterfaceRef)val2);
	if (order1 != order2) {
		return (order1 < order2) ? kCFCompareLessThan : kCFCompareGreaterThan;
	}
	if ((if1->entity_device == NULL) || (if2->entity_device == NULL)) {
		return kCFCompareEqualTo;
	}
	return CFStringCompare(if1->entity_device, if2->entity_device,
			       kCFCompareNumerically);
}

static void
add_interfaces(CFMutableArrayRef all_interfaces, CFArrayRef new_interfaces)
{
	if (new_interfaces != NULL) {
		CFArrayAppendArray(all_interfaces, new_interfaces,
				   CFRangeMake(0, CFArrayGetCount(new_interfaces)));
		CFRelease(new_interfaces);
	}
}

CFArrayRef
_SCNetworkInterfaceCopyAllWithPreferences(SCPreferencesRef prefs)
{
	CFMutableArrayRef	all_interfaces;
	Boolean			temp_preferences	= FALSE;

	/* initialize runtime (and the pseudo interfaces) */
	(void) SCNetworkInterfaceGetTypeID();

	all_interfaces = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);

	// get Ethernet and Wi-Fi interfaces
	add_interfaces(all_interfaces, SCNetworkInterfaceCopyAll());

	// get virtual network interfaces (Bond, Bridge, VLAN)
	if (prefs == NULL) {
		prefs = SCPreferencesCreate(NULL, CFSTR("SCNetworkInterfaceCopyAll"), NULL);
		if (prefs != NULL) {
			temp_preferences = TRUE;
		}
	}
	if (prefs != NULL) {
		add_interfaces(all_interfaces, SCBondInterfaceCopyAll(prefs));
		add_interfaces(all_interfaces, SCBridgeInterfaceCopyAll(prefs));
		add_interfaces(all_interfaces, SCVLANInterfaceCopyAll(prefs));

		if (temp_preferences) CFRelease(prefs);
	}

	// all interfaces have been identified, order and return
	CFArraySortValues(all_interfaces,
			  CFRangeMake(0, CFArrayGetCount(all_interfaces)),
			  __compareInterfaces,
			  NULL);

	return all_interfaces;
}

SCNetworkInterfaceRef
_SCNetworkInterfaceCopyActive(SCDynamicStoreRef store, CFStringRef bsdName)
{
	struct ifaddrs		*ifa;
	struct ifaddrs		*ifap		= NULL;
	SCNetworkInterfaceRef	interface	= NULL;
	char			name[IFNAMSIZ];

	if (!isA_CFString(bsdName) ||
	    !CFStringGetCString(bsdName, name, sizeof(name), kCFStringEncodingASCII)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return NULL;
	}

	/* initialize runtime (and the pseudo interfaces) */
	(void) SCNetworkInterfaceGetTypeID();

	if (getifaddrs(&ifap) != 0) {
		_SCErrorSet(kSCStatusFailed);
		return NULL;
	}

	for (ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
		if ((ifa->ifa_addr == NULL) ||
		    (ifa->ifa_addr->sa_family != AF_LINK) ||
		    (strcmp(ifa->ifa_name, name) != 0)) {
			continue;
		}

		if ((ifa->ifa_flags & IFF_LOOPBACK) != 0) {
			// the shared object: a store can't be attached to it
			interface = (SCNetworkInterfaceRef)CFRetain(kSCNetworkInterfaceLoopback);
			freeifaddrs(ifap);
			return interface;
		}

		interface = __SCNetworkInterfaceCreateForLink(ifa->ifa_name,
							      (struct sockaddr_dl *)(void *)ifa->ifa_addr);
		if (interface == NULL) {
			// a live interface of a kind we don't enumerate
			// (bridge, tap, ...)
			interface = __SCNetworkInterfaceCreateWithBSDName(NULL, bsdName);
		}
		break;
	}
	freeifaddrs(ifap);

	if (interface == NULL) {
		_SCErrorSet(kSCStatusNoKey);
		return NULL;
	}

	if (store != NULL) {
		((SCNetworkInterfacePrivateRef)interface)->store =
			(SCDynamicStoreRef)CFRetain(store);
	}

	return interface;
}

Boolean
SCNetworkInterfaceSetPrimaryRank(SCNetworkInterfaceRef interface,
				 SCNetworkServicePrimaryRank newRank)
{
	CFDictionaryRef			entity;
	SCNetworkInterfacePrivateRef	ip	= (SCNetworkInterfacePrivateRef)interface;
	CFStringRef			ifName;
	CFMutableDictionaryRef		newEntity;
	Boolean				ok	= TRUE;
	CFStringRef			path	= NULL;
	CFStringRef			rankStr;
	SCDynamicStoreRef		session;

	if (!isA_SCNetworkInterface(interface)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return FALSE;
	}

	ifName = SCNetworkInterfaceGetBSDName(interface);
	if ((ifName == NULL) || (ip->store == NULL)) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return FALSE;
	}

	session = ip->store;

	ok = __rank_to_str(newRank, &rankStr);
	if (!ok) {
		_SCErrorSet(kSCStatusInvalidArgument);
		return FALSE;
	}

	path = SCDynamicStoreKeyCreateNetworkInterfaceEntity(NULL,
							     kSCDynamicStoreDomainState,
							     ifName,
							     kSCEntNetService);

	entity = SCDynamicStoreCopyValue(session, path);
	if (entity != NULL) {
		if (!isA_CFDictionary(entity)) {
			CFRelease(entity);
			_SCErrorSet(kSCStatusFailed);
			ok = FALSE;
			goto done;
		}
		newEntity = CFDictionaryCreateMutableCopy(NULL, 0, entity);
		CFRelease(entity);
	} else {
		newEntity = CFDictionaryCreateMutable(NULL,
						      0,
						      &kCFTypeDictionaryKeyCallBacks,
						      &kCFTypeDictionaryValueCallBacks);
	}

	if (rankStr != NULL) {
		CFDictionarySetValue(newEntity, kSCPropNetServicePrimaryRank, rankStr);
	} else {
		CFDictionaryRemoveValue(newEntity, kSCPropNetServicePrimaryRank);
	}

	if (CFDictionaryGetCount(newEntity) > 0) {
		ok = SCDynamicStoreSetValue(session, path, newEntity);
	} else {
		ok = SCDynamicStoreRemoveValue(session, path);
	}

	CFRelease(newEntity);

    done :

	CFRelease(path);
	return ok;
}
