// hilcpu PID STEPS...: processor time of a program's threads while rwtouch runs the steps; user+system ms, name, priority
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <spawn.h>
#include <sys/wait.h>
extern int proc_pidinfo(int, int, uint64_t, void *, int); extern char **environ;
struct ti { uint64_t u, s; int32_t x[8]; char name[64]; };
#include <sys/sysctl.h>
static struct { uint64_t t, s; } R[2048];
static uint64_t last(void) { size_t n = sizeof R; uint64_t m = 0; if (sysctlbyname("kern.darwin.pace", R, &n, 0, 0)) return 0; for (int i = 0; i < 2048; i++) if (R[i].t > m) m = R[i].t; return m; }
int main(int c, char **v) { int on = 1; sysctlbyname("kern.darwin.pace", 0, 0, &on, 4); uint64_t from = 0; int p = atoi(v[1]); static uint64_t h[512], g[512]; static struct ti a[512], b; int n = proc_pidinfo(p, 6, 0, h, sizeof h) / 8; for (int i = 0; i < n; i++) proc_pidinfo(p, 5, h[i], &a[i], sizeof b);
	v[1] = "rwtouch"; pid_t k; if (posix_spawn(&k, "/darwin/bin/rwtouch", 0, 0, v + 1, environ)) return 1; int s; waitpid(k, &s, 0);
	int m = proc_pidinfo(p, 6, 0, g, sizeof g) / 8; for (int i = 0; i < m; i++) { memset(&b, 0, sizeof b); if (proc_pidinfo(p, 5, g[i], &b, sizeof b) <= 0) continue; uint64_t u = b.u, y = b.s; for (int j = 0; j < n; j++) if (h[j] == g[i]) { u -= a[j].u; y -= a[j].s; } if (u + y > 8000000) printf("%6.0f + %4.0f ms  pri %d  %s\n", u / 1e6, y / 1e6, b.x[5], b.name); } on = 0; sysctlbyname("kern.darwin.pace", 0, 0, &on, 4); last(); int f = 0; for (int i = 0; i < 2048; i++) f += R[i].t > from; printf("%d frames\n", f); }
