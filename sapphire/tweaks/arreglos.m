#include <dispatch/dispatch.h>
#include <os/lock.h>
#include <stdatomic.h>
// Arreglos.dylib: what iOS 27 takes for granted in an iPhone and this telephone has not got, in every program with a screen
//   vision   Vision's networks on the processor: MPSNeuralNetwork's kernels are not in the system partition (no room), and
//            Photos died at its first picture (MPSDevice::GetLibrary -> MTLReportFailure)
//   telephony  see below
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <sys/sysctl.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#include <execinfo.h>
#include <mach/mach.h>
#include <os/log.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
static void swap(Class c, const char *s, id block) { Method m = c ? class_getInstanceMethod(c, sel_getUid(s)) : NULL; if (!m) return; IMP i = imp_implementationWithBlock(block);
	if (!class_addMethod(c, sel_getUid(s), i, method_getTypeEncoding(m))) method_setImplementation(m, i); }
static id ask(Class c, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(c, sel_getUid(s)); }
static BOOL onProcessor(Class c, id d) { return ((BOOL (*)(id, SEL, id))objc_msgSend)(c, sel_getUid("isCPUComputeDevice:"), d); }
static NSArray *kept(Class c, NSArray *l) { return [l filteredArrayUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(id d, id b) { return onProcessor(c, d); }]]; }
static void vision(void) { static BOOL done; Class c = done ? Nil : objc_getClass("VNComputeDeviceUtilities"); if (!c) return; done = YES; Class k = object_getClass(c);
	for (NSString *s in @[@"allComputeDevices", @"allGPUComputeDevices", @"allNeuralEngineComputeDevices", @"allGPUAndNeuralEngineComputeDevices", @"allCPUAndGPUComputeDevices", @"allCPUAndNeuralEngineComputeDevices", @"espressoV1ModelComputeDevices"]) {
		Method m = class_getInstanceMethod(k, NSSelectorFromString(s)); if (!m) continue; id (*old)(id, SEL) = (void *)method_getImplementation(m); SEL q = NSSelectorFromString(s); swap(k, s.UTF8String, ^id(id x) { return kept(c, old(x, q)); }); }
	Method m = class_getInstanceMethod(k, sel_getUid("computeDevicesOfTypes:")); if (m) { id (*old)(id, SEL, NSUInteger) = (void *)method_getImplementation(m); swap(k, "computeDevicesOfTypes:", ^id(id x, NSUInteger t) { NSArray *r = kept(c, old(x, sel_getUid("computeDevicesOfTypes:"), t)); return r; }); }
	m = class_getInstanceMethod(k, sel_getUid("mostPerformantCPUComputeDevice")); if (!m) return; id (*cpu)(id, SEL) = (void *)method_getImplementation(m);
	for (NSString *s in @[@"mostPerformantComputeDevice", @"mostPerformantGPUComputeDevice"]) swap(k, s.UTF8String, ^id(id x) { return cpu(x, sel_getUid("mostPerformantCPUComputeDevice")); });
	Class h = objc_getClass("VNEspressoHelpers"); unsigned n = 0; Method *l = h ? class_copyMethodList(object_getClass(h), &n) : NULL;
	for (unsigned i = 0; i < n; i++) if (strstr(sel_getName(method_getName(l[i])), "forComputeDevice")) NSLog(@"arreglos: %s %s", sel_getName(method_getName(l[i])), method_getTypeEncoding(l[i])); free(l); }
// SpringBoard: no telephony service here. It asked for it again each second, for ever, and with it the calls, the status bar, the
// idle timer and the wallet: after three times it takes the answer
static void telephony(void) { static int times; Class c = objc_getClass("SBTelephonyManager"); Method m = c ? class_getInstanceMethod(c, sel_getUid("_handleTelephonyDaemonRestart")) : NULL; if (!m) return;
	void (*old)(id, SEL) = (void *)method_getImplementation(m); SEL q = method_getName(m); swap(c, "_handleTelephonyDaemonRestart", ^(id x) { if (__sync_fetch_and_add(&times, 1) < 3) old(x, q); }); }
// caidas: a program that dies of a trap or a bad access says where in the log first, no crash reporter being here to
static struct sigaction before[32];
static void died(int sig, siginfo_t *i, void *u) { _STRUCT_ARM_THREAD_STATE64 *s = &((ucontext_t *)u)->uc_mcontext->__ss; uintptr_t pc[64]; int n = 0; pc[n++] = (uintptr_t)arm_thread_state64_get_pc(*s); pc[n++] = (uintptr_t)arm_thread_state64_get_lr(*s) & 0x7fffffffffull;
	uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(*s), pair[2]; vm_size_t got; while (n < 64 && fp && !vm_read_overwrite(mach_task_self(), fp, 16, (vm_address_t)pair, &got) && pair[1]) { pc[n++] = pair[1] & 0x7fffffffffull; if (pair[0] <= fp) break; fp = pair[0]; }
	char l[900]; int at = 0; for (int k = 0; k < n; k++) { Dl_info d; const char *f = dladdr((void *)pc[k], &d) && d.dli_fname ? strrchr(d.dli_fname, '/') + 1 : "?"; at += snprintf(l + at, sizeof l - at, "%s+%#lx ", f, (long)(pc[k] - (f[0] == '?' ? 0 : (uintptr_t)d.dli_fbase))); if (at > 780 || k == n - 1) { os_log_error(OS_LOG_DEFAULT, "caida: signal %{public}d at %{public}p: %{public}s", sig, i->si_addr, l); at = 0; } }
	sigaction(sig, &before[sig], NULL); }
static void thrown(NSException *e) { os_log_error(OS_LOG_DEFAULT, "caida: %{public}@: %{public}@", e.name, e.reason); }
static void deaths(void) { NSSetUncaughtExceptionHandler(thrown); static char stack[65536]; stack_t a = { .ss_sp = stack, .ss_size = sizeof stack }; sigaltstack(&a, NULL); for (int *s = (int[]){ SIGTRAP, SIGILL, SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGSYS, 0 }; *s; s++) { struct sigaction x = { .sa_sigaction = died, .sa_flags = SA_SIGINFO | SA_ONSTACK }; sigaction(*s, &x, &before[*s]); } }
// heic: nothing here encodes HEVC, so a picture asked for as HEIC was an empty file (the lock screen's editor: "Unable to Save Wallpaper"). What the program adds is kept, and at the end
// written to the same place as JPEG, or as PNG when something in it is see-through: who reads it goes by what the file is, not by its name
typedef struct CGImageDestination *Dst; typedef const struct CGImageSource *Src; typedef void (^Op)(Dst); static CFStringRef heicKey = CFSTR("arreglos-heic");
@interface ArreglosHeic : NSObject { @public id where; int kind; NSMutableArray *ops; BOOL clear; int pictures; NSDictionary *options; } @end @implementation ArreglosHeic @end
static Dst (*o_url)(CFURLRef, CFStringRef, size_t, CFDictionaryRef), (*o_data)(CFMutableDataRef, CFStringRef, size_t, CFDictionaryRef), (*o_consumer)(CGDataConsumerRef, CFStringRef, size_t, CFDictionaryRef);
static void (*o_props)(Dst, CFDictionaryRef), (*o_add)(Dst, CGImageRef, CFDictionaryRef), (*o_from)(Dst, Src, size_t, CFDictionaryRef), (*o_meta)(Dst, CGImageRef, CFTypeRef, CFDictionaryRef), (*o_aux)(Dst, CFStringRef, CFDictionaryRef); static bool (*o_end)(Dst), (*o_copy)(Dst, Src, CFDictionaryRef, CFErrorRef *);
static CGImageRef (*sourceImage)(Src, size_t, CFDictionaryRef);
static BOOL seeThrough(CGImageRef i) { CGImageAlphaInfo a = i ? CGImageGetAlphaInfo(i) : kCGImageAlphaNone; if (a == kCGImageAlphaNone || a == kCGImageAlphaNoneSkipFirst || a == kCGImageAlphaNoneSkipLast) return NO; size_t w = CGImageGetWidth(i), h = CGImageGetHeight(i), row = (w + 15) & ~(size_t)15; uint8_t *b = calloc(h, row); CGContextRef x = b ? CGBitmapContextCreate(b, w, h, 8, row, NULL, (CGBitmapInfo)kCGImageAlphaOnly) : NULL; BOOL clear = NO;
	if (x) { CGContextDrawImage(x, CGRectMake(0, 0, w, h), i); for (size_t y = 0; y < h && !clear; y++) { uint8_t *p = b + y * row, all = 255; for (size_t k = 0; k < w; k++) all &= p[k]; clear = all < 252; } CGContextRelease(x); } free(b); return clear; }
static ArreglosHeic *heicOf(Dst d) { return d ? objc_getAssociatedObject((__bridge id)d, &heicKey) : nil; }
static BOOL isHeic(CFStringRef t) { return t && (CFEqual(t, CFSTR("public.heic")) || CFEqual(t, CFSTR("public.heif")) || CFEqual(t, CFSTR("public.heics")) || CFEqual(t, CFSTR("public.avci")) || CFEqual(t, CFSTR("public.heif-standard"))); }
static Dst stand(id where, int kind, CFDictionaryRef options) { Dst d = o_data((__bridge CFMutableDataRef)[NSMutableData data], CFSTR("public.jpeg"), 1, NULL); if (!d) return d; ArreglosHeic *k = [ArreglosHeic new]; k->where = where; k->kind = kind; k->ops = [NSMutableArray array]; k->options = [(__bridge NSDictionary *)options copy]; objc_setAssociatedObject((__bridge id)d, &heicKey, k, OBJC_ASSOCIATION_RETAIN); return d; }
static Dst h_url(CFURLRef u, CFStringRef t, size_t n, CFDictionaryRef o) { return u && isHeic(t) ? stand((__bridge id)u, 0, o) : o_url(u, t, n, o); }
static Dst h_data(CFMutableDataRef u, CFStringRef t, size_t n, CFDictionaryRef o) { return u && isHeic(t) ? stand((__bridge id)u, 1, o) : o_data(u, t, n, o); }
static Dst h_consumer(CGDataConsumerRef u, CFStringRef t, size_t n, CFDictionaryRef o) { return u && isHeic(t) ? stand((__bridge id)u, 2, o) : o_consumer(u, t, n, o); }
static void h_props(Dst d, CFDictionaryRef p) { ArreglosHeic *k = heicOf(d); if (!k) { o_props(d, p); return; } NSDictionary *q = [(__bridge NSDictionary *)p copy]; [k->ops addObject:^(Dst r) { o_props(r, (__bridge CFDictionaryRef)q); }]; }
static void picture(ArreglosHeic *k, CGImageRef i, CFTypeRef meta, CFDictionaryRef p) { if (k->pictures++) return; k->clear = seeThrough(i); id im = (__bridge id)i, m = (__bridge id)meta; NSDictionary *q = [(__bridge NSDictionary *)p copy]; [k->ops addObject:^(Dst r) { if (m) o_meta(r, (__bridge CGImageRef)im, (__bridge CFTypeRef)m, (__bridge CFDictionaryRef)q); else o_add(r, (__bridge CGImageRef)im, (__bridge CFDictionaryRef)q); }]; }
static void h_add(Dst d, CGImageRef i, CFDictionaryRef p) { ArreglosHeic *k = heicOf(d); if (!k || !i) o_add(d, i, p); else picture(k, i, NULL, p); }
static void h_meta(Dst d, CGImageRef i, CFTypeRef m, CFDictionaryRef p) { ArreglosHeic *k = heicOf(d); if (!k || !i) o_meta(d, i, m, p); else picture(k, i, m, p); }
static void h_from(Dst d, Src s, size_t n, CFDictionaryRef p) { ArreglosHeic *k = heicOf(d); if (!k || !s) { o_from(d, s, n, p); return; } if (k->pictures++) return; CGImageRef i = sourceImage(s, n, NULL); k->clear = seeThrough(i); if (i) CGImageRelease(i); id so = (__bridge id)s; NSDictionary *q = [(__bridge NSDictionary *)p copy]; [k->ops addObject:^(Dst r) { o_from(r, (__bridge Src)so, n, (__bridge CFDictionaryRef)q); }]; }
static void h_aux(Dst d, CFStringRef t, CFDictionaryRef p) { ArreglosHeic *k = heicOf(d); if (!k) { o_aux(d, t, p); return; } NSString *u = (__bridge NSString *)t; NSDictionary *q = [(__bridge NSDictionary *)p copy]; if (k->pictures == 1) [k->ops addObject:^(Dst r) { o_aux(r, (__bridge CFStringRef)u, (__bridge CFDictionaryRef)q); }]; }
static bool h_end(Dst d) { ArreglosHeic *k = heicOf(d); if (!k) return o_end(d); CFStringRef t = k->clear ? CFSTR("public.png") : CFSTR("public.jpeg"); CFDictionaryRef o = (__bridge CFDictionaryRef)k->options; CFTypeRef w = (__bridge CFTypeRef)k->where; Dst r = !k->pictures ? NULL : k->kind == 0 ? o_url(w, t, 1, o) : k->kind == 1 ? o_data((CFMutableDataRef)w, t, 1, o) : o_consumer((CGDataConsumerRef)w, t, 1, o);
	bool ok = false; if (r) { for (Op p in k->ops) p(r); ok = o_end(r); CFRelease(r); } os_log(OS_LOG_DEFAULT, "arreglos: a HEIC asked for, written as %{public}@: %{public}s", (__bridge id)t, ok ? "done" : "FAILED"); return ok; }
static bool h_copy(Dst d, Src s, CFDictionaryRef p, CFErrorRef *e) { ArreglosHeic *k = heicOf(d); if (!k) return o_copy(d, s, p, e); if (e) *e = NULL; h_from(d, s, 0, NULL); return h_end(d); }
static void heic(void) { static BOOL done; char b[1024] = ""; size_t z = sizeof b - 1; if (sysctlbyname("kern.bootargs", b, &z, NULL, 0) || !strstr(b, "thid_should_crash=0")) return; /* (ElleKit hooks short functions with an exception port: without that argument the kernel kills who sets one) */ void *io = done ? NULL : dlopen("/System/Library/Frameworks/ImageIO.framework/ImageIO", RTLD_NOW | RTLD_NOLOAD), *e = io ? dlopen("/var/jb/usr/lib/libellekit.dylib", RTLD_NOW) : NULL; void (*hook)(void *, void *, void **) = e ? dlsym(e, "MSHookFunction") : NULL; if (!hook) return; done = YES; sourceImage = dlsym(io, "CGImageSourceCreateImageAtIndex");
	struct { const char *n; void *to; void *was; } l[] = { { "CGImageDestinationCreateWithURL", h_url, &o_url }, { "CGImageDestinationCreateWithData", h_data, &o_data }, { "CGImageDestinationCreateWithDataConsumer", h_consumer, &o_consumer }, { "CGImageDestinationSetProperties", h_props, &o_props }, { "CGImageDestinationAddImage", h_add, &o_add }, { "CGImageDestinationAddImageAndMetadata", h_meta, &o_meta }, { "CGImageDestinationAddImageFromSource", h_from, &o_from }, { "CGImageDestinationAddAuxiliaryDataInfo", h_aux, &o_aux }, { "CGImageDestinationCopyImageSource", h_copy, &o_copy }, { "CGImageDestinationFinalize", h_end, &o_end } };
	for (int i = 0; i < 10; i++) *(void **)l[i].was = dlsym(io, l[i].n); const char *only = getenv("ARREGLOS_HEIC"); int mask = only ? (int)strtol(only, NULL, 0) : 1023; for (int i = 0; i < 10; i++) if (mask >> i & 1 && *(void **)l[i].was) hook(*(void **)l[i].was, l[i].to, l[i].was); }
// a layer of a photograph's wallpaper: Photos writes it with CMPhoto's HEVC encoder, which nobody has here; through ImageIO instead, whose HEIC is ours (above)
static BOOL layerToURL(id self, SEL c, NSURL *u, NSError **e) { CVPixelBufferRef p = ((CVPixelBufferRef (*)(id, SEL))objc_msgSend)(self, @selector(image)); static OSStatus (*make)(CVPixelBufferRef, CFDictionaryRef, CGImageRef *); static Dst (*create)(CFURLRef, CFStringRef, size_t, CFDictionaryRef); static void (*add)(Dst, CGImageRef, CFDictionaryRef); static bool (*end)(Dst);
	if (!make) { void *v = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW), *io = dlopen("/System/Library/Frameworks/ImageIO.framework/ImageIO", RTLD_NOW); create = dlsym(io, "CGImageDestinationCreateWithURL"); add = dlsym(io, "CGImageDestinationAddImage"); end = dlsym(io, "CGImageDestinationFinalize"); make = dlsym(v, "VTCreateCGImageFromCVPixelBuffer"); }
	CGImageRef i = NULL; OSStatus r = p && make ? make(p, NULL, &i) : -1; bool ok = false; if (i) { Dst d = create((__bridge CFURLRef)u, CFSTR("public.heic"), 1, NULL); if (d) { add(d, i, (__bridge CFDictionaryRef)@{ @"kCGImageDestinationLossyCompressionQuality": @0.92 }); ok = end(d); CFRelease(d); } }
	uint32_t f = p ? CFSwapInt32HostToBig(CVPixelBufferGetPixelFormatType(p)) : 0; os_log(OS_LOG_DEFAULT, "arreglos: the wallpaper's layer %{public}@: %zux%zu '%{public}.4s', image %d alpha %d: %{public}s", [u lastPathComponent], p ? CVPixelBufferGetWidth(p) : 0, p ? CVPixelBufferGetHeight(p) : 0, (char *)&f, (int)r, i ? (int)CGImageGetAlphaInfo(i) : -1, ok ? "written" : "NOT written");
	if (i) CGImageRelease(i); if (!ok && e) *e = [NSError errorWithDomain:@"com.apple.PhotosFormats" code:3 userInfo:nil]; return ok; }
static void layers(void) { static BOOL done; Class k = done ? Nil : objc_getClass("PFParallaxImageLayer"); Method m = k ? class_getInstanceMethod(k, sel_registerName("saveToURL:error:")) : NULL; if (m) { done = YES; method_setImplementation(m, (IMP)layerToURL); } }
static void video(void);
static void all(void) { video(); vision(); heic(); layers(); }
// (the images there are already, some 1500, are not looked at: all() has just been, and dladdr reads each one's header from the storage: 3.7 s of SpringBoard's start)
static BOOL noted; static void added(const struct mach_header *h, intptr_t s) { if (!noted) return; static BOOL ready, asked; if (!ready) { ready = dispatch_get_main_queue() != NULL; }
	Dl_info d; if (!dladdr(h, &d) || !d.dli_fname) return; const char *n = strrchr(d.dli_fname, '/'); if (!n) return; if (!strcmp(n, "/VideoToolbox")) { dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{ video(); }); return; } if (strcmp(n, "/Vision") || !strcmp(getprogname(), "cameracaptured")) return;
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{ all(); }); }
// the icons' cache: iconservicesagent throws all of it away when the folder's owner is not called _iconservices, and at the start of the phone nobody can say yet what user 276 is called: 95 icons drawn again at every start
static NSString *(*o_owner)(id, SEL); static NSString *owner(id self, SEL c) { NSString *n = o_owner(self, c); if (n || [((NSDictionary *)self)[NSFileOwnerAccountID] intValue] != 276) return n; os_log(OS_LOG_DEFAULT, "arreglos: user 276 has no name yet: _iconservices"); return @"_iconservices"; }
static void icons(void) { if (strcmp(getprogname(), "iconservicesagent")) return; Method m = class_getInstanceMethod([NSDictionary class], @selector(fileOwnerAccountName)); o_owner = (void *)method_getImplementation(m); class_replaceMethod([NSDictionary class], @selector(fileOwnerAccountName), (IMP)owner, method_getTypeEncoding(m)); os_log(OS_LOG_DEFAULT, "arreglos: iconservicesagent looked after"); }
// VideoToolbox's scaling, turning and conversion of pictures: by its own vectors on the processor (a camera's picture turned: 7 ms) and not on this GPU (its kernels, made for Apple's: 40 ms alone, 1500 with company, and the hangs of the camera at a photograph)
static OSStatus (*o_rotation)(CFAllocatorRef, void **), (*o_transfer)(CFAllocatorRef, void **), (*vt_set)(void *, CFStringRef, CFTypeRef);
static OSStatus vtOnProcessor(OSStatus r, void **s) { if (r == 0 && s && *s) vt_set(*s, CFSTR("EnableGPUAcceleratedTransfer"), kCFBooleanFalse); return r; }
static OSStatus h_rotation(CFAllocatorRef a, void **s) { return vtOnProcessor(o_rotation(a, s), s); }
static OSStatus h_transfer(CFAllocatorRef a, void **s) { return vtOnProcessor(o_transfer(a, s), s); }
#include "giro_neon.h"
// The Camera's preview, turned: by giro_neon.h (4 to 5 ms of one processor; VideoToolbox's 10 to 19 of several) when it is a quarter turn, mirrored or not, NV12 to the same NV12, no crop, made smaller by 2 at the most; anything else by VideoToolbox
// (which refuses the front camera's in Video, 1280x720 to 828x1792 turned left and mirrored: error -12914 at every picture, and the preview stayed at the last one of the back camera)
static OSStatus (*o_rotate)(void *, CVPixelBufferRef, CVPixelBufferRef); static OSStatus (*vt_get)(void *, CFStringRef, CFAllocatorRef, void *);
static bool vtIs(void *s, CFStringRef k, CFTypeRef want, bool none) { CFTypeRef v = NULL; if (vt_get(s, k, NULL, &v) || !v) return none; bool same = CFEqual(v, want); CFRelease(v); return same; }
static bool turned(void *s, CVPixelBufferRef a, CVPixelBufferRef b) {
	const uint32_t f = CVPixelBufferGetPixelFormatType(a); if ((f != '420f' && f != '420v') || CVPixelBufferGetPixelFormatType(b) != f || !vt_get) return false;
	const size_t sw = CVPixelBufferGetWidth(a), sh = CVPixelBufferGetHeight(a), dw = CVPixelBufferGetWidth(b), dh = CVPixelBufferGetHeight(b); if ((sw | sh | dw | dh) & 1 || !dw || !dh || sh > 2 * dw || sw > 2 * dh) return false;
	const CGRect ca = CVImageBufferGetCleanRect(a), cb = CVImageBufferGetCleanRect(b); if (ca.size.width != sw || ca.size.height != sh || cb.size.width != dw || cb.size.height != dh) return false;
	const bool other = vtIs(s, CFSTR("Rotation"), CFSTR("RotationCCW90"), false); if (!other && !vtIs(s, CFSTR("Rotation"), CFSTR("RotationCW90"), false)) return false;
	const bool up = other != !vtIs(s, CFSTR("FlipHorizontalOrientation"), kCFBooleanFalse, true), down = other != !vtIs(s, CFSTR("FlipVerticalOrientation"), kCFBooleanFalse, true);	// (a quarter to the left is one to the right with both flips; the flips come after the turn)
	if (CVPixelBufferLockBaseAddress(a, 1)) return false; if (CVPixelBufferLockBaseAddress(b, 0)) { CVPixelBufferUnlockBaseAddress(a, 1); return false; }
	bool ok = true; for (int k = 0; k < 2 && ok; k++) { const size_t v = k + 1; const uint8_t *A = CVPixelBufferGetBaseAddressOfPlane(a, k); uint8_t *B = CVPixelBufferGetBaseAddressOfPlane(b, k); const ptrdiff_t as = CVPixelBufferGetBytesPerRowOfPlane(a, k), bs = CVPixelBufferGetBytesPerRowOfPlane(b, k); ok = A && B && gn_turn(up ? A + (sh / v - 1) * as : A, up ? -as : as, 0, sw / v, sh / v, down ? B + (dh / v - 1) * bs : B, down ? -bs : bs, dw / v, dh / v, v); }
	CVPixelBufferUnlockBaseAddress(b, 0); CVPixelBufferUnlockBaseAddress(a, 1); if (ok) CVBufferPropagateAttachments(a, b); return ok; }
static OSStatus h_rotate(void *s, CVPixelBufferRef a, CVPixelBufferRef b) { return a && b && s && turned(s, a, b) ? 0 : o_rotate(s, a, b); }
// The Camera's preview goes to the window server in an image queue marked asynchronous (flag 1): the server then draws the whole screen again at every refresh, 60 times a second, for 24 to 30 pictures, and
// even with no picture at all (backboardd 141 % of a processor, the GPU at 67 %). Without the mark each picture put in the queue wakes it, once: 42 %. So the mark is off
// while they come one after another, and is back, as the system had it, 200 ms after the last. Only here: a film's have times of their own
static void (*o_qflags)(void *, uint32_t, uint32_t); static bool (*o_qinsert)(void *, double, int, uint64_t, uint32_t, uint32_t, void *, void *);
static struct { void *q; double last; int run; bool off; } queues[8]; static os_unfair_lock ql = OS_UNFAIR_LOCK_INIT; static dispatch_source_t qtimer;
static double qnow(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }
static void qlook(void) {	// marked again when its pictures stop; the queue is held while the mark is off
	for (int i = 0; i < 8; i++) { void *q = NULL; os_unfair_lock_lock(&ql); if (queues[i].off && qnow() - queues[i].last > 0.2) { q = queues[i].q; o_qflags(q, 1, 1); memset(&queues[i], 0, sizeof *queues); } os_unfair_lock_unlock(&ql); if (q) CFRelease(q); }
}
static void h_qflags(void *q, uint32_t mask, uint32_t f) {
	os_unfair_lock_lock(&ql); if (mask & 1) for (int i = 0; i < 8; i++) if (queues[i].q == q && queues[i].off) f &= ~1u; o_qflags(q, mask, f); os_unfair_lock_unlock(&ql);
}
static bool h_qinsert(void *q, double t, int kind, uint64_t id, uint32_t f, uint32_t turn, void *r, void *info) {
	bool ok = o_qinsert(q, t, kind, id, f, turn, r, info); if (!ok) return ok;
	double now = qnow(); os_unfair_lock_lock(&ql); int at = -1, old = -1;
	for (int i = 0; i < 8; i++) { if (queues[i].q == q) at = i; else if (!queues[i].off && (old < 0 || queues[i].last < queues[old].last)) old = i; }
	if (at < 0 && (at = old) >= 0) { memset(&queues[at], 0, sizeof *queues); queues[at].q = q; }
	if (at >= 0) { queues[at].run = now - queues[at].last < 0.15 ? queues[at].run + 1 : 0; queues[at].last = now; if (queues[at].run >= 12 && !queues[at].off) { CFRetain(q); queues[at].off = true; o_qflags(q, 1, 0); } }
	os_unfair_lock_unlock(&ql); return ok;
}
static void qhooks(void (*hook)(void *, void *, void **)) {
	void *a = dlsym(RTLD_DEFAULT, "CAImageQueueSetFlags"), *b = dlsym(RTLD_DEFAULT, "CAImageQueueInsertImageWithRotation"); if (!a || !b) return; hook(a, h_qflags, (void **)&o_qflags); hook(b, h_qinsert, (void **)&o_qinsert); if (!o_qflags || !o_qinsert) return;
	qtimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0)); dispatch_source_set_timer(qtimer, DISPATCH_TIME_NOW, 100000000, 20000000); dispatch_source_set_event_handler(qtimer, ^{ qlook(); }); dispatch_resume(qtimer);
}
static void video(void) { static atomic_flag done = ATOMIC_FLAG_INIT; char b[1024] = ""; size_t z = sizeof b - 1; if (sysctlbyname("kern.bootargs", b, &z, NULL, 0) || !strstr(b, "thid_should_crash=0")) return; void *v = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOLOAD | RTLD_NOW); if (!v || atomic_flag_test_and_set(&done)) return;
	void *e = dlopen("/var/jb/usr/lib/libellekit.dylib", RTLD_NOW); void (*hook)(void *, void *, void **) = e ? dlsym(e, "MSHookFunction") : NULL; if (!hook) return;
	vt_set = dlsym(v, "VTSessionSetProperty"); vt_get = dlsym(v, "VTSessionCopyProperty"); void *r = dlsym(v, "VTPixelRotationSessionCreate"), *t = dlsym(v, "VTPixelTransferSessionCreate"); if (!vt_set || !r || !t) return; hook(r, h_rotation, (void **)&o_rotation); hook(t, h_transfer, (void **)&o_transfer); if (!strcmp(getprogname(), "cameracaptured")) qhooks((void (*)(void *, void *, void **))hook); void *q = dlsym(v, "VTPixelRotationSessionRotateImage"); if (q && !strcmp(getprogname(), "cameracaptured")) hook(q, h_rotate, (void **)&o_rotate); os_log(OS_LOG_DEFAULT, "arreglos: VideoToolbox's pictures are the processor's here"); }
// gama: this system's pictures were thinned for an iPhone with a wide-gamut screen; the ones that differ are there as P3 alone, and to a screen said to be sRGB, as this one, CoreUI answered that there is none
// (the reactions' drawings in Messages, 4500 names in all; Journal unwraps one and died at every launch). Asked for as sRGB and not there: looked for as P3
typedef id (*Clave)(id, SEL, id, double, long, unsigned long, long, long, long, long, unsigned long, unsigned long, id, id, id, SEL, id); static Clave o_clave;
static id clave(id s, SEL c, id name, double scale, long idiom, unsigned long sub, long gamut, long dir, long h, long v, unsigned long mem, unsigned long gfx, id a1, id a2, id loc, SEL base, id adj) {
	id k = o_clave(s, c, name, scale, idiom, sub, gamut, dir, h, v, mem, gfx, a1, a2, loc, base, adj); return k || gamut != 0 ? k : o_clave(s, c, name, scale, idiom, sub, 1, dir, h, v, mem, gfx, a1, a2, loc, base, adj); }
static void gama(void) { Method m = class_getInstanceMethod(objc_getClass("CUICatalog"), sel_getUid("_resolvedRenditionKeyForName:scaleFactor:deviceIdiom:deviceSubtype:displayGamut:layoutDirection:sizeClassHorizontal:sizeClassVertical:memoryClass:graphicsClass:graphicsFallBackOrder:deviceSubtypeFallBackOrder:locale:withBaseKeySelector:adjustRenditionKeyWithBlock:"));
	const char *t = m ? method_getTypeEncoding(m) : ""; if (strcmp(t, "@136@0:8@16d24q32Q40q48q56q64q72Q80Q88@96@104@112:120@?128")) return; o_clave = (Clave)method_getImplementation(m); method_setImplementation(m, (IMP)clave); }
// The Camera app takes the phone for its identity's, an iPhone 11 with a second camera at the back, the ultra wide: it starts at the zoom that is "1x" there, 2.0, finds one camera only and calls that "2x": every photograph
// was the middle quarter of the picture. There is one camera at the back (the other sensor gives no pictures yet), and it is told so
static BOOL none(id self, SEL c) { return NO; }
static void oneCamera(void) { static BOOL done; Class k = done ? Nil : objc_getClass("CAMCaptureCapabilities"); if (!k) return; done = YES; for (NSString *n in @[@"isBackWideDualSupported", @"isBackSuperWideSupported"]) { Method m = class_getInstanceMethod(k, NSSelectorFromString(n)); if (m) method_setImplementation(m, (IMP)none); } }
__attribute__((constructor)) static void go(void) { if (!strcmp(getprogname(), "Camera")) { dlopen("/System/Library/PrivateFrameworks/CameraUI.framework/CameraUI", RTLD_NOW); oneCamera(); } if (!strcmp(getprogname(), "cameracaptured")) { video(); _dyld_register_func_for_add_image(added); noted = YES; return; } deaths(); if (!strcmp(getprogname(), "iconservicesagent")) { icons(); return; }
	gama(); all(); telephony(); _dyld_register_func_for_add_image(added); noted = YES; }
