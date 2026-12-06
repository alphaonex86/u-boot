/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * R3000-style vectors of the RLX core: UTLB refill at 0x80000000 and every
 * other exception at 0x80000080 once Status.BEV is clear. Both report and reset.
 */
#include <asm/asm.h>
#include <asm/regdef.h>
#include <asm/mipsregs.h>

	.set	noreorder

	.globl	luna_exc_vector
	.globl	luna_exc_vector_end
luna_exc_vector:
	la	k0, luna_exc_entry
	jr	k0
	 nop
luna_exc_vector_end:

LEAF(luna_exc_entry)
	mfc0	a0, CP0_CAUSE
	mfc0	a1, CP0_EPC
	mfc0	a2, CP0_BADVADDR
	nop			/* coprocessor move delay */
	move	a3, ra
	la	k0, luna_exception
	jr	k0
	 nop
	END(luna_exc_entry)
