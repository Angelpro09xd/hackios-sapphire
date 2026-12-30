// Lab.dylib: a look inside, and a hand in, any program with a screen. In every UIKit process; asked by lab.sh:
//   /var/mobile/tmp/lab.cmd holds "PROGRAM|all COMMAND ...", then the notification com.sapphire.lab; the answer is in
//   /var/mobile/tmp/lab-PROGRAM.txt (a sandboxed application's: its own tmp, the path in the log)
//   tree [DEPTH]          windows and their layers: class, view, frame, alpha, what they are filled, filtered, shadowed with
//   fps SECONDS           the main thread's display link: frames, those late, the longest
//   set CLASS KEY VALUE   key-value coding on every view, layer or controller's view of that class (a number, YES/NO, nil)
//   hide CLASS | show CLASS
//   methods CLASS [WORD]  its instance and class methods, ivars and superclasses
//   classes WORD          classes with WORD in their names
//   call CLASS SELECTOR   a method without arguments on every view/layer of that class (or the class itself), the result said
//   trace CLASS SELECTOR  each call of it logged with the time it took on the main thread (methods of up to 4 pointer/integer args)
//   stalls MS             from now on: the main thread's stack whenever it does not answer for MS (0: off)
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <mach/mach.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <pthread.h>

static FILE *out; static NSString *outPath;
static void say(const char *f, ...) {
	char l[1200]; va_list a; va_start(a, f); vsnprintf(l, sizeof l, f, a); va_end(a);
	if (out) fprintf(out, "%s\n", l); else os_log(OS_LOG_DEFAULT, "lab: %{public}s", l);
}
static void openOut(void) {
	NSString *n = [NSString stringWithFormat:@"lab-%s.txt", getprogname()];
	outPath = [@"/var/mobile/tmp/" stringByAppendingString:n]; out = fopen(outPath.UTF8String, "w");
	if (!out) { outPath = [NSTemporaryDirectory() stringByAppendingPathComponent:n]; out = fopen(outPath.UTF8String, "w"); os_log(OS_LOG_DEFAULT, "lab: answers in %{public}@", outPath); }
}
static NSArray *windows(void) {
	SEL s = @selector(allWindowsIncludingInternalWindows:onlyVisibleWindows:);
	if ([UIWindow respondsToSelector:s]) return ((id (*)(id, SEL, BOOL, BOOL))objc_msgSend)([UIWindow class], s, YES, NO);
	return UIApplication.sharedApplication.windows;
}
static NSString *color(CGColorRef c) {
	if (!c) return @""; const CGFloat *k = CGColorGetComponents(c); size_t n = CGColorGetNumberOfComponents(c); NSMutableString *s = [NSMutableString string];
	for (size_t i = 0; k && i < n; i++) [s appendFormat:@"%s%.2g", i ? "," : "", k[i]]; return s;
}
static void layerLine(CALayer *l, int depth, int most, const char *role) {
	if (!l || depth > most) return;
	NSMutableString *m = [NSMutableString string]; id d = l.delegate; CGRect f = l.frame;
	if ([d isKindOfClass:[UIView class]]) { UIViewController *vc = nil; UIResponder *r = [(UIView *)d nextResponder]; if ([r isKindOfClass:[UIViewController class]]) vc = (id)r;
		[m appendFormat:@" <%s%s%s>", object_getClassName(d), vc ? " of " : "", vc ? object_getClassName(vc) : ""]; }
	if (l.name) [m appendFormat:@" \"%@\"", l.name];
	if (l.hidden) [m appendString:@" HIDDEN"]; if (l.opacity < 1) [m appendFormat:@" alpha %.2f", l.opacity]; if (l.opaque) [m appendString:@" opaque"];
	if (l.backgroundColor) [m appendFormat:@" fill(%@)", color(l.backgroundColor)];
	if (l.contents) { NSString *c = [[l.contents description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "]; [m appendFormat:@" contents[%@]", c.length > 90 ? [c substringToIndex:90] : c]; }
	if (l.shadowOpacity > 0) [m appendFormat:@" SHADOW %.2f r%.1f%s", l.shadowOpacity, l.shadowRadius, l.shadowPath ? " path" : ""];
	if (l.cornerRadius > 0) [m appendFormat:@" r%.0f", l.cornerRadius]; if (l.masksToBounds) [m appendString:@" clips"]; if (l.shouldRasterize) [m appendString:@" RASTER"];
	for (id x in l.filters) [m appendFormat:@" FILTER(%@)", [x respondsToSelector:@selector(name)] ? [NSString stringWithFormat:@"%@ %@", [x valueForKey:@"type"], [x name]] : x];
	for (id x in l.backgroundFilters) [m appendFormat:@" BGFILTER(%@)", [x respondsToSelector:@selector(name)] ? [x valueForKey:@"type"] : x];
	if (l.compositingFilter) [m appendFormat:@" COMP(%@)", l.compositingFilter];
	if (l.animationKeys.count) [m appendFormat:@" anim(%@)", [l.animationKeys componentsJoinedByString:@","]];
	say("%*s%s%s %p %.0f,%.0f %.0fx%.0f%s", 2 * depth, "", role, object_getClassName(l), l, f.origin.x, f.origin.y, f.size.width, f.size.height, m.UTF8String);
	if (l.mask) layerLine(l.mask, depth + 1, most, "MASK ");
	for (CALayer *s in l.sublayers.copy) layerLine(s, depth + 1, most, "");
}
static bool isA(id o, const char *name) { for (Class c = object_getClass(o); c; c = class_getSuperclass(c)) if (!strcmp(class_getName(c), name)) return true; return false; }
static void eachLayer(CALayer *l, void (^b)(CALayer *)) { b(l); if (l.mask) eachLayer(l.mask, b); for (CALayer *s in l.sublayers.copy) eachLayer(s, b); }
static int each(const char *name, void (^b)(id)) {
	__block int n = 0;
	for (UIWindow *w in windows()) eachLayer(w.layer, ^(CALayer *l) { id d = l.delegate;
		if (isA(l, name)) n++, b(l);
		if ([d isKindOfClass:[UIView class]]) { if (isA(d, name)) n++, b(d); UIResponder *r = [(UIView *)d nextResponder]; if ([r isKindOfClass:[UIViewController class]] && isA(r, name)) n++, b(r); } });
	return n;
}
@interface LabFrames : NSObject { @public CFTimeInterval last, longest, from, until; int frames, late, bad; CADisplayLink *link; NSMutableArray *times; } @end
@implementation LabFrames
- (void)tick:(CADisplayLink *)k {
	CFTimeInterval t = CACurrentMediaTime(); if (last > 0) { CFTimeInterval d = t - last; frames++; if (d > longest) longest = d; if (d > 0.0125) late++; if (d > 0.034) bad++; [times addObject:@(d * 1e3)]; } else from = t; last = t;
	if (t >= until) { [link invalidate]; openOut(); [times sortUsingSelector:@selector(compare:)]; long n = times.count;
		say("fps %s: %.1f frames/s over %.1f s; half under %.1f ms, 95%% under %.1f; %d over 12.5 ms, %d over 34; longest %.1f ms", getprogname(), frames / (t - from), t - from, n ? [times[n / 2] doubleValue] : 0, n ? [times[n * 95 / 100] doubleValue] : 0, late, bad, longest * 1e3);
		fclose(out); out = NULL; }
}
@end
static id value(NSString *v) {
	if ([v isEqual:@"nil"]) return nil; if ([v isEqual:@"YES"]) return @YES; if ([v isEqual:@"NO"]) return @NO; if ([v isEqual:@"[]"]) return @[];
	NSScanner *s = [NSScanner scannerWithString:v]; double d; if ([s scanDouble:&d] && s.isAtEnd) return @(d); return v;
}
static void methodsOf(Class c, const char *word, const char *mark) {
	unsigned n = 0; Method *m = class_copyMethodList(c, &n);
	for (unsigned i = 0; i < n; i++) { const char *s = sel_getName(method_getName(m[i])); if (!word || strcasestr(s, word)) say("  %s%s  %s", mark, s, method_getTypeEncoding(m[i])); } free(m);
}
static void trace(Class c, SEL s) {
	Method m = class_getInstanceMethod(c, s); bool meta = false; if (!m) { m = class_getClassMethod(c, s); c = object_getClass(c); meta = true; } if (!m) { say("no such method"); return; }
	const char *t = method_getTypeEncoding(m); unsigned n = method_getNumberOfArguments(m); char a[32]; bool ok = n <= 6 && !strchr("fd{", t[0]);
	char one[32] = ""; if (n == 3) method_getArgumentType(m, 2, one, sizeof one); const char kind = one[0];
	if ((n == 2 || (n == 3 && strchr("dBq@", one[0]))) && t[0] == 'v') {   /* (to a file, with the time the frame recorder counts in) */
		static FILE *to; if (!to) to = fopen("/var/mobile/tmp/lab-times.txt", "a"); if (!to) { say("no lab-times.txt"); return; } IMP was = method_getImplementation(m); const char *said = sel_getName(s); IMP mine;
		if (one[0] == 'd') mine = imp_implementationWithBlock(^(id me, double x) { fprintf(to, "%.4f %s %s %.4f\n", CACurrentMediaTime(), object_getClassName(me), said, x); fflush(to); ((void (*)(id, SEL, double))was)(me, s, x); });
		else mine = imp_implementationWithBlock(^(id me, long x) { fprintf(to, "%.4f %s %s %lx\n", CACurrentMediaTime(), object_getClassName(me), said, n == 3 ? (kind == 'B' ? x & 1 : x) : 0); fflush(to); ((void (*)(id, SEL, long))was)(me, s, x); });
		if (!class_addMethod(c, s, mine, t)) method_setImplementation(m, mine); say("timing %s", said); return;
	}
	for (unsigned i = 2; i < n; i++) { method_getArgumentType(m, i, a, sizeof a); if (strchr("fd{", a[0])) ok = false; } if (!ok) { say("%s: not only pointers and integers", t); return; }
	IMP old = method_getImplementation(m); const char *name = sel_getName(s);
	IMP now = imp_implementationWithBlock(^long(id me, long x, long y, long z, long w) { double f = CACurrentMediaTime(); long r = ((long (*)(id, SEL, long, long, long, long))old)(me, s, x, y, z, w);
		os_log(OS_LOG_DEFAULT, "lab: trace %{public}s %{public}s(%lx, %lx) = %lx in %.2f ms%{public}s", object_getClassName(me), name, x, y, r, (CACurrentMediaTime() - f) * 1e3, pthread_main_np() ? "" : " (not main)"); return r; });
	if (!class_addMethod(c, s, now, t)) method_setImplementation(m, now); say("tracing %s%s", meta ? "+" : "-", name);
}
static volatile int stallMs; static volatile double beat; static thread_t mainThread;
static void *watch(void *x) {
	bool said = false;
	for (;;) { usleep(10000); if (!stallMs) { sleep(1); continue; } double was = beat; static double asked; if (was >= asked) { asked = CACurrentMediaTime(); said = false; dispatch_async(dispatch_get_main_queue(), ^{ beat = CACurrentMediaTime(); }); continue; }
		double late = (CACurrentMediaTime() - asked) * 1e3; if (late < stallMs || said) continue; said = true;
		arm_thread_state64_t st; mach_msg_type_number_t c = ARM_THREAD_STATE64_COUNT; uintptr_t pcs[40]; int n = 0;
		if (thread_suspend(mainThread)) continue;
		if (!thread_get_state(mainThread, ARM_THREAD_STATE64, (thread_state_t)&st, &c)) { pcs[n++] = arm_thread_state64_get_pc(st); pcs[n++] = arm_thread_state64_get_lr(st) & 0x7fffffffffull; uintptr_t fp = arm_thread_state64_get_fp(st), pair[2]; vm_size_t got;
			while (n < 40 && fp && !vm_read_overwrite(mach_task_self(), fp, 16, (vm_address_t)pair, &got) && pair[1]) { pcs[n++] = pair[1] & 0x7fffffffffull; if (pair[0] <= fp) break; fp = pair[0]; } }
		thread_resume(mainThread);
		NSMutableString *s = [NSMutableString string]; for (int i = 0; i < n; i++) { Dl_info d; if (dladdr((void *)pcs[i], &d) && d.dli_fname) [s appendFormat:@"%s%s+%ld", i ? " < " : "", d.dli_sname ?: strrchr(d.dli_fname, '/') + 1, (long)(pcs[i] - (uintptr_t)(d.dli_sname ? d.dli_saddr : d.dli_fbase))]; }
		for (NSUInteger i = 0; i < s.length; i += 900) os_log(OS_LOG_DEFAULT, "lab: STALL %.0f ms %{public}@", late, [s substringWithRange:NSMakeRange(i, MIN(900, s.length - i))]); }
	return NULL;
}
static void command(NSArray<NSString *> *w) {
	NSString *c = w[1]; NSString *(^at)(NSUInteger) = ^NSString *(NSUInteger i) { return i < w.count ? w[i] : nil; }; const char *name = at(2).UTF8String ?: "";
	if ([c isEqual:@"fps"]) { LabFrames *f = [LabFrames new]; f->times = [NSMutableArray array]; f->until = CACurrentMediaTime() + MAX(1, at(2).doubleValue); f->link = [CADisplayLink displayLinkWithTarget:f selector:@selector(tick:)];
		f->link.preferredFrameRateRange = CAFrameRateRangeMake(80, 120, 120); [f->link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes]; return; }
	openOut();
	if ([c isEqual:@"tree"]) for (UIWindow *x in windows()) { say("WINDOW %s level %.0f%s", object_getClassName(x), x.windowLevel, x.hidden ? " HIDDEN" : ""); if (!x.hidden) layerLine(x.layer, 1, at(2) ? at(2).intValue : 60, ""); }
	else if ([c isEqual:@"set"]) say("set on %d", each(name, ^(id o) { @try { [o setValue:value(at(4)) forKeyPath:at(3)]; } @catch (id e) { say("%s", [e description].UTF8String); } }));
	else if ([c isEqual:@"get"]) say("of %d", each(name, ^(id o) { @try { say("%p %s", o, [[o valueForKeyPath:at(3)] description].UTF8String); } @catch (id e) { say("%s", [e description].UTF8String); } }));
	else if ([c isEqual:@"hide"] || [c isEqual:@"show"]) say("%d", each(name, ^(id o) { [o isKindOfClass:[UIViewController class]] ? [[o view] setHidden:[c isEqual:@"hide"]] : [o setHidden:[c isEqual:@"hide"]]; }));
	else if ([c isEqual:@"call"]) { SEL s = NSSelectorFromString(at(3)); __block int n = 0; void (^b)(id) = ^(id o) { if ([o respondsToSelector:s]) { const char *t = [[o methodSignatureForSelector:s] methodReturnType]; long r = ((long (*)(id, SEL))objc_msgSend)(o, s); n++; if (t[0] == '@') say("%p %s", o, [(__bridge id)(void *)r description].UTF8String); else say("%p %ld (%s)", o, r, t); } }; if (!each(name, b) && objc_getClass(name)) b(objc_getClass(name)); say("called on %d", n); }
	else if ([c isEqual:@"methods"]) { Class k = objc_getClass(name); for (Class s = k; s; s = class_getSuperclass(s)) say("%s (%s)", class_getName(s), class_getImageName(s) ?: ""); if (k) { methodsOf(k, at(3).UTF8String, "-"); methodsOf(object_getClass(k), at(3).UTF8String, "+"); unsigned n; Ivar *v = class_copyIvarList(k, &n); for (unsigned i = 0; i < n; i++) say("  ivar %s %s", ivar_getName(v[i]), ivar_getTypeEncoding(v[i])); free(v); } }
	else if ([c isEqual:@"classes"]) { unsigned n; Class *k = objc_copyClassList(&n); for (unsigned i = 0; i < n; i++) if (strcasestr(class_getName(k[i]), name)) say("%s < %s", class_getName(k[i]), class_getSuperclass(k[i]) ? class_getName(class_getSuperclass(k[i])) : ""); free(k); }
	else if ([c isEqual:@"trace"]) { Class k = objc_getClass(name); if (k) trace(k, NSSelectorFromString(at(3))); else say("no class %s", name); }
	else if ([c isEqual:@"stalls"]) { static dispatch_once_t once; stallMs = at(2).intValue; dispatch_once(&once, ^{ pthread_t t; pthread_create(&t, NULL, watch, NULL); }); say("stalls over %d ms", stallMs); }
	else say("what is %s?", c.UTF8String);
	if (out) fclose(out); out = NULL;
}
// --- why a program died: TMPDIR/lab-crash.txt (nothing else on this system writes a report)
#include <signal.h>
#include <sys/ucontext.h>
static char crashPath[1024];
#define BARE(p) ((uint64_t)(p) & 0x7fffffffffull)
static void sayPlace(FILE *f, uint64_t a) {
	Dl_info d = {0}; dladdr((void *)a, &d); const char *im = d.dli_fname ? strrchr(d.dli_fname, '/') : NULL; uint64_t best = 0; SEL bs = NULL; Class bc = NULL; unsigned n = 0; Class *l = objc_copyClassList(&n);
	for (unsigned i = 0; i < n; i++) for (int k = 0; k < 2; k++) { unsigned m = 0; Method *q = class_copyMethodList(k ? object_getClass(l[i]) : l[i], &m);
		for (unsigned j = 0; j < m; j++) { uint64_t p = BARE(method_getImplementation(q[j])); if (p <= a && p > best) { best = p; bs = method_getName(q[j]); bc = l[i]; } } free(q); }
	free(l); fprintf(f, "  %s+0x%llx %s", im ? im + 1 : "?", d.dli_fbase ? a - (uint64_t)d.dli_fbase : a, d.dli_sname ? d.dli_sname : ""); if (best && a - best < 0x3000) fprintf(f, "  ~[%s %s]+%llu", class_getName(bc), sel_getName(bs), a - best); fputc('\n', f); fflush(f);
}
static void onException(NSException *e) {
	FILE *f = fopen(crashPath, "a"); if (!f) return; fprintf(f, "EXCEPTION %s: %s\n", e.name.UTF8String, e.reason.UTF8String); fflush(f);
	int n = 0; for (NSNumber *a in e.callStackReturnAddresses) if (n++ < 24) sayPlace(f, BARE(a.unsignedLongLongValue)); fclose(f);
}
static void onSignal(int sig, siginfo_t *i, void *c) {
	signal(sig, SIG_DFL); FILE *f = fopen(crashPath, "a"); if (f) { _STRUCT_ARM_THREAD_STATE64 *s = &((ucontext_t *)c)->uc_mcontext->__ss; uint64_t *r = (uint64_t *)s, fp = r[29], pc = BARE(r[32]);
		fprintf(f, "SIGNAL %d code %d at 0x%llx pc 0x%llx x0 0x%llx x8 0x%llx\n", sig, i->si_code, (uint64_t)i->si_addr, pc, r[0], r[8]); fflush(f); sayPlace(f, pc); sayPlace(f, BARE(r[30]));
		for (int n = 0; n < 26 && fp > 0x100000000ull && !(fp & 7); n++) { uint64_t two[2]; vm_size_t g = 16; if (vm_read_overwrite(mach_task_self(), fp, 16, (vm_address_t)two, &g)) break; if (!two[1]) break; sayPlace(f, BARE(two[1])); fp = two[0]; } fclose(f); }
	raise(sig);
}
static void watchDeath(void) {
	snprintf(crashPath, sizeof crashPath, "%s/lab-crash.txt", NSTemporaryDirectory().UTF8String); NSSetUncaughtExceptionHandler(onException);
	struct sigaction a = {0}; a.sa_sigaction = onSignal; a.sa_flags = SA_SIGINFO | SA_ONSTACK; stack_t alt = {.ss_sp = malloc(1 << 18), .ss_size = 1 << 18}; sigaltstack(&alt, NULL); int g[] = {SIGABRT, SIGTRAP, SIGSEGV, SIGBUS, SIGILL}; for (int k = 0; k < 5; k++) sigaction(g[k], &a, NULL);
}
__attribute__((constructor)) static void go(void) {
	if (strcmp(getprogname(), "SpringBoard")) watchDeath();
	mainThread = mach_thread_self(); int t;
	notify_register_dispatch("com.sapphire.lab", &t, dispatch_get_main_queue(), ^(int x) {
		NSString *s = [NSString stringWithContentsOfFile:@"/var/mobile/tmp/lab.cmd" encoding:NSUTF8StringEncoding error:nil];
		NSMutableArray *w = [[[s stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet] componentsSeparatedByString:@" "] mutableCopy];
		if (w.count < 2 || !([w[0] isEqual:@"all"] || !strcmp([w[0] UTF8String], getprogname()))) return;
		@try { command(w); } @catch (id e) { os_log(OS_LOG_DEFAULT, "lab: %{public}@", e); if (out) { fprintf(out, "%s\n", [e description].UTF8String); fclose(out); out = NULL; } } });
}
