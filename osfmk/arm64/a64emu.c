/*
 * The instructions of arm64e user code that a Cortex-A78/A55 (ARMv8.2) does not have, done
 * here when one of them traps (undefined instruction from EL0).
 *
 * Darwin 26 user space is arm64e only. tools/arm64/pacstrip rewrites the code sections of the dyld
 * shared cache and of the programs we ship so that pointer authentication is the identity: a
 * signature is never made and never checked (RETAB -> RET, BLRAA -> BLR, PACIA/AUTIA -> NOP,
 * PACGA -> EOR, ...). What it could not rewrite, or does not know about (code outside the sections
 * it walks, code generated at run time), arrives here, and gets the same meaning:
 *
 *   RETAA/RETAB                        return through x30
 *   BRAA/BRAB/BRAAZ/BRABZ              branch to Xn
 *   BLRAA/BLRAB/BLRAAZ/BLRABZ          call Xn
 *   PAC* / AUT* (register forms), XPACI/XPACD    nothing (the pointer stays as it is)
 *   PACGA Xd, Xn, Xm                   Xd = Xn ^ Xm (register 31 the zero register, as pacstrip's EOR)
 *   LDRAA/LDRAB                        LDR of 64 bits, with the pre-index writeback
 *   LDAPUR, LDAPURS, STLUR (RCPC2)     the access, with a barrier for the acquire or release order
 *   FJCVTZS (JSCVT)                    JavaScript's double -> int32, Z when exact
 *   SB                                 nothing (the exception return is a context synchronization)
 *
 * Anything else stays an undefined instruction (EXC_BAD_INSTRUCTION), as before. The first few
 * emulations of each kind are logged with the process and the address.
 *
 * The instruction is read as the processor fetched it (darwin_a64emu_fetch()): from a page the process may run but
 * not read too -- an execute-only page, vm_protect(VM_PROT_EXECUTE), as JavaScriptCore makes the thunk that writes
 * its JIT code where the processor has no fast JIT permissions; copyin(), whose reads are the process's own, could not
 * read its RETAB, and the process ended on SIGILL at the first JIT compilation.
 *
 * JavaScriptCore's JIT code (the region tagged VM_MEMORY_JAVASCRIPT_JIT_EXECUTABLE_ALLOCATOR) has pointer
 * authentication's instructions in every call through a signed pointer and every return, each a trap here on a
 * processor without them: on redwood fib(27) took 0.8 s under the JIT and 27 ms in the interpreter. One of them done
 * here there is made, in place, what pacstrip makes of the shared cache's (RETAA/RETAB RET, BRAA* BR, BLRAA* BLR,
 * PAC* and AUT* NOP, PACGA EOR) -- the same meaning here, where no signature is made or checked -- so that it traps
 * once (jit_patch()). Only that region, anonymous memory that JavaScriptCore alone writes, and only where the word is
 * still the one done (a compare-and-swap: the JIT may have put other code there meanwhile). A processor fetches either
 * word whole; both do the same. Boot-arg a64emu_jit=0: left as traps.
 */
/*
 * The setters of a saved state are Apple's for kernels with DTrace or of DEVELOPMENT only (mach/arm/thread_status.h);
 * the emulation sets the PC, LR and registers in every kernel, RELEASE among them (which did not build without them).
 */
#define HAS_SET_SAVED_STATE_PC          1
#define HAS_SET_SAVED_STATE_LR          1
#define HAS_SET_SAVED_STATE_REG         1
#define HAS_SET_SAVED_STATE_CPSR        1
#include <mach/mach_types.h>
#include <mach/arm/thread_status.h>
#include <kern/task.h>
#include <kern/misc_protos.h>
#include <arm64/proc_reg.h>
#include <machine/atomic.h>
#include <mach/mach_vm.h>
#include <mach/vm_region.h>
#include <vm/vm_map_xnu.h>
#include <arm/machine_routines.h>
#include <arm/caches_internal.h>
#include <pexpert/pexpert.h>

#include "a64emu.h"

enum {
	EMU_RET, EMU_BR, EMU_BLR, EMU_PAC, EMU_PACGA, EMU_LDRA, EMU_RCPC2, EMU_FJCVTZS, EMU_SB, EMU_LSE, EMU_CAS, EMU_LDAPR, EMU_FP16, EMU_SIMD, EMU_TRAMP, EMU_KINDS
};
static const char *const emu_names[EMU_KINDS] = {
	"RETAA/RETAB", "BRAA*", "BLRAA*", "PAC/AUT", "PACGA", "LDRAA/LDRAB", "LDAPUR/STLUR", "FJCVTZS", "SB", "LSE atomic", "CAS/CASP", "LDAPR", "half precision", "SIMD after v8.0", "made a trampoline"
};
static uint64_t emu_count[EMU_KINDS];
/* where they are, for sysctl kern.a64emu_places: what traps over and over is a file pacstrip has not seen */
struct a64emu_place { uint64_t pc; uint32_t instr, count; int32_t pid; uint32_t pad; };
struct a64emu_place darwin_a64emu_places[1024];
static void
emu_note(uint64_t pc, uint32_t instr)
{
	const int32_t pid = task_pid(current_task());
	const unsigned at = (unsigned)((pc >> 2) * 0x9e3779b1u ^ (unsigned)pid * 0x85ebca6bu) >> 22;

	for (unsigned i = 0; i < 8; i++) {
		struct a64emu_place *p = &darwin_a64emu_places[(at + i) & 1023];
		if (p->count != 0 && (p->pc != pc || p->pid != pid)) {
			continue;
		}
		p->pc = pc; p->instr = instr; p->pid = pid; p->count++;
		return;
	}
}

static uint64_t
xreg(arm_saved_state_t *ss, unsigned n, bool sp)
{
	if (n == 31) {
		return sp ? get_saved_state_sp(ss) : 0;
	}
	return get_saved_state_reg(ss, n);
}

static void
set_xreg(arm_saved_state_t *ss, unsigned n, uint64_t value, bool sp)
{
	if (n == 31) {
		if (sp) {
			set_saved_state_sp(ss, value);
		}
		return;
	}
	set_saved_state_reg(ss, n, value);
}

/*
 * The emulated loads and stores. An access of 4 or 8 bytes at an address that is a multiple of its size is one
 * access, as the instruction's own would be: copyin() and copyout() go a byte at a time under 16 bytes, and another
 * thread would see, or make, a value half old and half new -- a pointer or a counter of a lock-free structure torn.
 * (A load of 2 bytes reads the word they are in; a store of 2 bytes, or anything not so aligned, is a plain copy.)
 */
static int
user_load(user_addr_t address, uint64_t *value, unsigned size)
{
	uint32_t word;
	int error;

	if (size == 8 && (address & 7) == 0) {
		return copyin_atomic64(address, value);
	}
	if ((size == 4 && (address & 3) == 0) || (size == 2 && (address & 1) == 0)) {
		error = copyin_atomic32(address & ~(user_addr_t)3, &word);
		if (error == 0) {
			*value = size == 4 ? word : (word >> ((address & 2) * 8)) & 0xffff;
		}
		return error;
	}
	return copyin(address, value, size);
}

static int
user_store(user_addr_t address, uint64_t value, unsigned size)
{
	if (size == 8 && (address & 7) == 0) {
		return copyout_atomic64(value, address);
	}
	if (size == 4 && (address & 3) == 0) {
		return copyout_atomic32((uint32_t)value, address);
	}
	return copyout(&value, address, size);
}

/*
 * sapphire (ARMv8.0: Cortex-A73, A53): ARMv8.1's atomics. Each is a compare-and-swap of the user's memory in a loop,
 * the swap itself made of exclusives (machine_routines_asm.s); a page not there, or read-only for a copy, is the
 * kernel's fault in it, filled as copyin's and copyout's are.
 */
extern int _a64lse_cas8(user_addr_t addr, uint64_t *expected, uint64_t value);
extern int _a64lse_cas16(user_addr_t addr, uint64_t *expected, uint64_t value);
extern int _a64lse_cas32(user_addr_t addr, uint64_t *expected, uint64_t value);
extern int _a64lse_cas64(user_addr_t addr, uint64_t *expected, uint64_t value);
extern int _a64lse_casp64(user_addr_t addr, uint64_t expected[2], const uint64_t value[2]);

static bool
lse_user_range(uint64_t address, unsigned size)
{
	vm_map_t map = current_thread()->map;

	return (address & (size - 1)) == 0 && address >= vm_map_min(map) && address <= vm_map_max(map) - size;
}

static int
lse_cas(uint64_t address, unsigned size, uint64_t *expected, uint64_t value)
{
	switch (size) {
	case 1: return _a64lse_cas8(address, expected, value);
	case 2: return _a64lse_cas16(address, expected, value);
	case 4: return _a64lse_cas32(address, expected, value);
	default: return _a64lse_cas64(address, expected, value);
	}
}

static bool
emulate_lse(arm_saved_state_t *ss, uint32_t instr, unsigned *kind)
{
	uint64_t pc = get_saved_state_pc(ss);
	unsigned rt = instr & 31, rn = (instr >> 5) & 31, rs = (instr >> 16) & 31;
	unsigned size = 1u << (instr >> 30);
	uint64_t mask = size == 8 ? ~0ULL : (1ULL << (size * 8)) - 1;
	uint64_t address;

	if ((instr & 0x3ffffc00U) == 0x38bfc000U) {                     /* LDAPR */
		uint64_t value = 0;

		*kind = EMU_LDAPR;
		address = xreg(ss, rn, true);
		if (!lse_user_range(address, size) || user_load((user_addr_t)address, &value, size) != 0) {
			return false;
		}
		__builtin_arm_dmb(0xb);
		set_xreg(ss, rt, value & mask, false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x3fa07c00U) == 0x08a07c00U) {                     /* CAS, CASA, CASL, CASAL (B, H, W, X) */
		uint64_t expected = xreg(ss, rs, false) & mask;

		*kind = EMU_CAS;
		address = xreg(ss, rn, true);
		if (!lse_user_range(address, size) || lse_cas(address, size, &expected, xreg(ss, rt, false) & mask) != 0) {
			return false;
		}
		__builtin_arm_dmb(0xb);
		set_xreg(ss, rs, expected & mask, false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xbfa07c00U) == 0x08207c00U) {                     /* CASP: a pair of W or of X */
		bool wide = (instr >> 30) & 1;

		*kind = EMU_CAS;
		if ((rs & 1) || (rt & 1) || rs == 31 || rt == 31) {
			return false;
		}
		address = xreg(ss, rn, true);
		if (!lse_user_range(address, wide ? 16 : 8)) {
			return false;
		}
		if (wide) {
			uint64_t expected[2] = { xreg(ss, rs, false), xreg(ss, rs + 1, false) };
			uint64_t value[2] = { xreg(ss, rt, false), xreg(ss, rt + 1, false) };

			if (_a64lse_casp64(address, expected, value) != 0) {
				return false;
			}
			set_xreg(ss, rs, expected[0], false);
			set_xreg(ss, rs + 1, expected[1], false);
		} else {
			uint64_t expected = (xreg(ss, rs, false) & 0xffffffffULL) | xreg(ss, rs + 1, false) << 32;
			uint64_t value = (xreg(ss, rt, false) & 0xffffffffULL) | xreg(ss, rt + 1, false) << 32;

			if (_a64lse_cas64(address, &expected, value) != 0) {
				return false;
			}
			set_xreg(ss, rs, expected & 0xffffffffULL, false);
			set_xreg(ss, rs + 1, expected >> 32, false);
		}
		__builtin_arm_dmb(0xb);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x3f200c00U) == 0x38200000U) {                     /* LD<op>, ST<op> (Rt 31), SWP */
		unsigned opc = (instr >> 12) & 7;
		bool swap = (instr >> 15) & 1;
		uint64_t operand = xreg(ss, rs, false) & mask, old = 0, value;
		unsigned shift = 64 - size * 8;

		if (swap && opc != 0) {
			return false;
		}
		*kind = EMU_LSE;
		address = xreg(ss, rn, true);
		if (!lse_user_range(address, size) || user_load((user_addr_t)address, &old, size) != 0) {
			return false;
		}
		old &= mask;
		for (;;) {
			uint64_t was = old;
			int64_t so = (int64_t)(old << shift) >> shift, sv = (int64_t)(operand << shift) >> shift;

			if (swap) {
				value = operand;
			} else {
				switch (opc) {
				case 0: value = old + operand; break;
				case 1: value = old & ~operand; break;
				case 2: value = old ^ operand; break;
				case 3: value = old | operand; break;
				case 4: value = so > sv ? old : operand; break;
				case 5: value = so < sv ? old : operand; break;
				case 6: value = old > operand ? old : operand; break;
				default: value = old < operand ? old : operand; break;
				}
			}
			if (lse_cas(address, size, &old, value & mask) != 0) {
				return false;
			}
			old &= mask;
			if (old == was) {
				break;
			}
		}
		__builtin_arm_dmb(0xb);
		set_xreg(ss, rt, old, false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	return false;
}

/*
 * sapphire: half precision (FP16, FHM) and FCMA, DotProd, RDM, SHA-512, SHA-3 on the thread's saved registers, with the
 * processor's own single and double arithmetic. The processor's FPCR and FPSR are used meanwhile and put back; the
 * thread's own come back from its saved state.
 */
#include "a64fp16.h"
#include "a64simd.h"

static bool
emulate_fp(arm_context_t *context, uint32_t instr, unsigned *kind)
{
	arm_saved_state64_t *s64 = saved_state64(&context->ss);
	uint64_t pstate = s64->cpsr, fpcr, fpsr;
	const struct a64fp_regs fr = {
		.x = &s64->x[0], .pstate = &pstate, .v = (__uint128_t *)&context->ns.ns_64.v.q[0],
		.fpsr = &context->ns.ns_64.fpsr, .fpcr = &context->ns.ns_64.fpcr,
	};
	int done;

	_Static_assert(__builtin_offsetof(arm_saved_state64_t, lr) == 30 * sizeof(uint64_t), "x0..x30 are one array");
	disable_preemption();
	__asm__ volatile ("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(fpcr), "=r"(fpsr));
	done = a64fp16_emulate(instr, &fr) ? 1 : a64simd_emulate(instr, &fr) ? 2 : 0;
	__asm__ volatile ("msr fpcr, %0\n\tmsr fpsr, %1" : : "r"(fpcr), "r"(fpsr));
	enable_preemption();
	if (done == 0) {
		return false;
	}
	*kind = done == 1 ? EMU_FP16 : EMU_SIMD;
	s64->cpsr = (uint32_t)pstate;
	set_saved_state_pc(&context->ss, get_saved_state_pc(&context->ss) + 4);
	return true;
}

/* JavaScript's ToInt32 of a double, as FJCVTZS: the result modulo 2^32, and whether it was exact */
static uint32_t
js_int32(uint64_t bits, bool *exact)
{
	bool negative = (bits >> 63) != 0;
	int exponent = (int)((bits >> 52) & 0x7ff);
	uint64_t fraction = bits & ((1ULL << 52) - 1);
	uint64_t mantissa = fraction | (1ULL << 52), integer;
	uint32_t result;
	bool inexact, overflow;

	if (exponent == 0x7ff) {                        /* infinity, NaN */
		*exact = false;
		return 0;
	}
	if (exponent == 0) {                            /* zero, subnormal */
		*exact = fraction == 0 && !negative;    /* (-0 is not exact) */
		return 0;
	}
	int shift = exponent - 1075;
	if (shift >= 0) {                               /* |value| >= 2^52: an integer, out of range */
		result = shift < 32 ? (uint32_t)(mantissa << shift) : 0;
		*exact = false;
		return negative ? (uint32_t)-result : result;
	}
	if (-shift >= 64) {
		integer = 0;
		inexact = true;
	} else {
		integer = mantissa >> -shift;
		inexact = (mantissa & ((1ULL << -shift) - 1)) != 0;
	}
	overflow = integer > (negative ? 0x80000000ULL : 0x7fffffffULL);
	result = (uint32_t)integer;
	*exact = !inexact && !overflow && !(negative && integer == 0);
	return negative ? (uint32_t)-result : result;
}

static bool
emulate(arm_context_t *context, uint32_t instr, unsigned *kind)
{
	arm_saved_state_t *ss = &context->ss;
	uint64_t pc = get_saved_state_pc(ss);
	unsigned rd = instr & 31, rn = (instr >> 5) & 31, rm = (instr >> 16) & 31;

	if ((instr & 0xfffffbffU) == 0xd65f0bffU) {                     /* RETAA, RETAB */
		*kind = EMU_RET;
		set_saved_state_pc(ss, get_saved_state_reg(ss, 30));
		return true;
	}
	if ((instr & 0xfffff800U) == 0xd71f0800U || (instr & 0xfffff81fU) == 0xd61f081fU) {     /* BRAA/BRAB, BRAAZ/BRABZ */
		*kind = EMU_BR;
		set_saved_state_pc(ss, xreg(ss, rn, false));
		return true;
	}
	if ((instr & 0xfffff800U) == 0xd73f0800U || (instr & 0xfffff81fU) == 0xd63f081fU) {     /* BLRAA/BLRAB, BLRAAZ/BLRABZ */
		uint64_t target = xreg(ss, rn, false);

		*kind = EMU_BLR;
		set_saved_state_lr(ss, pc + 4);
		set_saved_state_pc(ss, target);
		return true;
	}
	/* (PACIZA..AUTDZB, opcode 8 to 15, only with Rn 31: with another register they are unallocated, as pacstrip has them) */
	if (((instr & 0xffffc000U) == 0xdac10000U && ((instr & (1U << 13)) == 0 || rn == 31)) ||
	    (instr & 0xfffffbe0U) == 0xdac143e0U) {                     /* PAC*, AUT*, XPACI/XPACD */
		*kind = EMU_PAC;
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xffe0fc00U) == 0x9ac03000U) {                     /* PACGA */
		*kind = EMU_PACGA;
		set_xreg(ss, rd, xreg(ss, rn, false) ^ xreg(ss, rm, false), false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xff200400U) == 0xf8200400U) {                     /* LDRAA, LDRAB */
		int64_t offset = (int64_t)((uint64_t)(((instr >> 12) & 0x1ff) | ((instr >> 13) & 0x200)) << 54) >> 51;
		uint64_t address = xreg(ss, rn, true) + (uint64_t)offset, value;

		*kind = EMU_LDRA;
		if (user_load((user_addr_t)address, &value, sizeof(value)) != 0) {
			return false;                   /* (a bad address: the undefined instruction stands) */
		}
		if (instr & (1U << 11)) {
			set_xreg(ss, rn, address, true);
		}
		set_xreg(ss, rd, value, false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x3f200c00U) == 0x19000000U) {                     /* LDAPUR*, STLUR* */
		unsigned size = 1U << (instr >> 30), opc = (instr >> 22) & 3;
		int64_t offset = (int64_t)((uint64_t)((instr >> 12) & 0x1ff) << 55) >> 55;
		uint64_t address = xreg(ss, rn, true) + (uint64_t)offset, value = 0;

		*kind = EMU_RCPC2;
		if (opc == 0) {                                         /* STLUR: release, then the store */
			value = xreg(ss, rd, false);
			__builtin_arm_dmb(0xb);                         /* DMB ISH */
			if (user_store((user_addr_t)address, value, size) != 0) {
				return false;
			}
		} else {
			if ((size == 8 && opc != 1) || (size == 4 && opc == 3)) {
				return false;                           /* (unallocated) */
			}
			if (user_load((user_addr_t)address, &value, size) != 0) {
				return false;
			}
			__builtin_arm_dmb(0x9);                         /* DMB ISHLD: acquire */
			if (opc >= 2 && size < 8) {                     /* LDAPURS*: sign-extended */
				unsigned bits = size * 8;

				value = (uint64_t)((int64_t)(value << (64 - bits)) >> (64 - bits));
				if (opc == 3) {
					value &= 0xffffffffULL;         /* (to a W register) */
				}
			}
			set_xreg(ss, rd, value, false);
		}
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xfffffc00U) == 0x1e7e0000U) {                     /* FJCVTZS Wd, Dn */
		uint64_t bits;
		bool exact;
		uint32_t result;

		*kind = EMU_FJCVTZS;
		__builtin_memcpy(&bits, &context->ns.ns_64.v.q[rn], sizeof(bits));
		result = js_int32(bits, &exact);
		set_xreg(ss, rd, result, false);
		set_saved_state_cpsr(ss, (get_saved_state_cpsr(ss) & ~0xf0000000U) | (exact ? 0x40000000U : 0));
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if (emulate_lse(ss, instr, kind)) {
		return true;
	}
	if (emulate_fp(context, instr, kind)) {
		return true;
	}
	if (instr == 0xd50330ffU) {                                     /* SB */
		*kind = EMU_SB;
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	return false;
}

/* what the current map says of the address: its protection and its region's tag; false where it maps nothing there */
static bool
region_at(uint64_t address, vm_prot_t *protection, unsigned *tag)
{
	/* (the entry itself: mach_vm_region()'s extended information counts the region's pages one by one, 0.1 ms and more of
	 * JavaScriptCore's 32 MB for each word of its code) */
	extern bool darwin_map_region_tag(vm_map_t map, vm_map_offset_t address, vm_prot_t *protection, unsigned *tag);

	return darwin_map_region_tag(current_map(), address, protection, tag);
}

/*
 * The current process's instruction at pc, as the processor fetches it: where the process may read it, as it would
 * (copyin()); else where its map lets it run what it cannot read (execute-only), from the page the tables map there.
 * 0, or -1.
 */
int
darwin_a64emu_fetch(uint64_t pc, uint32_t *instr)
{
	if (copyin((user_addr_t)pc, instr, sizeof(*instr)) == 0) {
		return 0;
	}
	vm_prot_t protection;
	unsigned tag;

	if ((pc & 3) != 0 || !region_at(pc, &protection, &tag) || !(protection & VM_PROT_EXECUTE)) {
		return -1;
	}
	const pmap_paddr_t pa = pmap_find_pa(current_map()->pmap, pc);
	if (pa == 0) {
		return -1;
	}
	*instr = (uint32_t)ml_phys_read_word((vm_offset_t)pa);
	return 0;
}

/* (VM_MEMORY_JAVASCRIPT_JIT_EXECUTABLE_ALLOCATOR: JavaScriptCore's tag of its JIT region) */
#define A64EMU_JIT_TAG          64
static uint64_t jit_patched[EMU_KINDS];
static int jit_mode = -1;               /* (boot-arg a64emu_jit, read at the first use) */

/* instr, at pc in JavaScriptCore's JIT code and just done (kind), made what pacstrip makes it, in place */
static void
jit_patch(uint64_t pc, uint32_t instr, unsigned kind)
{
	const unsigned rn = (instr >> 5) & 31;
	uint32_t to;

	switch (kind) {
	case EMU_RET:
		to = 0xd65f03c0U;                       /* RET */
		break;
	case EMU_BR:
		to = 0xd61f0000U | rn << 5;             /* BR Xn */
		break;
	case EMU_BLR:
		to = 0xd63f0000U | rn << 5;             /* BLR Xn */
		break;
	case EMU_PAC:
		to = 0xd503201fU;                       /* NOP */
		break;
	case EMU_PACGA:
		to = 0xca000000U | (instr & 0x001f03ffU);       /* EOR Xd, Xn, Xm */
		break;
	default:
		return;                                 /* (LDRAA's offset, FJCVTZS, RCPC2, SB: no one word does them) */
	}
	if (jit_mode < 0) {
		int mode = 1;

		(void)PE_parse_boot_argn("a64emu_jit", &mode, sizeof(mode));
		jit_mode = mode != 0;
	}
	vm_prot_t protection;
	unsigned tag;

	/*
	 * JavaScriptCore's code; and on sapphire a file's, mapped to be run and not written -- a program or library pacstrip
	 * has not seen, as each tweak a package brings: Cylinder's Lua trapped 54 000 times for two swipes between the home
	 * screen's pages, 45 % of SpringBoard's main thread. The word is changed in the page as it lies in memory, already
	 * validated: read from the file again it has the instruction again, which traps once more.
	 */
	if (!jit_mode || !region_at(pc, &protection, &tag) || !(protection & VM_PROT_EXECUTE)) {
		return;
	}
#ifdef DARWIN_ARMV80
	if (tag != A64EMU_JIT_TAG && (protection & VM_PROT_WRITE)) {
		return;
	}
#else
	if (tag != A64EMU_JIT_TAG) {
		return;
	}
#endif
	const pmap_paddr_t pa = pmap_find_pa(current_map()->pmap, pc);
	if (pa == 0) {
		return;
	}
	uint32_t *const word = (uint32_t *)phystokv(pa);
	if (!os_atomic_cmpxchg(word, instr, to, relaxed)) {
		return;                                 /* (other code there now: the JIT's) */
	}
	CleanPoU_DcacheRegion((vm_offset_t)word, sizeof(*word));
	InvalidatePoU_IcacheRegion((vm_offset_t)word, sizeof(*word));
	const uint64_t n = os_atomic_inc_orig(&jit_patched[kind], relaxed);
	if (n < 3 || n == 1000 || n == 1000000) {
		printf("a64emu: pid %d: %s (%#x) at %#llx made %#x in place (JavaScriptCore's JIT code), %llu so far\n",
		    task_pid(current_task()), emu_names[kind], instr, (unsigned long long)pc, to, (unsigned long long)n + 1);
	}
}

/*
 * sapphire: an instruction of the shared cache that an ARMv8.0 core lacks, made a branch to a trampoline that does the
 * same (gsi_lse.h), so that it traps once. The page is the cache file's, the same in every process; read from the file
 * again (let go, then needed) it has the instruction again, which traps again and gets the same trampoline's branch.
 */
#include <arm64/a64tramp.h>
#include <kern/locks.h>
#include <arm/pmap.h>
#include "gsi_lse.h"

static LCK_GRP_DECLARE(tramp_grp, "a64tramp");
static LCK_SPIN_DECLARE(tramp_lock, &tramp_grp);
static uint64_t tramp_made, tramp_inplace, tramp_full, tramp_again;
static int tramp_mode = -1;             /* (boot-arg a64tramp, read at the first use; 0: traps only) */
#define TRAMP_KNOWN     (1u << 16)
static struct { uint64_t site, at; } *tramp_known;

static bool
tramp_region(uint64_t pc)
{
	return os_atomic_load(&darwin_a64tramp_holes, acquire) != 0 && pc >= darwin_a64tramp_first && pc < darwin_a64tramp_last;
}

/*
 * The image that checks its own code (a section __fips_hmacs: corecrypto's self-test, which a process must pass to
 * run, and the system to start): its instructions stay traps. Found once, from the cache's header, in the first
 * process that traps in the region. 0: not looked for, 1: being looked for, 2: found, 3: no cache's header (no
 * trampolines at all).
 */
static uint32_t _Atomic tramp_fips_state;
static uint64_t tramp_fips_start, tramp_fips_end;

static void
tramp_fips_find(void)
{
	const uint64_t first = darwin_a64tramp_first;
	const vm_size_t cmds_max = 64 << 10;
	uint8_t hdr[0x98], *cmds;
	uint64_t map0[2], images, nimages, slide, start = 0, end = 0;
	uint32_t mapoff, result = 3;

	if (copyin(first, hdr, sizeof(hdr)) != 0 || memcmp(hdr, "dyld_v1", 7) != 0) {
		goto out;
	}
	memcpy(&mapoff, hdr + 0x10, 4);
	memcpy(&images, hdr + 0x88, 8);
	memcpy(&nimages, hdr + 0x90, 8);
	if (copyin(first + mapoff, map0, sizeof(map0)) != 0 || nimages == 0 || nimages > 65536 || images >= map0[1]) {
		goto out;
	}
	slide = first - map0[0];
	cmds = kalloc_data(cmds_max, Z_WAITOK);
	if (cmds == NULL) {
		goto out;
	}
	result = 2;
	for (uint64_t k = 0; k < nimages && end == 0; k++) {
		uint64_t info[2];       /* (dyld_cache_image_text_info: uuid, then loadAddress, textSegmentSize and pathOffset) */
		uint32_t mh[8];
		const uint8_t *lc = cmds, *lc_end;

		if (copyin(first + images + 32 * k + 16, info, sizeof(info)) != 0 || copyin(info[0] + slide, mh, sizeof(mh)) != 0 ||
		    mh[0] != 0xfeedfacf || mh[5] > cmds_max || copyin(info[0] + slide + sizeof(mh), cmds, mh[5]) != 0) {
			continue;
		}
		lc_end = lc + mh[5];
		for (uint32_t c = 0; c < mh[4] && lc + 8 <= lc_end; c++) {
			uint32_t cmd, size, nsects;

			memcpy(&cmd, lc, 4);
			memcpy(&size, lc + 4, 4);
			if (size < 8 || lc + size > lc_end) {
				break;
			}
			if (cmd == 0x19 && size >= 72) {
				memcpy(&nsects, lc + 64, 4);
				for (uint32_t q = 0; q < nsects && 72 + 80 * (q + 1) <= size; q++) {
					if (memcmp(lc + 72 + 80 * q, "__fips_hmacs", 13) == 0) {
						start = info[0] + slide;
						end = start + (uint32_t)info[1];
					}
				}
			}
			lc += size;
		}
	}
	kfree_data(cmds, cmds_max);
	tramp_fips_start = start;
	tramp_fips_end = end;
out:
	printf("a64tramp: the image that checks its own code: 0x%llx..0x%llx%s\n", start, end,
	    result == 3 ? " (no cache's header read: no trampolines)" : "");
	os_atomic_store(&tramp_fips_state, result, release);
}

static bool
tramp_try(uint64_t pc, uint32_t instr)
{
	uint32_t holes, word, w[GSI_LSE_WORDS];
	int kind;
	pmap_paddr_t pa;

	if (tramp_mode < 0) {
		uint32_t mode = 1;

		PE_parse_boot_argn("a64tramp", &mode, sizeof(mode));
		tramp_mode = (int)mode;
	}
	if (tramp_mode == 0 || !tramp_region(pc)) {
		return false;
	}
	if (os_atomic_load(&tramp_fips_state, acquire) < 2) {
		if (os_atomic_cmpxchg(&tramp_fips_state, 0, 1, relaxed)) {
			tramp_fips_find();
		}
		if (os_atomic_load(&tramp_fips_state, acquire) < 2) {
			return false;
		}
	}
	if (tramp_fips_state == 3 || (pc >= tramp_fips_start && pc < tramp_fips_end)) {
		return false;
	}
	kind = gsi_lse_kind(instr);
	if (kind != GSI_LSE_ATOMIC && kind != GSI_LSE_RCPC && kind != GSI_LSE_RCPC2 && kind != GSI_LSE_JSCVT && kind != GSI_LSE_FP16) {
		return false;
	}
	holes = os_atomic_load(&darwin_a64tramp_holes, acquire);
	word = gsi_lse_inplace(instr);
	if (word != 0) {
		tramp_inplace++;
	} else {
		struct darwin_a64tramp_hole *hole = NULL;
		uint64_t at = 0, best = ~0ULL;
		unsigned slot = (unsigned)((pc >> 2) * 0x9e3779b1u) & (TRAMP_KNOWN - 1), n;

		lck_spin_lock(&tramp_lock);
		if (tramp_known != NULL && tramp_known[slot].site == pc) {
			at = tramp_known[slot].at;
			tramp_again++;
		} else {
			for (uint32_t h = 0; h < holes; h++) {
				struct darwin_a64tramp_hole *c = &darwin_a64tramp_hole[h];
				uint64_t far = c->start > pc ? c->end - pc : pc - c->start;

				if (far < (120ULL << 20) && far < best && c->used + sizeof(w) <= c->end - c->start) {
					best = far;
					hole = c;
				}
			}
			if (hole == NULL) {
				tramp_full++;
				lck_spin_unlock(&tramp_lock);
				return false;
			}
			at = hole->start + hole->used;
			n = gsi_lse_tramp(instr, pc, at, w);
			if (n == 0) {
				lck_spin_unlock(&tramp_lock);
				return false;
			}
			memcpy((void *)(hole->kva + hole->used), w, n * sizeof(w[0]));
			flush_dcache64(hole->kva + hole->used, n * sizeof(w[0]), FALSE);
			hole->used += n * sizeof(w[0]);
			if (tramp_known != NULL) {
				tramp_known[slot].site = pc;
				tramp_known[slot].at = at;
			}
			tramp_made++;
		}
		lck_spin_unlock(&tramp_lock);
		word = gsi_lse_b(pc, at);
		if (word == 0) {
			return false;
		}
	}
	pa = pmap_find_pa(vm_map_pmap(current_thread()->map), pc);
	if (pa == 0) {
		return false;
	}
	*(volatile uint32_t *)phystokv(pa) = word;
	flush_dcache64(phystokv(pa), sizeof(word), FALSE);
	InvalidatePoU_Icache();
	if (tramp_made == 1 || tramp_made % 20000 == 0) {
		printf("a64tramp: %llu trampolines, %llu in place, %llu again, %llu left as traps (no room)\n",
		    tramp_made, tramp_inplace, tramp_again, tramp_full);
	}
	return true;
}

bool
darwin_a64emu(arm_context_t *context)
{
	arm_saved_state_t *ss = &context->ss;
	uint64_t pc;
	uint32_t instr;
	unsigned kind = EMU_KINDS;

	if (!PSR64_IS_USER64(get_saved_state_cpsr(ss))) {
		return false;
	}
	pc = get_saved_state_pc(ss);
	if (darwin_a64emu_fetch(pc, &instr) != 0) {
		return false;
	}
	if (tramp_known == NULL && tramp_mode != 0 && os_atomic_load(&darwin_a64tramp_holes, acquire) != 0) {
		void *table = kalloc_data(TRAMP_KNOWN * sizeof(tramp_known[0]), Z_WAITOK | Z_ZERO);

		if (table != NULL && !os_atomic_cmpxchg(&tramp_known, NULL, table, relaxed)) {
			kfree_data(table, TRAMP_KNOWN * sizeof(tramp_known[0]));
		}
	}
	/* (a branch where the trap was: another thread made the trampoline meanwhile; the processor fetches it now) */
	if (tramp_region(pc) && ((instr & 0xfc000000U) == 0x14000000U || tramp_try(pc, instr))) {
		return true;
	}
	/*
	 * (nor is an LDAR what trapped: it was an LDAPR, and another thread's trap made it one, in place, meanwhile. Taken
	 * for an unknown instruction it ended SpringBoard: libate's threads all reach the same LDAPR at once)
	 */
	if (tramp_region(pc) && (instr & 0x3ffffc00U) == 0x08dffc00U) {
		return true;
	}
	if (!emulate(context, instr, &kind)) {
		return false;
	}
	jit_patch(pc, instr, kind);
	if (kind < EMU_KINDS) {
		uint64_t n = os_atomic_inc_orig(&emu_count[kind], relaxed);
		emu_note(pc, instr);

		if (n < 3 || n == 1000 || n == 1000000) {
			printf("a64emu: pid %d: %s (%#x) at %#llx, %llu so far\n", task_pid(current_task()), emu_names[kind], instr,
			    (unsigned long long)pc, (unsigned long long)n + 1);
		}
	}
	return true;
}

/* sysctl kern.a64emu_total (bsd/dev/board/adreno_a610.c): instructions emulated since the boot, by kind and in all */
uint64_t
darwin_a64emu_total(unsigned kind)
{
	uint64_t all = 0;

	for (unsigned i = 0; i < EMU_KINDS; i++) {
		all += kind == i || kind >= EMU_KINDS ? emu_count[i] : 0;
	}
	return all;
}

/*
 * Objective-C's method cache on processors without LSE2 (gsi_lse.h, gsi_lse_objc_site(), has the whole of it): a bucket's
 * {IMP, SEL} may be read with its SEL there and its IMP still 0, and objc_msgSend branches to 0. SpringBoard ended so at
 * a boot (-[LSApplicationRecord identities]), and hackios' objc_race within a second, each time. The GSI's kernel has the
 * cure as it fills the cache's pages; this one had not. Nothing traps here, so it is done as the page's hash is
 * found right (the shared cache's pages alone: vm_page_validate_cs_mapped_slow), before anybody runs it, and again if
 * it is let go and read again.
 * Boot-arg objc_pair=0: never.
 */
void darwin_objc_pair_fix(uint8_t *page, size_t size);
extern uint64_t _Atomic darwin_objc_pairs;
uint64_t _Atomic darwin_objc_pairs;
static TUNABLE(uint32_t, objc_pair_mode, "objc_pair", 1);

void
darwin_objc_pair_fix(uint8_t *page, size_t size)
{
	uint32_t *w = (uint32_t *)(void *)page;
	const unsigned n = (unsigned)(size >> 2);

	if (objc_pair_mode == 0) {
		return;
	}
	for (unsigned i = 0; i < n; i++) {
		if (__improbable(w[i] == 0xca01014au)) {
			const uint32_t cbz = gsi_lse_objc_site(w, i, n);

			if (cbz != 0) {
				w[i] = cbz;
				flush_dcache64((addr64_t)(uintptr_t)&w[i], sizeof(w[i]), FALSE);
				InvalidatePoU_Icache();
				if (os_atomic_inc(&darwin_objc_pairs, relaxed) == 1) {
					printf("a64emu: Objective-C's cache hits test their IMP (no LSE2)\n");
				}
			}
		}
	}
}
