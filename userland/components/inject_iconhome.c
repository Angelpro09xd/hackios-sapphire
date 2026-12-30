/*
 * inject_iconhome.c: Metal's cache of compiled libraries kept from one start of the phone to the next.
 * (The kernel gives every program FS_CACHE_REUSE_ON_REBOOT=1, see exec_extract_strings: without it what an earlier start
 * iconservicesagent, whose user (_iconservices) has /var/empty for a home, is told of a folder: 24 s of a core at each start.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CASA "/private/var/db/iconservices-home"

__attribute__((constructor)) static void
casa(void)
{
	if (strcmp(getprogname(), "iconservicesagent") != 0 || access(CASA, W_OK) != 0) {
		return;
	}
	void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
	void (*path)(CFStringRef) = metal != NULL ? (void (*)(CFStringRef))dlsym(metal, "MTLSetShaderCachePath") : NULL;

	if (path != NULL) {
		mkdir(CASA "/metal", 0700);
		path(CFSTR(CASA "/metal"));          /* (an NSString: a C string there is a crash, and lsd and SpringBoard wait for this program) */
	}
}
