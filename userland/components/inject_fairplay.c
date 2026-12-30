/*
 * libdarwin-fairplay: inside fairplayd.H2, which finds no SEP and no driver of its own here and leaves at once. Whoever
 * had asked it something then waited for an answer for ever: Freeform and Podcasts with their main thread, white. This
 * takes its services and answers every request with an error, which is the truth: there is no FairPlay on this machine.
 */
#include <mach/mach.h>
#include <mach/ndr.h>
#include <mach/mig_errors.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
kern_return_t bootstrap_check_in(mach_port_t, const char *, mach_port_t *);
extern mach_port_t bootstrap_port;

static void
answer(mach_port_t set)
{
	static union { mach_msg_header_t h; char room[65536]; } in;
	unsigned seen = 0;
	int log = open("/dev/console", O_WRONLY);

	for (;;) {
		mig_reply_error_t out;

		in.h.msgh_size = sizeof(in);
		in.h.msgh_local_port = set;
		kern_return_t r = mach_msg(&in.h, MACH_RCV_MSG | MACH_RCV_LARGE, 0, sizeof(in), set, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		if (r != KERN_SUCCESS) {
			if (r == MACH_RCV_TOO_LARGE) {          /* (not one of its routines': taken off the queue) */
				in.h.msgh_size = sizeof(in);
				(void)mach_msg(&in.h, MACH_RCV_MSG, 0, sizeof(in), set, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
			}
			continue;
		}
		if (seen++ < 40) {
			dprintf(log, "fairplay: request %d, %u bytes: answered with an error\n", in.h.msgh_id, in.h.msgh_size);
		}
		/* (a connection of XPC's, not a routine: let go whole, and who made it is told that it was cut) */
		if (in.h.msgh_remote_port == MACH_PORT_NULL || in.h.msgh_id == 0x10000000 || in.h.msgh_id == 0x77303074) {
			mach_msg_destroy(&in.h);
			continue;
		}
		memset(&out, 0, sizeof(out));
		out.Head.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(in.h.msgh_bits), 0);
		out.Head.msgh_size = sizeof(out);
		out.Head.msgh_remote_port = in.h.msgh_remote_port;
		out.Head.msgh_id = in.h.msgh_id + 100;
		out.NDR = NDR_record;
		out.RetCode = KERN_FAILURE;
		in.h.msgh_remote_port = MACH_PORT_NULL;         /* (the reply's right goes with the reply; the rest is let go) */
		mach_msg_destroy(&in.h);
		if (mach_msg(&out.Head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(out), 0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) != KERN_SUCCESS) {
			mach_msg_destroy(&out.Head);
		}
	}
}

__attribute__((constructor)) static void
start(void)
{
	static const char *const names[] = { "com.apple.fairplayd", "com.apple.fairplayd.versioned", "com.apple.fairplayd.xpc" };
	mach_port_t set = MACH_PORT_NULL, port;
	unsigned got = 0;

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set) != KERN_SUCCESS) {
		return;
	}
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (bootstrap_check_in(bootstrap_port, names[i], &port) == KERN_SUCCESS && mach_port_move_member(mach_task_self(), port, set) == KERN_SUCCESS) {
			got++;
		}
	}
	if (got != 0) {
		answer(set);            /* (never returns: the daemon's own main() is not reached) */
	}
}
