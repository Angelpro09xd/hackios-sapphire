// libdarwin-fondo: a daemon whose work at the start of the phone nobody waits for (amsengagementd: the App Store's promotions, 20 to 35 s of JavaScript at every start)
// goes to the background band until the start is over, so that it takes only the time the others leave; afterwards it is as it was
#include <dispatch/dispatch.h>
#include <sys/resource.h>
#include <time.h>
#include <string.h>
extern const char *getprogname(void);
// (the others -- Health, sharing, search, iCloud, Siri: a hundred daemons fill all the cores until the lock screen is there --: only until it is)
#define START (strcmp(getprogname(), "amsengagementd") == 0 ? 240 : 70)
__attribute__((constructor)) static void go(void) {
	long up = (long)(clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000000); if (up >= START) return;
	setpriority(PRIO_DARWIN_PROCESS, 0, PRIO_DARWIN_BG);
	dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(0, 0)); dispatch_source_set_timer(t, dispatch_time(0, (START - up) * 1000000000ll), DISPATCH_TIME_FOREVER, 1000000000);
	dispatch_source_set_event_handler(t, ^{ setpriority(PRIO_DARWIN_PROCESS, 0, 0); dispatch_source_cancel(t); }); dispatch_resume(t); }
