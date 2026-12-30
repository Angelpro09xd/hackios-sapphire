/* One register of one of the phone's power chips, read or written, for sapphire_camera.c (its supplies are switched by their GPIOs). */
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include "kernel.h"
#include "mmio.h"
#include "spmi.h"

int sapphire_cam_spmi(unsigned sid, unsigned addr, uint8_t *value, bool write);

int
sapphire_cam_spmi(unsigned sid, unsigned addr, uint8_t *value, bool write)
{
	static struct darwin_spmi arb;
	static bool mapped;
	static struct { uint16_t id; vm_offset_t out; } outs[4];        /* (each mapped once) */
	const uint16_t id = (uint16_t)(sid << 8 | addr >> 8);
	const char *problem = "not ours";
	bool ours = false;
	vm_offset_t out = 0;
	int channel;

	if (!mapped && !(mapped = darwin_spmi_map(&arb))) {
		return EIO;
	}
	if ((channel = darwin_spmi_find(&arb, id, &ours)) < 0) {
		return ENODEV;
	}
	if (write) {
		if (!ours) {
			return EPERM;
		}
		for (unsigned i = 0; i < 4 && out == 0; i++) {
			if (outs[i].id == id && outs[i].out != 0) {
				out = outs[i].out;
			} else if (outs[i].out == 0) {
				outs[i].id = id;
				out = outs[i].out = darwin_spmi_map_write(&arb, (uint32_t)channel);
				break;
			}
		}
		if (out == 0) {
			return EIO;
		}
	}
	darwin_spmi_lock();
	problem = write ? darwin_spmi_write(out, (uint8_t)addr, *value) :
	    darwin_spmi_read(darwin_spmi_observer(&arb, (uint32_t)channel), (uint8_t)addr, value, 1);
	darwin_spmi_unlock();
	return problem == NULL ? 0 : EIO;
}

/* kern.power_reg: a register of the power chips read, by its number sid << 16 | address (root): written, then read back as its value */
static int
sysctl_power_reg SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	static int value = -1;
	int v = value, error = sysctl_handle_int(oidp, &v, 0, req);
	uint8_t b = 0;

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	error = sapphire_cam_spmi((unsigned)v >> 16, (unsigned)v & 0xffff, &b, false);
	value = error == 0 ? b : -1;
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, power_reg, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_power_reg, "I", "");

/* kern.rail_level: the CX (or, + 0x10000, the MX) rail asked for at a level, as the GPU's clock did (root) */
extern int topaz_rpm_vote(uint32_t set, uint32_t type, uint32_t id, uint32_t key, uint32_t value);

static int
sysctl_rail_level SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int v = 0, error = sysctl_handle_int(oidp, &v, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	return topaz_rpm_vote(0, (v & 0x10000) ? 0x786d7772 : 0x78637772, 0, 0x6c766c76, (uint32_t)v & 0xffff) == 0 ? 0 : EIO;
}
SYSCTL_PROC(_kern, OID_AUTO, rail_level, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_rail_level, "I", "");
