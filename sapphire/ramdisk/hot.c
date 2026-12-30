/* hot: the little commands a shell on iOS lacks, one program under many names (hot ls ..., or a link named ls) */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/mount.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
extern int proc_kmsgbuf(void *, uint32_t);

static int bad(const char *what) { fprintf(stderr, "hot: %s: %s\n", what, strerror(errno)); return 1; }

static int
ls(const char *path, int all)
{
	struct stat st;
	struct dirent *e;
	DIR *d;
	if (lstat(path, &st) != 0) return bad(path);
	d = S_ISDIR(st.st_mode) ? opendir(path) : NULL;
	if (S_ISDIR(st.st_mode) && d == NULL) return bad(path);
	do {
		char full[2048], to[1024] = "", when[32], kind;
		const char *name = path;
		ssize_t n;
		if (d != NULL) {
			if ((e = readdir(d)) == NULL) break;
			if (!all && e->d_name[0] == '.') continue;
			name = e->d_name;
			snprintf(full, sizeof(full), "%s/%s", path, name);
		} else strlcpy(full, path, sizeof(full));
		if (lstat(full, &st) != 0) { bad(full); continue; }
		kind = S_ISDIR(st.st_mode) ? 'd' : S_ISLNK(st.st_mode) ? 'l' : S_ISCHR(st.st_mode) ? 'c' : S_ISBLK(st.st_mode) ? 'b' : S_ISSOCK(st.st_mode) ? 's' : '-';
		if (kind == 'l' && (n = readlink(full, to + 4, sizeof(to) - 5)) > 0) { memcpy(to, " -> ", 4); to[4 + n] = 0; }
		strftime(when, sizeof(when), "%Y-%m-%d %H:%M", localtime(&st.st_mtime));
		printf("%c%04o %5u %5u %11lld %s %s%s\n", kind, st.st_mode & 07777, st.st_uid, st.st_gid, (long long)st.st_size, when, name, to);
	} while (d != NULL);
	if (d != NULL) closedir(d);
	return 0;
}

static int
cp(const char *from, const char *to)
{
	static char buf[1 << 17];
	char temp[2048], into[2048];
	struct stat st, td;
	ssize_t n;
	int in, out;
	if ((in = open(from, O_RDONLY)) < 0 || fstat(in, &st) != 0) return bad(from);
	if (stat(to, &td) == 0 && S_ISDIR(td.st_mode)) {
		const char *base = strrchr(from, '/');
		snprintf(into, sizeof(into), "%s/%s", to, base ? base + 1 : from); to = into;
	}
	/* beside it and then renamed: a signed file in use must not be written over */
	snprintf(temp, sizeof(temp), "%s.hot-new", to);
	if ((out = open(temp, O_WRONLY | O_CREAT | O_TRUNC, 0600)) < 0) return bad(temp);
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		for (ssize_t at = 0, w; at < n; at += w) {
			if ((w = write(out, buf + at, (size_t)(n - at))) <= 0) { bad(temp); unlink(temp); return 1; }
		}
	}
	if (n < 0) { bad(from); unlink(temp); return 1; }
	fchmod(out, st.st_mode & 07777); fchown(out, st.st_uid, st.st_gid);
	close(out); close(in);
	return rename(temp, to) == 0 ? 0 : bad(to);
}

static int
rm(const char *path, int deep)
{
	struct stat st;
	if (lstat(path, &st) != 0) return bad(path);
	if (S_ISDIR(st.st_mode)) {
		DIR *d;
		struct dirent *e;
		if (!deep) { fprintf(stderr, "hot: %s: a directory (rm -r)\n", path); return 1; }
		for (int again = 1; again;) {
			again = 0;
			if ((d = opendir(path)) == NULL) return bad(path);
			while ((e = readdir(d)) != NULL) {
				char full[2048];
				if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
				snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
				if (rm(full, 1)) { closedir(d); return 1; }
				again = 1;
			}
			closedir(d);
		}
		return rmdir(path) == 0 ? 0 : bad(path);
	}
	return unlink(path) == 0 ? 0 : bad(path);
}

static int
control(const char *arg)
{
	char name[256], *eq;
	int mib[CTL_MAXNAME];
	size_t depth = CTL_MAXNAME, len = 0;
	char fmt[64] = "", *value;
	int query[CTL_MAXNAME + 2] = { 0, 4 };
	strlcpy(name, arg, sizeof(name));
	if ((eq = strchr(name, '=')) != NULL) *eq++ = 0;
	if (sysctlnametomib(name, mib, &depth) != 0) return bad(name);
	memcpy(query + 2, mib, depth * sizeof(int));
	len = sizeof(fmt);
	(void)sysctl(query, (u_int)depth + 2, fmt, &len, NULL, 0);
	const char type = fmt[4];
	if (eq != NULL) {
		int i = (int)strtoll(eq, NULL, 0);
		long long q = strtoll(eq, NULL, 0);
		int r = type == 'A' ? sysctl(mib, (u_int)depth, NULL, NULL, eq, strlen(eq)) :
		    type == 'Q' || type == 'L' ? sysctl(mib, (u_int)depth, NULL, NULL, &q, sizeof(q)) :
		    sysctl(mib, (u_int)depth, NULL, NULL, &i, sizeof(i));
		if (r != 0) return bad(name);
	}
	len = 0;
	if (sysctl(mib, (u_int)depth, NULL, &len, NULL, 0) != 0) return bad(name);
	len += 4096;
	value = calloc(1, len + 1);
	if (sysctl(mib, (u_int)depth, value, &len, NULL, 0) != 0) return bad(name);
	if (type == 'A') printf("%s: %s\n", name, value);
	else if (type == 'I' && len == 4) printf(fmt[5] == 'U' ? "%s: %u\n" : "%s: %d\n", name, *(int *)value);
	else if (len == 8) printf("%s: %lld\n", name, *(long long *)value);
	else if (len == 4) printf("%s: %d\n", name, *(int *)value);
	else { printf("%s (%s, %zu):", name, fmt + 4, len); for (size_t i = 0; i < len && i < 256; i++) printf(" %02x", (unsigned char)value[i]); printf("\n"); }
	return 0;
}

static int
killall(const char *name, int signal)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 }, hit = 0;
	size_t len = 0;
	sysctl(mib, 4, NULL, &len, NULL, 0);
	len += len / 4;
	struct kinfo_proc *p = malloc(len);
	if (sysctl(mib, 4, p, &len, NULL, 0) != 0) return bad("processes");
	for (size_t i = 0; i < len / sizeof(*p); i++) {
		if (strncmp(p[i].kp_proc.p_comm, name, MAXCOMLEN) == 0 && p[i].kp_proc.p_pid > 1) {
			printf("%s[%d] %s\n", name, p[i].kp_proc.p_pid, kill(p[i].kp_proc.p_pid, signal) == 0 ? "signalled" : strerror(errno));
			hit++;
		}
	}
	if (!hit) fprintf(stderr, "hot: no process is called %s\n", name);
	return !hit;
}

/* the time zone's link, when it is still the one the image was made with (or always, with force) */
static int
zone(const char *name, int force)
{
	const char *link = "/private/var/db/timezone/localtime";
	char to[512], now[512] = "";
	ssize_t n = readlink(link, now, sizeof(now) - 1);
	if (n > 0) now[n] = 0;
	if (n > 0 && !force && strstr(now, "/Europe/Kyiv") == NULL) { printf("hot: the time zone stays %s\n", now); return 0; }
	snprintf(to, sizeof(to), "/var/db/timezone/zoneinfo/%s", name);
	if (access(to, R_OK) != 0) return bad(to);
	unlink(link);
	if (symlink(to, link) != 0) return bad(link);
	printf("hot: the time zone: %s, was %s\n", to, now);
	return 0;
}

int
main(int argc, char **argv)
{
	const char *me = strrchr(argv[0], '/');
	int r = 0;
	me = me ? me + 1 : argv[0];
	if (!strcmp(me, "hot")) { argv++; argc--; me = argc > 0 ? argv[0] : ""; }
	const char *opt = argc > 1 && argv[1][0] == '-' ? argv[1] : "";
	const int first = *opt ? 2 : 1;
#define EACH(call) do { for (int i = first; i < argc; i++) r |= (call); return r; } while (0)
	if (!strcmp(me, "ls")) { if (argc <= first) return ls(".", *opt != 0); for (int i = first; i < argc; i++) { if (argc > first + 1) printf("%s:\n", argv[i]); r |= ls(argv[i], *opt != 0); } return r; }
	if (!strcmp(me, "cp") && argc == first + 2) return cp(argv[first], argv[first + 1]);
	if (!strcmp(me, "mv") && argc == first + 2) return rename(argv[first], argv[first + 1]) == 0 ? 0 : bad(argv[first + 1]);
	if (!strcmp(me, "ln") && argc == first + 2) { if (strchr(opt, 'f')) unlink(argv[first + 1]); return (strchr(opt, 's') ? symlink : link)(argv[first], argv[first + 1]) == 0 ? 0 : bad(argv[first + 1]); }
	if (!strcmp(me, "rm")) EACH(rm(argv[i], strchr(opt, 'r') != NULL));
	if (!strcmp(me, "mkdir")) EACH(mkdir(argv[i], 0755) == 0 || (strchr(opt, 'p') && errno == EEXIST) ? 0 : bad(argv[i]));
	if (!strcmp(me, "chmod") && argc >= 3) { for (int i = 2; i < argc; i++) r |= chmod(argv[i], (mode_t)strtol(argv[1], NULL, 8)) == 0 ? 0 : bad(argv[i]); return r; }
	if (!strcmp(me, "chown") && argc >= 4) { for (int i = 3; i < argc; i++) r |= lchown(argv[i], (uid_t)atoi(argv[1]), (gid_t)atoi(argv[2])) == 0 ? 0 : bad(argv[i]); return r; }
	if (!strcmp(me, "sysctl")) EACH(control(argv[i]));
	if (!strcmp(me, "killall")) EACH(killall(argv[i], *opt ? atoi(opt + 1) : SIGTERM));
	if (!strcmp(me, "shot")) {      /* the picture on the panel: 8 bytes of geometry, then its rows */
		static char page[16384]; uint64_t g = 0, at = ~0ull; size_t n = sizeof(g);
		if (sysctlbyname("kern.darwin.screen", &g, &n, &at, sizeof(at))) return bad("kern.darwin.screen");
		fwrite(&g, 1, sizeof(g), stdout);
		const uint64_t size = (g >> 16 & 0xffff) * (g >> 32), step = (uint64_t)getpagesize();
		for (at = 0; at * step < size; at++) { n = sizeof(page); if (sysctlbyname("kern.darwin.screen", page, &n, &at, sizeof(at))) return bad("page"); fwrite(page, 1, n, stdout); }
		return 0;
	}
	if (!strcmp(me, "sync")) { sync(); return 0; }
	if (!strcmp(me, "date")) { time_t t = time(NULL); if (argc > 1) { struct timeval tv = { atol(argv[1]), 0 }; if (settimeofday(&tv, NULL)) return bad("date"); t = tv.tv_sec; } printf("%ld %s", (long)t, ctime(&t)); return 0; }
	if (!strcmp(me, "zone") && argc == first + 1) return zone(argv[first], *opt != 0);
	if (!strcmp(me, "dmesg")) { static char buf[8 << 20]; extern int proc_kmsgbuf(void *, uint32_t); int n = proc_kmsgbuf(buf, sizeof(buf)); if (n <= 0) return bad("dmesg"); fwrite(buf, 1, (size_t)n, stdout); return 0; }
	if (!strcmp(me, "slice") && argc == 4) {
		static char buf[1 << 18];
		off_t at = strtoll(argv[2], NULL, 0), left = strtoll(argv[3], NULL, 0);
		int fd = open(argv[1], O_RDONLY);
		if (fd < 0) return bad(argv[1]);
		while (left > 0) {
			ssize_t n = pread(fd, buf, left < (off_t)sizeof(buf) ? (size_t)left : sizeof(buf), at);
			if (n <= 0) return n < 0 ? bad(argv[1]) : 0;
			fwrite(buf, 1, (size_t)n, stdout); at += n; left -= n;
		}
		return 0;
	}
	if (!strcmp(me, "head") && argc > 1) { char line[8192]; int n = *opt ? atoi(opt + 1) : 10; FILE *in = argc > first ? fopen(argv[first], "r") : stdin; if (!in) return bad(argv[first]); while (n-- > 0 && fgets(line, sizeof(line), in)) fputs(line, stdout); return 0; }
	if (!strcmp(me, "grep") && argc > first) { char line[16384]; int hit = 0; const char *what = argv[first]; for (int i = first + 1; i < argc || i == first + 1; i++) { FILE *in = i < argc ? fopen(argv[i], "r") : stdin; if (!in) { bad(argv[i]); continue; } while (fgets(line, sizeof(line), in)) if ((strchr(opt, 'i') ? strcasestr(line, what) : strstr(line, what)) != NULL) { hit = 1; fputs(line, stdout); } if (in != stdin) fclose(in); } return !hit; }
	if (!strcmp(me, "mounts")) { struct statfs *m; int n = getmntinfo(&m, MNT_NOWAIT); for (int i = 0; i < n; i++) printf("%s on %s (%s%s) %llu MB free of %llu\n", m[i].f_mntfromname, m[i].f_mntonname, m[i].f_fstypename, m[i].f_flags & MNT_RDONLY ? ", read only" : "", m[i].f_bavail * m[i].f_bsize >> 20, m[i].f_blocks * m[i].f_bsize >> 20); return 0; }
	if (!strcmp(me, "restart") && argc == 2) {
		const char *to = argv[1];
		sync(); sleep(2); sync();
		return control(!strcmp(to, "fastboot") ? "kern.darwin.restart_phone=2" : !strcmp(to, "recovery") ? "kern.darwin.restart_phone=3" :
		    !strcmp(to, "android") ? "kern.darwin.restart_phone=1" : "kern.darwin.restart_phone");
	}
	fprintf(stderr, "hot: ls [-a], cp, mv, ln [-sf], rm [-r], mkdir [-p], chmod OCTAL, chown UID GID, sysctl NAME[=VALUE], killall [-N] NAME, sync, "
	    "date [SECONDS], zone [-f] AREA/CITY, dmesg, mounts, slice FILE OFFSET LENGTH, head [-N], grep [-i] TEXT, restart fastboot|recovery|android\n");
	return 2;
}
