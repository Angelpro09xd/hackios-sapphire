/*
 * ccbridge.dylib: loaded into Apple's CommCenter (DYLD_INSERT_LIBRARIES in its launchd job) so
 * that iOS's own telephony stack runs on the sapphire's Qualcomm modem. Apple's Qualcomm iPhones
 * ("Maverick" basebands) speak QMI in QMUX frames over PCIe channels (libPCITransport.dylib);
 * ours speaks the same QMI over QRTR (/dev/darwin-qmiN, kernel 0220). This library patches
 * the places where CommCenter would talk to Apple hardware we do not have.
 *
 * Addresses are iOS 16.7.16 (20H392) iPhone10,3 shared cache addresses, unslid; every patch
 * first checks the instruction bytes it expects and leaves the function alone if they differ.
 * Log: /private/var/tmp/puente.log.
 *
 * The Apple drivers it opens (AppleBaseband: power, reset, GPIO; AppleIPAppender: cellular data)
 * are answered by a fake IOKit in this library (fake_classes); Apple's AppleBasebandManager takes
 * its fake-boot path (no firmware download). ApplePDPHelperInterface::init() patched to return
 * true was the first try: registerHandlerInternal() then asserts (no notification port).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <pthread.h>
#include <mach/thread_act.h>
#include <libkern/OSCacheControl.h>
#include <stdlib.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <spawn.h>
#include <notify.h>
#include <sys/ioctl.h>
#include <sys/select.h>

#define CACHE_BASE              0x180000000UL

extern const void *_dyld_get_shared_cache_range(size_t *length);

static uintptr_t slide;
static int verbose_bridge = 1;
static int log_fd = -1;

static void
say(const char *fmt, ...)
{
	char buf[512];
	struct timeval tv;
	gettimeofday(&tv, NULL);
	int n = snprintf(buf, sizeof(buf), "%ld.%03d [%d] ", (long)tv.tv_sec, (int)(tv.tv_usec / 1000), getpid());
	va_list ap;
	va_start(ap, fmt);
	n += vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
	buf[n++] = '\n';
	/* one writer at a time: the rotation below closes and reopens log_fd under the other threads */
	static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
	pthread_mutex_lock(&log_lock);
	if (log_fd < 0) {
		log_fd = open("/private/var/tmp/puente.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
	}
	if (log_fd >= 0) {
		/*
		 * At most 8 MB, then it becomes ccbridge.log.1 (the one before goes). Checked every 64
		 * writes. If the rename is refused (/var/tmp is sticky: a ccbridge.log.1 or ccbridge.log
		 * owned by root makes rename() EPERM for CommCenter's _wireless; or the sandbox), the old
		 * .1 is removed and the rename tried again, and failing that the log is cut to 0 in place.
		 */
		static unsigned writes;
		struct stat st;
		if ((writes++ & 63) == 0 && fstat(log_fd, &st) == 0 && st.st_size > 8 * 1024 * 1024) {
			int e1 = 0, e2 = 0;
			if (rename("/private/var/tmp/puente.log", "/private/var/tmp/puente.log.1") != 0) {
				e1 = errno;
				unlink("/private/var/tmp/puente.log.1");
				if (rename("/private/var/tmp/puente.log", "/private/var/tmp/puente.log.1") != 0) e2 = errno;
			}
			if (e2 != 0) {
				ftruncate(log_fd, 0);
			} else {
				close(log_fd);
				log_fd = open("/private/var/tmp/puente.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
			}
			if (log_fd >= 0 && (e1 || e2)) {
				char note[160];
				int m = snprintf(note, sizeof(note), "log rotation: rename errno %d, %s (errno %d)\n", e1,
				    e2 ? "cut to 0 in place" : "renamed after removing the old .1", e2);
				write(log_fd, note, (size_t)m);
			}
		}
		if (log_fd >= 0) {
			write(log_fd, buf, (size_t)n);
		}
	}
	pthread_mutex_unlock(&log_lock);
}

/* overwrite instructions in the shared cache (a private copy of the page, then r-x again) */
static int
patch_code(const char *what, uintptr_t addr, uint64_t expect, const uint32_t *insns, unsigned count)
{
	uint32_t *p = (uint32_t *)(addr + slide);
	uint64_t have;
	memcpy(&have, p, 8);
	if (have != expect) {
		say("%s: %#lx holds %016llx, not %016llx: left alone", what, addr, (unsigned long long)have,
		    (unsigned long long)expect);
		return -1;
	}
	vm_address_t page = (vm_address_t)p & ~(vm_address_t)(vm_page_size - 1);
	vm_size_t size = ((vm_address_t)(p + count) - page + vm_page_size - 1) & ~(vm_size_t)(vm_page_size - 1);
	kern_return_t kr = vm_protect(mach_task_self(), page, size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("%s: not writable (%d)", what, kr);
		return -1;
	}
	memcpy(p, insns, count * 4);
	kr = vm_protect(mach_task_self(), page, size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(p, count * 4);
	say("%s: patched at %#lx%s", what, addr, kr == KERN_SUCCESS ? "" : " (r-x again FAILED)");
	return 0;
}

/*
 * Inline hooks with trampolines: the first 4 instructions of the target go to an executable
 * buffer followed by a jump back; the target starts with "ldr x16, #8; br x16; .quad hook".
 * Only for targets whose first 4 instructions do not depend on the PC (checked).
 */
static int
pc_relative(uint32_t i)
{
	return (i & 0x9f000000u) == 0x90000000u ||    /* adrp */
	    (i & 0x9f000000u) == 0x10000000u ||       /* adr */
	    (i & 0x7c000000u) == 0x14000000u ||       /* b, bl */
	    (i & 0xff000010u) == 0x54000000u ||       /* b.cond */
	    (i & 0x7e000000u) == 0x34000000u ||       /* cbz, cbnz */
	    (i & 0x7e000000u) == 0x36000000u ||       /* tbz, tbnz */
	    (i & 0x3b000000u) == 0x18000000u;         /* ldr (literal) */
}

static uint32_t *tramp_pool;
static unsigned tramp_used;

static void *hook_at(const char *name, uint32_t *target, void *replacement);

static void *
hook(const char *name, void *replacement)
{
	uint32_t *target = (uint32_t *)dlsym(RTLD_DEFAULT, name);
	if (target == NULL) {
		say("hook %s: no such symbol", name);
		return NULL;
	}
	return hook_at(name, target, replacement);
}

/* a cache function by its unslid address (for images not loaded yet: the whole cache is mapped) */
static void *
hook_cache(const char *name, uintptr_t addr, void *replacement)
{
	return hook_at(name, (uint32_t *)(addr + slide), replacement);
}

/* the first 8 bytes at a cache address (unslid) are the ones expected: else say so and leave it alone */
static int
cache_bytes_are(const char *what, uintptr_t addr, uint64_t expect)
{
	uint64_t have;
	memcpy(&have, (const void *)(addr + slide), 8);
	if (have != expect) {
		say("%s: %#lx holds %016llx, not %016llx: left alone", what, (unsigned long)addr, (unsigned long long)have,
		    (unsigned long long)expect);
		return 0;
	}
	return 1;
}

static void *
hook_sym(const char *name, const char *symbol, void *replacement)
{
	uint32_t *target = (uint32_t *)dlsym(RTLD_DEFAULT, symbol);
	if (target == NULL) {
		say("hook %s: no such symbol", name);
		return NULL;
	}
	return hook_at(name, target, replacement);
}

/* a function that answers the same always */
static void
fixed(const char *name, const char *symbol, int value)
{
	uintptr_t at = (uintptr_t)dlsym(RTLD_DEFAULT, symbol);
	uint64_t have;
	if (at == 0) {
		say("%s: no such symbol", name);
		return;
	}
	const uint32_t code[2] = { 0x52800000u | (uint32_t)value << 5, 0xd65f03c0u };
	memcpy(&have, (void *)at, 8);
	patch_code(name, at - slide, have, code, 2);
}

/*
 * The iPhone 11's modem is Intel's; the phone's is Qualcomm's, as the iPhone 12's is (radio 9 of
 * libTelephonyUtil's table, vendor 1, product 0x63; the older ones have no values left in libTelephonyCapabilities). The library keeps what it found in four words, each read by
 * a getter: adrp x8; ldr w0, [x8, #o] at +0x10 of it (after its dispatch_once).
 */
static void
radio_word(const char *getter, int value)
{
	uint32_t *f = (uint32_t *)dlsym(RTLD_DEFAULT, getter);
	if (f == NULL) {
		say("%s: no such symbol", getter);
		return;
	}
	int was = ((int (*)(void))f)();
	uint32_t a = f[4], l = f[5];
	if ((a & 0x9f00001fu) != 0x90000008u || (l & 0xffc003ffu) != 0xb9400100u) {
		say("%s: not as expected (%08x %08x)", getter, a, l);
		return;
	}
	int64_t pages = (int64_t)(((uint64_t)(a >> 5 & 0x7ffff) << 2 | (a >> 29 & 3)) << 43) >> 43;
	int *word = (int *)(((uintptr_t)(f + 4) & ~0xfffUL) + (uintptr_t)(pages * 4096) + ((l >> 10 & 0xfff) << 2));
	kern_return_t kr = vm_protect(mach_task_self(), (vm_address_t)word & ~(vm_page_size - 1), vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE);
	*word = value;
	say("%s: %d, now %d (%d)", getter, was, ((int (*)(void))f)(), kr);
}
static void
radio_set(void)
{
	int product = 0x63, radio = 9;
	FILE *f = fopen("/private/var/tmp/puente.radio", "r");
	if (f != NULL) {
		fscanf(f, "%i %i", &product, &radio);
		fclose(f);
	}
	radio_word("TelephonyRadiosGetProduct", product);
	radio_word("TelephonyRadiosGetRadio", radio);
	radio_word("TelephonyRadiosGetRadioVendor", 1);
}

static void *
hook_at(const char *name, uint32_t *target, void *replacement)
{
	if (tramp_pool == NULL) {
		tramp_pool = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (tramp_pool == MAP_FAILED) {
			tramp_pool = NULL;
			return NULL;
		}
	}
	uint32_t *t = tramp_pool + tramp_used, *p = t;
	mprotect(tramp_pool, 0x4000, PROT_READ | PROT_WRITE);
	for (int k = 0; k < 4; k++) {
		const uint32_t i = target[k];
		if ((i & 0x1f000000u) == 0x10000000u) {         /* adr, adrp: the address itself, in four moves */
			int64_t v = (int64_t)(((uint64_t)(i >> 5 & 0x7ffff) << 2 | (i >> 29 & 3)) << 43) >> 43;
			uint64_t to = i >> 31 ? ((uint64_t)(target + k) & ~0xfffULL) + (uint64_t)(v * 4096) : (uint64_t)(target + k) + (uint64_t)v;
			for (unsigned s = 0; s < 4; s++) {
				*p++ = (s ? 0xf2800000u : 0xd2800000u) | s << 21 | (uint32_t)(to >> (16 * s) & 0xffff) << 5 | (i & 31);
			}
		} else if ((i & 0x7e000000u) == 0x34000000u || (i & 0xff000010u) == 0x54000000u) { /* cbz, cbnz, b.cond: over a long jump */
			const int64_t v = (int64_t)((uint64_t)(i >> 5 & 0x7ffff) << 45) >> 43;
			const uint64_t to = (uint64_t)(target + k) + (uint64_t)v;
			*p++ = (i & ~0xffffe0u) | 2u << 5;
			*p++ = 0x14000005u;
			*p++ = 0x58000050u;
			*p++ = 0xd61f0200u;
			memcpy(p, &to, 8);
			p += 2;
		} else if (pc_relative(i)) {
			say("hook %s: instruction %d (%08x) depends on the PC: not hooked", name, k, i);
			mprotect(tramp_pool, 0x4000, PROT_READ | PROT_EXEC);
			return NULL;
		} else {
			*p++ = i;
		}
	}
	if ((uintptr_t)p & 4) {
		*p++ = 0xd503201fu;
	}
	*p++ = 0x58000050u;                     /* ldr x16, #8 */
	*p++ = 0xd61f0200u;                     /* br x16 */
	uint64_t back = (uint64_t)(target + 4);
	memcpy(p, &back, 8);
	p += 2;
	tramp_used = (unsigned)(((p - tramp_pool) + 1) & ~1);
	mprotect(tramp_pool, 0x4000, PROT_READ | PROT_EXEC);
	sys_icache_invalidate(t, (size_t)((char *)p - (char *)t));

	uint32_t detour[4] = { 0x58000050u, 0xd61f0200u, 0, 0 };
	uint64_t to = (uint64_t)replacement;
	memcpy(detour + 2, &to, 8);
	vm_address_t page = (vm_address_t)target & ~(vm_address_t)(vm_page_size - 1);
	vm_size_t size = ((vm_address_t)(target + 4) - page + vm_page_size - 1) & ~(vm_size_t)(vm_page_size - 1);
	if (vm_protect(mach_task_self(), page, size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("hook %s: not writable", name);
		return NULL;
	}
	memcpy(target, detour, 16);
	vm_protect(mach_task_self(), page, size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(target, 16);
	say("hook %s: on", name);
	return t;
}

/*
 * A fake IOKit for the Apple drivers CommCenter wants and we do not have. A fake service or
 * connection is a mach port of our own (a unique name the real IOKit never hands out here);
 * the calls on it are answered and logged.
 */
#define FAKE_MAX        32
static const char *fake_classes[] = { "AppleBaseband", "AppleIPAppender", "AppleBasebandPCIControl", NULL };
static struct { mach_port_t port; const char *cls; int kind; } fakes[FAKE_MAX];   /* kind 1 service, 2 connection, 3 iterator */
static unsigned nfakes;

static mach_port_t
fake_new(const char *cls, int kind)
{
	mach_port_t p = MACH_PORT_NULL;
	if (nfakes >= FAKE_MAX || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p) != KERN_SUCCESS) {
		return MACH_PORT_NULL;
	}
	/* a send right too, with extra references: IOObjectRetain/Release work on it like on a real one */
	mach_port_insert_right(mach_task_self(), p, p, MACH_MSG_TYPE_MAKE_SEND);
	mach_port_mod_refs(mach_task_self(), p, MACH_PORT_RIGHT_SEND, 1000);
	fakes[nfakes].port = p;
	fakes[nfakes].cls = cls;
	fakes[nfakes].kind = kind;
	nfakes++;
	return p;
}

static int
fake_find(mach_port_t p, const char **cls)
{
	for (unsigned i = 0; i < nfakes; i++) {
		if (fakes[i].port == p && p != MACH_PORT_NULL) {
			if (cls) *cls = fakes[i].cls;
			return fakes[i].kind;
		}
	}
	return 0;
}

/* the class a matching dictionary asks for, if it is one we fake */
static const char *
fake_class_of(CFDictionaryRef d, char *desc, size_t descsz)
{
	desc[0] = 0;
	if (d == NULL || CFGetTypeID(d) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	static const char *keys[] = { "IOProviderClass", "IONameMatch", "IOClass" };
	for (int k = 0; k < 3; k++) {
		CFStringRef key = CFStringCreateWithCString(NULL, keys[k], kCFStringEncodingUTF8);
		CFTypeRef v = CFDictionaryGetValue(d, key);
		CFRelease(key);
		char buf[128] = "";
		if (v != NULL && CFGetTypeID(v) == CFStringGetTypeID()) {
			CFStringGetCString(v, buf, sizeof(buf), kCFStringEncodingUTF8);
		} else if (v != NULL && CFGetTypeID(v) == CFArrayGetTypeID() && CFArrayGetCount(v) > 0) {
			CFTypeRef e = CFArrayGetValueAtIndex(v, 0);
			if (CFGetTypeID(e) == CFStringGetTypeID()) CFStringGetCString(e, buf, sizeof(buf), kCFStringEncodingUTF8);
		}
		if (buf[0]) {
			snprintf(desc, descsz, "%s=%s", keys[k], buf);
			for (int c = 0; fake_classes[c]; c++) {
				if (strcmp(buf, fake_classes[c]) == 0) return fake_classes[c];
			}
			return NULL;
		}
	}
	snprintf(desc, descsz, "(other matching)");
	return NULL;
}

static io_service_t (*real_GetMatchingService)(mach_port_t, CFDictionaryRef);
static kern_return_t (*real_GetMatchingServices)(mach_port_t, CFDictionaryRef, io_iterator_t *);
static kern_return_t (*real_AddMatchingNotification)(IONotificationPortRef, const io_name_t, CFDictionaryRef,
    IOServiceMatchingCallback, void *, io_iterator_t *);
static io_object_t (*real_IteratorNext)(io_iterator_t);
static kern_return_t (*real_ServiceOpen)(io_service_t, task_port_t, uint32_t, io_connect_t *);
static kern_return_t (*real_ServiceClose)(io_connect_t);
static kern_return_t (*real_CallMethod)(mach_port_t, uint32_t, const uint64_t *, uint32_t, const void *, size_t,
    uint64_t *, uint32_t *, void *, size_t *);
static kern_return_t (*real_CallAsyncMethod)(mach_port_t, uint32_t, mach_port_t, uint64_t *, uint32_t,
    const uint64_t *, uint32_t, const void *, size_t, uint64_t *, uint32_t *, void *, size_t *);
static CFTypeRef (*real_SearchCFProperty)(io_registry_entry_t, const io_name_t, CFStringRef, CFAllocatorRef, IOOptionBits);
static kern_return_t (*real_AddInterestNotification)(IONotificationPortRef, io_service_t, const io_name_t,
    IOServiceInterestCallback, void *, io_object_t *);

static io_service_t
my_GetMatchingService(mach_port_t main, CFDictionaryRef matching)
{
	char desc[160];
	const char *cls = fake_class_of(matching, desc, sizeof(desc));
	if (cls != NULL) {
		if (matching) CFRelease(matching);  /* consumed, as by IOKit */
		io_service_t s = fake_new(cls, 1);
		say("IOServiceGetMatchingService %s -> fake %#x", desc, s);
		return s;
	}
	io_service_t s = real_GetMatchingService(main, matching);
	say("IOServiceGetMatchingService %s -> %#x", desc, s);
	return s;
}

static kern_return_t
my_GetMatchingServices(mach_port_t main, CFDictionaryRef matching, io_iterator_t *it)
{
	char desc[160];
	const char *cls = fake_class_of(matching, desc, sizeof(desc));
	if (cls != NULL) {
		if (matching) CFRelease(matching);
		*it = fake_new(cls, 3);
		say("IOServiceGetMatchingServices %s -> fake iterator %#x", desc, *it);
		return KERN_SUCCESS;
	}
	kern_return_t kr = real_GetMatchingServices(main, matching, it);
	say("IOServiceGetMatchingServices %s -> %#x", desc, kr);
	return kr;
}

static kern_return_t
my_AddMatchingNotification(IONotificationPortRef port, const io_name_t type, CFDictionaryRef matching,
    IOServiceMatchingCallback cb, void *ref, io_iterator_t *it)
{
	char desc[160];
	const char *cls = fake_class_of(matching, desc, sizeof(desc));
	if (cls != NULL) {
		if (matching) CFRelease(matching);
		*it = fake_new(cls, 3);
		say("IOServiceAddMatchingNotification %s %s -> fake iterator %#x", type, desc, *it);
		return KERN_SUCCESS;
	}
	kern_return_t kr = real_AddMatchingNotification(port, type, matching, cb, ref, it);
	say("IOServiceAddMatchingNotification %s %s -> %#x", type, desc, kr);
	return kr;
}

/* a fake iterator gives one fake service of its class, then nothing */
static io_object_t
my_IteratorNext(io_iterator_t it)
{
	const char *cls;
	if (fake_find(it, &cls) == 3) {
		for (unsigned i = 0; i < nfakes; i++) {
			if (fakes[i].port == it) {
				if (fakes[i].kind == 3 && fakes[i].cls != NULL) {
					fakes[i].cls = NULL;    /* drained */
					io_service_t s = fake_new(cls, 1);
					say("IOIteratorNext fake %#x -> fake service %#x (%s)", it, s, cls);
					return s;
				}
			}
		}
		return MACH_PORT_NULL;
	}
	return real_IteratorNext(it);
}

static kern_return_t
my_ServiceOpen(io_service_t s, task_port_t task, uint32_t type, io_connect_t *c)
{
	const char *cls;
	if (fake_find(s, &cls) == 1) {
		*c = fake_new(cls, 2);
		say("IOServiceOpen fake %s type %u -> %#x", cls, type, *c);
		return KERN_SUCCESS;
	}
	return real_ServiceOpen(s, task, type, c);
}

static kern_return_t
my_ServiceClose(io_connect_t c)
{
	if (fake_find(c, NULL) == 2) {
		return KERN_SUCCESS;
	}
	return real_ServiceClose(c);
}

static kern_return_t
fake_call(const char *how, mach_port_t c, const char *cls, uint32_t sel, const uint64_t *in, uint32_t inCnt,
    size_t inStructCnt, uint64_t *out, uint32_t *outCnt, void *outStruct, size_t *outStructCnt)
{
	char ins[128] = "";
	for (uint32_t k = 0, o = 0; k < inCnt && k < 6 && o < sizeof(ins) - 24; k++) {
		o += (uint32_t)snprintf(ins + o, sizeof(ins) - o, " %#llx", (unsigned long long)in[k]);
	}
	say("%s %s sel %u in[%u]:%s struct %zu -> out %u, struct %zu", how, cls, sel, inCnt, ins, inStructCnt,
	    outCnt ? *outCnt : 0, outStructCnt ? *outStructCnt : 0);
	if (outCnt) {
		for (uint32_t k = 0; k < *outCnt; k++) out[k] = 0;
	}
	if (outStruct && outStructCnt) {
		memset(outStruct, 0, *outStructCnt);
	}
	return KERN_SUCCESS;
}

static kern_return_t
my_CallMethod(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t inCnt, const void *inStruct, size_t inStructCnt,
    uint64_t *out, uint32_t *outCnt, void *outStruct, size_t *outStructCnt)
{
	const char *cls;
	if (fake_find(c, &cls) == 2) {
		return fake_call("IOConnectCallMethod", c, cls, sel, in, inCnt, inStructCnt, out, outCnt, outStruct, outStructCnt);
	}
	return real_CallMethod(c, sel, in, inCnt, inStruct, inStructCnt, out, outCnt, outStruct, outStructCnt);
}

static kern_return_t
my_CallAsyncMethod(mach_port_t c, uint32_t sel, mach_port_t wake, uint64_t *ref, uint32_t refCnt, const uint64_t *in,
    uint32_t inCnt, const void *inStruct, size_t inStructCnt, uint64_t *out, uint32_t *outCnt, void *outStruct,
    size_t *outStructCnt)
{
	const char *cls;
	if (fake_find(c, &cls) == 2) {
		return fake_call("IOConnectCallAsyncMethod", c, cls, sel, in, inCnt, inStructCnt, out, outCnt, outStruct, outStructCnt);
	}
	return real_CallAsyncMethod(c, sel, wake, ref, refCnt, in, inCnt, inStruct, inStructCnt, out, outCnt, outStruct, outStructCnt);
}

static kern_return_t (*real_CallScalar)(mach_port_t, uint32_t, const uint64_t *, uint32_t, uint64_t *, uint32_t *);
static kern_return_t (*real_CallStruct)(mach_port_t, uint32_t, const void *, size_t, void *, size_t *);
static kern_return_t (*real_CallAsyncScalar)(mach_port_t, uint32_t, mach_port_t, uint64_t *, uint32_t, const uint64_t *,
    uint32_t, uint64_t *, uint32_t *);
static kern_return_t (*real_CallAsyncStruct)(mach_port_t, uint32_t, mach_port_t, uint64_t *, uint32_t, const void *, size_t,
    void *, size_t *);

static kern_return_t
my_CallScalar(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t inCnt, uint64_t *out, uint32_t *outCnt)
{
	const char *cls;
	if (fake_find(c, &cls) == 2) {
		return fake_call("IOConnectCallScalarMethod", c, cls, sel, in, inCnt, 0, out, outCnt, NULL, NULL);
	}
	return real_CallScalar(c, sel, in, inCnt, out, outCnt);
}

static kern_return_t
my_CallStruct(mach_port_t c, uint32_t sel, const void *inS, size_t inSCnt, void *outS, size_t *outSCnt)
{
	const char *cls;
	if (fake_find(c, &cls) == 2) {
		return fake_call("IOConnectCallStructMethod", c, cls, sel, NULL, 0, inSCnt, NULL, NULL, outS, outSCnt);
	}
	return real_CallStruct(c, sel, inS, inSCnt, outS, outSCnt);
}

static kern_return_t
my_CallAsyncScalar(mach_port_t c, uint32_t sel, mach_port_t wake, uint64_t *ref, uint32_t refCnt, const uint64_t *in,
    uint32_t inCnt, uint64_t *out, uint32_t *outCnt)
{
	const char *cls;
	if (fake_find(c, &cls) == 2) {
		return fake_call("IOConnectCallAsyncScalarMethod", c, cls, sel, in, inCnt, 0, out, outCnt, NULL, NULL);
	}
	return real_CallAsyncScalar(c, sel, wake, ref, refCnt, in, inCnt, out, outCnt);
}

static kern_return_t
my_CallAsyncStruct(mach_port_t c, uint32_t sel, mach_port_t wake, uint64_t *ref, uint32_t refCnt, const void *inS,
    size_t inSCnt, void *outS, size_t *outSCnt)
{
	const char *cls;
	if (fake_find(c, &cls) == 2) {
		return fake_call("IOConnectCallAsyncStructMethod", c, cls, sel, NULL, 0, inSCnt, NULL, NULL, outS, outSCnt);
	}
	return real_CallAsyncStruct(c, sel, wake, ref, refCnt, inS, inSCnt, outS, outSCnt);
}

static CFTypeRef
my_SearchCFProperty(io_registry_entry_t e, const io_name_t plane, CFStringRef key, CFAllocatorRef a, IOOptionBits o)
{
	const char *cls;
	if (fake_find(e, &cls) != 0) {
		char k[128] = "";
		if (key) CFStringGetCString(key, k, sizeof(k), kCFStringEncodingUTF8);
		say("property %s of fake %s: none", k, cls);
		return NULL;
	}
	return real_SearchCFProperty(e, plane, key, a, o);
}

static kern_return_t
my_AddInterestNotification(IONotificationPortRef port, io_service_t s, const io_name_t type, IOServiceInterestCallback cb,
    void *ref, io_object_t *n)
{
	const char *cls;
	if (fake_find(s, &cls) == 1) {
		*n = fake_new(cls, 4);
		say("IOServiceAddInterestNotification %s on fake %s -> %#x", type, cls, *n);
		return KERN_SUCCESS;
	}
	return real_AddInterestNotification(port, s, type, cb, ref, n);
}

/*
 * Spies on AppleBasebandManager's BootModule (libBasebandManager, exported C++ methods): which
 * stage runs, with which state. They log and go on to the original.
 */
static void *bm_this;
static void (*real_bm_initialize)(void *, void *);
static void (*real_bm_start)(void *, void *);
static void (*real_bm_finish)(void *);
static void (*real_bm_change)(void *, int);
static void (*real_bm_boot)(void *);

static void my_bm_initialize(void *t, void *g) { bm_this = t; say("BootModule::initialize(%p)", t); real_bm_initialize(t, g); }
static void my_bm_start(void *t, void *g) { bm_this = t; say("BootModule::start(%p)", t); real_bm_start(t, g); }
static void my_bm_finish(void *t) { say("BootModule::finishInitialization_sync(%p)", t); real_bm_finish(t); }
static void *mav_controller;
#define MAX_SHIMS 4
static void *qmi_shims[MAX_SHIMS];
static unsigned qmi_iface[MAX_SHIMS], nshims;
static void *pci_shims_seen[4];
static unsigned npci_seen;
static int (*real_shim_init)(void *);
static int (*real_shim_engage)(void *, void *);
static int my_shim_init(void *t) { int r = real_shim_init(t); if (npci_seen < 4) pci_shims_seen[npci_seen++] = t; say("pci_shim::init(%p) -> %d", t, r); return r; }
static int (*real_ctl_engage)(void *);
static void *ipc_controller;
static void (*real_ipc_change)(void *, int);
static void my_ipc_change(void *t, int st) { ipc_controller = t; say("RouterIPCController::changeState_sync(%p, %d)", t, st); real_ipc_change(t, st); }
static void (*real_ipc_ctor)(void *, void *);
static void (*real_ipc_activate)(void *);
static void my_ipc_ctor(void *t, void *w) { ipc_controller = t; say("RouterIPCController %p", t); real_ipc_ctor(t, w); }
static int ipc_activated, bm_booting, engaged_once;
static void engage_later(void *arg);
/*
 * RouterIPCController's layout, from its code (checked in bm_spies_install, ipc_layout_ok):
 *   +0x58 its serial queue "ipc.router.ctrl" (constructor 0x1b7f9efac..efd0: dispatch_queue_create_with_target,
 *         stored at [this+0x48+0x10]); RouterIPCController::engage(std::function) 0x1b7f9f958 does
 *         "ldr x20, [x20, #0x58]" and dispatch_async_f's its lambda (0x1b7fa196c) there.
 *   +0xb0 fState: 0 kOffline, 1 kEngaged, 2 kDisengaged, 3 kSleep (table 0x1d90e5db8). engage_sync()
 *         0x1b7fa0604 "ldr w8, [x20, #0xb0]; cmp w8, #2" and asserts (ABM ASSERT "fState ==
 *         State::kDisengaged", RouterIPCController.cpp:161, brk at +0x2a8) when it is anything else.
 *   activate() (kOffline -> kDisengaged), engage_sync (-> kEngaged), recover_sync (-> kDisengaged),
 *   teardown_sync (-> kOffline), sleep/wake write fState themselves: changeState_sync is not called.
 */
#define IPC_QUEUE_OFF   0x18
#define IPC_STATE_OFF   0x78
#define IPC_DISENGAGED  2
static int ipc_layout_ok;
/*
 * Engage once both have happened: the IPC controller activated (kDisengaged) and the fake boot began.
 * ABM engages it itself now (QMITransportService::engage -> RouterIPCController::engage -> its queue
 * -> engage_sync, every boot): ours is only the fallback, late enough to let ABM go first -- if ours
 * went first, ABM's own lambda would find kEngaged and answer its caller "failed".
 */
static void
maybe_engage(void)
{
	if (ipc_activated && bm_booting && !__sync_lock_test_and_set(&engaged_once, 1)) {
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC),
		    dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), NULL, engage_later);
	}
}
static void my_ipc_activate(void *t) { ipc_controller = t; say("RouterIPCController::activate(%p)", t); real_ipc_activate(t); ipc_activated = 1; maybe_engage(); }

/* on the controller's own queue, like Apple's engage lambda (0x1b7fa19c8): engage_sync only from kDisengaged */
static void
engage_on_ctl_queue(void *ctl)
{
	int st = *(volatile int *)((char *)ctl + IPC_STATE_OFF);
	if (st != IPC_DISENGAGED) {
		say("RouterIPCController %p is in state %d (0 off, 1 engaged, 2 disengaged, 3 sleep): not engaging it ourselves", ctl, st);
		return;
	}
	/* RouterIPCController::engage_sync(): setup, router engage, kEngaged, workers (QMux start) */
	int (*engage_sync)(void *) = (int (*)(void *))dlsym(RTLD_DEFAULT, "_ZN19RouterIPCController11engage_syncEv");
	say("RouterIPCController::engage_sync(%p) ourselves, on its queue", ctl);
	int r = engage_sync(ctl);
	say("  engage_sync -> %d", r);
}

static void
engage_later(void *arg)
{
	(void)arg;
	if (ipc_controller != NULL) {
		dispatch_queue_t q = ipc_layout_ok ? *(dispatch_queue_t *)((char *)ipc_controller + IPC_QUEUE_OFF) : NULL;
		if (q == NULL) {
			/* off its queue engage_sync races ABM's own engage and traps on the state assertion */
			say("RouterIPCController %p: layout not as expected (or no queue): not engaging it", ipc_controller);
			return;
		}
		dispatch_async_f(q, ipc_controller, engage_on_ctl_queue);
	} else if (mav_controller != NULL && real_ctl_engage != NULL) {
		say("engaging mav_router controller %p ourselves", mav_controller);
		real_ctl_engage(mav_controller);
		say("  engage returned");
		/* the controller engages only the first PCI device: the second QMI channel too */
		for (unsigned i = 0; i < npci_seen; i++) {
			int done = 0;
			for (unsigned k = 0; k < nshims; k++) done |= qmi_shims[k] == pci_shims_seen[i];
			if (!done && real_shim_engage != NULL) {
				dispatch_group_t g = dispatch_group_create();
				say("engaging pci_shim %p ourselves", pci_shims_seen[i]);
				real_shim_engage(pci_shims_seen[i], g);
			}
		}
	}
}

static void
my_bm_change(void *t, int st)
{
	say("BootModule::changeState_sync(%p, %d)", t, st);
	real_bm_change(t, st);
	if (st == 2) {      /* Booting (fake boot): nothing engages the PCI devices, we do, before QMux starts */
		bm_booting = 1;
		maybe_engage();
	}
}
static void my_bm_boot(void *t) { say("BootModule::boot_sync(%p)", t); real_bm_boot(t); }

/*
 * Why ABM resets the baseband. BootModule states (table 0x1d90e2bb0): 0 Not Booted, 1 Resetting,
 * 2 Booting, 3 Booted, 4 IsReady, 5 Boot Error, 6 Dead, 7 Shutting Down, 8 Shutdown.
 * BootModule::requestReset(ResetInfo, dispatch::block<void(^)(int, std::string)>) 0x1b7f40794 has three
 * callers in libBasebandManager, told apart by the return address:
 *   0x1b7f44150  BootModule::init block_invoke_2: a PCI event ("PCI-EVENT: ...", pci::event::Listener)
 *   0x1b7f46f18  BootModule::initialize block_invoke.33: a client's reset command (CommCenter et al.)
 *   0x1b7f4a064  BootModule::handleBootFailed_sync
 * ResetInfo::asString() const 0x1b7fa31e0 gives Apple's own description (std::string returned via x8:
 * a 24-byte struct return in C is the same convention). libc++ alternate layout: byte 23 < 0 -> long
 * string {char *data; size_t size; size_t cap}, else inline chars with byte 23 = size.
 *
 * Loop breaker: when the resets come faster than RESET_BURST in RESET_WINDOW s, further requests
 * are answered the way Apple's own "#I Ignoring modem reset request" path does
 * (capabilities::bb::abm::shouldIgnoreResets(), 0x1b7f40898..408bc: completion block called with
 * (0, "") and nothing else) for RESET_QUIET s. OFF by default: only when /private/var/tmp/puente.breakloop exists.
 */
#define RESET_BURST     5
#define RESET_WINDOW    60
#define RESET_QUIET     600
struct cxx_string { char b[24]; };
static struct cxx_string (*resetinfo_asstring)(const void *);
static void (*cxx_delete)(void *);
static void (*real_bm_request_reset)(void *, void *, void *);
static void (*real_bm_boot_failed)(void *, void *);

static void
cxx_string_get(struct cxx_string *s, char *out, size_t outsz, int destroy)
{
	const char *p;
	size_t n;
	if ((signed char)s->b[23] < 0) {
		memcpy(&p, s->b, sizeof(p));
		memcpy(&n, s->b + 8, sizeof(n));
	} else {
		p = s->b;
		n = (unsigned char)s->b[23];
	}
	if (n >= outsz) n = outsz - 1;
	memcpy(out, p, n);
	out[n] = 0;
	if (destroy && (signed char)s->b[23] < 0 && cxx_delete != NULL) cxx_delete((void *)p);
}

static void
my_bm_request_reset(void *t, void *info, void *blk)
{
	uintptr_t lr = (uintptr_t)__builtin_return_address(0) - slide;
	const char *who = lr == 0x1b7f44150UL ? "PCI event" : lr == 0x1b7f46f18UL ? "client reset command" :
	    lr == 0x1b7f4a064UL ? "boot failed" : "?";
	char why[256] = "?";
	if (resetinfo_asstring != NULL && info != NULL) {
		struct cxx_string s = resetinfo_asstring(info);
		cxx_string_get(&s, why, sizeof(why), 1);
	}
	say("BootModule::requestReset from %#lx (%s): %s", (unsigned long)lr, who, why);

	static time_t win_start, quiet_until;
	static int in_win;
	time_t now = time(NULL);
	if (now - win_start > RESET_WINDOW) { win_start = now; in_win = 0; }
	if (++in_win > RESET_BURST && quiet_until < now && access("/private/var/tmp/puente.breakloop", F_OK) == 0) {
		quiet_until = now + RESET_QUIET;
		say("  %d resets in %ld s: ignoring reset requests for %d s", in_win, (long)(now - win_start), RESET_QUIET);
	}
	if (quiet_until >= now) {
		/* Apple's ignore path: the completion block gets (0, "") */
		void *b = blk != NULL ? *(void **)blk : NULL;
		if (b != NULL) {
			struct cxx_string empty;
			memset(&empty, 0, sizeof(empty));
			void (*invoke)(void *, int, void *) = *(void (**)(void *, int, void *))((char *)b + 0x10);
			invoke(b, 0, &empty);
		}
		say("  ignored");
		return;
	}
	real_bm_request_reset(t, info, blk);
}

static void
my_bm_boot_failed(void *t, void *reason)
{
	char why[256] = "?";
	if (reason != NULL) cxx_string_get((struct cxx_string *)reason, why, sizeof(why), 0);
	say("BootModule::handleBootFailed_sync(%p): %s", t, why);
	real_bm_boot_failed(t, reason);
}

/* ResetDetection's AppleBaseband interest callback: 0xe3ff8000 reset detected, 0xe3ff8001 alive (0x1b7fa6dec) */
static void (*real_rd_callback)(void *, unsigned, unsigned, void *);
static void
my_rd_callback(void *ref, unsigned service, unsigned type, void *arg)
{
	say("ResetDetection callback: message %#x (%s)", type,
	    type == 0xe3ff8000u ? "baseband reset detected" : type == 0xe3ff8001u ? "baseband alive" : "other");
	real_rd_callback(ref, service, type, arg);
}

static void *(*real_abm_init)(void *, void *, void *, void *);
static void *(*real_abm_start)(void *, void *, void *, void *);
static void *(*real_srv_start)(void *, void *);
static void *my_abm_init(void *a, void *b, void *c, void *d) { say("AppleBasebandManagerInitServer(%p, %p)", a, b); void *r = real_abm_init(a, b, c, d); say("  InitServer -> %p", r); return r; }
static void *my_abm_start(void *a, void *b, void *c, void *d) { say("AppleBasebandManagerStartServer(%p, %p)", a, b); void *r = real_abm_start(a, b, c, d); say("  StartServer -> %p", r); return r; }
static void *my_srv_start(void *t, void *g) { say("ABMServer::start(%p)", t); return real_srv_start(t, g); }

/* every thread's stack (frame pointer walk), into the log: who waits on what */
static void
dump_stacks(const char *why)
{
	thread_act_array_t th;
	mach_msg_type_number_t n;
	if (task_threads(mach_task_self(), &th, &n) != KERN_SUCCESS) {
		return;
	}
	say("--- stacks (%s): %u threads", why, n);
	for (mach_msg_type_number_t i = 0; i < n; i++) {
		if (th[i] == mach_thread_self()) {
			continue;
		}
		arm_thread_state64_t st;
		mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
		if (thread_get_state(th[i], ARM_THREAD_STATE64, (thread_state_t)&st, &cnt) != KERN_SUCCESS) {
			continue;
		}
		char line[400];
		int o = snprintf(line, sizeof(line), "T%u pc %llx lr %llx:", i, st.__pc - slide, st.__lr - slide);
		uint64_t fp = st.__fp;
		for (int k = 0; k < 14 && fp && (fp & 7) == 0 && o < (int)sizeof(line) - 20; k++) {
			uint64_t *f = (uint64_t *)fp;
			uint64_t ret = f[1];
			if (ret == 0) break;
			o += snprintf(line + o, sizeof(line) - (size_t)o, " %llx", ret - slide);
			if (f[0] <= fp) break;
			fp = f[0];
		}
		say("%s", line);
	}
}

static void *
watchdog(void *arg)
{
	(void)arg;
	sleep(20);
	dump_stacks("20 s");
	return NULL;
}

/*
 * libPCITransport replaced for the QMI channels: TelephonyBasebandPCITransportCreate fills its
 * 0x58-byte object (+0x00 Write, +0x08 Read, +0x10 UnblockRead, +0x18 FlushRead, +0x20 SendImage,
 * +0x28 ReadRegister, +0x30 Free, +0x38 IsValid, +0x50 internal) with ours. mav_router's pci_shim
 * keeps it at shim+0x38; what the shim transmits is taken in handle_transmit (below), what the
 * modem answers goes in through pci_shim::handleRead.
 */

static int tp_ok(void) { return 1; }
static int tp_no(void) { return 0; }

static int (*real_tp_create)(void *, void *);
static int
my_tp_create(void *out, void *params)
{
	const uint8_t *p = params;
	uint32_t iface;
	memcpy(&iface, p, 4);
	char hex[0x58 * 3 + 1];
	for (int i = 0; i < 0x58; i++) snprintf(hex + 3 * i, 4, "%02x ", p[i]);
	say("TelephonyBasebandPCITransportCreate(%p, interface %u, params: %s)", out, iface, hex);
	void **o = out;
	memset(out, 0, 0x58);
	o[0] = (void *)tp_ok;           /* Write: never reached, handle_transmit is ours */
	o[1] = (void *)tp_no;           /* Read */
	o[2] = (void *)tp_ok;           /* UnblockRead */
	o[3] = (void *)tp_ok;           /* FlushRead */
	o[4] = (void *)tp_no;           /* SendImage */
	o[5] = (void *)tp_no;           /* ReadRegister */
	o[6] = (void *)tp_ok;           /* Free */
	o[7] = (void *)tp_ok;           /* IsValid */
	o[10] = (void *)out;            /* internal: anything not NULL */
	if (nshims < MAX_SHIMS) {
		qmi_shims[nshims] = (char *)out - 0x38;
		qmi_iface[nshims] = iface;
		say("  QMI transport %u: shim %p", nshims, qmi_shims[nshims]);
		nshims++;
	}
	return 1;
}

/* the two that tell the rest of CommCenter (27.2's, checked by their first words): "/cc/props/baseband_activated", a bool, and
 * "/cc/props/baseband_service_provisioned_states", a std::map of slot -> state (2: kProvisioned) */
static void (*real_activated)(void *, const uint8_t *);
static void
my_activated(void *t, const uint8_t *on)
{
	static const uint8_t yes = 1;
	say("bridge: baseband activated %u -> 1", *on);
	real_activated(t, &yes);
}

static void (*real_states)(void *, void **);
static void
my_states(void *t, void **map)
{
	/* begin, root, size; the root of a map of one or two is above every node */
	uint8_t *node[3] = { map[1], NULL, NULL };
	int was[3] = { 0 };
	if (node[0] != NULL && (uintptr_t)map[2] <= 3) {
		node[1] = ((void **)node[0])[0];
		node[2] = ((void **)node[0])[1];
	}
	for (int i = 0; i < 3; i++) {
		if (node[i] == NULL || *(int *)(node[i] + 0x1c) != 1) continue;     /* the first slot's */
		was[i] = node[i][0x20];
		node[i][0x20] = 2;
		say("bridge: slot 1 provisioned %d -> 2", was[i]);
	}
	real_states(t, map);
	for (int i = 0; i < 3; i++) if (was[i]) node[i][0x20] = (uint8_t)was[i];
}

/* the messages' router (tmk.router): what it tells Messages (sent, received) needs the slot's subscription from its list, an
 * optional vector at +0x50 (there: +0x68) of 0xf8 bytes each, the slot first; without it the notification is dropped */
struct sub_ctx { uint8_t b[0xe8]; };
static struct sub_ctx (*real_ctx)(uint8_t *, int);
static struct sub_ctx
my_ctx(uint8_t *r, int slot)
{
	struct sub_ctx c = real_ctx(r, slot);
	uint8_t *at = *(uint8_t **)(r + 0x50), *end = *(uint8_t **)(r + 0x58);
	int there = r[0x68], n = there ? (int)((end - at) / 0xf8) : 0;
	say("bridge: messages: slot %d: list %s, %d in it, first slot %d -> %s", slot, there ? "there" : "never published", n,
	    n > 0 ? *(int *)at : -1, c.b[0xe0] ? "found" : "not found");
	return c;
}

extern dispatch_queue_t dispatch_get_current_queue(void);

/* The carrier's bundle is chosen with the SIM's numbers, which an iPhone gets in its activation record; there is none here, so the
 * bundle of the SIM was never linked, its line never turned on and Messages never heard of an SMS. CommCenter itself reads those
 * numbers from the SIM and looks a bundle up with them (the plans' list): the same ones go to the function that links it, on the
 * same queue, once for each SIM. Nothing of them is written to the log. */
struct look { uint8_t b[0x80]; };
struct linked { uint8_t b[0x100]; };
static struct look (*real_look)(void *, int, const void **);
static struct linked (*real_update)(void *, const void **, const void **, const int *, int, int);
static void (*linked_free)(struct linked *);
static CFDictionaryRef sim_info;
static int sim_tech = -1;

static struct linked
my_update(void *me, const void **info, const void **activation, const int *tech, int slot, int force)
{
	const void *mine = sim_info;
	if (slot == 1) {
		sim_tech = *tech;
	}
	if (slot == 1 && *info == NULL && mine != NULL) {
		say("bridge: carrier: the SIM's own numbers given (a radio change)");
		return real_update(me, &mine, activation, tech, slot, force);
	}
	return real_update(me, info, activation, tech, slot, force);
}

static struct look
my_look(void *me, int type, const void **info)
{
	const void *d = *info;
	if (type == 1 && d != NULL && CFGetTypeID(d) == CFDictionaryGetTypeID()) {
		const void *card = CFDictionaryGetValue(d, CFSTR("IntegratedCircuitCardIdentity"));
		if (card != NULL && CFDictionaryGetValue(d, CFSTR("InternationalMobileSubscriberIdentity")) != NULL) {
			const void *old = sim_info != NULL ? CFDictionaryGetValue(sim_info, CFSTR("IntegratedCircuitCardIdentity")) : NULL;
			if (old == NULL || !CFEqual(old, card)) {
				CFDictionaryRef copy = CFDictionaryCreateCopy(NULL, d);
				sim_info = copy;                        /* (the old one stays: a few bytes for each SIM change) */
				say("bridge: carrier: the SIM's numbers are here, %d of them, radio %d", (int)CFDictionaryGetCount(copy), sim_tech);
				if (sim_tech != -1) {
					dispatch_async(dispatch_get_current_queue(), ^{
						const void *i = copy, *none = NULL;
						const int tech = sim_tech;
						struct linked r = real_update(me, &i, &none, &tech, 1, 1);
						linked_free(&r);
						say("bridge: carrier: bundle asked for");
					});
				}
			}
		}
	}
	return real_look(me, type, info);
}

/* The SIM's PIN: iOS keeps it (keychain) for a CommCenter that crashes and forgets it when the phone is shut down. A forced restart
 * (fastboot) has no shutdown, so the PIN outlived it and the SIM opened by itself. So: until a PIN was sent since the phone started
 * (the mark lies in /private/var/tmp, which every start empties), "the kept one is good" is answered "it is not", and iOS asks. */
#define PIN_MARK "/private/var/tmp/puente.pin"
/* the data service waits to hear which SIM the user wants for data; a phone with two slots hears it from the plans' controller,
 * which never says it here (no eUICC): the first slot, once, on the service's own queue (this is where it takes the modem's word) */
static void (*real_bbsim)(uint8_t *, int);
static void (*set_data_slot)(uint8_t *, int);
static void
my_bbsim(uint8_t *me, int slot)
{
	static int said;
	real_bbsim(me, slot);
	if (!said && *(int *)(me + 0x1168) == 0) {
		said = 1;
		say("bridge: data: the first SIM is the user's (mode %d, %d)", *(int *)(me + 0x1224), *(int *)(me + 0x120c));
		set_data_slot(me, 1);
		say("bridge: data: the slot now %d, mode %d, preferred %d, current %d", *(int *)(me + 0x1168), *(int *)(me + 0x116c),
		    *(int *)(me + 0x1170), *(int *)(me + 0x1178));
	}
}

/* the modem's word that the data SIM is set, which the data service waits for (in airplane mode) before it goes on: this modem
 * has nothing to set for one SIM and says nothing; said here when the driver's part has ended well */
static void (*real_dataconf)(uint8_t **, const uint8_t *);
static void (*bb_says_slot)(uint8_t *, int, int, int, int);
static void
my_dataconf(uint8_t **block, const uint8_t *fine)
{
	uint8_t *me = block[3];
	int slot = *(int *)&block[4], mode = *(int *)&block[6], ok = *fine;
	real_dataconf(block, fine);
	say("bridge: data: SIM %d configured (mode %d): %d", slot, mode, ok);
	if (ok) bb_says_slot(me, slot, mode, 1, 1);
}

static void (*real_kept)(void *, const uint8_t *);
static void
my_kept(void *me, const uint8_t *valid)
{
	uint8_t v[2] = { valid[0], valid[1] };          /* std::optional<bool> */
	if (v[1] && v[0] && access(PIN_MARK, F_OK) != 0) {
		say("bridge: the SIM's PIN: a kept one from before this start, not used: iOS asks");
		v[0] = 0;
	}
	real_kept(me, v);
}

static void
provisioned_default(void)
{
	uintptr_t s = 0;
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		if (_dyld_get_image_header(i)->filetype == 2) {         /* MH_EXECUTE: not always the first, with libraries put in */
			s = (uintptr_t)_dyld_get_image_vmaddr_slide(i);
		}
	}
	uint32_t *a = (uint32_t *)(0x10160f340UL + s), *b = (uint32_t *)(0x10160f570UL + s);
	if (a[1] != 0xd10103ffu || a[6] != 0x39400020u || b[1] != 0xd10283ffu || b[9] != 0xaa0103f4u) {
		say("bridge: another CommCenter (%08x %08x): the line stays not provisioned", a[1], b[1]);
		return;
	}
	uint32_t *m = (uint32_t *)(0x100f05108UL + s);
	if (m[1] == 0xa9bd57f6u && m[5] == 0xaa0803f3u && m[6] == 0x3941a008u) {
		real_ctx = (struct sub_ctx (*)(uint8_t *, int))hook_at("CommCenter messages' subscription", m, (void *)my_ctx);
	}
	uint32_t *o = (uint32_t *)(0x1015b9b8cUL + s);
	if (o[1] == 0xd101c3ffu && o[6] == 0xaa0003f4u && o[7] == 0x79400028u) {
		real_kept = (void (*)(void *, const uint8_t *))hook_at("CommCenter kept PIN", o, (void *)my_kept);
	}
	uint32_t *d1 = (uint32_t *)(0x100a35248UL + s), *d2 = (uint32_t *)(0x100a36b68UL + s);
	if (d1[1] == 0xd10103ffu && d1[5] == 0x9100c3fdu && d1[6] == 0xaa0103f3u && d2[1] == 0xd10103ffu && d2[6] == 0xaa0103f3u) {
		set_data_slot = (void (*)(uint8_t *, int))d2;
		real_bbsim = (void (*)(uint8_t *, int))hook_at("CommCenter data SIM", d1, (void *)my_bbsim);
	}
	uint32_t *e1 = (uint32_t *)(0x100a3aa2cUL + s), *e2 = (uint32_t *)(0x100a36710UL + s);
	if (e1[1] == 0xd10203ffu && e1[7] == 0xaa0003f4u && e1[8] == 0x39400035u && e2[1] == 0xd10283ffu && e2[5] == 0xaa0003f3u) {
		bb_says_slot = (void (*)(uint8_t *, int, int, int, int))e2;
		real_dataconf = (void (*)(uint8_t **, const uint8_t *))hook_at("CommCenter data SIM set", e1, (void *)my_dataconf);
	}
	/*
	 * A connection has no context (-2) while the baseband lacks its postponement ticket, which Apple's
	 * activation gives to Apple's modems. This one is Xiaomi's and knows of none: never held back.
	 */
	static const struct { uintptr_t at; uint32_t second; } held[2] = { { 0x100092bf4UL, 0xa9be4ff4u }, { 0x10009598cUL, 0xd10143ffu } };
	for (int i = 0; i < 2; i++) {
		static const uint32_t no[2] = { 0x52800000u, 0xd65f03c0u };	/* return false */
		patch_code("CommCenter data held back", held[i].at + s - slide, (uint64_t)held[i].second << 32 | 0xd503237fu, no, 2);
	}
	uint32_t *l = (uint32_t *)(0x10144c474UL + s), *c = (uint32_t *)(0x10144d854UL + s);
	if (l[1] == 0xa9ba6ffcu && l[8] == 0xd106c3ffu && c[1] == 0xa9ba6ffcu && c[8] == 0xd10a03ffu) {
		linked_free = (void (*)(struct linked *))(0x1014b726cUL + s);
		real_update = (struct linked (*)(void *, const void **, const void **, const int *, int, int))hook_at("CommCenter carrier update", c, (void *)my_update);
		if (real_update != NULL) {
			real_look = (struct look (*)(void *, int, const void **))hook_at("CommCenter carrier lookup", l, (void *)my_look);
		}
	}
	real_activated = hook_at("CommCenter baseband_activated", a, (void *)my_activated);
	real_states = hook_at("CommCenter provisioned states", b, (void *)my_states);
}

/*
 * The QMUX <-> QRTR bridge. mav_router's PCI control channels carry standard Qualcomm QMUX frames
 * (I/F type 1, u16 length, control flags, service, client id, then the QMI SDU), as libqmi
 * speaks to a USB modem. Our modem speaks QMI over QRTR (/dev/darwin-qmiN, kernel 0220):
 *   - QMI_CTL (service 0) is answered here: SYNC, client ids, version info.
 *   - every other service gets one QRTR client port (one /dev/darwin-qmi node) shared by all of
 *     CommCenter's QMUX clients of that service on that channel; requests get a fresh txn,
 *     answers go back to the client that asked with its own txn, indications to every client.
 *   - services the modem does not have (Apple's own 0xe1..) answer "not supported".
 * Frames to CommCenter go in through pci_shim::handleRead (0x1ea5fe404).
 */
struct sqhdr { uint32_t node, port; };
struct sqlookup { uint32_t svc, inst, index, node, port, found_inst; };
#define SQ_LOOKUP       _IOWR('q', 1, struct sqlookup)

#define BR_SVCS         32
#define BR_CIDS         64
struct br_svc {
	uint8_t svc;
	uint8_t sub;                    /* the SIM slot its clients are bound to: 0, 1 */
	int fd;                         /* -1: not on the modem, answered here */
	uint32_t node, port;
	uint8_t cids[BR_CIDS];
	unsigned ncids;
	struct { uint16_t txn; uint8_t cid; uint8_t used; uint16_t orig; uint16_t as_ind; uint16_t msg; uint64_t t; } pend[64];
	uint16_t next_txn;
	uint8_t ind_on[256];            /* indication switches some client turned on (br_merge_ind_reg) */
};
struct br_chan {
	void *shim;
	struct br_svc svcs[BR_SVCS];
	unsigned nsvcs;
	uint8_t next_cid[256];
};
static struct br_chan br_chans[MAX_SHIMS];
static pthread_mutex_t br_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
static void (*shim_handle_read)(void *, const void *, unsigned);
static pthread_t br_reader;
static int br_reader_started;

static void
hexsay(const char *what, const uint8_t *b, size_t n)
{
	char hex[3 * 140 + 1] = "";
	size_t most = n > 4 && b[4] == 0x01 ? 140 : 48;            /* (the data service's in full) */
	for (size_t i = 0; i < n && i < most; i++) snprintf(hex + 3 * i, 4, "%02x ", b[i]);
	say("%s (%zu): %s", what, n, hex);
}

/* one QMUX frame to CommCenter */
static void
br_to_cc(struct br_chan *c, uint8_t svc, uint8_t cid, const uint8_t *sdu, size_t n)
{
	/* handleRead's dispatch_data takes the buffer and frees it (DISPATCH_DATA_DESTRUCTOR_FREE) */
	uint8_t *f = malloc(n + 6);
	if (f == NULL) return;
	f[0] = 0x01;
	uint16_t l = (uint16_t)(n + 5);
	memcpy(f + 1, &l, 2);
	f[3] = 0x80;                    /* from the service */
	f[4] = svc;
	f[5] = cid;
	memcpy(f + 6, sdu, n);
	if (svc == 0x02 && sdu[0] == 2 && n > 7 && sdu[3] == 0x2d && sdu[4] == 0) {     /* DMS GET_OPERATING_MODE's answer */
		for (size_t o = 7; o + 3 < n; o += 3u + (size_t)(sdu[o + 1] | sdu[o + 2] << 8)) {
			if (sdu[o] == 0x01 && sdu[o + 3] == 5) {
				f[6 + o + 3] = 1;
				say("bridge: the modem's mode 5 told as low power");
			}
		}
	}
	if (verbose_bridge) hexsay("  -> cc", f, n + 6);
	/*
	 * Delivered from our own serial queue, never under br_lock: handleRead may wait on
	 * mav_router's queue, which may be in my_shim_tx waiting for br_lock (the reader thread and
	 * the router deadlocked: no modem answer reached CommCenter).
	 */
	static dispatch_queue_t q;
	static dispatch_once_t once;
	dispatch_once(&once, ^{ q = dispatch_queue_create("ccbridge.deliver", DISPATCH_QUEUE_SERIAL); });
	void *shim = c->shim;
	unsigned len = (unsigned)(n + 6);
	dispatch_async(q, ^{ shim_handle_read(shim, f, len); });
}

static struct br_chan *
br_chan_of(void *shim)
{
	for (unsigned i = 0; i < MAX_SHIMS; i++) {
		if (br_chans[i].shim == shim) return &br_chans[i];
	}
	for (unsigned i = 0; i < MAX_SHIMS; i++) {
		if (br_chans[i].shim == NULL) { br_chans[i].shim = shim; return &br_chans[i]; }
	}
	return NULL;
}

static int br_test_block(uint8_t svc);

static struct br_svc *
br_svc_get(struct br_chan *c, uint8_t svc, uint8_t sub, int create)
{
	for (unsigned i = 0; i < c->nsvcs; i++) {
		if (c->svcs[i].svc == svc && c->svcs[i].sub == sub) return &c->svcs[i];
	}
	if (!create) return NULL;
	struct br_svc *v = NULL;
	for (unsigned i = 0; i < c->nsvcs && v == NULL; i++) {
		if (c->svcs[i].svc == 0) v = &c->svcs[i];               /* (a data client's, given back) */
	}
	if (v == NULL) {
		if (c->nsvcs >= BR_SVCS) return NULL;
		v = &c->svcs[c->nsvcs++];
	}
	memset(v, 0, sizeof(*v));
	v->svc = svc;
	v->sub = sub;
	v->fd = -1;
	v->next_txn = 1;
	/*
	 * kept away from the modem, answered here (QMI_ERR_NOT_SUPPORTED): with CommCenter talking
	 * to it the modem died minutes after registering ("dog_hb.c: Task starvation: dcc"),
	 * never with qmitool alone. First suspects: COEX (0x22, re-configured every 30 s), QOS (0x04)
	 * and 0x2a.
	 */
	if (svc == 0x22 || svc == 0x04 || br_test_block(svc)) {
		say("bridge: service 0x%x kept from the modem (answered here)", svc);
		return v;
	}
	char path[32];
	for (int i = 0; i < 32; i++) {
		snprintf(path, sizeof(path), "/dev/darwin-qmi%d", i);
		int fd = open(path, O_RDWR);
		if (fd < 0) continue;
		struct sqlookup lk = { svc, ~0u, 0, 0, 0, 0 };
		if (ioctl(fd, SQ_LOOKUP, &lk) != 0) {
			close(fd);
			say("bridge: service 0x%x is not on the modem (answered here)", svc);
			break;
		}
		v->fd = fd;
		v->node = lk.node;
		v->port = lk.port;
		say("bridge: service 0x%x -> %s (modem %u:%x)", svc, path, lk.node, lk.port);
		break;
	}
	return v;
}

static struct br_svc *
br_svc_of(struct br_chan *c, uint8_t svc, int create)
{
	return br_svc_get(c, svc, 0, create);
}

/* the modem's client that this client of CommCenter's goes through */
static struct br_svc *
br_svc_of_cid(struct br_chan *c, uint8_t svc, uint8_t cid)
{
	for (unsigned i = 0; i < c->nsvcs; i++) {
		for (unsigned k = 0; c->svcs[i].svc == svc && k < c->svcs[i].ncids; k++) {
			if (c->svcs[i].cids[k] == cid) return &c->svcs[i];
		}
	}
	return br_svc_get(c, svc, 0, 1);
}

static void
br_cid_away(struct br_svc *v, uint8_t cid)
{
	for (unsigned i = 0; v && i < v->ncids; i++) {
		if (v->cids[i] == cid) { v->cids[i] = v->cids[--v->ncids]; break; }
	}
}

/* "bind to a subscription": the client moves to the modem's client of that slot, which the request then binds */
static struct br_svc *
br_bind(struct br_chan *c, struct br_svc *v, uint8_t cid, uint16_t msg, const uint8_t *sdu, size_t sn)
{
	if (v->svc == 0x2a && msg == 0x0027 && sn >= 14 && sdu[7] == 0x01 && (sdu[10] == 1 || sdu[10] == 2) && v->fd >= 0 && sdu[10] - 1 != v->sub) {
		struct br_svc *o = br_svc_get(c, v->svc, sdu[10] - 1, 1);
		if (o == NULL || o->fd < 0 || o->ncids >= BR_CIDS) return v;
		br_cid_away(v, cid);
		o->cids[o->ncids++] = cid;
		say("bridge: service 0x2a client %u is slot %u's", cid, o->sub + 1);
		return o;
	}
	int bind = (v->svc == 0x03 && msg == 0x0045) || (v->svc == 0x05 && msg == 0x004c) || (v->svc == 0x09 && msg == 0x0044);
	if (!bind || v->fd < 0 || sn < 11 || sdu[7] != 0x01 || sdu[10] > 1 || sdu[10] == v->sub) return v;
	struct br_svc *to = br_svc_get(c, v->svc, sdu[10], 1);
	if (to == NULL || to->fd < 0 || to->ncids >= BR_CIDS) return v;
	br_cid_away(v, cid);
	to->cids[to->ncids++] = cid;
	say("bridge: service 0x%x client %u is slot %u's", v->svc, cid, to->sub + 1);
	return to;
}

/*
 * The way of the packets, set up once and kept for as long as CommCenter runs: DPM Open Port (the embedded endpoint: the IPA's pipes 1,
 * to the modem, and 9, from it), then WDA Set Data Format (raw IP in QMAP both ways). An iPhone's own baseband has no such step.
 */
static int
br_ask(int fd, struct sqhdr h, const uint8_t *sdu, size_t n)
{
	uint8_t b[1024];
	memcpy(b, &h, sizeof(h));
	memcpy(b + sizeof(h), sdu, n);
	if (write(fd, b, sizeof(h) + n) < 0) return -errno;
	for (int tries = 0; tries < 4; tries++) {
		fd_set r;
		struct timeval tv = { 1, 0 };
		FD_ZERO(&r);
		FD_SET(fd, &r);
		if (select(fd + 1, &r, NULL, NULL, &tv) <= 0) continue;
		ssize_t got = read(fd, b, sizeof(b));
		const uint8_t *a = b + sizeof(h);
		if (got < (ssize_t)sizeof(h) + 14 || a[0] != 2 || a[3] != sdu[3] || a[4] != sdu[4]) continue;
		for (size_t o = 7; o + 7 <= (size_t)got - sizeof(h); o += 3u + (size_t)(a[o + 1] | a[o + 2] << 8)) {
			if (a[o] == 0x02) return a[o + 3] ? a[o + 5] | a[o + 6] << 8 : 0;
		}
		return -EBADMSG;
	}
	return -ETIMEDOUT;
}

static int
br_open_client(uint32_t svc, struct sqhdr *h)
{
	char path[32];
	for (int i = 0; i < 64; i++) {
		snprintf(path, sizeof(path), "/dev/darwin-qmi%d", i);
		int fd = open(path, O_RDWR);
		if (fd < 0) continue;
		struct sqlookup lk = { svc, ~0u, 0, 0, 0, 0 };
		if (ioctl(fd, SQ_LOOKUP, &lk) != 0) {
			close(fd);
			return -1;
		}
		h->node = lk.node;
		h->port = lk.port;
		return fd;
	}
	return -1;
}

static void
br_data_open(void)
{
	static int done;
	static const uint8_t port[] = { 0, 1, 0, 0x20, 0, 20, 0, 0x11, 17, 0, 1, 4, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 9, 0, 0, 0 };
	static const uint8_t format[] = { 0, 1, 0, 0x20, 0, 46, 0,
	    0x11, 4, 0, 2, 0, 0, 0, 0x12, 4, 0, 5, 0, 0, 0, 0x13, 4, 0, 5, 0, 0, 0,
	    0x15, 4, 0, 32, 0, 0, 0, 0x16, 4, 0, 0, 0x80, 0, 0, 0x17, 8, 0, 4, 0, 0, 0, 1, 0, 0, 0 };
	if (done) return;
	struct sqhdr hd, hw;
	int dpm = br_open_client(0x2f, &hd), wda = br_open_client(0x1a, &hw);
	if (dpm < 0 || wda < 0) {
		say("bridge: data: no DPM or no WDA on the modem yet (%d, %d)", dpm, wda);
		if (dpm >= 0) close(dpm);
		if (wda >= 0) close(wda);
		return;
	}
	done = 1;
	_Static_assert(sizeof(port) == 7 + 20 && sizeof(format) == 7 + 46, "lengths");
	int e1 = br_ask(dpm, hd, port, sizeof(port));
	int e2 = br_ask(wda, hw, format, sizeof(format));
	say("bridge: data: the port %d, its format %d (0: fine)", e1, e2);
}

/* a QMI_CTL answer: flags 1, txn, msg, TLVs (result first) */
static void
br_ctl_reply(struct br_chan *c, uint8_t txn, uint16_t msg, const uint8_t *tlvs, size_t tn, uint16_t err)
{
	uint8_t sdu[512];
	sdu[0] = 0x01;
	sdu[1] = txn;
	memcpy(sdu + 2, &msg, 2);
	uint8_t res[7] = { 0x02, 4, 0, (uint8_t)(err ? 1 : 0), 0, (uint8_t)err, (uint8_t)(err >> 8) };
	uint16_t len = (uint16_t)(7 + tn);
	memcpy(sdu + 4, &len, 2);
	memcpy(sdu + 6, res, 7);
	if (tn) memcpy(sdu + 13, tlvs, tn);
	br_to_cc(c, 0, 0, sdu, 13 + tn);
}

static void
br_ctl(struct br_chan *c, const uint8_t *sdu, size_t n)
{
	if (n < 6) return;
	uint8_t txn = sdu[1];
	uint16_t msg, len;
	memcpy(&msg, sdu + 2, 2);
	memcpy(&len, sdu + 4, 2);
	const uint8_t *t = sdu + 6;
	switch (msg) {
	case 0x0022: {                  /* GET_CLIENT_ID: TLV 1 service */
		uint8_t svc = (len >= 4 && t[0] == 0x01) ? t[3] : 0;
		uint8_t cid = ++c->next_cid[svc];
		if (cid == 0 || cid == 0xff) cid = c->next_cid[svc] = 1;
		if (svc == 0x01) br_data_open();
		struct br_svc *v = svc == 0x01 ? br_svc_get(c, svc, cid, 1) : br_svc_of(c, svc, 1);
		if (v && v->ncids < BR_CIDS) v->cids[v->ncids++] = cid;
		uint8_t r[5] = { 0x01, 2, 0, svc, cid };
		say("bridge: CTL client id for service 0x%x: %u", svc, cid);
		br_ctl_reply(c, txn, msg, r, 5, 0);
		break;
	}
	case 0x0023: {                  /* RELEASE_CLIENT_ID: TLV 1 {service, cid} */
		uint8_t svc = len >= 5 ? t[3] : 0, cid = len >= 5 ? t[4] : 0;
		struct br_svc *was = br_svc_of_cid(c, svc, cid);
		br_cid_away(was, cid);
		if (svc == 0x01 && was != NULL && was->ncids == 0) {     /* the session ends with its client */
			if (was->fd >= 0) close(was->fd);
			memset(was, 0, sizeof(*was));
			was->fd = -1;
		}
		uint8_t r[5] = { 0x01, 2, 0, svc, cid };
		br_ctl_reply(c, txn, msg, r, 5, 0);
		break;
	}
	case 0x0021: {                  /* GET_VERSION_INFO: TLV 1 {count, {svc, major u16, minor u16}...} */
		static const uint8_t svcs[] = { 0, 1, 2, 3, 4, 5, 6, 9, 0x0a, 0x0b, 0x0c, 0x10, 0x1a, 0x24, 0x2f, 0xe1, 0xe2, 0xe4, 0xe8 };
		uint8_t r[3 + 1 + sizeof(svcs) * 5];
		uint16_t l = (uint16_t)(1 + sizeof(svcs) * 5);
		r[0] = 0x01;
		memcpy(r + 1, &l, 2);
		r[3] = sizeof(svcs);
		for (unsigned i = 0; i < sizeof(svcs); i++) {
			uint8_t *e = r + 4 + i * 5;
			e[0] = svcs[i]; e[1] = 1; e[2] = 0; e[3] = 50; e[4] = 0;
		}
		br_ctl_reply(c, txn, msg, r, sizeof(r), 0);
		break;
	}
	default:                        /* SYNC (0x27), SET_INSTANCE_ID (0x20), data format...: fine */
		say("bridge: CTL msg 0x%04x answered ok", msg);
		br_ctl_reply(c, txn, msg, NULL, 0, 0);
		break;
	}
}

static void *br_reader_main(void *arg);

/*
 * The call's sound: the DSP's voice graphs are opened by a root tool (arplay watch, through
 * /dev/redwood-gpr), not from CommCenter. It learns from here whether a call has sound: the
 * notification "dev.darwin.call.audio", state 1 while a call is alerting (the network's
 * ringback), in conversation or held, 0 otherwise. From VOICE ALL_CALL_STATUS_IND (0x2e): TLV 1,
 * a count, then 7 bytes a call (id, state, type, direction, mode, multiparty, ALS).
 */
static void
br_voice_ind(const uint8_t *sdu, size_t sn)
{
	static int token = -1;
	static uint64_t was;
	uint16_t msg;
	memcpy(&msg, sdu + 3, 2);
	if (msg != 0x002e) return;
	int on = 0;
	for (size_t o = 7; o + 3 <= sn;) {
		uint16_t tl;
		memcpy(&tl, sdu + o + 1, 2);
		if (o + 3 + tl > sn) break;
		const uint8_t *t = sdu + o + 3;
		if (sdu[o] == 0x01 && tl >= 1) {
			for (unsigned i = 0; i < t[0] && 1 + 7 * (i + 1) <= tl; i++) {
				uint8_t st = t[1 + 7 * i + 1];
				on |= st == 3 || st == 5 || st == 6;
			}
		}
		o += 3 + tl;
	}
	if (token == -1 && notify_register_check("dev.darwin.call.audio", &token) != NOTIFY_STATUS_OK) {
		token = -2;
	}
	if (token >= 0 && (uint64_t)on != was) {
		was = (uint64_t)on;
		notify_set_state(token, was);
		notify_post("dev.darwin.call.audio");
		say("bridge: call sound %s", on ? "on" : "off");
	}
}

/*
 * NAS: CommCenter asks its registration through Apple's own NAS messages (0x556a, 0x555b, not
 * on this modem) and otherwise waits for indications, which the modem sends only on a change:
 * a modem that registered before CommCenter started never tells it. The bridge asks GET SERVING
 * SYSTEM (0x24) itself and hands the answer in as the 0x24 indication; now (after an indication
 * register) and every 20 s.
 */
static void
br_nas_query(struct br_chan *c, uint16_t msg, uint16_t as_ind)
{
	struct br_svc *v = br_svc_of(c, 0x03, 0);
	if (v == NULL || v->fd < 0 || v->ncids == 0) {
		say("bridge: NAS poll 0x%04x on channel %p: no NAS client (%p)", msg, c->shim, (void *)v);
		return;
	}
	unsigned slot = v->next_txn % 64;
	uint16_t nt = v->next_txn++;
	if (v->next_txn == 0) v->next_txn = 1;
	v->pend[slot].txn = nt;
	v->pend[slot].cid = 0;
	v->pend[slot].orig = 0;
	v->pend[slot].used = 1;
	v->pend[slot].as_ind = as_ind;
	v->pend[slot].msg = msg;
	v->pend[slot].t = clock_gettime_nsec_np(CLOCK_MONOTONIC);
	uint8_t buf[sizeof(struct sqhdr) + 7];
	struct sqhdr h = { v->node, v->port };
	memcpy(buf, &h, sizeof(h));
	uint8_t q[7] = { 0x00, 0, 0, 0, 0, 0, 0 };
	memcpy(q + 1, &nt, 2);
	memcpy(q + 3, &msg, 2);
	memcpy(buf + sizeof(h), q, 7);
	ssize_t w = write(v->fd, buf, sizeof(buf));
	say("bridge: NAS poll 0x%04x txn %u -> %zd", msg, nt, w);
}

static void
br_nas_poll(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&br_lock);
	for (unsigned i = 0; i < MAX_SHIMS; i++) {
		if (br_chans[i].shim == NULL) continue;
		br_nas_query(&br_chans[i], 0x0024, 0x0024);
		/*
		 * SYS_INFO: CommCenter never asks for it and the modem only indicates changes, so
		 * after CommCenter starts it has none and shows "No Service". The answer as indication
		 * 0x4e keeps only TLVs 0x10-0x1d (service status and system info of each RAT), which
		 * the answer and the indication number alike; the later ones differ, and passing
		 * them made Apple's parser throw tlv::TlvParseException.
		 */
		br_nas_query(&br_chans[i], 0x004d, 0x004e);
	}
	pthread_mutex_unlock(&br_lock);
}

static void
br_nas_poll_soon(struct br_chan *c)
{
	(void)c;
	static int timer_on;
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
	    NULL, br_nas_poll);
	if (!timer_on) {
		timer_on = 1;
		dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
		    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
		dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), 20 * NSEC_PER_SEC, NSEC_PER_SEC);
		dispatch_source_set_event_handler_f(t, br_nas_poll);
		dispatch_resume(t);
	}
}

/*
 * All of CommCenter's clients of a service share one client on the modem, and the modem keeps
 * one set of indication switches per client: the last "register indications" won. NAS client 1
 * asked for SYS_INFO (0x4e, TLV 0x18 = 1) and the next ones, with 0x18 = 0, turned it off again,
 * so CommCenter never heard that the modem had registered. A switch any client turned on stays on
 * (the bridge hands each indication to every client anyway).
 */
/* bisecting the IPA assert: services listed in /private/var/tmp/puente.block (hex, one per line) stay here */
static int
br_test_block(uint8_t svc)
{
	FILE *f = fopen("/private/var/tmp/puente.block", "r");
	unsigned v;
	int hit = 0;
	if (f == NULL) return 0;
	while (!hit && fscanf(f, "%x", &v) == 1) hit = v == svc;
	fclose(f);
	return hit;
}

/* bisecting: "SVC MSG" lines (hex) in /private/var/tmp/puente.okmsg are answered success here */
static int
br_test_ok(uint8_t svc, uint16_t msg)
{
	FILE *f = fopen("/private/var/tmp/puente.okmsg", "r");
	unsigned a, b;
	int hit = 0;
	if (f == NULL) return 0;
	while (!hit && fscanf(f, "%x %x", &a, &b) == 2) hit = a == svc && b == msg;
	fclose(f);
	return hit;
}

static void
br_merge_ind_reg(struct br_svc *v, uint16_t msg, uint8_t *sdu, size_t sn)
{
	int reg = (v->svc == 0x03 && msg == 0x0003) ||     /* NAS indication register */
	    (v->svc == 0x09 && msg == 0x0003) ||           /* VOICE indication register */
	    (v->svc == 0x02 && msg == 0x0001) ||           /* DMS set event report */
	    (v->svc == 0x01 && msg == 0x0001) ||           /* WDS set event report */
	    (v->svc == 0x05 && msg == 0x0001);             /* WMS set event report */
	if (!reg || sn < 7) return;
	size_t end = 7 + (size_t)(sdu[5] | sdu[6] << 8);
	if (end > sn) end = sn;
	for (size_t o = 7; o + 3 <= end;) {
		uint8_t type = sdu[o];
		size_t len = sdu[o + 1] | sdu[o + 2] << 8;
		if (o + 3 + len > end) break;
		if (len == 1) {
			if (v->svc == 0x09 && type == 0x13 && !sdu[o + 3]) {
				/*
				 * VOICE call notification events: CommCenter turns them off (Apple's baseband
				 * reports calls some other way), so ALL_CALL_STATUS (0x2e) never came: a call
				 * that rang, was answered and hung up stayed "dialing" in iOS (the green clock).
				 */
				sdu[o + 3] = 1;
				say("bridge: VOICE call notification events turned on");
			}
			if (sdu[o + 3]) {
				v->ind_on[type] = 1;
			} else if (v->ind_on[type]) {
				sdu[o + 3] = 1;
				say("bridge: service 0x%x msg 0x%04x: indication switch 0x%02x kept on", v->svc, msg, type);
			}
		}
		o += 3 + len;
	}
}

#define PROFILES "/private/var/tmp/puente.perfiles"
static uint8_t br_profiles_old[32];
static unsigned br_profiles_n;
static int br_profiles_read;
static void
br_profiles_clean(struct br_svc *v)
{
	if (!br_profiles_read) {
		br_profiles_read = 1;
		FILE *f = fopen(PROFILES, "r");
		unsigned p;
		while (f && br_profiles_n < 32 && fscanf(f, "%x", &p) == 1) if (p > 7 && p < 0x40) br_profiles_old[br_profiles_n++] = (uint8_t)p;
		if (f) fclose(f);
		unlink(PROFILES);
	}
	while (br_profiles_n) {
		uint8_t b[sizeof(struct sqhdr) + 12] = { 0 }, *q = b + sizeof(struct sqhdr);
		struct sqhdr h = { v->node, v->port };
		uint16_t nt = v->next_txn++;
		if (v->next_txn == 0) v->next_txn = 1;
		memcpy(b, &h, sizeof(h));
		memcpy(q + 1, &nt, 2);
		q[3] = 0x29; q[5] = 5; q[7] = 0x01; q[8] = 2; q[11] = br_profiles_old[--br_profiles_n];	/* delete {3GPP, index} */
		v->pend[nt % 64].used = 0;
		say("bridge: data: the profile %u of the CommCenter before taken away", q[11]);
		write(v->fd, b, sizeof(b));
	}
}

/* 1: answered here */
static int
br_wds_out(struct br_chan *c, struct br_svc *v, uint8_t cid, uint16_t txn, uint16_t msg, const uint8_t *sdu, size_t sn)
{
	static uint8_t cdma = 100;
	if (msg < 0x0027 || msg > 0x0029 || sn < 11 || sdu[7] != 0x01) return 0;
	if (sdu[10] != 1) {
		if (msg == 0x0027) br_profiles_clean(v);
		return 0;
	}
	uint8_t r[19] = { 0x02, 0, 0, 0, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0, 0x01, 2, 0, 1, 0 };
	size_t rn = 14;
	memcpy(r + 1, &txn, 2);
	memcpy(r + 3, &msg, 2);
	if (msg == 0x0027) { r[5] = 12; r[18] = cdma++; rn = 19; }
	br_to_cc(c, 0x01, cid, r, rn);
	return 1;
}

static void
br_from_cc(struct br_chan *c, const uint8_t *f, size_t n)
{
	if (n < 6 || f[0] != 0x01) {
		hexsay("bridge: not a QMUX frame", f, n);
		return;
	}
	uint8_t svc = f[4], cid = f[5];
	const uint8_t *sdu = f + 6;
	size_t sn = n - 6;
	if (svc == 0) {
		br_ctl(c, sdu, sn);
		return;
	}
	if (sn < 7) return;
	struct br_svc *v = br_svc_of_cid(c, svc, cid);
	if (v == NULL) return;
	uint16_t txn, msg;
	memcpy(&txn, sdu + 1, 2);
	memcpy(&msg, sdu + 3, 2);
	v = br_bind(c, v, cid, msg, sdu, sn);
	/*
	 * (Before there was an IPA here:) WDS stayed away from the modem: its data call task hung as soon as the data path is set
	 * up (no IPA on our side) and ten seconds later the modem watchdog kills it ("dog_hb.c:367:
	 * Task starvation: dcc"), with qmitool alone as well: WDS 0x0085 alone did it, 0x00cd after
	 * CommCenter's other WDS set-up too. With WDS let through but 0x0085 held back, the modem
	 * died of "ipa_dl_opt_lte.c:551: IPA Assert: new_free_space > 0" instead.
	 */
	if (br_test_ok(svc, msg)) {
		uint8_t r[14] = { 0x02, 0, 0, 0, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
		memcpy(r + 1, &txn, 2);
		memcpy(r + 3, &msg, 2);
		say("bridge: service 0x%x msg 0x%04x answered ok here", svc, msg);
		br_to_cc(c, svc, cid, r, sizeof(r));
		return;
	}
	/*
	 * PDS (0x06, the GPS service locationd uses) is not on our modem. locationd's
	 * CLQmiPdsManager::handleResponse (locationd 0x1004e7xxx) resets the baseband through its
	 * virtual +0xf8 (CTServerConnectionResetModemWithCrashLogs, "AP-triggered: locationd Qmi Error
	 * Response: ...") on ANY error to QMI_PDS_RESET (0x0000, "Reset failed with ecode"), on any
	 * error outside its benign list (0x1a, 0x46, 0x4b, 0x4c) to the others, and when a
	 * GET_GPS_SERVICE_STATE answer lacks TLV 1 ("Invalid Data"); all only while its PDS state
	 * (+0x84) is 2. With QMI_ERR_NOT_SUPPORTED that was a HardReset every ~5 s.
	 * So PDS is answered here: success with the result TLV only, plus TLV 1 {enabled, tracking}
	 * for GET_GPS_SERVICE_STATE (0x0020), consistent with the last SET_GPS_SERVICE_STATE (0x0021):
	 * disabled/inactive until locationd enables it.
	 * /private/var/tmp/puente.pdsnotsupp brings the old answer (NOT_SUPPORTED) back.
	 */
	if (svc == 0x06 && v->fd < 0 && access("/private/var/tmp/puente.pdsnotsupp", F_OK) != 0) {
		static unsigned pds_said;
		static uint8_t pds_enabled;
		uint16_t len_in;
		memcpy(&len_in, sdu + 5, 2);
		if (msg == 0x0021) {
			/* request TLV 1: first byte = GPS service state (0 off, 1 on) */
			for (size_t o = 7; o + 3 <= sn && o + 3 <= (size_t)len_in + 7;) {
				uint16_t tl;
				memcpy(&tl, sdu + o + 1, 2);
				if (o + 3 + tl > sn) break;
				if (sdu[o] == 0x01 && tl >= 1) pds_enabled = sdu[o + 3] ? 1 : 0;
				o += 3 + tl;
			}
		}
		uint8_t r[19] = { 0x02, 0, 0, 0, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
		size_t rn = 14;
		memcpy(r + 1, &txn, 2);
		memcpy(r + 3, &msg, 2);
		if (msg == 0x0020) {
			r[5] = 12;                      /* result TLV + TLV 1 (2 bytes) */
			r[14] = 0x01; r[15] = 2; r[16] = 0;
			r[17] = pds_enabled;
			r[18] = pds_enabled ? 2 : 1;    /* tracking session: active / inactive */
			rn = 19;
		}
		if (pds_said < 32) {
			pds_said++;
			say("bridge: PDS msg 0x%04x (cid %u) answered success here (no PDS on the modem; enabled %u)", msg, cid, pds_enabled);
		}
		br_to_cc(c, svc, cid, r, rn);
		return;
	}
	int dsd_kept = svc == 0x2a && msg != 0x0024 && msg != 0x0025 && msg != 0x0027;
	if (v->fd < 0 || dsd_kept) {
		/*
		 * not on the modem (Apple's own services: BSP 0xe2, AUDIO 0xe1, ...): QMI_ERR_NOT_SUPPORTED
		 * (0x5e). An empty success is worse: BSP 0xb001/0xb004 (CPMS power budget) then read an
		 * empty vector with at() and CommCenter dies of std::out_of_range.
		 */
		uint8_t r[14] = { 0x02, 0, 0, 0, 0, 7, 0, 0x02, 4, 0, 1, 0, 0x5e, 0 };
		memcpy(r + 1, &txn, 2);
		memcpy(r + 3, &msg, 2);
		br_to_cc(c, svc, cid, r, sizeof(r));
		return;
	}
	if (svc == 0x01 && br_wds_out(c, v, cid, txn, msg, sdu, sn)) return;
	unsigned slot = v->next_txn % 64;
	uint16_t nt = v->next_txn++;
	if (v->next_txn == 0) v->next_txn = 1;
	v->pend[slot].txn = nt;
	v->pend[slot].cid = cid;
	v->pend[slot].orig = txn;
	v->pend[slot].used = 1;
	v->pend[slot].as_ind = 0;
	v->pend[slot].msg = msg;
	v->pend[slot].t = clock_gettime_nsec_np(CLOCK_MONOTONIC);
	if (svc == 0x03 && msg == 0x0003) {
		br_nas_poll_soon(c);    /* CommCenter registered for NAS indications: tell it where we are */
	}
	uint8_t buf[sizeof(struct sqhdr) + 0x4000];
	struct sqhdr h = { v->node, v->port };
	memcpy(buf, &h, sizeof(h));
	memcpy(buf + sizeof(h), sdu, sn);
	memcpy(buf + sizeof(h) + 1, &nt, 2);
	br_merge_ind_reg(v, msg, buf + sizeof(h), sn);
	if (svc == 0x01 && msg == 0x0020) {
		uint8_t *q = buf + sizeof(h);
		for (size_t o = 7; o + 3 <= sn;) {		/* a session without the 3GPP2 profile */
			size_t l = 3u + (size_t)(q[o + 1] | q[o + 2] << 8);
			if (o + l > sn) break;
			if (q[o] != 0x32) { o += l; continue; }
			memmove(q + o, q + o + l, sn - o - l);
			sn -= l;
			uint16_t left = (uint16_t)(sn - 7);
			memcpy(q + 5, &left, 2);
		}
	}
	if (svc == 0x01 && msg == 0x00a2) {
		/* the mux of a session: this modem wants to hear on which endpoint too */
		static const uint8_t ep[11] = { 0x10, 8, 0, 4, 0, 0, 0, 1, 0, 0, 0 };
		uint8_t *q = buf + sizeof(h);
		int there = 0;
		for (size_t o = 7; o + 3 <= sn; o += 3u + (size_t)(q[o + 1] | q[o + 2] << 8)) there |= q[o] == 0x10;
		if (!there) {
			uint16_t l = (uint16_t)(sn - 7 + sizeof(ep));
			memcpy(q + sn, ep, sizeof(ep));
			memcpy(q + 5, &l, 2);
			sn += sizeof(ep);
		}
	}
	if (write(v->fd, buf, sizeof(h) + sn) < 0) {
		say("bridge: write to service 0x%x: %s", svc, strerror(errno));
	}
	if (!br_reader_started) {
		br_reader_started = 1;
		pthread_create(&br_reader, NULL, br_reader_main, NULL);
	}
}

/* everything the modem says, back into CommCenter as QMUX */
static void *
br_reader_main(void *arg)
{
	(void)arg;
	for (;;) {
		fd_set fds;
		FD_ZERO(&fds);
		int maxfd = -1;
		pthread_mutex_lock(&br_lock);
		for (unsigned i = 0; i < MAX_SHIMS; i++) {
			for (unsigned k = 0; k < br_chans[i].nsvcs; k++) {
				int fd = br_chans[i].svcs[k].fd;
				if (fd >= 0) { FD_SET(fd, &fds); if (fd > maxfd) maxfd = fd; }
			}
		}
		pthread_mutex_unlock(&br_lock);
		struct timeval tv = { 0, 200000 };
		int ready = select(maxfd + 1, &fds, NULL, NULL, &tv);
		pthread_mutex_lock(&br_lock);
		/*
		 * a request the modem did not answer in 4 s gets QMI_ERR_INTERNAL from us: ATCS's own
		 * timeout (ATCS_TIMEOUT) makes ABM hard-reset the "baseband" and CommCenter drop the
		 * registration (seen with WDS SetEventReport)
		 */
		uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
		for (unsigned i = 0; i < MAX_SHIMS; i++) {
			struct br_chan *c = &br_chans[i];
			for (unsigned k = 0; k < c->nsvcs; k++) {
				struct br_svc *v = &c->svcs[k];
				for (unsigned m = 0; m < 64; m++) {
					if (!v->pend[m].used || now - v->pend[m].t < 4000000000ULL) continue;
					v->pend[m].used = 0;
					say("bridge: service 0x%x msg 0x%04x: no answer from the modem in 4 s, QMI_ERR_INTERNAL", v->svc, v->pend[m].msg);
					if (v->pend[m].as_ind) continue;
					uint8_t r[14] = { 0x02, 0, 0, 0, 0, 7, 0, 0x02, 4, 0, 1, 0, 0x03, 0 };
					memcpy(r + 1, &v->pend[m].orig, 2);
					memcpy(r + 3, &v->pend[m].msg, 2);
					br_to_cc(c, v->svc, v->pend[m].cid, r, sizeof(r));
				}
			}
		}
		if (ready <= 0) {
			pthread_mutex_unlock(&br_lock);
			continue;
		}
		for (unsigned i = 0; i < MAX_SHIMS; i++) {
			struct br_chan *c = &br_chans[i];
			for (unsigned k = 0; k < c->nsvcs; k++) {
				struct br_svc *v = &c->svcs[k];
				if (v->fd < 0 || !FD_ISSET(v->fd, &fds)) continue;
				uint8_t buf[sizeof(struct sqhdr) + 0x4000];
				ssize_t r = read(v->fd, buf, sizeof(buf));
				if (r < (ssize_t)sizeof(struct sqhdr) + 7) continue;
				uint8_t *sdu = buf + sizeof(struct sqhdr);
				size_t sn = (size_t)r - sizeof(struct sqhdr);
				uint16_t txn;
				memcpy(&txn, sdu + 1, 2);
				if (sdu[0] == 0x04) {           /* indication: every client of the service */
					if (v->svc == 0x09) br_voice_ind(sdu, sn);
					for (unsigned m = 0; m < v->ncids; m++) br_to_cc(c, v->svc, v->cids[m], sdu, sn);
					continue;
				}
				unsigned slot = txn % 64;
				if (v->svc == 0x01 && sdu[3] == 0x27 && sdu[4] == 0 && sn >= 19 && sdu[7] == 0x02 && sdu[10] == 0 && sdu[14] == 0x01 && sdu[17] == 0) {
					FILE *pf = fopen(PROFILES, "a");
					if (pf) { fprintf(pf, "%x\n", sdu[18]); fclose(pf); }
				}
				if (v->pend[slot].used && v->pend[slot].txn == txn && v->pend[slot].as_ind) {
					/*
					 * our own query (br_nas_poll): its answer goes to every NAS client as the
					 * indication carrying the same TLVs, without the result TLV 0x02
					 */
					v->pend[slot].used = 0;
					say("bridge: NAS poll answer 0x%04x (%zu bytes) -> indication to %u clients", v->pend[slot].as_ind, sn, v->ncids);
					uint8_t ind[0x4000];
					size_t in = 7;
					ind[0] = 0x04;
					memset(ind + 1, 0, 2);
					memcpy(ind + 3, &v->pend[slot].as_ind, 2);
					for (size_t o = 7; o + 3 <= sn;) {
						uint16_t tl;
						memcpy(&tl, sdu + o + 1, 2);
						if (o + 3 + tl > sn) break;
						int keep = sdu[o] != 0x02;
						if (v->pend[slot].as_ind == 0x004e) keep = sdu[o] >= 0x10 && sdu[o] <= 0x1d;
						if (keep && in + 3 + tl < sizeof(ind)) {
							memcpy(ind + in, sdu + o, 3 + tl);
							in += 3 + tl;
						}
						o += 3 + tl;
					}
					uint16_t tlen = (uint16_t)(in - 7);
					memcpy(ind + 5, &tlen, 2);
					for (unsigned m = 0; m < v->ncids; m++) br_to_cc(c, v->svc, v->cids[m], ind, in);
					continue;
				}
				if (v->pend[slot].used && v->pend[slot].txn == txn) {
					v->pend[slot].used = 0;
					memcpy(sdu + 1, &v->pend[slot].orig, 2);
					br_to_cc(c, v->svc, v->pend[slot].cid, sdu, sn);
				} else {
					say("bridge: service 0x%x answer with unknown txn %u dropped", v->svc, txn);
				}
			}
		}
		pthread_mutex_unlock(&br_lock);
	}
	return NULL;
}

/* mav_router's PCI shim transmit: the QMUX frames CommCenter sends towards the baseband */
static int (*real_shim_tx)(void *, void *);
static int
my_shim_tx(void *shim, void *msg)
{
	const void *buf = NULL;
	size_t len = 0;
	dispatch_data_t map = dispatch_data_create_map((dispatch_data_t)msg, &buf, &len);
	if (verbose_bridge) {
		const uint8_t *q = (const uint8_t *)buf;
		int pin = len >= 11 && q[4] == 0x0b && q[9] >= 0x25 && q[9] <= 0x28 && q[10] == 0;
		hexsay(pin ? "cc -> (a PIN, not shown)" : "cc ->", buf, pin ? 13 : len);
		if (pin && q[9] == 0x26) {
			int mark = open("/private/var/tmp/puente.pin", O_WRONLY | O_CREAT, 0644);
			if (mark >= 0) {
				close(mark);
			}
		}
	}
	pthread_mutex_lock(&br_lock);
	struct br_chan *c = br_chan_of(shim);
	/* a mav_router message may carry several frames back to back */
	const uint8_t *p = buf;
	size_t off = 0;
	while (c && off + 3 <= len) {
		uint16_t l;
		memcpy(&l, p + off + 1, 2);
		size_t fl = (size_t)l + 1;
		if (p[off] != 0x01 || off + fl > len) { hexsay("bridge: bad frame", p + off, len - off); break; }
		br_from_cc(c, p + off, fl);
		off += fl;
	}
	pthread_mutex_unlock(&br_lock);
	if (map) dispatch_release(map);
	return 0;                       /* MAV_ROUTER_SUCCESS */
}

static int (*real_ctl_engage_blk)(void *, void *);
static void (*real_shim_error)(void *, int);
static void (*real_ctl_ctor)(void *, void *);
static void my_ctl_ctor(void *t, void *w) { mav_controller = t; say("mav_router controller %p", t); real_ctl_ctor(t, w); }
static int my_shim_engage(void *t, void *g) { say("pci_shim::engage(%p)", t); int r = real_shim_engage(t, g); say("  pci_shim::engage -> %d", r); return r; }
static int my_ctl_engage_blk(void *t, void *b) { say("controller::engage(%p, block)", t); int r = real_ctl_engage_blk(t, b); say("  controller::engage(block) -> %d", r); return r; }
static int my_ctl_engage(void *t) { say("controller::engage(%p)", t); int r = real_ctl_engage(t); say("  controller::engage -> %d", r); return r; }
static void my_shim_error(void *t, int e) { say("pci_shim::handleError(%p, %d)", t, e); real_shim_error(t, e); }

static void (*real_atcs_assert)(const char *, unsigned, const char *, const char *, const char *, unsigned long, unsigned long);
static void
my_atcs_assert(const char *a, unsigned line, const char *b, const char *c, const char *d, unsigned long e, unsigned long f)
{
	say("ATCS assertion: '%s' line %u '%s' '%s' '%s' %#lx %#lx", a ? a : "", line, b ? b : "", c ? c : "", d ? d : "", e, f);
	dump_stacks("ATCS assertion");
	real_atcs_assert(a, line, b, c, d, e, f);
}

/*
 * CommCenter (main binary) 0x1006ea6d0: "Baseband service provisioned state changing from %s to
 * %s" (byte +0x648). Anything but 2 (provisioned) reports registration as "not registered" or
 * "emergency only" ("as report emergency only is true"). Apple's baseband says provisioned through
 * its BSP service (0xe2), which this modem does not have: always 2.
 */
static void (*real_cc_regstat)(void *, int);
static void
my_cc_regstat(void *t, int st)
{
	uintptr_t main_slide = (uintptr_t)_dyld_get_image_header(0) - 0x100000000UL;
	void **gate = *(void ***)((char *)t + 0x5a8);
	uintptr_t fn = 0;
	if (gate != NULL) {
		fn = (*(uintptr_t **)gate)[0x80 / 8];
	}
	Dl_info di = { 0 };
	dladdr((void *)fn, &di);
	say("CommCenter provisioned state %d -> 2 (raw [+0x20] %d, shown [+0x648] %d); gate %p vfunc+0x80 %#lx = %s %s+%#lx (main %#lx)",
	    st, *(int *)((char *)t + 0x20), *(uint8_t *)((char *)t + 0x648), (void *)gate, fn,
	    di.dli_fname ? di.dli_fname : "?", di.dli_sname ? di.dli_sname : "?",
	    di.dli_saddr ? fn - (uintptr_t)di.dli_saddr : 0, fn - main_slide);
	real_cc_regstat(t, 2);
	/*
	 * "baseband activated" (byte +0x5f0) is Apple's activation too: set here. (Calling the
	 * operator name evaluation, vfunc +0x140, from this hook trapped CommCenter.)
	 */
	if (!*((uint8_t *)t + 0x5f0)) {
		*((uint8_t *)t + 0x5f0) = 1;
		say("CommCenter: baseband marked activated");
	}
}

/* every C++ exception CommCenter throws: its type and the throwing stack */
static void (*real_cxa_throw)(void *, void *, void (*)(void *));
static void
my_cxa_throw(void *obj, void *tinfo, void (*dest)(void *))
{
	const char *name = tinfo ? ((const char *const *)tinfo)[1] : "?";
	char line[600];
	int o = snprintf(line, sizeof(line), "C++ throw %s:", name);
	uint64_t *fp = __builtin_frame_address(0);
	for (int k = 0; k < 16 && fp && ((uintptr_t)fp & 7) == 0 && o < (int)sizeof(line) - 20; k++) {
		uint64_t ret = fp[1];
		if (ret == 0) break;
		o += snprintf(line + o, sizeof(line) - (size_t)o, " %llx", ret - slide);
		if ((uint64_t *)fp[0] <= fp) break;
		fp = (uint64_t *)fp[0];
	}
	say("%s", line);
	real_cxa_throw(obj, tinfo, dest);
}

static void
bm_spies_install(void)
{
	real_cxa_throw = hook("__cxa_throw", (void *)my_cxa_throw);
	real_ctl_ctor = hook_sym("mav_router::device::controller::controller", "_ZN10mav_router6device10controllerC2ENSt3__18weak_ptrI12mav_router_tEE", (void *)my_ctl_ctor);
	real_ipc_change = hook_sym("RouterIPCController::changeState_sync", "_ZN19RouterIPCController16changeState_syncENS_5StateE", (void *)my_ipc_change);
	real_ipc_ctor = hook_sym("RouterIPCController::RouterIPCController", "_ZN19RouterIPCControllerC2ENSt3__18weak_ptrI16ATCSResetInvokerEE", (void *)my_ipc_ctor);
	real_ipc_activate = hook_sym("RouterIPCController::activate", "_ZN19RouterIPCController8activateEv", (void *)my_ipc_activate);
	real_shim_init = hook_sym("pci_shim::init", "_ZN10mav_router6device8pci_shim4initEv", (void *)my_shim_init);
	real_shim_engage = hook_sym("pci_shim::engage", "_ZN10mav_router6device8pci_shim6engageEP16dispatch_group_s", (void *)my_shim_engage);
	real_ctl_engage_blk = hook_sym("controller::engage(block)", "_ZN10mav_router6device10controller6engageEU13block_pointerFv19mav_router_result_tE", (void *)my_ctl_engage_blk);
	real_ctl_engage = hook_sym("controller::engage", "_ZN10mav_router6device10controller6engageEv", (void *)my_ctl_engage);
	real_shim_error = hook_sym("pci_shim::handleError", "_ZN10mav_router6device8pci_shim11handleErrorEi", (void *)my_shim_error);
	shim_handle_read = (void (*)(void *, const void *, unsigned))dlsym(RTLD_DEFAULT, "_ZN10mav_router6device8pci_shim10handleReadEPKvj");
	real_shim_tx = hook_sym("pci_shim::handle_transmit", "_ZN10mav_router6device8pci_shim15handle_transmitEPv", (void *)my_shim_tx);
	real_tp_create = hook_sym("TelephonyBasebandPCITransportCreate", "TelephonyBasebandPCITransportCreate", (void *)my_tp_create);
	pthread_t wt;
	pthread_create(&wt, NULL, watchdog, NULL);
	real_abm_init = hook_sym("AppleBasebandManagerInitServer", "AppleBasebandManagerInitServer", (void *)my_abm_init);
	real_abm_start = hook_sym("AppleBasebandManagerStartServer", "AppleBasebandManagerStartServer", (void *)my_abm_start);
	real_srv_start = hook_sym("ABMServer::start", "_ZN9ABMServer5startEP16dispatch_group_s", (void *)my_srv_start);
	real_bm_start = hook_sym("BootModule::start", "_ZN10BootModule5startEN8dispatch13group_sessionE", (void *)my_bm_start);
	real_bm_change = hook_sym("BootModule::changeState_sync", "_ZN10BootModule16changeState_syncENS_5StateE", (void *)my_bm_change);
	real_bm_boot = hook_sym("BootModule::boot_sync", "_ZN10BootModule9boot_syncEv", (void *)my_bm_boot);
	ipc_layout_ok = 1;
	resetinfo_asstring = (struct cxx_string (*)(const void *))dlsym(RTLD_DEFAULT, "_ZNK9ResetInfo8asStringEv");
	cxx_delete = (void (*)(void *))dlsym(RTLD_DEFAULT, "_ZdlPv");
	real_bm_request_reset = hook_sym("BootModule::requestReset", "_ZN10BootModule12requestResetE9ResetInfoN8dispatch5blockIU13block_pointerFviNSt3__112basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEEEEE", (void *)my_bm_request_reset);
	real_bm_boot_failed = hook_sym("BootModule::handleBootFailed_sync", "_ZN10BootModule21handleBootFailed_syncENSt3__112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEE", (void *)my_bm_boot_failed);
}

static void
fake_iokit_install(void)
{
	real_GetMatchingService = hook("IOServiceGetMatchingService", (void *)my_GetMatchingService);
	real_GetMatchingServices = hook("IOServiceGetMatchingServices", (void *)my_GetMatchingServices);
	real_AddMatchingNotification = hook("IOServiceAddMatchingNotification", (void *)my_AddMatchingNotification);
	real_IteratorNext = hook("IOIteratorNext", (void *)my_IteratorNext);
	real_ServiceOpen = hook("IOServiceOpen", (void *)my_ServiceOpen);
	real_ServiceClose = hook("IOServiceClose", (void *)my_ServiceClose);
	real_CallMethod = hook("IOConnectCallMethod", (void *)my_CallMethod);
	real_CallAsyncMethod = hook("IOConnectCallAsyncMethod", (void *)my_CallAsyncMethod);
	real_CallScalar = hook("IOConnectCallScalarMethod", (void *)my_CallScalar);
	real_CallStruct = hook("IOConnectCallStructMethod", (void *)my_CallStruct);
	real_CallAsyncScalar = hook("IOConnectCallAsyncScalarMethod", (void *)my_CallAsyncScalar);
	real_CallAsyncStruct = hook("IOConnectCallAsyncStructMethod", (void *)my_CallAsyncStruct);
	real_SearchCFProperty = hook("IORegistryEntrySearchCFProperty", (void *)my_SearchCFProperty);
	real_AddInterestNotification = hook("IOServiceAddInterestNotification", (void *)my_AddInterestNotification);
	say("fake IOKit: %s", real_CallMethod && real_GetMatchingService && real_IteratorNext ? "on" : "INCOMPLETE");
	bm_spies_install();
}

#define A64_MOV_W0_1    0x52800020u     /* mov w0, #1 */
#define A64_RET         0xd65f03c0u

/*
 * the mobile data call (qmitool autodata, setuid root: address, route, configd), started with
 * CommCenter; one instance (its own lock), so a CommCenter restart leaves the running one alone.
 * /var/tmp/autodata.off keeps it from starting.
 */
extern char **environ;
static void
start_autodata(void)
{
	static const char *tool = "/darwin/bin/qmitool";
	if (access(tool, X_OK) != 0 || access("/var/tmp/autodata.off", F_OK) == 0) {
		return;
	}
	posix_spawn_file_actions_t fa;
	posix_spawnattr_t at;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/var/tmp/autodata.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
	posix_spawn_file_actions_adddup2(&fa, 1, 2);
	posix_spawnattr_init(&at);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID);
	char *argv[] = { (char *)"qmitool", (char *)"autodata", NULL };
	pid_t pid = 0;
	int e = posix_spawn(&pid, tool, &fa, &at, argv, environ);
	say("autodata: %s (pid %d)", e == 0 ? "started" : strerror(e), (int)pid);
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
}

/*
 * ABM's remote file system (FSModule, AppleBasebandManager/Server/RFS/FSModule.cpp). On an
 * iPhone the Qualcomm baseband keeps its EFS on the AP: on every "baseband booted" FSModule opens
 * baseband transport interface 3, starts a BBUFS file server (EURStateMachine*, ETL/Sahara over
 * that channel) and loops BBUFSServerFlush; a flush that fails while the server runs sends ABM a
 * client reset command, HardReset/RemoteFSSyncError "filesystem flush operation failed"
 * (repeatFlushOperation_sync's block, then resetBaseband_sync). Our modem keeps its EFS on its
 * own side and has no such channel: interface 3 is one of our dummy transports (Read fails), the
 * flush fails at once, and every boot cycle ends in that reset 24 ms after IsReady: the ~1.1 s
 * loop. Explicit sync requests (periodic timer, CommCenter's kCommandBasebandSyncFS) would go to
 * QMI service 0x2c, absent here: "Failed to issue rfs sync command to baseband", the same reset.
 *
 * 1. handleBasebandBooted_sync: "if (fTransportEstablished) skip": the cbz becomes a nop, so it
 *    always takes ABM's own "#I skipping establishing transport" path (only the sync timer is
 *    restarted). No interface-3 transport, no file server, no flush; fTransportEstablished
 *    (+0x378) stays 0.
 * 2. requestFSSync's block with fTransportEstablished == 0 answers its caller at once, without
 *    any QMI (Apple's own path when no server is up), but with false; CommCenter takes a failed
 *    RFS sync as a reason to restore carrier NV and reset the baseband. It answers true instead,
 *    as Apple's code does for "#I No new data to sync; skipping rfs sync".
 * /private/var/tmp/puente.rfsserver keeps Apple's behaviour (diagnostics).
 */
__attribute__((constructor)) static void
ccbridge_init(void)
{
	size_t length = 0;
	const void *cache = _dyld_get_shared_cache_range(&length);
	if (cache == NULL) {
		say("no shared cache: nothing patched");
		return;
	}
	slide = (uintptr_t)cache - CACHE_BASE;
	/* installed as /usr/appleinternal/lib/liblinkguard.dylib, which other daemons weak-link too */
	if (strcmp(getprogname(), "CommCenter") != 0) {
		return;
	}
	say("---- the bridge in %s, cache slide %#lx", getprogname(), slide);
	radio_set();
	provisioned_default();
	if (dlopen("/usr/lib/libBasebandManager.dylib", RTLD_NOW) == NULL) {
		say("libBasebandManager: %s", dlerror());
	}
	fixed("capabilities::abs::shouldBoot", "_ZN12capabilities3abs10shouldBootEv", 0);
	fixed("capabilities::abs::shouldIgnoreResets", "_ZN12capabilities3abs18shouldIgnoreResetsEv", 1);
	/* the controller of data subscriptions talks to a service of Apple's modem; without it the data service does its own work */
	fixed("capabilities::ct::supportsDataSubscriptionController", "_ZN12capabilities2ct34supportsDataSubscriptionControllerEv", 0);
	/* no power manager shared with the modem (CPMS, ApplePPM), no gesture nor panic that resets it */
	static const char *const none[] = { "2ct23supportsMultiClientCPMSEv", "3abs14getCPMSVariantEv", "3abs26supportsCPMSConnectedStateEv", "3abs26supportsCPMSGetPowerFromBBEv",
	    "3abs27supportsPPMReportingViaSPMIEv", "7txpower20userSpaceCPMSVariantEv", "3abs24shouldDetect3FingerResetEv", "3abs26shouldPanicOnBasebandResetEv" };
	for (unsigned i = 0; i < sizeof none / sizeof none[0]; i++) {
		char s[96];
		snprintf(s, sizeof s, "_ZN12capabilities%s", none[i]);
		fixed(none[i], s, 0);
	}
	fake_iokit_install();
	/* the modem's files (its EFS) are its own, not ours to serve: no server, and nothing to flush into a "reset" */
	fixed("FSModule::handleBasebandBooted_sync", "_ZN8FSModule25handleBasebandBooted_syncEv", 0);
	fixed("FSModule::repeatFlushOperation_sync", "_ZN8FSModule25repeatFlushOperation_syncEv", 0);
}
