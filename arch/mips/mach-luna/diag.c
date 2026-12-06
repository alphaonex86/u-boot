// SPDX-License-Identifier: GPL-2.0+
/*
 * Diagnostic build: a boot-progress record in uncached DRAM that survives a
 * watchdog reset, the previous boot's ending, self-tests and one verdict line.
 */
#include <bootstage.h>
#include <env.h>
#include <image.h>
#include <init.h>
#include <spi.h>
#include <spi_flash.h>
#include <time.h>
#include <u-boot/crc.h>
#include <watchdog.h>
#include <asm/global_data.h>
#include <asm/io.h>
#include <asm/addrspace.h>
#include <linux/delay.h>
#include <mach/luna.h>

DECLARE_GLOBAL_DATA_PTR;

#define REC	((struct luna_bootrec *)LUNA_KSEG1(CONFIG_LUNA_BOOTREC_ADDR))
#define REC_CRC_LEN	offsetof(struct luna_bootrec, crc)

/* Taken before relocation, so it lives in .data and moves with the image. */
static struct luna_bootrec prev __section(".data");
static bool prev_valid __section(".data");

static const char *const stage_name[LUNA_STAGE_COUNT] = {
	"none", "board_f", "board_r", "selftest", "console", "kernel", "exception",
};

static void rec_seal(void)
{
	REC->crc = crc32(0, (const void *)REC, REC_CRC_LEN);
}

static bool rec_valid(const struct luna_bootrec *r)
{
	return r->magic == LUNA_BOOTREC_MAGIC && r->stage < LUNA_STAGE_COUNT &&
	       r->crc == crc32(0, (const void *)r, REC_CRC_LEN);
}

int board_early_init_f(void)
{
	memcpy(&prev, (const void *)REC, sizeof(prev));
	prev_valid = rec_valid(&prev);
	memset((void *)REC, 0, sizeof(*REC));
	REC->magic = LUNA_BOOTREC_MAGIC;
	REC->boots = prev_valid ? prev.boots + 1 : 1;
	REC->stage = LUNA_STAGE_BOARD_F;
	rec_seal();
	return 0;
}

void luna_stage(enum luna_stage stage)
{
	REC->stage = stage;
	rec_seal();
}

void show_boot_progress(int val)
{
	REC->progress = val;
	rec_seal();
}

void luna_note_exception(u32 cause, u32 epc, u32 badvaddr, u32 ra)
{
	REC->exc_cause = cause;
	REC->exc_epc = epc;
	REC->exc_badvaddr = badvaddr;
	REC->exc_ra = ra;
	luna_stage(LUNA_STAGE_EXCEPTION);
}

static void report_previous(void)
{
	if (!prev_valid) {
		puts("DIAG: previous boot: no record (power-on, or DRAM lost it)\n");
		return;
	}
	printf("DIAG: previous boot #%u ended at %s, progress %d, failures 0x%x",
	       prev.boots, stage_name[prev.stage], (int)prev.progress, prev.failures);
	if (prev.failures & LUNA_FAIL_DRAM)
		printf(", DRAM fault at 0x%08x", prev.bad_addr);
	puts("\n");
	if (prev.stage == LUNA_STAGE_EXCEPTION)
		printf("DIAG: previous exception: cause %08x epc %08x badvaddr %08x ra %08x\n",
		       prev.exc_cause, prev.exc_epc, prev.exc_badvaddr, prev.exc_ra);
}

/* Address-as-data then its complement, uncached: catches stuck data bits and aliased address lines. */
static bool dram_region_ok(ulong start, ulong end, ulong *bad)
{
	u32 pass, a;

	for (pass = 0; pass < 2; pass++) {
		u32 flip = pass ? ~0u : 0;

		for (a = start; a < end; a += 4) {
			writel(a ^ flip, (void *)LUNA_KSEG1(a));
			if (!(a & 0xfffff))
				schedule();
		}
		for (a = start; a < end; a += 4) {
			if (readl((void *)LUNA_KSEG1(a)) != (a ^ flip)) {
				*bad = a;
				return false;
			}
			if (!(a & 0xfffff))
				schedule();
		}
	}
	return true;
}

static int test_dram(void)
{
	/* Below the stack U-Boot runs on, above the exception vectors. */
	ulong floor = 0x100000, ceil = CPHYSADDR(gd->start_addr_sp) - 0x100000;
	ulong bad, tested = 0;
	int i;

	for (i = 0; i < CONFIG_NR_DRAM_BANKS && gd->dram[i].size; i++) {
		ulong start = CPHYSADDR(gd->dram[i].start);
		ulong end = start + gd->dram[i].size;

		start = max(start, floor);
		end = min(end, ceil);
		if (start >= end)
			continue;
		if (!dram_region_ok(start, end, &bad)) {
			printf("DIAG: dram: FAIL at 0x%08lx (bank %d)\n", bad, i);
			REC->bad_addr = bad;
			return LUNA_FAIL_DRAM;
		}
		tested += end - start;
	}
	printf("DIAG: dram: %lu KiB tested, OK\n", tested >> 10);
	return 0;
}

static int test_kernel(const char *var, int fail_bit)
{
	ulong addr = env_get_hex(var, 0);
	const struct legacy_img_hdr *hdr;

	if (!addr) {
		printf("DIAG: %s: not set, skipped\n", var);
		return 0;
	}
	hdr = (const void *)LUNA_KSEG1(CPHYSADDR(addr));
	if (!image_check_magic(hdr) || !image_check_hcrc(hdr)) {
		printf("DIAG: %s @%08lx: no valid uImage header\n", var, addr);
		return fail_bit;
	}
	if (!image_check_dcrc(hdr)) {
		printf("DIAG: %s @%08lx: data CRC mismatch\n", var, addr);
		return fail_bit;
	}
	printf("DIAG: %s @%08lx: \"%.32s\" OK\n", var, addr, image_get_name(hdr));
	return 0;
}

static int test_flash(void)
{
	struct spi_flash *flash = spi_flash_probe(CONFIG_SF_DEFAULT_BUS, CONFIG_SF_DEFAULT_CS,
						  CONFIG_SF_DEFAULT_SPEED, CONFIG_SF_DEFAULT_MODE);
	int fail;

	if (!flash) {
		puts("DIAG: flash: no answer to RDID or unknown chip\n");
		return LUNA_FAIL_FLASH_ID;
	}
	printf("DIAG: flash: %s, %u KiB, OK\n", flash->name, flash->size >> 10);
	fail = test_kernel("img0_kernel", LUNA_FAIL_KERNEL0);
	return fail | test_kernel("img1_kernel", LUNA_FAIL_KERNEL1);
}

static int test_timer(void)
{
	u64 t0 = get_ticks();
	volatile u32 spin;

	for (spin = 0; spin < 100000; spin++)
		;
	if (get_ticks() == t0) {
		puts("DIAG: timer: does not advance\n");
		return LUNA_FAIL_TIMER;
	}
	puts("DIAG: timer: advances, OK\n");
	return 0;
}

int misc_init_r(void)
{
	static const char *const fail_name[] = { "dram", "flash-id", "kernel0", "kernel1", "timer" };
	char verdict[96] = "PASS";
	int failures, i, n = 0;

	luna_stage(LUNA_STAGE_BOARD_R);
	printf("DIAG: boot #%u, record at 0x%08x\n", REC->boots, CONFIG_LUNA_BOOTREC_ADDR);
	report_previous();

	luna_stage(LUNA_STAGE_SELFTEST);
	failures = test_timer() | test_dram() | test_flash();
	REC->failures = failures;
	rec_seal();

	for (i = 0; i < ARRAY_SIZE(fail_name); i++)
		if (failures & BIT(i))
			n += snprintf(verdict + n, sizeof(verdict) - n, "%s%s",
				      n ? " " : "FAIL ", fail_name[i]);
	printf("DIAG VERDICT: %s\n", verdict);
	env_set("diag_verdict", verdict);
	luna_stage(LUNA_STAGE_CONSOLE);
	return 0;
}
