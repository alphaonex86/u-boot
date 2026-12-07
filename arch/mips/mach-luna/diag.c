// SPDX-License-Identifier: GPL-2.0+
/*
 * The refurb diagnosis, run once on a unit the operator declared lost, with nobody at the console: the checks of
 * luna_diag_table.h in order, each under the watchdog. Each check's start and verdict are lines of an append-only
 * log in flash; after a reset, a check that started and never finished is reported HUNG and skipped, and the run
 * goes on. The run ends with the summary block (luna_diag.c), on the console and kept in the log: a later boot
 * prints it again, "diag run" starts a new run. A boot-progress record in uncached DRAM says how the previous boot
 * ended.
 */
#include <command.h>
#include <env.h>
#include <image.h>
#include <init.h>
#include <malloc.h>
#include <net.h>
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
#include <linux/log2.h>
#include <linux/sizes.h>
#include <mach/luna.h>
#include <mach/luna_diag.h>

DECLARE_GLOBAL_DATA_PTR;

#define REC	((struct luna_bootrec *)LUNA_KSEG1(CONFIG_LUNA_BOOTREC_ADDR))
#define REC_CRC_LEN	offsetof(struct luna_bootrec, crc)
/* The SPL's attempt log owns the area's last 4 KiB */
#define LOG_SIZE	(CONFIG_LUNA_DIAG_LOG_SIZE - (IS_ENABLED(CONFIG_LUNA_SPL_ATTEMPT_LOG) ? SZ_4K : 0))
#define LOG_END		(CONFIG_LUNA_DIAG_LOG_OFFSET + LOG_SIZE)
#define FULL		IS_ENABLED(CONFIG_LUNA_DIAG_FULL)
#define RUN		"DIAG RUN "
#define DONE		"DIAG END"
#define CHECK		"DIAG CHECK "
/* uboot_image.py's trailer at the end of the SPL's 32 KiB: magic, length, crc32 of [0, length) */
#define SPL_TRAILER	(SZ_32K - 12)
#define SPL_TRAILER_MAGIC 0x4c535043	/* "LSPC" */
#define GPHY		LUNA_KSEG1(0x1b000000)	/* the switch core's PHY window: WD, CMD +4, RD +8 */
#define GPHY_EN		BIT(21)
#define GPHY_BUSY	BIT(16)
#define MII_BMSR_OCP	(0xa400 + 2 * 1)

/* Taken before relocation, so it lives in .data and moves with the image. */
static struct luna_bootrec prev __section(".data");
static bool prev_valid __section(".data");

static struct spi_flash *flash;
static char *log_text;		/* the flash log as this boot found it, NUL-terminated */
static u32 log_at;		/* next free flash offset; 0: no log */
static struct luna_diag_res res[DC_COUNT];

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

/* One line to the console (bold: the operator's verdict) and, the same bytes, to the flash log: programmed only. */
static void emit(const char *text, bool bold)
{
	char line[208];
	int len = snprintf(line, sizeof(line), bold ? "\033[1;97m%s\033[0m" : "%s", text);

	puts(line);
	putc('\n');
	if (!log_at)
		return;
	if (log_at + len + 1 > LOG_END) {
		puts("DIAG: the flash log is full: the lines above are on the console only\n");
		log_at = 0;
		return;
	}
	if (spi_flash_write(flash, log_at, len, line) || spi_flash_write(flash, log_at + len, 1, "\n")) {
		printf("DIAG: flash log write at 0x%x failed: console only from here\n", log_at);
		log_at = 0;
		return;
	}
	log_at += len + 1;
}

static void __printf(1, 2) diag_log(const char *fmt, ...)
{
	char line[192];
	va_list args;

	va_start(args, fmt);
	vscnprintf(line, sizeof(line), fmt, args);
	va_end(args);
	emit(line, false);
}

static void console_only(const char *line, bool bold)
{
	printf(bold ? "\033[1;97m%s\033[0m\n" : "%s\n", line);
}

/* The log region: what earlier boots of this image wrote, and where the next line goes. */
static void log_open(void)
{
	u32 used = LOG_SIZE;

	log_text = malloc(LOG_SIZE + 1);
	if (!log_text || spi_flash_read(flash, CONFIG_LUNA_DIAG_LOG_OFFSET, LOG_SIZE, log_text)) {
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
		diag_log("DIAG: previous boot: no RAM record (power-on, or DRAM lost it)");
		return;
	}
	diag_log("DIAG: previous boot #%u ended at %s, progress %d", prev.boots, stage_name[prev.stage],
		 (int)prev.progress);
	if (prev.stage == LUNA_STAGE_EXCEPTION)
		diag_log("DIAG: previous exception: cause %08x epc %08x badvaddr %08x ra %08x", prev.exc_cause,
			 prev.exc_epc, prev.exc_badvaddr, prev.exc_ra);
}

#define ok(r)			luna_diag_set(r, DV_OK, 0, "%s", "")
#define fault(r, p, ...)	luna_diag_set(r, DV_FAULT, p, __VA_ARGS__)
#define skipped(r, ...)		luna_diag_set(r, DV_SKIPPED, 0, __VA_ARGS__)

/* Its reset IS the pass: the run finds it started and never finished (run()). */
static int check_wdt(struct luna_diag_res *r)
{
	ulong start;

	if (!log_at)
		return skipped(r, "no flash log to carry it across the reset");
	luna_stage(LUNA_STAGE_WDT_TEST);
	writel(LUNA_WDT_KICK, (void *)LUNA_KSEG1(LUNA_WDT_CNT));
	writel(LUNA_WDT_TEST_WORD, (void *)LUNA_KSEG1(LUNA_WDT_CTRL));
	for (start = get_timer(0); get_timer(start) < 10000;)
		;
	writel(LUNA_WDT_MAX_WORD, (void *)LUNA_KSEG1(LUNA_WDT_CTRL));
	luna_stage(LUNA_STAGE_SELFTEST);
	return fault(r, 0, "did not reset the chip within 10 s");
}

/* The chip (quick: its first MiB) read twice through the memory window, its first 64 KiB through both paths. */
static int check_flash_stable(struct luna_diag_res *r)
{
	fdt_addr_t win = ofnode_get_addr_index(ofnode_path("spi0"), 0);
	const void *map = (const void *)LUNA_KSEG1(win);
	u32 crc1, crc2, len;
	void *pio;
	int bad;

	if (!flash)
		return skipped(r, "the flash did not probe");
	if (win == FDT_ADDR_T_NONE)
		return skipped(r, "the device tree gives no flash window");
	len = FULL ? flash->size : min_t(u32, SZ_1M, flash->size);
	crc1 = crc32_wd(0, map, len, SZ_64K);
	crc2 = crc32_wd(0, map, len, SZ_64K);
	if (crc1 != crc2)
		return fault(r, 0, "two reads differ: crc %08x then %08x", crc1, crc2);
	pio = malloc(SZ_64K);
	if (!pio)
		return skipped(r, "no memory for the PIO read");
	bad = spi_flash_read(flash, 0, SZ_64K, pio) || memcmp(pio, map, SZ_64K);
	free(pio);
	if (bad)
		return fault(r, 0, "the controller's and the window's first 64 KiB differ");
	return ok(r);
}

static int check_spl_crc(struct luna_diag_res *r)
{
	u32 t[3], len;
	void *buf;
	int ret;

	if (!flash || spi_flash_read(flash, SPL_TRAILER, sizeof(t), t))
		return skipped(r, "the flash did not probe or read");
	if (t[0] != SPL_TRAILER_MAGIC || t[1] > SPL_TRAILER)
		return skipped(r, "no SPL trailer: this boot loader was not written whole");
	len = t[1];
	buf = malloc(len);
	if (!buf || spi_flash_read(flash, 0, len, buf)) {
		free(buf);
		return skipped(r, "the SPL could not be read");
	}
	ret = crc32(0, buf, len) == t[2] ? ok(r) : fault(r, 0, "crc %08x, the trailer says %08x", crc32(0, buf, len),
							  t[2]);
	free(buf);
	return ret;
}

/* Each copy: crc32 of its data, then a flags byte (the redundant layout) */
static int check_env_crc(struct luna_diag_res *r)
{
	static const u32 at[2] = { CONFIG_ENV_OFFSET, CONFIG_ENV_OFFSET_REDUND };
	u8 *buf = malloc(CONFIG_ENV_SIZE);
	u32 bad = 0, i;

	if (!flash || !buf) {
		free(buf);
		return skipped(r, "the flash did not probe");
	}
	for (i = 0; i < 2; i++)
		if (spi_flash_read(flash, at[i], CONFIG_ENV_SIZE, buf) ||
		    crc32(0, buf + 5, CONFIG_ENV_SIZE - 5) != *(u32 *)buf)
			bad |= BIT(i);
	free(buf);
	if (bad == 3)
		return fault(r, bad, "both copies bad: the default env runs");
	return bad ? fault(r, bad, "copy %u's CRC bad", bad == 1 ? 1 : 2) : ok(r);
}

static int check_ethaddr(struct luna_diag_res *r)
{
	static const u8 placeholder[ARP_HLEN] = { 0x00, 0xe0, 0x4c, 0x86, 0x70, 0x01 };	/* never personalised */
	const char *s = env_get("ethaddr");
	u8 mac[ARP_HLEN];

	if (!s)
		return fault(r, 0, "ethaddr unset");
	string_to_enetaddr(s, mac);
	if (!is_valid_ethaddr(mac) || !memcmp(mac, placeholder, ARP_HLEN))
		return fault(r, 0, "ethaddr %.17s: not a unit's MAC", s);
	return ok(r);
}

static int check_identity(struct luna_diag_res *r)
{
	u32 *buf = malloc(SZ_4K), i;
	int set = 0;

	if (!flash || !buf || spi_flash_read(flash, CONFIG_LUNA_DIAG_CONFIG_OFFSET, SZ_4K, buf)) {
		free(buf);
		return skipped(r, "the config partition could not be read");
	}
	for (i = 0; i < SZ_4K / 4; i++)
		set |= buf[i] != ~0u && buf[i];
	free(buf);
	return set ? ok(r) : fault(r, 0, "the config partition at 0x%x is blank", CONFIG_LUNA_DIAG_CONFIG_OFFSET);
}

static int check_kernel(struct luna_diag_res *r, u32 bank)
{
	const char *var = bank ? "img1_kernel" : "img0_kernel";
	ulong addr = env_get_hex(var, 0);
	const struct legacy_img_hdr *hdr;

	if (!addr && bank && env_get_hex("img0_kernel", 0))
		return ok(r);		/* a single-bank layout (V2801RGW stock, our OpenWrt): no bank 1 to check */
	if (!addr)
		return skipped(r, "%s unset", var);
	hdr = (const void *)LUNA_KSEG1(CPHYSADDR(addr));
	if (!image_check_magic(hdr) || !image_check_hcrc(hdr))
		return fault(r, bank, "bank %u: no valid uImage header at %08lx", bank, addr);
	if (!image_check_dcrc(hdr))
		return fault(r, bank, "bank %u: data CRC mismatch at %08lx", bank, addr);
	return ok(r);
}

static int check_kernel0(struct luna_diag_res *r)
{
	return check_kernel(r, 0);
}

static int check_kernel1(struct luna_diag_res *r)
{
	return check_kernel(r, 1);
}

/* The committed bank boots: it must hold a kernel the checks above found valid */
static int check_boot_bank(struct luna_diag_res *r)
{
	ulong bank = env_get_ulong("sw_commit", 10, 2);

	if (bank > 1)
		return fault(r, 0, "sw_commit unset or not 0/1");
	if (res[bank ? DC_kernel1 : DC_kernel0].verdict != DV_OK)
		return fault(r, bank, "the committed bank %lu holds no valid kernel", bank);
	return ok(r);
}

/* Address-as-data then its complement, uncached: stuck data bits and aliased address lines. */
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

/*
 * Every bank (quick: the first MiB of every 4) but what must survive: the exception vectors' page, U-Boot (its
 * stack up to the top of RAM) and the record. A fault's parameter: the RAM below it, a power of two in MiB.
 */
static int check_dram(struct luna_diag_res *r)
{
	const ulong keep[][2] = {
		{ 0, SZ_4K },
		{ CPHYSADDR(gd->start_addr_sp) - SZ_1M, CPHYSADDR(gd->ram_top - 1) + 1 },
		/* where the record's cell is when the upper half aliases (the SPL accepted half the DRAM) */
		{ CONFIG_LUNA_BOOTREC_ADDR & (gd->ram_size - 1), (CONFIG_LUNA_BOOTREC_ADDR & (gd->ram_size - 1)) + SZ_4K },
	};
	ulong bad, tested = 0;
	int i, k;

	for (i = 0; i < CONFIG_NR_DRAM_BANKS && gd->dram[i].size; i++) {
		ulong at = CPHYSADDR(gd->dram[i].start), hi = at + gd->dram[i].size;

		while (at < hi) {
			ulong end = FULL ? hi : min(hi, ALIGN_DOWN(at, SZ_4M) + SZ_1M);

			for (k = 0; k < ARRAY_SIZE(keep); k++) {
				if (at >= keep[k][0] && at < keep[k][1]) {
					at = keep[k][1];
					k = -1;		/* restart: the next kept range may follow */
				} else if (keep[k][0] > at && keep[k][0] < end) {
					end = keep[k][0];
				}
			}
			if (at >= end) {
				at = FULL ? end : ALIGN_DOWN(at, SZ_4M) + SZ_4M;
				continue;
			}
			if (!dram_region_ok(at, end, &bad)) {
				REC->bad_addr = bad;
				rec_seal();
				return fault(r, bad < SZ_1M ? 0 : rounddown_pow_of_two(bad >> 20), "bad at 0x%08lx", bad);
			}
			tested += end - at;
			at = FULL ? end : ALIGN_DOWN(at, SZ_4M) + SZ_4M;
		}
	}
	return tested ? ok(r) : skipped(r, "no DRAM left to test");
}

/* The PHY's status register through the switch core's window: 0 or 0xffff is nobody answering */
static int check_eth_phy(struct luna_diag_res *r)
{
	ulong start = get_timer(0);
	u32 v;

	writel(GPHY_EN | CONFIG_LUNA_DIAG_PHY << 16 | MII_BMSR_OCP, (void *)(GPHY + 4));
	while ((v = readl((void *)(GPHY + 8))) & GPHY_BUSY)
		if (get_timer(start) > 10)
			return fault(r, 0, "PHY %d: the window stays busy", CONFIG_LUNA_DIAG_PHY);
	v &= 0xffff;
	if (!v || v == 0xffff)
		return fault(r, 0, "PHY %d: BMSR reads 0x%04x", CONFIG_LUNA_DIAG_PHY, v);
	return ok(r);
}

#define X(n) [DC_##n] = check_##n,
static int (*const check_fn[DC_COUNT])(struct luna_diag_res *r) = { LUNA_DIAG_PROPER(X) };
#undef X

/* The newest run in the log, or NULL */
static const char *last_run(void)
{
	const char *p, *run = NULL;

	for (p = log_text; p && (p = strstr(p, RUN)); p++)
		run = p;
	return run;
}

/* What the kept run says of check c: its verdict line (DV_*), DV_COUNT if it never started; *started: it did */
static int kept(const char *run, u8 c, bool *started)
{
	char key[40];
	const char *p, *line = NULL;
	int v;

	snprintf(key, sizeof(key), CHECK "%s ", luna_dc_name[c]);
	*started = false;
	for (p = run; (p = strstr(p, key)); p++) {
		if (!strncmp(p + strlen(key), "started", 7))
			*started = true;
		else
			line = p + strlen(key);
	}
	if (!line)
		return DV_COUNT;
	for (v = 0; v < DV_COUNT; v++) {
		u32 n = strlen(luna_dverdict_name[v]);
		const char *sig, *end;

		if (strncmp(line, luna_dverdict_name[v], n) || line[n] != ' ')
			continue;
		res[c].verdict = v;
		res[c].param = simple_strtoul(line + n + 1, (char **)&sig, 10);
		sig += *sig == ' ';
		end = strchrnul(sig, '\n');
		snprintf(res[c].sig, sizeof(res[c].sig), "%.*s", (int)(end - sig), sig);
		return v;
	}
	return DV_COUNT;
}

static void verdict_out(u8 c)
{
	diag_log(CHECK "%s %s %u %s", luna_dc_name[c], luna_dverdict_name[res[c].verdict], res[c].param, res[c].sig);
}

/* A run: new (the log erased first), or the kept one resumed after a reset; a finished one is shown again. */
static void run(bool fresh)
{
	struct luna_diag_res spl[DC_COUNT];
	const char *kept_run = fresh ? NULL : last_run();
	bool started;
	u8 c;

	if (kept_run && strstr(kept_run, DONE)) {
		puts("DIAG: the last run is complete, its summary follows; \"diag run\" starts a new one\n");
		for (c = 0; c < DC_COUNT; c++)
			if (kept(kept_run, c, &started) == DV_COUNT)
				luna_diag_set(&res[c], DV_SKIPPED, 0, "%s", "missing from the kept run");
		luna_diag_summary(res, console_only);
		return;
	}
	memset(spl, 0, sizeof(spl));
	luna_diag_spl_rows(spl, false);
	if (!kept_run) {
		if (flash && spi_flash_erase(flash, CONFIG_LUNA_DIAG_LOG_OFFSET, CONFIG_LUNA_DIAG_LOG_SIZE))
			puts("DIAG: the flash log could not be erased: console only\n");
		log_at = flash ? CONFIG_LUNA_DIAG_LOG_OFFSET : 0;
		diag_log(RUN "level=%s checks=%u", FULL ? "full" : "quick", DC_COUNT);
	} else {
		diag_log("DIAG RESUME after a reset, boot #%u", REC->boots);
	}
	for (c = 0; c < DC_COUNT; c++) {
		if (kept_run && kept(kept_run, c, &started) != DV_COUNT)
			continue;
		if (kept_run && started) {
			if (c == DC_wdt)
				ok(&res[c]);
			else
				luna_diag_set(&res[c], DV_HUNG, 0, "%s", "never finished: the watchdog reset it");
		} else if (luna_diag_full_row(c) && !FULL) {
			skipped(&res[c], "the full level only");
		} else {
			diag_log(CHECK "%s started", luna_dc_name[c]);
			writel(LUNA_WDT_KICK, (void *)LUNA_KSEG1(LUNA_WDT_CNT));
			writel(LUNA_WDT_MAX_WORD, (void *)LUNA_KSEG1(LUNA_WDT_CTRL));
			REC->check = LUNA_DIAG_MARK | c;
			if (luna_diag_spl_row(c))
				res[c] = spl[c];
			else
				check_fn[c](&res[c]);
		}
		verdict_out(c);
	}
	luna_diag_summary(res, emit);
	diag_log(DONE);
}

int misc_init_r(void)
{
	luna_stage(LUNA_STAGE_BOARD_R);
	flash = spi_flash_probe(CONFIG_SF_DEFAULT_BUS, CONFIG_SF_DEFAULT_CS, CONFIG_SF_DEFAULT_SPEED,
				CONFIG_SF_DEFAULT_MODE);
	if (flash)
		log_open();
	else
		puts("DIAG: flash: no answer to RDID or unknown chip: console only\n");
	printf("DIAG: boot #%u, record at 0x%08x, log at 0x%x\n", REC->boots, CONFIG_LUNA_BOOTREC_ADDR, log_at);
	report_previous();
	luna_stage(LUNA_STAGE_SELFTEST);
	run(false);
	env_set("bootdelay", "-1");	/* the unit's env would boot on: stay at the prompt, nothing saved */
	luna_stage(LUNA_STAGE_CONSOLE);
	return 0;
}

static int do_diag(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	if (argc != 2 || strcmp(argv[1], "run"))
		return CMD_RET_USAGE;
	memset(res, 0, sizeof(res));
	run(true);
	return 0;
}

U_BOOT_CMD(diag, 2, 0, do_diag, "the refurb diagnosis", "run - a new run: the log erased, every check again");
