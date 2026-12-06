// SPDX-License-Identifier: GPL-2.0+
/*
 * RLX "Taroko" core glue: whole-cache control through CP0 $20 (the core has
 * no index cache ops), R3000-style exception vectors, watchdog reset, DRAM.
 */
#include <bootstage.h>
#include <cpu_func.h>
#include <fdtdec.h>
#include <init.h>
#include <asm/global_data.h>
#include <asm/io.h>
#include <asm/mipsregs.h>
#include <asm/sections.h>
#include <linux/string.h>
#include <mach/luna.h>

DECLARE_GLOBAL_DATA_PTR;

#define CCTL_D_WBINV	0x200
#define CCTL_ALL	0x202

/* Armed by a zero write, then one operation, as the stock firmware does. */
#define cctl(op)						\
	__asm__ __volatile__(					\
		"	.set	push		\n"		\
		"	.set	noreorder	\n"		\
		"	mtc0	$0, $20		\n"		\
		"	li	$8, %0		\n"		\
		"	mtc0	$8, $20		\n"		\
		"	.set	pop		\n"		\
		: : "i" (op) : "$8", "memory")

/* Fixed geometry and whole-cache operations: there is nothing to probe. */
void mips_cache_probe(void)
{
}

void flush_cache(ulong start, ulong size)
{
	if (size)
		cctl(CCTL_ALL);
}

void flush_dcache_range(ulong start, ulong stop)
{
	if (start != stop)
		cctl(CCTL_D_WBINV);
}

/* No invalidate-only form: a write-back first is harmless for a buffer its owner flushed before the DMA. */
void invalidate_dcache_range(ulong start, ulong stop)
{
	if (start != stop)
		cctl(CCTL_D_WBINV);
}

void __noreturn luna_reset_chip(void)
{
	writel(LUNA_WDT_RESET_WORD, (void *)LUNA_KSEG1(LUNA_WDT_CTRL));
	for (;;)
		;
}

void _machine_restart(void)
{
	luna_reset_chip();
}

extern char luna_exc_vector[], luna_exc_vector_end[];

int arch_initr_trap(void)
{
	ulong len = luna_exc_vector_end - luna_exc_vector;

	memcpy((void *)CKSEG0ADDR(0x000), luna_exc_vector, len);
	memcpy((void *)CKSEG0ADDR(0x080), luna_exc_vector, len);
	flush_cache(CKSEG0ADDR(0), 0x100);
	clear_c0_status(ST0_BEV);
	return 0;
}

/* The kernel may load over the vectors: give exceptions back to the boot ROM first. */
void arch_preboot_os(void)
{
	set_c0_status(ST0_BEV);
	if (IS_ENABLED(CONFIG_LUNA_DIAG))
		luna_stage(LUNA_STAGE_KERNEL);
}

void __noreturn luna_exception(u32 cause, u32 epc, u32 badvaddr, u32 ra)
{
	printf("\nEXCEPTION: code %u cause %08x epc %08x badvaddr %08x ra %08x\n",
	       (cause >> 2) & 0x1f, cause, epc, badvaddr, ra);
	if (IS_ENABLED(CONFIG_LUNA_DIAG))
		luna_note_exception(cause, epc, badvaddr, ra);
	puts("resetting\n");
	luna_reset_chip();
}

int dram_init(void)
{
	return fdtdec_setup_mem_size_base();
}

/* U-Boot addresses DRAM through KSEG0, like CFG_SYS_SDRAM_BASE: the device tree gives physical banks. */
int dram_init_banksize(void)
{
	int i, ret = fdtdec_setup_memory_banksize();

	if (ret)
		return ret;
	for (i = 0; i < CONFIG_NR_DRAM_BANKS && gd->dram[i].size; i++)
		gd->dram[i].start = CKSEG0ADDR(gd->dram[i].start);
	return 0;
}

/* Everything from the boot-progress record up stays out of U-Boot's reach. */
phys_addr_t board_get_usable_ram_top(phys_size_t total_size)
{
	phys_addr_t top = gd->ram_top;
	phys_addr_t rec = CKSEG0ADDR(CONFIG_LUNA_BOOTREC_ADDR);

	return rec < top ? rec : top;
}
