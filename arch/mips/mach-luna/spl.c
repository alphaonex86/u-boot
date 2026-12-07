// SPDX-License-Identifier: GPL-2.0+
/*
 * Realtek Luna SPL: from reset to U-Boot proper on a trained DRAM. The watchdog is armed at the first instruction,
 * every step is announced on the UART and kept in a record at the top of the on-chip SRAM. An attempt that fails,
 * hangs or takes an exception resets the chip; the next boot finds it in the record and tries the next rung of a
 * finite ladder of safer settings. When the last rung failed, the watchdog is stopped and the report repeated.
 */
#include <image.h>
#include <init.h>
#include <serial.h>
#include <time.h>
#include <asm/global_data.h>
#include <asm/io.h>
#include <asm/sections.h>
#include <linux/delay.h>
#include <linux/log2.h>
#include <linux/sizes.h>
#include <u-boot/lz4.h>
#include <mach/luna.h>
#include <mach/luna_diag.h>

DECLARE_GLOBAL_DATA_PTR;

#define B		(&luna_spl_board)
#define REC		luna_rec
#define TC1		LUNA_KSEG1(0x18003210)	/* the second timer unit: DATA, CNT, CTRL */
#define TC_TOP		0x0fffffff
#define TC_RUN		(BIT(28) | BIT(24))
#define SOC_ID		0x180010fc
#define BOND		0x1b010008
#define PAYLOAD_BUF	0xa1000000	/* U-Boot proper as stored, read from flash */
#define PAYLOAD_MAX	SZ_4M
#define LOG_SIZE	SZ_4K
#define LOG_MAGIC	0x4c534531	/* "LSE1" */

/* What changes the record; the flash log holds the same events, replayed through the same function */
enum { EV_START, EV_STEP, EV_FAIL, EV_DONE, EV_EXHAUSTED, EV_COUNT };

struct log_slot {
	u32 magic;
	u8 ev, rung, step, fault;
	u32 detail, crc;
};

#define step_name	luna_step_name
#define fault_name	luna_fault_name
#define UART_RBR	LUNA_KSEG1(0x18002000)
#define UART_MCR	LUNA_KSEG1(0x18002010)
#define UART_LSR	LUNA_KSEG1(0x18002014)
#define UART_LOOP	BIT(4)
/* A 1 ms wait on a dead timer ends here: ~200x the loops the timer allows (two uncached reads each), well inside the
 * reset vector's 5 s watchdog */
#define ENTRY_LOOPS	1000000

static const char *const warn_name[] = { "jedec", "bond", "narrow", "log", "half", "replay", "dqs", "uart" };

static u16 cpu_mhz, mem_mhz;	/* nominal, after the bond id */
static u16 clk_words[4];	/* handed to U-Boot proper: CPU, memory, LX MHz, DRAM MiB */
static bool log_ok, failing;
static u32 chain;		/* U-Boot proper's image in DRAM (chain-loaded), else 0: from flash */

static void timer_start(void)
{
	writel(0, (void __iomem *)(TC1 + 8));
	writel(TC_TOP, (void __iomem *)TC1);
	writel(TC_RUN | B->lx_mhz, (void __iomem *)(TC1 + 8));
}

u64 notrace get_ticks(void)
{
	u32 now = readl((void __iomem *)(TC1 + 4)) & TC_TOP;

	if (now < gd->timebase_l)
		gd->timebase_h++;
	gd->timebase_l = now;
	return (u64)gd->timebase_h * (TC_TOP + 1) + now;
}

ulong notrace get_tbclk(void)
{
	return 1000000;
}

static void wdt(u32 word)
{
	writel(LUNA_WDT_KICK, (void __iomem *)LUNA_KSEG1(LUNA_WDT_CNT));
	writel(word, (void __iomem *)LUNA_KSEG1(LUNA_WDT_CTRL));
}

/* Where every boot starts: the corrective safest_rung skips the rungs this unit fails */
#define FIRST_RUNG	(IS_ENABLED(CONFIG_LUNA_FIX_SAFEST_RUNG) ? LUNA_LADDER - 1 : 0)

/* A rung: 0 is the stock setting, each next one slower; the CPU never above twice the memory clock minus 25 MHz */
static void __attribute__((mips16)) rung(u32 r, struct luna_setting *s)
{
	static const u8 mem_down[LUNA_LADDER] = { 0, 0, 3, 6, 14 };	/* x 25 MHz */
	u32 pll;

	s->nom_mem = mem_mhz;
	s->mem_mhz = max_t(int, 250, mem_mhz - 25 * mem_down[r]);
	pll = min((u32)(r >= 3 ? cpu_mhz - 100 : cpu_mhz), 2u * s->mem_mhz - 25) * B->cpu_div;
	s->cpu_mhz = clamp(pll / 25 * 25, 450u, 725u) / B->cpu_div;
	s->wscan = r >= 1;
	s->slow_spi = r >= 3;
	s->half_ok = r == LUNA_LADDER - 1 || IS_ENABLED(CONFIG_LUNA_FIX_HALF_RAM);
}

static void apply(u8 ev, u8 r, u8 step, u8 fault, u32 detail)
{
	struct luna_spl_try *t = &REC->tries[r];

	switch (ev) {
	case EV_START:
		if (r == FIRST_RUNG) {
			memset(REC->tries, 0, sizeof(REC->tries));
			REC->warn = 0;
		}
		REC->setting = r;
		REC->state = LR_RUNNING;
		t->step = LS_ENTRY;
		t->fault = LF_NONE;
		t->detail = 0;
		break;
	case EV_STEP:
		t->step = step;
		break;
	case EV_FAIL:
		t->step = step;
		t->fault = fault;
		t->detail = detail;
		REC->state = LR_FAILED;
		break;
	case EV_DONE:
		REC->state = LR_HANDED_OFF;
		REC->good = r;
		break;
	case EV_EXHAUSTED:
		REC->state = LR_EXHAUSTED;
		break;
	}
	luna_spl_seal();
}

#ifdef CONFIG_LUNA_SPL_ATTEMPT_LOG
static u32 log_next;
#define LOG_OFF	(CONFIG_LUNA_DIAG_LOG_OFFSET + CONFIG_LUNA_DIAG_LOG_SIZE - LOG_SIZE)

static u32 slot_crc(const struct log_slot *s)
{
	return crc32(0, (const void *)s, offsetof(struct log_slot, crc));
}

/* Finds the first erased slot; with replay, applies every intact slot before it. -> whether one was applied */
static bool log_scan(bool replay)
{
	struct log_slot s;
	bool any = false;

	for (log_next = 0; log_next < LOG_SIZE; log_next += sizeof(s)) {
		if (luna_spif_read(LOG_OFF + log_next, &s, sizeof(s))) {
			log_ok = false;
			return any;
		}
		if (s.magic == 0xffffffff && s.crc == 0xffffffff)
			break;
		if (replay && s.magic == LOG_MAGIC && s.crc == slot_crc(&s) && s.ev < EV_COUNT &&
		    s.rung < LUNA_LADDER) {
			apply(s.ev, s.rung, s.step, s.fault, s.detail);
			any = true;
		}
	}
	return any;
}

/* Programmed without an erase: a reset mid-write leaves a torn slot that the replay skips */
static void log_event(u8 ev, u8 r, u8 step, u8 fault, u32 detail)
{
	struct log_slot s = { LOG_MAGIC, ev, r, step, fault, detail };

	if (!log_ok)
		return;
	if (log_next + sizeof(s) > LOG_SIZE) {
		log_ok = false;
		luna_spl_warn(LW_LOG);
		return;
	}
	s.crc = slot_crc(&s);
	if (luna_spif_program(LOG_OFF + log_next, &s, sizeof(s))) {
		log_ok = false;
		luna_spl_warn(LW_LOG);
	}
	log_next += sizeof(s);
}
#else
static bool log_scan(bool replay)
{
	return false;
}

static void log_event(u8 ev, u8 r, u8 step, u8 fault, u32 detail)
{
}
#endif

static void event(u8 ev, u8 r, u8 step, u8 fault, u32 detail)
{
	apply(ev, r, step, fault, detail);
	log_event(ev, r, step, fault, detail);
}

/* Cold, printed when the SPL ends: MIPS16 (as diag_common.o) */
static void __attribute__((mips16)) report(void)
{
	struct luna_setting s;
	u32 i;

	printf("SPL-RECORD boots=%u rung=%u state=%u good=%u warn=0x%02x dram=%uMiB\n", REC->boots, REC->setting,
	       REC->state, REC->good, REC->warn, REC->dram_bytes >> 20);
	for (i = 0; i < LUNA_LADDER; i++) {
		struct luna_spl_try *t = &REC->tries[i];

		if (!t->step || t->step >= LS_COUNT || t->fault >= LF_COUNT)
			continue;
		rung(i, &s);
		printf("SPL-TRY rung=%u cpu=%u mem=%u step=%s fault=%s detail=0x%08x\n", i, s.cpu_mhz, s.mem_mhz,
		       step_name[t->step], fault_name[t->fault], t->detail);
	}
}

static void __attribute__((mips16)) summary_line(const char *line, bool bold)
{
	printf(bold ? "\033[1;97m%s\033[0m\n" : "%s\n", line);
}

/* The run ends in the SPL: the watchdog off, the report and the diagnosis' summary repeated */
static void __noreturn halt_report(const char *why)
{
	struct luna_diag_res r[IS_ENABLED(CONFIG_LUNA_DIAG) ? DC_COUNT : 1];

	writel(0, (void __iomem *)LUNA_KSEG1(LUNA_WDT_CTRL));
	luna_spl_seal();
	for (;;) {
		printf("SPL-EXHAUSTED %s; power-cycle to start again\n", why);
		report();
		if (IS_ENABLED(CONFIG_LUNA_DIAG)) {
			memset(r, 0, sizeof(r));
			luna_diag_spl_rows(r, true);
			luna_diag_summary(r, summary_line);
		}
		mdelay(10000);
	}
}

static void __noreturn exhausted(void)
{
	event(EV_EXHAUSTED, REC->setting, 0, 0, 0);
	halt_report("every rung failed");
}

void luna_spl_step(enum luna_spl_step step)
{
	wdt(LUNA_SPL_WDT_WORD);
	printf("[%s]\n", step_name[step]);
	event(EV_STEP, REC->setting, step, 0, 0);
}

void luna_spl_warn(u8 bit)
{
	REC->warn |= bit;
	luna_spl_seal();
	printf("WARN %s\n", warn_name[ilog2(bit)]);
}

void __noreturn luna_spl_fail(enum luna_spl_fault fault, u32 detail)
{
	u8 step = REC->tries[REC->setting].step;

	if (failing)
		luna_reset_chip();
	failing = true;
	printf("FAIL %s at %s, detail 0x%08x\n", fault_name[fault], step_name[step], detail);
	event(EV_FAIL, REC->setting, step, fault, detail);
	report();
	if (REC->setting + 1 >= LUNA_LADDER)
		exhausted();
	puts("resetting into the next rung\n");
	luna_reset_chip();
}

void __noreturn luna_exception(u32 cause, u32 epc, u32 badvaddr, u32 ra)
{
	printf("EXCEPTION code %u cause %08x epc %08x badvaddr %08x ra %08x\n", (cause >> 2) & 0x1f, cause, epc,
	       badvaddr, ra);
	luna_spl_fail(LF_EXC, epc);
}

/*
 * The flash id read comes before the record can open (the flash log needs the flash): counted in the SRAM record, so
 * a bus that never answers it stops after a ladder's worth of resets instead of resetting for ever. Without an SRAM
 * that survives a reset nothing can count it.
 */
/* timer_ok false: 0, never asked (every flash command waits on the timer, its delays) */
static u32 flash_id(bool timer_ok)
{
	u32 id;

	if (!luna_spl_rec_valid()) {
		memset(REC, 0, sizeof(*REC));
		REC->magic = LUNA_SPL_REC_MAGIC;
	}
	if (!timer_ok)
		return 0;
	if (REC->id_reads++ >= LUNA_LADDER)
		halt_report("the flash id read never returned");
	luna_spl_seal();
	id = luna_spif_rdid();
	REC->id_reads = 0;
	luna_spl_seal();
	return id;
}

/* How the previous boot ended decides this one's rung; a record no boot opened yet is rebuilt from the flash log */
static void open_record(bool flash_ok)
{
	bool valid = REC->boots, replayed;
	struct luna_spl_try *t;
	u32 next = 0;

	log_ok = IS_ENABLED(CONFIG_LUNA_SPL_ATTEMPT_LOG) && flash_ok && !chain;
	replayed = log_ok && log_scan(!valid);
	REC->boots++;
	luna_spl_seal();
	printf("record %s, log %s\n", valid ? "kept" : replayed ? "rebuilt from flash" : "new",
	       log_ok ? "on" : "off");
	t = &REC->tries[REC->setting];
	switch (REC->state) {
	case LR_HANDED_OFF:
		puts("U-Boot proper never relocated\n");
		event(EV_FAIL, REC->setting, LS_UBOOT, LF_HANG, 0);
		next = REC->setting + 1;
		break;
	case LR_RUNNING:
		printf("the attempt never ended: a hang or a reset at %s\n", step_name[t->step % LS_COUNT]);
		event(EV_FAIL, REC->setting, t->step, LF_HANG, 0);
		next = REC->setting + 1;
		break;
	case LR_FAILED:
		next = REC->setting + 1;
		break;
	}
	if (next < FIRST_RUNG)
		next = FIRST_RUNG;
	report();
	/* Rebuilt from flash but unable to log the next rung: the next reset would rebuild the same, so stop here */
	if (next >= LUNA_LADDER || (replayed && !log_ok))
		exhausted();
	event(EV_START, next, LS_ENTRY, 0, 0);
	if (replayed)
		luna_spl_warn(LW_REPLAY);
}

/* Raw facts before anything changes; the bond id may set the nominal clocks */
/* The CPU's loops in 1 ms of the timer; ENTRY_LOOPS: the timer never advanced */
static u32 timer_loops(void)
{
	ulong t0;
	u32 v;

	for (v = 0, t0 = timer_get_us(); timer_get_us() - t0 < 1000 && v < ENTRY_LOOPS; v++)
		;
	return v;
}

static void entry(u32 loops)
{
	u32 v, id;

	printf("MCR 0x%08x SOC 0x%08x CPU PLL 0x%08x SRAM 0x%08x/0x%08x\n", readl((void *)LUNA_KSEG1(0x18001000)),
	       readl((void *)LUNA_KSEG1(SOC_ID)), readl((void *)LUNA_KSEG1(0x18000208)),
	       readl((void *)LUNA_KSEG1(0x18004000)), readl((void *)LUNA_KSEG1(0x18004004)));
	printf("efuse 3 0x%08x 4 0x%08x 5 0x%08x\n", luna_efuse(3), luna_efuse(4), luna_efuse(5));
	cpu_mhz = B->cpu_mhz;
	mem_mhz = B->mem_mhz;
	if (B->bonds) {
		v = readl((void *)LUNA_KSEG1(BOND));
		writel(v | B->bond_en, (void *)LUNA_KSEG1(BOND));
		id = readl((void *)LUNA_KSEG1(BOND)) & 0x1f;
		writel(v, (void *)LUNA_KSEG1(BOND));
		if (id >= B->nbonds) {
			printf("bond 0x%02x: past the table\n", id);
			luna_spl_warn(LW_BOND);
		} else {
			const u16 *r = B->bonds[id];

			printf("bond 0x%02x: type 0x%04x cpu %u mem %u last 0x%04x\n", id, r[1], r[2], r[3], r[5]);
			if (r[1] != B->bond_type) {
				luna_spl_warn(LW_BOND);
			} else {
				cpu_mhz = r[2];
				mem_mhz = r[3];
			}
		}
	}
	printf("%u loops in 1 ms\n", loops);
	if (loops >= ENTRY_LOOPS)
		luna_spl_fail(LF_POLL, loops);	/* the timer never advanced */
}

/* The UART answers itself in loopback; a dead one is only recorded, the boot goes on */
/* A register is its word's first byte (big-endian): byte accesses, as the console driver's */
static bool uart_loopback(void)
{
	u8 mcr = readb((void __iomem *)UART_MCR);
	bool ok = false;
	u32 i;

	writeb(mcr | UART_LOOP, (void __iomem *)UART_MCR);
	writeb(0x5a, (void __iomem *)UART_RBR);
	for (i = 0; i < 100000 && !ok; i++)
		ok = (readb((void __iomem *)UART_LSR) & 1) && readb((void __iomem *)UART_RBR) == 0x5a;
	writeb(mcr, (void __iomem *)UART_MCR);
	return ok;
}

/* U-Boot proper's image from off: from DRAM when chain-loaded, else from flash */
static int fetch(u32 off, void *buf, size_t len)
{
	if (!chain)
		return luna_spif_read(CONFIG_LUNA_SPL_PAYLOAD_OFFS + off, buf, len);
	memcpy(buf, (void *)(chain + off), len);
	return 0;
}

static void __noreturn load(void)
{
	struct legacy_img_hdr h;
	void *dst;
	size_t out = SZ_8M;
	u32 size, crc;
	int ret;

	wdt(LUNA_WDT_MAX_WORD);
	if (fetch(0, &h, sizeof(h)))
		luna_spl_fail(LF_SPI, CONFIG_LUNA_SPL_PAYLOAD_OFFS);
	if (be32_to_cpu(h.ih_magic) != IH_MAGIC)
		luna_spl_fail(LF_PAYLOAD, be32_to_cpu(h.ih_magic));
	crc = be32_to_cpu(h.ih_hcrc);
	h.ih_hcrc = 0;
	if (crc32(0, (void *)&h, sizeof(h)) != crc)
		luna_spl_fail(LF_PAYLOAD, crc);
	size = be32_to_cpu(h.ih_size);
	if (size > PAYLOAD_MAX)
		luna_spl_fail(LF_PAYLOAD, size);
	if (fetch(sizeof(h), (void *)PAYLOAD_BUF, size))
		luna_spl_fail(LF_SPI, CONFIG_LUNA_SPL_PAYLOAD_OFFS + sizeof(h));
	crc = crc32(0, (void *)PAYLOAD_BUF, size);
	printf("U-Boot proper: %u bytes, data crc 0x%08x, header says 0x%08x\n", size, crc, be32_to_cpu(h.ih_dcrc));
	if (crc != be32_to_cpu(h.ih_dcrc))		/* the same buffer twice: DRAM if it moves, else flash */
		luna_spl_fail(crc32(0, (void *)PAYLOAD_BUF, size) == crc ? LF_PAYLOAD : LF_RAM, crc);
	dst = (void *)(be32_to_cpu(h.ih_load) | 0xa0000000);
	if (h.ih_comp == IH_COMP_LZ4) {
		ret = ulz4fn((void *)PAYLOAD_BUF, size, dst, &out);
		if (ret)
			luna_spl_fail(LF_PAYLOAD, ret);
	} else if (h.ih_comp == IH_COMP_NONE) {
		memcpy(dst, (void *)PAYLOAD_BUF, size);
	} else {
		luna_spl_fail(LF_PAYLOAD, h.ih_comp);
	}
	event(EV_DONE, REC->setting, LS_LOAD, 0, 0);
	report();
	printf("SPL-OK rung=%u entry 0x%08x\n", REC->setting, be32_to_cpu(h.ih_ep));
	/* Still armed: U-Boot proper stops it once relocated (accept_spl), so a hang before that resets the chip */
	wdt(LUNA_WDT_MAX_WORD);
	cctl(CCTL_ALL);
	((void (*)(void *))be32_to_cpu(h.ih_ep))(clk_words);
	for (;;)
		;
}

void board_init_f(ulong dummy)
{
	struct luna_setting s;
	bool uart_ok;
	u32 id, loops;

	memset(__bss_start, 0, __bss_end - __bss_start);
	if (readl((void __iomem *)LUNA_SPL_CHAIN) == LUNA_SPL_CHAIN_MAGIC)
		chain = readl((void __iomem *)(LUNA_SPL_CHAIN + 4));
	writel(0, (void __iomem *)LUNA_SPL_CHAIN);	/* one boot only: a reset after it boots from flash */
	timer_start();
	gd->baudrate = CONFIG_BAUDRATE;
	serial_init();
	gd->flags |= GD_FLG_HAVE_CONSOLE;
	printf("\nLuna SPL %s\n", B->name);
	if (chain)
		printf("chain-loaded: U-Boot proper from RAM 0x%08x\n", chain);	/* the flash never written */
	uart_ok = !IS_ENABLED(CONFIG_LUNA_DIAG) || uart_loopback();
	loops = timer_loops();
	id = flash_id(loops < ENTRY_LOOPS);
	open_record(id == B->jedec);
	if (!uart_ok)
		luna_spl_warn(LW_UART);
	luna_spl_step(LS_ENTRY);
	entry(loops);
	luna_spl_step(LS_SPIF);
	printf("flash id 0x%06x, the board's 0x%06x\n", id, B->jedec);
	if (!id || id == 0xffffff)
		luna_spl_fail(LF_SPI, id);
	if (id != B->jedec)
		luna_spl_warn(LW_JEDEC);
	rung(REC->setting, &s);
	printf("rung %u: cpu %u mem %u MHz%s%s%s\n", REC->setting, s.cpu_mhz, s.mem_mhz, s.wscan ? ", write tap scan" : "",
	       s.slow_spi ? ", SPI-F at reset clock" : "", s.half_ok ? ", half size accepted" : "");
	clk_words[0] = cpu_to_be16(s.cpu_mhz);
	clk_words[1] = cpu_to_be16(s.mem_mhz);
	clk_words[2] = cpu_to_be16(B->lx_mhz);
	luna_run(B->seq, &s);
	clk_words[3] = cpu_to_be16(REC->dram_bytes >> 20);
	luna_spl_step(LS_LOAD);
	load();
}
