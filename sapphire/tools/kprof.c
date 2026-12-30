// kprof SECS: where the kernel was at each interrupt in that time: "pid cpu pc callers..."
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/sysctl.h>
struct look { int32_t pid; uint32_t cpu; uint64_t at[11]; };
int main(int c, char **v) { int on = c > 2 ? atoi(v[2]) : 1; size_t n = 96 * 16384; struct look *l = malloc(n); if (atof(v[1]) > 0 && sysctlbyname("kern.kprof", 0, 0, &on, 4)) { perror("kern.kprof"); return 1; } usleep(atof(v[1]) * 1e6); on = 0; if (sysctlbyname("kern.kprof", l, &n, &on, 4)) { perror("read"); return 1; }
 for (size_t i = 0; i < n / 96; i++) { printf("%d %u.%u", l[i].pid, l[i].cpu >> 4, l[i].cpu & 15); for (int k = 0; k < 11 && l[i].at[k]; k++) printf(" %llx", (unsigned long long)l[i].at[k]); puts(""); } return 0; }
