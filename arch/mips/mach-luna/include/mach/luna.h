/* SPDX-License-Identifier: GPL-2.0+ */
/* Realtek Luna (RTL960x) SoC facts shared by start.S and C. */
#ifndef __MACH_LUNA_H
#define __MACH_LUNA_H

#define LUNA_KSEG1(pa)		(0xa0000000 | (pa))

#define LUNA_WDT_CNT		0x18003260	/* bit 31: kick */
#define LUNA_WDT_CTRL		0x18003268
#define LUNA_WDT_KICK		0x80000000
/* Stock's own "en_wdt" word: enable, scale 3, phase-1 31: 42 s at LX 200 MHz */
#define LUNA_WDT_MAX_WORD	0xe7c00000
/* Enable, scale 0, phase-1 1, full-chip reset: the kernel's restart word */
#define LUNA_WDT_RESET_WORD	0x80400000

#define LUNA_BOOTREC_MAGIC	0x4c425231	/* "LBR1" */
/* Beside the record, kept out of its reset: the preloader's clock words (a0 at entry -> 4 x u16 MHz: CPU, DRAM, LX, 4th) */
#define LUNA_BOOTREC_CLK	0x40
#define LUNA_CLK_MAGIC		0x434c4b31	/* "CLK1" */
/* Enable, scale 0, phase-1 8 ticks: a 1.3 s reset, the diagnosis' watchdog test */
#define LUNA_WDT_TEST_WORD	0x81c00000

#ifndef __ASSEMBLY__
#include <linux/types.h>

enum luna_stage {
	LUNA_STAGE_NONE,
	LUNA_STAGE_BOARD_F,	/* first C, before relocation */
	LUNA_STAGE_BOARD_R,	/* relocated */
	LUNA_STAGE_SELFTEST,
	LUNA_STAGE_CONSOLE,	/* autoboot / prompt */
	LUNA_STAGE_KERNEL,	/* handed to the OS */
	LUNA_STAGE_EXCEPTION,
	LUNA_STAGE_WDT_TEST,	/* waiting for the watchdog to reset the chip */
	LUNA_STAGE_COUNT
};

/* Self-test result bits */
#define LUNA_FAIL_DRAM		BIT(0)
#define LUNA_FAIL_FLASH_ID	BIT(1)
#define LUNA_FAIL_KERNEL0	BIT(2)
#define LUNA_FAIL_KERNEL1	BIT(3)
#define LUNA_FAIL_TIMER		BIT(4)
#define LUNA_FAIL_FLASH_READ	BIT(5)
#define LUNA_FAIL_CLOCK		BIT(6)
#define LUNA_FAIL_WDT		BIT(7)

struct luna_bootrec {
	u32 magic;
	u32 boots;		/* boots seen since the record was created */
	u32 stage;		/* enum luna_stage reached by this boot */
	u32 progress;		/* last show_boot_progress() id */
	u32 failures;		/* LUNA_FAIL_* of this boot */
	u32 bad_addr;		/* first failing DRAM address, physical */
	u32 exc_cause, exc_epc, exc_badvaddr, exc_ra;
	u32 crc;		/* crc32 over every field above */
	u32 check;		/* LUNA_DIAG_MARK | the diagnosis' check running (a VM halts on its write) */
};

#define LUNA_DIAG_MARK		0x4c440000	/* "LD" */

#define CCTL_D_WBINV	0x200
#define CCTL_ALL	0x202	/* D write-back-invalidate and I invalidate */

/* Whole-cache operation through CP0 $20: armed by a zero write, then the operation, as the stock firmware does */
#define cctl(op)						\
	__asm__ __volatile__(					\
		"	.set	push		\n"		\
		"	.set	noreorder	\n"		\
		"	mtc0	$0, $20		\n"		\
		"	li	$8, %0		\n"		\
		"	mtc0	$8, $20		\n"		\
		"	.set	pop		\n"		\
		: : "i" (op) : "$8", "memory")

static inline void __noreturn luna_reset_chip(void)
{
	*(volatile u32 *)LUNA_KSEG1(LUNA_WDT_CTRL) = LUNA_WDT_RESET_WORD;
	for (;;)
		;
}

void luna_stage(enum luna_stage stage);
void luna_note_exception(u32 cause, u32 epc, u32 badvaddr, u32 ra);
#endif

#endif
