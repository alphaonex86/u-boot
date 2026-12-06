// SPDX-License-Identifier: GPL-2.0+
/*
 * Diagnostic build, run once on a faulty unit: every detector in one boot (plus the one reset the
 * watchdog test causes). Its findings go to the console, to a boot-progress record in uncached DRAM
 * that survives a warm reset, and to an append-only log in flash that a programmer reads back.
 */
#include <bootstage.h>
#include <env.h>
#include <image.h>
#include <init.h>
#include <malloc.h>
#include <spi.h>
#include <spi_flash.h>
#include <stdarg.h>
#include <time.h>
#include <u-boot/crc.h>
#include <watchdog.h>
#include <asm/global_data.h>
#include <asm/io.h>
#include <asm/addrspace.h>
#include <dm/ofnode.h>
#include <linux/delay.h>
#include <linux/sizes.h>
#include <mach/luna.h>

DECLARE_GLOBAL_DATA_PTR;

#define REC	((struct luna_bootrec *)LUNA_KSEG1(CONFIG_LUNA_BOOTREC_ADDR))
#define CLK	((u32 *)LUNA_KSEG1(CONFIG_LUNA_BOOTREC_ADDR + LUNA_BOOTREC_CLK))
#define REC_CRC_LEN	offsetof(struct luna_bootrec, crc)
/* The SPL's attempt log owns the area's last 4 KiB */
#define LOG_SIZE	(CONFIG_LUNA_DIAG_LOG_SIZE - (IS_ENABLED(CONFIG_LUNA_SPL_ATTEMPT_LOG) ? SZ_4K : 0))
#define LOG_END		(CONFIG_LUNA_DIAG_LOG_OFFSET + LOG_SIZE)
#define WDT_ARMED	"DIAG: watchdog: armed"
#define WDT_MISSED	"DIAG: watchdog: did not reset"

/* Taken before relocation, so it lives in .data and moves with the image. */
static struct luna_bootrec prev __section(".data");
static bool prev_valid __section(".data");

static struct spi_flash *flash;
static char *log_text;		/* the flash log as this boot found it, NUL-terminated */
static u32 log_at;		/* next free flash offset; 0: no log */

static const char *const stage_name[LUNA_STAGE_COUNT] = {
	"none", "board_f", "board_r", "selftest", "console", "kernel", "exception", "watchdog test",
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

/* Console, and the flash log when there is room: programmed only, never erased. */
static void __printf(1, 2) diag_log(const char *fmt, ...)
{
	char line[192];
	va_list args;
	int len;

	va_start(args, fmt);
	len = vscnprintf(line, sizeof(line), fmt, args);
	va_end(args);
	puts(line);
	if (!log_at)
		return;
	if (log_at + len > LOG_END) {
		puts("DIAG: the flash log is full: the lines above are on the console only\n");
		log_at = 0;
		return;
	}
	if (spi_flash_write(flash, log_at, len, line)) {
		printf("DIAG: flash log write at 0x%x failed: console only from here\n", log_at);
		log_at = 0;
		return;
	}
	log_at += len;
}

static bool log_has(const char *what)
{
	return log_text && strstr(log_text, what);
}

/* The log region: what earlier boots of this image wrote, and where the next line goes. */
static void log_open(void)
{
	u32 size = LOG_SIZE, used = size;

	log_text = malloc(size + 1);
	if (!log_text || spi_flash_read(flash, CONFIG_LUNA_DIAG_LOG_OFFSET, size, log_text)) {
		puts("DIAG: flash log unreadable: console only\n");
		free(log_text);
		log_text = NULL;
		return;
	}
	while (used && (u8)log_text[used - 1] == 0xff)
		used--;
	log_text[used] = 0;
	log_at = CONFIG_LUNA_DIAG_LOG_OFFSET + used;
}

static void report_previous(void)
{
	if (!prev_valid) {
		diag_log("DIAG: previous boot: no RAM record (power-on, or DRAM lost it)\n");
		return;
	}
	diag_log("DIAG: previous boot #%u ended at %s, progress %d, failures 0x%x\n",
		 prev.boots, stage_name[prev.stage], (int)prev.progress, prev.failures);
	if (prev.stage == LUNA_STAGE_EXCEPTION)
		diag_log("DIAG: previous exception: cause %08x epc %08x badvaddr %08x ra %08x\n",
			 prev.exc_cause, prev.exc_epc, prev.exc_badvaddr, prev.exc_ra);
}

/* The preloader's words against the board's device tree: a wrong PLL setting shows here. */
static int test_clocks(void)
{
	static const char *const name[] = { "cpu", "dram", "lx" };
	u32 want[3];
	u16 got[4];
	int i, fail = 0;

	if (CLK[0] != LUNA_CLK_MAGIC) {
		diag_log("DIAG: clocks: no preloader words at entry (chain-loaded?): not checked\n");
		return 0;
	}
	for (i = 0; i < 4; i++)
		got[i] = CLK[1 + i / 2] >> (i & 1 ? 0 : 16);
	if (ofnode_read_u32_array(ofnode_root(), "realtek,boot-clocks-mhz", want, 3)) {
		diag_log("DIAG: clocks: cpu %u dram %u lx %u MHz, 4th word %u; the device tree gives none to compare\n",
			 got[0], got[1], got[2], got[3]);
		return LUNA_FAIL_CLOCK;
	}
	/* the preloader's order: CPU, DRAM, LX */
	for (i = 0; i < 3; i++) {
		if (got[i] == want[i])
			continue;
		diag_log("DIAG: clocks: %s %u MHz, the board's is %u\n", name[i], got[i], want[i]);
		fail = LUNA_FAIL_CLOCK;
	}
	diag_log("DIAG: clocks: cpu %u dram %u lx %u MHz, 4th word %u%s\n", got[0], got[1], got[2], got[3],
		 fail ? "" : ", OK");
	return fail;
}

static int test_timer(void)
{
	u64 t0 = get_ticks();
	volatile u32 spin;

	for (spin = 0; spin < 100000; spin++)
		;
	if (get_ticks() == t0) {
		diag_log("DIAG: timer: does not advance\n");
		return LUNA_FAIL_TIMER;
	}
	diag_log("DIAG: timer: advances, OK\n");
	return 0;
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

/* Every bank but what must survive: the exception vectors' page, U-Boot (its stack up to the top of RAM) and the record. */
static int test_dram(void)
{
	const ulong keep[][2] = {
		{ 0, SZ_4K },
		{ CPHYSADDR(gd->start_addr_sp) - SZ_1M, CPHYSADDR(gd->ram_top - 1) + 1 },
		/* where the record's cell is when the upper half aliases (the SPL accepted half the DRAM) */
		{ CONFIG_LUNA_BOOTREC_ADDR & (gd->ram_size - 1), (CONFIG_LUNA_BOOTREC_ADDR & (gd->ram_size - 1)) + SZ_4K },
	};
	ulong bad, tested = 0, total = 0;
	int i, k;

	for (i = 0; i < CONFIG_NR_DRAM_BANKS && gd->dram[i].size; i++) {
		ulong at = CPHYSADDR(gd->dram[i].start), hi = at + gd->dram[i].size;

		total += hi - at;
		while (at < hi) {
			ulong end = hi;

			for (k = 0; k < ARRAY_SIZE(keep); k++) {
				if (at >= keep[k][0] && at < keep[k][1]) {
					at = keep[k][1];
					k = -1;		/* restart: the next kept range may follow */
				} else if (keep[k][0] > at && keep[k][0] < end) {
					end = keep[k][0];
				}
			}
			if (at >= end)
				break;
			if (!dram_region_ok(at, end, &bad)) {
				diag_log("DIAG: dram: FAIL at 0x%08lx (bank %d)\n", bad, i);
				REC->bad_addr = bad;
				return LUNA_FAIL_DRAM;
			}
			tested += end - at;
			at = end;
		}
	}
	diag_log("DIAG: dram: %lu of %lu KiB tested (all but the vectors, U-Boot and the record), OK\n",
		 tested >> 10, total >> 10);
	return 0;
}

static int test_kernel(const char *var, int fail_bit)
{
	ulong addr = env_get_hex(var, 0);
	const struct legacy_img_hdr *hdr;

	if (!addr) {
		diag_log("DIAG: %s: not set, skipped\n", var);
		return 0;
	}
	hdr = (const void *)LUNA_KSEG1(CPHYSADDR(addr));
	if (!image_check_magic(hdr) || !image_check_hcrc(hdr)) {
		diag_log("DIAG: %s @%08lx: no valid uImage header\n", var, addr);
		return fail_bit;
	}
	if (!image_check_dcrc(hdr)) {
		diag_log("DIAG: %s @%08lx: data CRC mismatch\n", var, addr);
		return fail_bit;
	}
	diag_log("DIAG: %s @%08lx: \"%.32s\" OK\n", var, addr, image_get_name(hdr));
	return 0;
}

/* The whole chip read twice through the memory window, and its first 64 KiB through both paths. */
static int test_flash_read(void)
{
	fdt_addr_t win = ofnode_get_addr_index(ofnode_path("spi0"), 0);
	const void *map = (const void *)LUNA_KSEG1(win);
	u32 crc1, crc2;
	void *pio;

	if (win == FDT_ADDR_T_NONE) {
		diag_log("DIAG: flash read: the device tree gives no window\n");
		return LUNA_FAIL_FLASH_READ;
	}
	crc1 = crc32_wd(0, map, flash->size, SZ_64K);
	crc2 = crc32_wd(0, map, flash->size, SZ_64K);
	if (crc1 != crc2) {
		diag_log("DIAG: flash read: two reads differ (crc %08x then %08x)\n", crc1, crc2);
		return LUNA_FAIL_FLASH_READ;
	}
	pio = malloc(SZ_64K);
	if (!pio || spi_flash_read(flash, 0, SZ_64K, pio) || memcmp(pio, map, SZ_64K)) {
		diag_log("DIAG: flash read: the controller's and the window's first 64 KiB differ\n");
		free(pio);
		return LUNA_FAIL_FLASH_READ;
	}
	free(pio);
	diag_log("DIAG: flash read: %u KiB stable over two reads, both paths agree, crc %08x, OK\n",
		 flash->size >> 10, crc1);
	return 0;
}

/* Proven by the boot after it: the log says armed, and no line says it missed. */
static int test_watchdog(void)
{
	ulong start;

	if (!log_at && !log_text) {
		diag_log("DIAG: watchdog: not run, no flash log to prove it across the reset\n");
		return LUNA_FAIL_WDT;
	}
	if (log_has(WDT_MISSED))
		return LUNA_FAIL_WDT;
	if (log_has(WDT_ARMED) && prev_valid && prev.stage == LUNA_STAGE_WDT_TEST) {
		diag_log("DIAG: watchdog: reset the chip, OK; the RAM record survived the reset\n");
		return 0;
	}
	if (log_has(WDT_ARMED)) {
		diag_log("DIAG: watchdog: reset the chip in an earlier boot (see the log above it), OK\n");
		return 0;
	}
	diag_log(WDT_ARMED ", the chip must reset within 2 s\n");
	luna_stage(LUNA_STAGE_WDT_TEST);
	writel(LUNA_WDT_KICK, (void *)LUNA_KSEG1(LUNA_WDT_CNT));
	writel(LUNA_WDT_TEST_WORD, (void *)LUNA_KSEG1(LUNA_WDT_CTRL));
	for (start = get_timer(0); get_timer(start) < 10000;)
		;
	writel(LUNA_WDT_MAX_WORD, (void *)LUNA_KSEG1(LUNA_WDT_CTRL));
	luna_stage(LUNA_STAGE_SELFTEST);
	diag_log(WDT_MISSED " the chip within 10 s\n");
	return LUNA_FAIL_WDT;
}

int misc_init_r(void)
{
	static const char *const fail_name[] = {
		"dram", "flash-id", "kernel0", "kernel1", "timer", "flash-read", "clock", "watchdog",
	};
	char verdict[128] = "PASS";
	int failures = 0, i, n = 0;

	luna_stage(LUNA_STAGE_BOARD_R);
	flash = spi_flash_probe(CONFIG_SF_DEFAULT_BUS, CONFIG_SF_DEFAULT_CS, CONFIG_SF_DEFAULT_SPEED,
				CONFIG_SF_DEFAULT_MODE);
	if (flash)
		log_open();
	diag_log("DIAG: boot #%u, record at 0x%08x, log at 0x%x\n", REC->boots, CONFIG_LUNA_BOOTREC_ADDR,
		 log_at);
	report_previous();
	if (!flash) {
		diag_log("DIAG: flash: no answer to RDID or unknown chip\n");
		failures |= LUNA_FAIL_FLASH_ID;
	} else {
		diag_log("DIAG: flash: %s, %u KiB, OK\n", flash->name, flash->size >> 10);
	}

	luna_stage(LUNA_STAGE_SELFTEST);
	failures |= test_clocks() | test_timer() | test_dram();
	if (flash)
		failures |= test_flash_read() | test_kernel("img0_kernel", LUNA_FAIL_KERNEL0) |
			    test_kernel("img1_kernel", LUNA_FAIL_KERNEL1) | test_watchdog();
	REC->failures = failures;
	rec_seal();

	for (i = 0; i < ARRAY_SIZE(fail_name); i++)
		if (failures & BIT(i))
			n += snprintf(verdict + n, sizeof(verdict) - n, "%s%s", n ? " " : "FAIL ", fail_name[i]);
	diag_log("DIAG VERDICT: %s\n", verdict);
	env_set("diag_verdict", verdict);
	env_set("bootdelay", "-1");	/* the unit's env would boot on: stay at the prompt, nothing saved */
	luna_stage(LUNA_STAGE_CONSOLE);
	return 0;
}
