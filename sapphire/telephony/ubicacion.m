// Ubicacion: locationd asks Apple's own modem (libARI) for its satellites; there is none here, and it waited for its answer for ever: every
// program that asked whether it may know the place hung with it (Maps' main thread), until locationd was started again. The function's own word
// for "no connection", -1, at once
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
static int none(const char *name, int *out, int n, void *queue, unsigned a, unsigned b) { return -1; }
__attribute__((constructor)) static void go(void) {
	if (strcmp(getprogname(), "locationd")) return;
	void *ari = dlopen("/usr/lib/libARI.dylib", RTLD_NOW), *f = ari ? dlsym(ari, "_ZN7AriHost14RegisterClientEPKcPiP16dispatch_queue_sjj") : 0;
	void (*hook)(void *, void *, void **) = dlsym(dlopen("/var/jb/usr/lib/libsubstrate.dylib", RTLD_NOW), "MSHookFunction"); static void *old; if (f && hook) hook(f, (void *)none, &old);
	char b[200]; int d = open("/dev/console", O_WRONLY | O_NOCTTY), k = snprintf(b, sizeof b, "locationd: Apple's modem is not asked for satellites (libARI %p, function %p, replaced: %d)\n", ari, f, old != 0); if (d >= 0) { write(d, b, k); close(d); } }
