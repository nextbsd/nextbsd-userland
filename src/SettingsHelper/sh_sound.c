/*
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * sh_sound.c — the sound output and input (SetSoundOutput, SetSoundInput;
 * nextbsd/nextbsd#782) for Sound.app.
 *
 * The choice is audiod's (nextbsd/nextbsd#781): Output and Input in
 * /Local/Library/Preferences/org.nextbsd.audio.plist, a device's
 * /dev/sndstat description plus " #n" when several share one. Writing it
 * and posting org.nextbsd.audio.prefs is all there is to do; audiod moves
 * the running mixer, so programs keep playing. An empty name removes the
 * key: the built-in device again.
 */
#include <sys/types.h>

#include <CoreFoundation/CoreFoundation.h>

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <notify.h>

#include "SettingsHelper.h"

#define	AUDIO_PREFS	"/Local/Library/Preferences/org.nextbsd.audio.plist"
#define	AUDIO_NOTIFY	"org.nextbsd.audio.prefs"

int
sh_sound_set(bool output, const char *name)
{
	CFMutableDictionaryRef dict = NULL;
	CFPropertyListRef old = NULL;
	CFDataRef data = NULL, xml = NULL;
	CFStringRef key = output ? CFSTR("Output") : CFSTR("Input");
	CFStringRef value;
	char *buf;
	size_t len, i;
	bool ok;

	/* a sndstat description: printable, no angle brackets */
	for (i = 0; name[i] != '\0'; i++)
		if ((unsigned char)name[i] < 0x20 || name[i] == '<' ||
		    name[i] == '>')
			return (SH_ERR_INVALID);
	if ((buf = sh_read_file(AUDIO_PREFS, &len)) != NULL) {
		data = CFDataCreate(NULL, (const UInt8 *)buf, (CFIndex)len);
		free(buf);
		if (data != NULL)
			old = CFPropertyListCreateWithData(NULL, data,
			    kCFPropertyListImmutable, NULL, NULL);
		if (data != NULL)
			CFRelease(data);
	}
	if (old != NULL && CFGetTypeID(old) == CFDictionaryGetTypeID())
		dict = CFDictionaryCreateMutableCopy(NULL, 0, old);
	else
		dict = CFDictionaryCreateMutable(NULL, 0,
		    &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
	if (old != NULL)
		CFRelease(old);
	if (dict == NULL)
		return (SH_ERR_FAILED);
	if (name[0] == '\0')
		CFDictionaryRemoveValue(dict, key);
	else {
		value = CFStringCreateWithCString(NULL, name,
		    kCFStringEncodingUTF8);
		if (value == NULL) {
			CFRelease(dict);
			return (SH_ERR_INVALID);
		}
		CFDictionarySetValue(dict, key, value);
		CFRelease(value);
	}
	xml = CFPropertyListCreateData(NULL, dict, kCFPropertyListXMLFormat_v1_0,
	    0, NULL);
	CFRelease(dict);
	if (xml == NULL)
		return (SH_ERR_FAILED);
	ok = sh_write_file(AUDIO_PREFS, (const char *)CFDataGetBytePtr(xml),
	    (size_t)CFDataGetLength(xml));
	CFRelease(xml);
	if (!ok)
		return (SH_ERR_FAILED);
	(void)notify_post(AUDIO_NOTIFY);
	return (SH_OK);
}
