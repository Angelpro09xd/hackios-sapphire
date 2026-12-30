/*
 * The interface first: which cores a program's threads are for, while a finger moves something.
 *
 * XNU's Edge scheduler expects a performance controller (Apple's CLPC, not part of XNU) to say which cluster each thread
 * group prefers. Nobody said it here, so every group kept what it was born with: the boot cluster, the four big cores. An
 * application on its way to the background, a daemon indexing something and the window server all asked for the same four, and
 * what did not fit went to the small ones whoever it was, the window server's drawing threads among them. Measured on an SM6225
 * (4 + 3 cores) as the home screen's pages were swiped after five applications: 39 % of the processor time was Safari's, already
 * sent away; 60 frames a second instead of 76.
 *
 * So, from a touch until UI_FIRST_MS after the last one, the groups with nothing on the screen prefer the small cores (from
 * where threads do not spill to the big ones), and all have the big ones again afterwards. A group is the interface's when one
 * of its tasks is the application in front (its role, as RunningBoard sets it), the window server or in the list below. A
 * daemon's thread that serves a request of the interface runs in the interface's group already (vouchers, thread_group_set_bank).
 *
 *   sysctl kern.ui_first          0 off, 1 while touched, 2 always
 *   sysctl kern.ui_first_apps     the buckets sent away of an application behind (bit 1 FG, 2 IN, 3 DF, 4 UT, 5 BG)
 *   sysctl kern.ui_first_daemons  ... of everything else
 *   sysctl kern.ui_first_ms       for how long after a touch
 */
#include <kern/coalition.h>
#include <kern/kern_types.h>
#include <kern/policy_internal.h>
#include <kern/processor.h>
#include <kern/sched_clutch.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_group.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>

#if CONFIG_THREAD_GROUPS && CONFIG_SCHED_EDGE

extern char *proc_best_name(struct proc *);
extern struct thread_group *task_coalition_get_thread_group(task_t task);
extern lck_mtx_t tasks_threads_lock;

uint32_t ui_first = 1, ui_first_apps = 0x3e, ui_first_daemons = 0x3c, ui_first_ms = 2500;
uint32_t ui_first_passes, ui_first_away, ui_first_us, ui_first_touches;

#define UI_FIRST_GROUPS 512
#define UI_FIRST_LOOK   200     /* ms between looks while touched, for what the wakeups do not tell */

enum { GROUP_DAEMON, GROUP_BEHIND, GROUP_UI };
static struct ui_group {
	struct thread_group *tg;
	uint32_t kind;
} ui_groups[UI_FIRST_GROUPS];

static uint64_t ui_touched_at, ui_span;
static uint32_t ui_awake, ui_changed;
static event_t const ui_event = (event_t)&ui_touched_at;

/* those the picture, the sound or the touch waits for, whatever their role says */
static const char *const ui_names[] = {
	"backboardd", "SpringBoard", "InputUI", "launchd", "launchd.darwin", "runningboardd", "cameracaptured", "audiomxd", "mediaserverd", "bluetoothd",
};

static uint32_t
ui_kind(task_t task)
{
	int role = proc_get_effective_task_policy(task, TASK_POLICY_ROLE);
	void *proc = get_bsdtask_info(task);

	if (task == kernel_task || role == TASK_FOREGROUND_APPLICATION || role == TASK_CONTROL_APPLICATION || role == TASK_GRAPHICS_SERVER) {
		return GROUP_UI;
	}
	if (proc != NULL) {
		const char *name = proc_best_name(proc);

		for (unsigned i = 0; i < sizeof(ui_names) / sizeof(ui_names[0]); i++) {
			if (strncmp(name, ui_names[i], 32) == 0) {
				return GROUP_UI;
			}
		}
	}
	return role != TASK_UNSPECIFIED ? GROUP_BEHIND : GROUP_DAEMON;
}

/* every group there is, held, with the most important kind of its tasks */
static uint32_t
ui_collect(void)
{
	uint32_t count = 0;
	task_t task;

	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, task, task_t, tasks) {
		struct thread_group *tg = task_coalition_get_thread_group(task);
		uint32_t kind, i;

		if (tg == NULL) {
			continue;
		}
		kind = ui_kind(task);
		for (i = 0; i < count && ui_groups[i].tg != tg; i++) {
		}
		if (i == count) {
			if (count == UI_FIRST_GROUPS) {
				continue;
			}
			ui_groups[count].tg = thread_group_retain(tg);
			ui_groups[count++].kind = kind;
		} else if (kind > ui_groups[i].kind) {
			ui_groups[i].kind = kind;
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	return count;
}

static void
ui_pass(bool away, pset_id_t big, pset_id_t small)
{
	uint64_t from = mach_absolute_time(), ns;
	uint32_t count = ui_collect(), sent = 0;

	for (uint32_t i = 0; i < count; i++) {
		uint32_t mask = !away || ui_groups[i].kind == GROUP_UI ? 0 : ui_groups[i].kind == GROUP_BEHIND ? ui_first_apps : ui_first_daemons;
		pset_id_t to[TH_BUCKET_SCHED_MAX];

		for (sched_bucket_t b = 0; b < TH_BUCKET_SCHED_MAX; b++) {
			to[b] = b != TH_BUCKET_FIXPRI && ((mask >> b) & 1) ? small : big;
		}
		sent += mask != 0;
		sched_edge_tg_preferred_pset_change(ui_groups[i].tg, to,
		    SCHED_PERFCONTROL_PREFERRED_CLUSTER_MIGRATE_RUNNING | SCHED_PERFCONTROL_PREFERRED_CLUSTER_MIGRATE_RUNNABLE);
		thread_group_release(ui_groups[i].tg);
		ui_groups[i].tg = NULL;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns);
	ui_first_us = (uint32_t)(ns / 1000);
	ui_first_away = sent;
	ui_first_passes++;
}

static void
ui_thread(void *arg __unused, wait_result_t wr __unused)
{
	pset_id_t big = sched_boot_pset->pset_id, small = PSET_ID_INVALID;
	bool away = false;

	for (pset_id_t i = 0; i < sched_num_psets; i++) {
		if (pset_for_id(i)->pset_type == PSET_AMP_E) {
			small = i;
		}
	}
	if (small == PSET_ID_INVALID || small == big) {
		return;
	}
	for (;;) {
		uint64_t span;
		bool now;

		nanoseconds_to_absolutetime((uint64_t)ui_first_ms * NSEC_PER_MSEC, &span);
		os_atomic_store(&ui_changed, 0, relaxed);
		now = ui_first == 2 || (ui_first == 1 && ui_touched_at != 0 && mach_absolute_time() - ui_touched_at < span);
		if (now || away) {
			ui_pass(now, big, small);
			away = now;
		}
		os_atomic_store(&ui_awake, now, seq_cst);
		assert_wait_timeout(ui_event, THREAD_UNINT, now ? UI_FIRST_LOOK : 1000, NSEC_PER_MSEC);
		if (os_atomic_load(&ui_changed, seq_cst)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* a finger is on the screen (darwin_cpufreq_hint) */
void
ui_first_touched(void)
{
	os_atomic_store(&ui_touched_at, mach_absolute_time(), relaxed);
	ui_first_touches++;
	if (!os_atomic_load(&ui_awake, seq_cst)) {
		os_atomic_store(&ui_awake, 1, relaxed);
		os_atomic_store(&ui_changed, 1, seq_cst);
		thread_wakeup(ui_event);
	}
}

/* a task has another role: in front, or no longer (task_policy.c) */
void
ui_first_role(void)
{
	if (os_atomic_load(&ui_awake, relaxed)) {
		os_atomic_store(&ui_changed, 1, seq_cst);
		thread_wakeup(ui_event);
	}
}

/* who is what now, for sysctl kern.ui_first_who */
int
ui_first_report(char *out, size_t room)
{
	size_t at = 0;
	task_t task;

	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, task, task_t, tasks) {
		void *proc = get_bsdtask_info(task);
		struct thread_group *tg = task_coalition_get_thread_group(task);

		if (at + 64 < room) {
			at += (size_t)scnprintf(out + at, room - at, "%s %d r%d g%llu\n", proc != NULL ? proc_best_name(proc) : "?",
			    (int)ui_kind(task), proc_get_effective_task_policy(task, TASK_POLICY_ROLE), tg != NULL ? thread_group_get_id(tg) : 0);
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	return (int)at;
}

void
ui_first_start(void)
{
	thread_t thread;

	PE_parse_boot_argn("ui_first", &ui_first, sizeof(ui_first));
	if (kernel_thread_start_priority(ui_thread, NULL, BASEPRI_PREEMPT_HIGH, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
#endif
