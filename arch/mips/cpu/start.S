/* SPDX-License-Identifier: GPL-2.0+ */
/*
 *  Startup Code for MIPS32 CPU-core
 *
 *  Copyright (c) 2003	Wolfgang Denk <wd@denx.de>
 */

#include <asm-offsets.h>
#include <config.h>
#include <asm/asm.h>
#include <asm/regdef.h>
#include <asm/mipsregs.h>
#include <system-constants.h>
#ifdef CONFIG_ARCH_LUNA
#include <mach/luna.h>
#ifdef CONFIG_XPL_BUILD
#include <mach/luna_spl.h>
/* The SPL's stack and global data sit in the on-chip SRAM, under its record */
#undef SYS_INIT_SP_ADDR
#define SYS_INIT_SP_ADDR	LUNA_SPL_REC
#endif
#endif

#ifdef CONFIG_32BIT
# define STATUS_SET	0
#endif

#ifdef CONFIG_64BIT
# define STATUS_SET	ST0_KX
#endif

	.set noreorder

	.macro init_wr sel
	MTC0	zero, CP0_WATCHLO,\sel
	mtc0	t1, CP0_WATCHHI,\sel
	mfc0	t0, CP0_WATCHHI,\sel
	bgez	t0, wr_done
	 nop
	.endm

	.macro uhi_mips_exception
	move	k0, t9		# preserve t9 in k0
	move	k1, a0		# preserve a0 in k1
	li	t9, 15		# UHI exception operation
	li	a0, 0		# Use hard register context
	sdbbp	1		# Invoke UHI operation
	.endm

	.macro setup_stack_gd
	li	t0, -16
	PTR_LI	t1, SYS_INIT_SP_ADDR
	and	sp, t1, t0		# force 16 byte alignment
	PTR_SUBU \
		sp, sp, GD_SIZE		# reserve space for gd
	and	sp, sp, t0		# force 16 byte alignment
	move	k0, sp			# save gd pointer
#if CONFIG_IS_ENABLED(SYS_MALLOC_F) && \
    !CONFIG_IS_ENABLED(INIT_STACK_WITHOUT_MALLOC_F)
	li	t2, CONFIG_VAL(SYS_MALLOC_F_LEN)
	PTR_SUBU \
		sp, sp, t2		# reserve space for early malloc
	and	sp, sp, t0		# force 16 byte alignment
#endif
	move	fp, sp

	/* Clear gd */
	move	t0, k0
1:
	PTR_S	zero, 0(t0)
	PTR_ADDIU t0, PTRSIZE
	blt	t0, t1, 1b
	 nop

#if CONFIG_IS_ENABLED(SYS_MALLOC_F) && \
    !CONFIG_IS_ENABLED(INIT_STACK_WITHOUT_MALLOC_F)
	PTR_S	sp, GD_MALLOC_BASE(k0)	# gd->malloc_base offset
#endif
	.endm

ENTRY(_start)
	/*
	 * U-Boot entry point.
	 * Do not add instructions to the branch delay slot! Some SoC's
	 * like Octeon might patch the final U-Boot binary at this location
	 * with additional boot headers.
	 */
	b	reset
	 nop

#if defined(CONFIG_ARCH_LUNA) && defined(CONFIG_XPL_BUILD)
	/* The RLX's boot exception vector (Status.BEV) when this image is the flash's reset code */
	.org 0x180
	la	k0, luna_exc_entry
	jr	k0
	 nop
#endif

#if defined(CONFIG_MIPS_INSERT_BOOT_CONFIG)
	/*
	 * Store some board-specific boot configuration. This is used by some
	 * MIPS systems like Malta.
	 */
	.org 0x10
	.word CONFIG_MIPS_BOOT_CONFIG_WORD0
	.word CONFIG_MIPS_BOOT_CONFIG_WORD1
#endif

#if defined(CONFIG_ROM_EXCEPTION_VECTORS)
	/*
	 * Exception vector entry points. When running from ROM, an exception
	 * cannot be handled. Halt execution and transfer control to debugger,
	 * if one is attached.
	 */
	.org 0x200
	/* TLB refill, 32 bit task */
	uhi_mips_exception

	.org 0x280
	/* XTLB refill, 64 bit task */
	uhi_mips_exception

	.org 0x300
	/* Cache error exception */
	uhi_mips_exception

	.org 0x380
	/* General exception */
	uhi_mips_exception

	.org 0x400
	/* Catch interrupt exceptions */
	uhi_mips_exception

	.org 0x480
	/* EJTAG debug exception */
1:	b	1b
	 nop

	.org 0x500
#endif

reset:
#ifdef CONFIG_CPU_RLX
#if defined(CONFIG_ARCH_LUNA) && defined(CONFIG_XPL_BUILD)
	/* Watchdog first: a hang from here on resets into the next rung */
	li	t0, LUNA_KSEG1(LUNA_WDT_CNT)
	li	t1, LUNA_WDT_KICK
	sw	t1, 0(t0)
	li	t0, LUNA_KSEG1(LUNA_WDT_CTRL)
	li	t1, LUNA_SPL_WDT_WORD
	sw	t1, 0(t0)
	/* Map the on-chip SRAM at 0x1f000000, its size code as the chip reports it, as the stock boot loader does */
	li	t0, LUNA_KSEG1(LUNA_SRAM_SEG0)
	lw	t1, 4(t0)
	li	t2, LUNA_SRAM_MAP
	li	t3, LUNA_KSEG1(LUNA_SRAM_UNMAP)
	sw	t2, 0(t3)
	sw	t1, 4(t3)
	sw	t2, 0(t0)
	/* Run from the SRAM: copy this image to its link address unless it already runs there (a chain-load) */
	bal	1f
	 nop
1:	PTR_LA	t1, 1b
	subu	t0, ra, t1
	beqz	t0, 3f
	 nop
	PTR_LA	t2, _start
	PTR_LA	t3, __image_copy_end
	addu	t4, t2, t0
2:	lw	t5, 0(t4)
	sw	t5, 0(t2)
	addiu	t2, 4
	blt	t2, t3, 2b
	 addiu	t4, 4
	PTR_LA	t9, 3f
	jr	t9
	 nop
3:
#elif defined(CONFIG_LUNA_DIAG)
	/* Watchdog first: a hang from here on resets into the next diagnosis */
	li	t0, LUNA_KSEG1(LUNA_WDT_CNT)
	li	t1, LUNA_WDT_KICK
	sw	t1, 0(t0)
	li	t0, LUNA_KSEG1(LUNA_WDT_CTRL)
	li	t1, LUNA_WDT_MAX_WORD
	sw	t1, 0(t0)
	/* Keep the preloader's clock words when a0 is an aligned KSEG0/1 pointer (a chain-load passes argc) */
	li	t3, LUNA_KSEG1(CONFIG_LUNA_BOOTREC_ADDR + LUNA_BOOTREC_CLK)
	sw	zero, 0(t3)
	srl	t0, a0, 30
	li	t1, 2
	bne	t0, t1, 1f
	 andi	t0, a0, 3
	bnez	t0, 1f
	 nop
	lw	t1, 0(a0)
	lw	t2, 4(a0)
	sw	t1, 4(t3)
	sw	t2, 8(t3)
	li	t1, LUNA_CLK_MAGIC
	sw	t1, 0(t3)
1:
#endif
	/* R3000-style CP0: no Count/Compare, EBASE, Config1 or Watch; one core */
	li	t0, ST0_BEV
	mtc0	t0, CP0_STATUS
	mtc0	zero, CP0_CAUSE
#else
	mtc0	zero, CP0_COUNT	# clear cp0 count for most accurate boot timing
#if __mips_isa_rev >= 6
	mfc0	t0, CP0_CONFIG, 5
	and	t0, t0, MIPS_CONF5_VP
	beqz	t0, 1f
	 nop

	b	2f
	 mfc0	t0, CP0_GLOBALNUMBER
#endif

#ifdef CONFIG_ARCH_BMIPS
1:	mfc0	t0, CP0_DIAGNOSTIC, 3
	and	t0, t0, (1 << 31)
#else
1:	mfc0	t0, CP0_EBASE
	and	t0, t0, MIPS_EBASE_CPUNUM
#endif

	/* Hang if this isn't the first CPU in the system */
2:	beqz	t0, 4f
	 nop
3:	wait
	b	3b
	 nop

	/* Init CP0 Status */
4:	mfc0	t0, CP0_STATUS
	and	t0, ST0_IMPL
	or	t0, ST0_BEV | ST0_ERL | STATUS_SET
	mtc0	t0, CP0_STATUS

	/*
	 * Check whether CP0 Config1 is implemented. If not continue
	 * with legacy Watch register initialization.
	 */
	mfc0	t0, CP0_CONFIG
	bgez	t0, wr_legacy
	 nop

	/*
	 * Check WR bit in CP0 Config1 to determine if Watch registers
	 * are implemented.
	 */
	mfc0	t0, CP0_CONFIG, 1
	andi	t0, (1 << 3)
	beqz	t0, wr_done
	 nop

	/* Clear Watch Status bits and disable watch exceptions */
	li	t1, 0x7		# Clear I, R and W conditions
	init_wr	0
	init_wr	1
	init_wr	2
	init_wr	3
	init_wr	4
	init_wr	5
	init_wr	6
	init_wr	7
	b	wr_done
	 nop

wr_legacy:
	MTC0	zero, CP0_WATCHLO
	mtc0	zero, CP0_WATCHHI

wr_done:
	/* Clear WP, IV and SW interrupts */
	mtc0	zero, CP0_CAUSE

	/* Clear timer interrupt (CP0_COUNT cleared on branch to 'reset') */
	mtc0	zero, CP0_COMPARE
#endif /* CONFIG_CPU_RLX */

#ifdef CONFIG_MIPS_CACHE_DISABLE
	/* Disable caches */
	PTR_LA	t9, mips_cache_disable
	jalr	t9
	 nop
#endif

#ifdef CONFIG_MIPS_CM
	PTR_LA	t9, mips_cm_map
	jalr	t9
	 nop
#endif

#ifdef CONFIG_MIPS_INIT_STACK_IN_SRAM
#ifdef CONFIG_MIPS_SRAM_INIT
	/* Initialize the SRAM first */
	PTR_LA	t9, mips_sram_init
	jalr	t9
	 nop
#endif

	/* Set up initial stack and global data */
	setup_stack_gd

# ifdef CONFIG_DEBUG_UART
	/* Earliest point to set up debug uart */
	PTR_LA	t9, debug_uart_init
	jalr	t9
	 nop
# endif
#endif

#if !CONFIG_IS_ENABLED(SKIP_LOWLEVEL_INIT)
# ifdef CONFIG_SYS_MIPS_CACHE_INIT_RAM_LOAD
	/* Initialize any external memory */
	PTR_LA	t9, lowlevel_init
	jalr	t9
	 nop
# endif
#endif

#ifdef CONFIG_MIPS_MACH_EARLY_INIT
	bal	mips_mach_early_init
	 nop
#endif

#ifdef CONFIG_MIPS_CACHE_SETUP
	/* Initialize caches... */
	PTR_LA	t9, mips_cache_reset
	jalr	t9
	 nop
#endif

#if !CONFIG_IS_ENABLED(SKIP_LOWLEVEL_INIT)
# ifndef CONFIG_SYS_MIPS_CACHE_INIT_RAM_LOAD
	/* Initialize any external memory */
	PTR_LA	t9, lowlevel_init
	jalr	t9
	 nop
# endif
#endif

#ifndef CONFIG_MIPS_INIT_STACK_IN_SRAM
	/* Set up initial stack and global data */
	setup_stack_gd

# ifdef CONFIG_DEBUG_UART
	/* Earliest point to set up debug uart */
	PTR_LA	t9, debug_uart_init
	jalr	t9
	 nop
# endif
#endif

	move	a0, zero		# a0 <-- boot_flags = 0
	PTR_LA	t9, board_init_f

	jr	t9
	 move	ra, zero

	END(_start)
