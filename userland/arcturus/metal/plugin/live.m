/*
 * What a program that draws can be told while it runs: /private/var/tmp/arcturus.live, words "key=value" (or "key") apart
 * by spaces or lines, looked at twice a second by every process that has this plug-in. "for=NAME,NAME" first: only those.
 *   draws=1        every draw of a sysmem pass timed by itself (as metal_fps=draws)
 *   gmem_draws=N   passes of fewer than N draws in sysmem (100000: all of them, so that draws=1 can time them)
 *   gmem=0         every pass in sysmem, so that draws=1 can time all of its draws
 *   passes=N       one command buffer in N listed pass by pass
 *   heavy_ms=N     the draws of a pass over N ms are listed
 *   skip=WORD      draws whose trace line (program, constants, target, textures) holds WORD are not made ('_' a space)
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"
#include <sys/stat.h>

#define HM_LIVE "/private/var/tmp/arcturus.live"

static struct {
	pthread_mutex_t lock;
	double looked;
	struct timespec changed;
	int64_t size;
	char words[1024];
	unsigned generation;
} live = { .lock = PTHREAD_MUTEX_INITIALIZER, .looked = -1 };

static void
look(void)
{
	const double now = hm_now();
	struct stat st;

	if (live.looked >= 0 && now - live.looked < 0.5) return;
	live.looked = now;
	if (stat(HM_LIVE, &st) != 0) {
		if (live.words[0] != 0) live.words[0] = 0, live.size = 0, live.generation++;
		return;
	}
	if (st.st_size == live.size && st.st_mtimespec.tv_sec == live.changed.tv_sec && st.st_mtimespec.tv_nsec == live.changed.tv_nsec) return;
	live.size = st.st_size;
	live.changed = st.st_mtimespec;
	live.words[0] = 0;
	live.generation++;
	FILE *f = fopen(HM_LIVE, "r");
	if (f == NULL) return;
	size_t n = fread(live.words, 1, sizeof(live.words) - 1, f);
	fclose(f);
	live.words[n] = 0;
	for (char *c = live.words; *c != 0; c++) if (*c == '\n' || *c == '\t' || *c == '\r') *c = ' ';
	const char *who = strstr(live.words, "for=");
	if (who != NULL && !hm_listed(who + 4, getprogname())) live.words[0] = 0;
	hm_print("live: %s\n", live.words[0] != 0 ? live.words : "(nothing for this program)");
}

/* the value of KEY into OUT; NO when it is not there */
BOOL
hm_live_value(const char *key, char *out, size_t cap)
{
	const size_t length = strlen(key);
	BOOL found = NO;

	pthread_mutex_lock(&live.lock);
	look();
	for (const char *at = live.words; !found && (at = strstr(at, key)) != NULL; at += length) {
		if ((at == live.words || at[-1] == ' ') && at[length] == '=') {
			const char *v = at + length + 1;
			size_t n = strcspn(v, " ");
			if (n >= cap) n = cap - 1;
			memcpy(out, v, n);
			out[n] = 0;
			found = YES;
		}
	}
	pthread_mutex_unlock(&live.lock);
	return found;
}

int
hm_live_int(const char *key, int elsewise)
{
	char v[32];

	return hm_live_value(key, v, sizeof(v)) ? atoi(v) : elsewise;
}

/* one more each time the file says something else */
unsigned
hm_live_generation(void)
{
	pthread_mutex_lock(&live.lock);
	look();
	const unsigned g = live.generation;
	pthread_mutex_unlock(&live.lock);
	return g;
}
