// SPDX-License-Identifier: GPL-2.0+
/* RLX "Taroko" caches: whole-cache control through CP0 $20 (the core has no index cache ops). SPL and U-Boot proper. */
#include <cpu_func.h>
#include <asm/cacheops.h>
#include <asm/mipsregs.h>
#include <mach/luna.h>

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

int dcache_status(void)
{
	return (read_c0_config() & CONF_CM_CMASK) != CONF_CM_UNCACHED;
}
