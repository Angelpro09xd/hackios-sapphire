/* sapphire: the holes of the shared region that hold the trampolines of the instructions an ARMv8.0 core lacks */
#ifndef A64TRAMP_H
#define A64TRAMP_H

#include <mach/vm_types.h>
#include <stdint.h>

#define DARWIN_A64TRAMP_HOLES   64
#define DARWIN_A64TRAMP_SIZE    (2u << 20)      /* of a hole, at most */

struct darwin_a64tramp_hole {
	uint64_t        start, end;             /* where the processes have it */
	vm_offset_t     kva;                    /* where the kernel writes it */
	uint32_t        used;
};
extern struct darwin_a64tramp_hole darwin_a64tramp_hole[DARWIN_A64TRAMP_HOLES];
extern uint32_t _Atomic darwin_a64tramp_holes;
extern uint64_t darwin_a64tramp_first, darwin_a64tramp_last;   /* the region's code lies between them */

#endif /* A64TRAMP_H */
