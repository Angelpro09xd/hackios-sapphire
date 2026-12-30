// smp SECONDS EVERY_MS PROGRAM[:FIRST_N_THREADS]...: the stacks of every thread that is not merely waiting for a message, of each program, as they change.
// Lines: "T ms program thread state cpu: frame < frame ..." ; a stack seen again is only counted ("xN").
#import <Foundation/Foundation.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <dlfcn.h>
#include <sys/sysctl.h>
#import <objc/runtime.h>
int proc_listallpids(void *, int); int proc_name(int, void *, uint32_t);
kern_return_t mach_vm_read_overwrite(vm_map_t, mach_vm_address_t, mach_vm_size_t, mach_vm_address_t, mach_vm_size_t *);
kern_return_t mach_vm_region(vm_map_t, mach_vm_address_t *, mach_vm_size_t *, vm_region_flavor_t, vm_region_info_t, mach_msg_type_number_t *, mach_port_t *);
#define STRIP(a) ((a) & 0xfffffffffull)
#define DEEP 220
struct img { uint64_t base, end; char name[64]; };
struct prog { char name[64]; int pid; int only; task_t task; struct img img[64]; int n; } P[6];
static double now(void) { static mach_timebase_info_data_t t; if (!t.denom) mach_timebase_info(&t); return mach_absolute_time() * (double)t.numer / t.denom / 1e6; }
static int pidOf(const char *n) { if (atoi(n) > 0) return atoi(n); static int a[4096]; int c = proc_listallpids(a, sizeof a); for (int i = 0; i < c; i++) { char b[256] = ""; proc_name(a[i], b, sizeof b); if (!strcmp(b, n)) return a[i]; } return 0; }
static void images(struct prog *p) {
	struct task_dyld_info d; mach_msg_type_number_t c = TASK_DYLD_INFO_COUNT; if (task_info(p->task, TASK_DYLD_INFO, (task_info_t)&d, &c)) return;
	uint64_t h[4]; mach_vm_size_t g; if (mach_vm_read_overwrite(p->task, d.all_image_info_addr, 32, (mach_vm_address_t)h, &g)) return;
	uint32_t n = h[0] >> 32; uint64_t arr = STRIP(h[1]);
	for (uint32_t i = 0; i < n && p->n < 64; i++) { uint64_t e[3]; char path[512] = "";
		if (mach_vm_read_overwrite(p->task, arr + 24 * i, 24, (mach_vm_address_t)e, &g)) continue;
		for (int k = 0; k < 512; k += 64) if (mach_vm_read_overwrite(p->task, STRIP(e[1]) + k, 64, (mach_vm_address_t)path + k, &g) || memchr(path + k, 0, 64)) break;
		path[511] = 0; if (STRIP(e[0]) >= 0x180000000ull && !strstr(path, "Arcturus") && !strstr(path, "/jb/")) continue;
		struct img *m = &p->img[p->n++]; m->base = STRIP(e[0]); m->end = m->base + 0x4000000; strlcpy(m->name, strrchr(path, '/') ? strrchr(path, '/') + 1 : path, 64); }
}
struct meth { uint64_t a; SEL s; Class c; int meta; }; static struct meth *M; static int Mn;
static int byA(const void *x, const void *y) { uint64_t a = ((struct meth *)x)->a, b = ((struct meth *)y)->a; return a < b ? -1 : a > b; }
static void methods(void) { unsigned n = 0; Class *l = objc_copyClassList(&n); M = malloc(sizeof *M * 3000000);
	for (unsigned i = 0; i < n; i++) for (int k = 0; k < 2; k++) { unsigned m = 0; Method *q = class_copyMethodList(k ? object_getClass(l[i]) : l[i], &m);
		for (unsigned j = 0; j < m && Mn < 3000000; j++) M[Mn++] = (struct meth){ STRIP((uint64_t)method_getImplementation(q[j])), method_getName(q[j]), l[i], k }; free(q); }
	qsort(M, Mn, sizeof *M, byA); }
static NSString *objcOf(uint64_t a, uint64_t sym) { int lo = 0, hi = Mn; while (lo < hi) { int m = (lo + hi) / 2; if (M[m].a <= a) lo = m + 1; else hi = m; } if (!lo || a - M[lo - 1].a > 0x1000 || M[lo - 1].a < sym) return nil;
	struct meth *m = &M[lo - 1]; return [NSString stringWithFormat:@"%c[%s %s]+%llu", m->meta ? 43 : 45, class_getName(m->c), sel_getName(m->s), a - m->a]; }
static NSString *nameOf(struct prog *p, uint64_t a) {
	static NSMutableDictionary *seen; if (!seen) seen = [NSMutableDictionary new]; NSNumber *k = @(a ^ ((uint64_t)p->pid << 44)); NSString *s = seen[k]; if (s) return s;
	struct img *best = NULL; for (int i = 0; i < p->n; i++) if (a >= p->img[i].base && a < p->img[i].end && (!best || p->img[i].base > best->base)) best = &p->img[i];
	Dl_info d; if (best) s = [NSString stringWithFormat:@"%s+0x%llx", best->name, a - best->base];
	else if (!dladdr((void *)a, &d) || !d.dli_fname) s = [NSString stringWithFormat:@"0x%llx", a];
	else if ((s = objcOf(a, d.dli_sname && strcmp(d.dli_sname, "<redacted>") ? STRIP((uint64_t)d.dli_saddr) : 0))) ;
	else { const char *f = strrchr(d.dli_fname, '/'); s = d.dli_sname && strcmp(d.dli_sname, "<redacted>") ? [NSString stringWithFormat:@"%s", d.dli_sname] : [NSString stringWithFormat:@"%s+0x%llx", f ? f + 1 : d.dli_fname, a - (uint64_t)d.dli_fbase]; }
	seen[k] = s; return s; }
int main(int c, char **v) { @autoreleasepool {
	double secs = atof(v[1]), every = atof(v[2]); int n = 0;
	const char *libs[] = { "/System/Library/Frameworks/QuartzCore.framework/QuartzCore", "/System/Library/Frameworks/Metal.framework/Metal", "/System/Library/Frameworks/UIKit.framework/UIKit", "/System/Library/PrivateFrameworks/SpringBoard.framework/SpringBoard", "/System/Library/PrivateFrameworks/RenderBox.framework/RenderBox", "/System/Library/PrivateFrameworks/BackBoardServices.framework/BackBoardServices" };
	for (int i = 0; i < 6; i++) dlopen(libs[i], RTLD_LAZY | RTLD_NOLOAD) ?: dlopen(libs[i], RTLD_LAZY);
	for (int i = 3; i < c && n < 6; i++) { struct prog *p = &P[n]; strlcpy(p->name, v[i], 64); char *co = strchr(p->name, 58); if (co) { *co = 0; p->only = atoi(co + 1); } p->pid = pidOf(p->name); kern_return_t k = p->pid ? task_for_pid(mach_task_self(), p->pid, &p->task) : -1; printf("%s pid %d task %d\n", v[i], p->pid, k); if (!k) { images(p); n++; } }
	methods(); printf("%d methods\n", Mn); double t0 = now(); time_t wall = time(NULL); printf("began %ld at %.0f ms since boot\n", wall, t0);
	NSMutableDictionary *last = [NSMutableDictionary new];
	while (now() - t0 < secs * 1e3) { double t = now();
		for (int i = 0; i < n; i++) { thread_act_array_t th; mach_msg_type_number_t tn; if (task_threads(P[i].task, &th, &tn)) continue;
			for (unsigned j = 0; j < tn; j++) { if (P[i].only && j >= P[i].only) { mach_port_deallocate(mach_task_self(), th[j]); continue; } @autoreleasepool {
				thread_basic_info_data_t b; mach_msg_type_number_t bc = THREAD_BASIC_INFO_COUNT; arm_thread_state64_t s; mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;
				NSNumber *key = @(((uint64_t)i << 32) | th[j]);
				if (thread_info(th[j], THREAD_BASIC_INFO, (thread_info_t)&b, &bc) || thread_get_state(th[j], ARM_THREAD_STATE64, (thread_state_t)&s, &sc)) { mach_port_deallocate(mach_task_self(), th[j]); continue; }
				uint64_t raw[34]; memcpy(raw, &s, sizeof raw > sizeof s ? sizeof s : sizeof raw); uint64_t fp = raw[29], pc[DEEP]; int d = 0; pc[d++] = STRIP(raw[32]); pc[d++] = STRIP(raw[30]);
				while (d < DEEP && fp > 0x1000) { uint64_t f[2]; mach_vm_size_t g; if (mach_vm_read_overwrite(P[i].task, STRIP(fp), 16, (mach_vm_address_t)f, &g) || !f[1]) break; pc[d++] = STRIP(f[1]); if (STRIP(f[0]) <= STRIP(fp)) break; fp = f[0]; }
				NSMutableString *o = [NSMutableString new]; for (int q = 0; q < d; q++) [o appendFormat:@"%s%@", q ? " < " : "", nameOf(&P[i], pc[q])];
				BOOL waits = b.run_state != TH_STATE_RUNNING && ([o hasPrefix:@"mach_msg"] || [o hasPrefix:@"__workq"] || [o hasPrefix:@"semaphore_"] || [o hasPrefix:@"__psynch_cvwait"]) && d < 9;
				NSArray *was = last[key];
				if (was && [was[0] isEqual:o]) last[key] = @[o, @([was[1] intValue] + 1), was[2]];
				else { if (was && [was[1] intValue] > 1) printf("%.0f %s %x same x%d until %.0f\n", [was[2] doubleValue], P[i].name, th[j], [was[1] intValue], t - t0);
					if (!waits) printf("%.0f %s %x st%d cpu%d: %s\n", t - t0, P[i].name, th[j], b.run_state, b.cpu_usage / 10, o.UTF8String); last[key] = @[o, @1, @(t - t0)]; }
				mach_port_deallocate(mach_task_self(), th[j]); } }
			vm_deallocate(mach_task_self(), (vm_address_t)th, tn * sizeof *th); }
		double took = now() - t; if (took > 12) printf("%.0f smp round %.0f ms\n", t - t0, took); double left = every - took; if (left > 0) usleep(left * 1e3); }
	} return 0; }
