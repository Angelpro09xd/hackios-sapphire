// uprof SECONDS PROGRAM [N]: where a program's own code was at each interrupt, all its threads (kern.kprof with the user's pc and lr)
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
struct prog { char name[64]; int pid; int only; task_t task; struct img img[128]; int n; } P[6];
static double now(void) { static mach_timebase_info_data_t t; if (!t.denom) mach_timebase_info(&t); return mach_absolute_time() * (double)t.numer / t.denom / 1e6; }
static int pidOf(const char *n) { if (atoi(n) > 0) return atoi(n); static int a[4096]; int c = proc_listallpids(a, sizeof a); for (int i = 0; i < c; i++) { char b[256] = ""; proc_name(a[i], b, sizeof b); if (!strcmp(b, n)) return a[i]; } return 0; }
static void images(struct prog *p) {
	struct task_dyld_info d; mach_msg_type_number_t c = TASK_DYLD_INFO_COUNT; if (task_info(p->task, TASK_DYLD_INFO, (task_info_t)&d, &c)) return;
	uint64_t h[4]; mach_vm_size_t g; if (mach_vm_read_overwrite(p->task, d.all_image_info_addr, 32, (mach_vm_address_t)h, &g)) return;
	uint32_t n = h[0] >> 32; uint64_t arr = STRIP(h[1]);
	for (uint32_t i = 0; i < n && p->n < 128; i++) { uint64_t e[3]; char path[512] = "";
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
struct klook { int32_t pid; uint32_t cpu; uint64_t at[11]; };
int main(int c, char **v) { @autoreleasepool { struct prog *p = &P[0]; strlcpy(p->name, v[2], 64); p->pid = pidOf(v[2]); kern_return_t k = task_for_pid(mach_task_self(), p->pid, &p->task); if (k) { printf("%s pid %d: %d\n", v[2], p->pid, k); return 1; }
	int on = 1; size_t z = 96 * 16384; struct klook *l = malloc(z); if (sysctlbyname("kern.kprof", 0, 0, &on, 4)) { perror("kern.kprof"); return 1; } usleep(atof(v[1]) * 1e6); on = 0; sysctlbyname("kern.kprof", l, &z, &on, 4); int n = z / 96;
	images(p); methods(); NSMutableDictionary *leaf = [NSMutableDictionary new], *lib = [NSMutableDictionary new], *pair = [NSMutableDictionary new]; int all = 0, mine = 0, kern = 0;
	for (int i = 0; i < n; i++) { if (l[i].pid) all++; if (l[i].pid != p->pid) continue; mine++; if (!l[i].at[0] || l[i].at[0] >> 60) { kern++; continue; }
		NSString *a = nameOf(p, STRIP(l[i].at[0])), *b = nameOf(p, STRIP(l[i].at[1])); Dl_info d; NSRange r = [a rangeOfString:@"+0x"]; NSString *im = r.length ? [a substringToIndex:r.location] : dladdr((void *)STRIP(l[i].at[0]), &d) && d.dli_fname ? @(strrchr(d.dli_fname, 47) ? strrchr(d.dli_fname, 47) + 1 : d.dli_fname) : @"?";
		lib[im] = @([lib[im] intValue] + 1); leaf[a] = @([leaf[a] intValue] + 1); NSString *q = [NSString stringWithFormat:@"%@ < %@", a, b]; pair[q] = @([pair[q] intValue] + 1); }
	printf("%d looks, %d of %s, %d in the kernel; over %u ms\n", all, mine, v[2], kern, n ? (l[n - 1].cpu >> 4) - (l[0].cpu >> 4) : 0); int top = c > 3 ? atoi(v[3]) : 30;
	for (NSDictionary *w in @[ lib, leaf, pair ]) { puts("--"); int j = 0; for (NSString *s in [w keysSortedByValueUsingComparator:^(id x, id y) { return [y compare:x]; }]) { if (j++ >= (w == lib ? 14 : top)) break; printf("%d %s\n", [w[s] intValue], s.UTF8String); } } } return 0; }
