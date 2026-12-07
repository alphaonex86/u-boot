// SPDX-License-Identifier: GPL-2.0+
/*
 * RLX "Taroko" core glue: R3000-style exception vectors, watchdog reset, DRAM.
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
#include <mach/luna_spl.h>

DECLARE_GLOBAL_DATA_PTR;

void _machine_restart(void)
{
	luna_reset_chip();
}

extern char luna_exc_vector[], luna_exc_vector_end[];

/* Relocated: U-Boot proper ran from the SPL's DRAM setting, which a reset must no longer count against it */
static void accept_spl(void)
{
	if (IS_ENABLED(CONFIG_SPL) && luna_spl_rec_valid() && luna_rec->state == LR_HANDED_OFF) {
		writel(0, (void __iomem *)LUNA_KSEG1(LUNA_WDT_CTRL));
		luna_rec->state = LR_ACCEPTED;
		luna_spl_seal();
	}
}

int arch_initr_trap(void)
{
	ulong len = luna_exc_vector_end - luna_exc_vector;

	accept_spl();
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

/* The device tree's size, or less when the SPL accepted only part of it (an aliasing upper half) */
int dram_init(void)
{
	int ret = fdtdec_setup_mem_size_base();

	if (!ret && IS_ENABLED(CONFIG_SPL) && luna_spl_rec_valid() && luna_rec->state == LR_HANDED_OFF &&
	    luna_rec->dram_bytes && luna_rec->dram_bytes < gd->ram_size) {
		printf("DRAM: %u MiB as the SPL accepted it\n", luna_rec->dram_bytes >> 20);
		gd->ram_size = luna_rec->dram_bytes;
	}
	if (!ret && CONFIG_LUNA_FIX_RAM_LIMIT && gd->ram_size > (phys_size_t)CONFIG_LUNA_FIX_RAM_LIMIT << 20) {
		printf("DRAM: capped at %u MiB, below a bad address (corrective)\n", CONFIG_LUNA_FIX_RAM_LIMIT);
		gd->ram_size = (phys_size_t)CONFIG_LUNA_FIX_RAM_LIMIT << 20;
	}
	return ret;
}

/* U-Boot addresses DRAM through KSEG0, like CFG_SYS_SDRAM_BASE: the device tree gives physical banks. */
int dram_init_banksize(void)
{
	int i, ret = fdtdec_setup_memory_banksize();
	phys_size_t left = gd->ram_size;	/* less than the device tree's when the SPL accepted half */

	if (ret)
		return ret;
	for (i = 0; i < CONFIG_NR_DRAM_BANKS && gd->dram[i].size; i++) {
		gd->dram[i].start = CKSEG0ADDR(gd->dram[i].start);
		gd->dram[i].size = min(gd->dram[i].size, left);
		left -= gd->dram[i].size;
	}
	return 0;
}

/* Everything from the boot-progress record up stays out of U-Boot's reach. */
phys_addr_t board_get_usable_ram_top(phys_size_t total_size)
{
	phys_addr_t top = gd->ram_top;
	phys_addr_t rec = CKSEG0ADDR(CONFIG_LUNA_BOOTREC_ADDR);

	return rec < top ? rec : top;
}
