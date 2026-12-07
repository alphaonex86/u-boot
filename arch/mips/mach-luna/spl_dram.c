// SPDX-License-Identifier: GPL-2.0+
/*
 * Luna SPL: runs a board's operation list for one rung of the ladder, finds the DQ read windows (and, when asked,
 * the write tap and the DQS enable delay), then tests the data bus and the size. Every wait is bounded and names
 * what it waited for.
 */
#include <init.h>
#include <time.h>
#include <asm/io.h>
#include <linux/delay.h>
#include <linux/log2.h>
#include <linux/sizes.h>
#include <mach/luna.h>
#include <mach/luna_spl.h>

#define B		(&luna_spl_board)
#define MCR		0x18001000
#define MCR_GO		BIT(14)
#define DMCR		0x1800101c
#define DMCR_BUSY	BIT(31)
#define DMCR_DIS_REF	BIT(24)
#define DTR0		0x18001008
#define DTR0_REFI	GENMASK(11, 8)
#define ZQ_CTRL		0x18001094
#define ZQ_STATUS	0x18001098
#define ZQ_FAIL		BIT(29)
#define SYNC_WB		0x18001038
#define PHY_CTRL	0x18001500
#define DQ_DLY		0x18001510	/* 32: rising DQ0..15, falling DQ0..15; write tap [28:24], max, center, min */
#define DQS_EN		0x180015d0	/* 4, one delay per byte */
#define CPU_CKSE	0x18000044
#define CPU_PLL		0x18000208
#define MPLL_CTRL	0x18000244
#define MPLL_PI		0x18000234
#define MPLL_CP		0x18000238
#define MPLL_LF		0x1800023c
#define MPLL_N		0x18000240
#define EFUSE_CMD	0x1b00001c
#define EFUSE_DATA	0x1b000020
#define EFUSE_BUSY	BIT(16)
#define POLL_MS		10
#define TEST_BASE	0xa0000000
#define PAT_WORDS	64
#define TAPS		32
#define DQ_REGS		32
#define NARROW		4
#define LANE0		0x00ff00ff	/* data bits of DQ0..7 on both edges */
#define LANE1		0xff00ff00

static u32 rd(u32 a)
{
	return readl((void __iomem *)LUNA_KSEG1(a));
}

static void wr(u32 a, u32 v)
{
	writel(v, (void __iomem *)LUNA_KSEG1(a));
}

static u32 poll(u32 a, u32 mask, u32 val, enum luna_spl_fault fault)
{
	ulong start = get_timer(0);
	u32 v;

	while (((v = rd(a)) & mask) != val) {
		if (get_timer(start) > POLL_MS) {
			printf("0x%08x & 0x%08x never 0x%08x: 0x%08x\n", a, mask, val, v);
			luna_spl_fail(fault, a);
		}
	}
	return v;
}

/* An indirect read of the chip's fuse words */
u32 luna_efuse(u32 idx)
{
	wr(EFUSE_CMD, ((rd(EFUSE_CMD) & 0xffff0000) | idx | BIT(16)) & ~BIT(17));
	return poll(EFUSE_DATA, EFUSE_BUSY, 0, LF_POLL);
}

static void cpu_pll(const struct luna_setting *s)
{
	u32 val = (s->cpu_mhz * B->cpu_div / 25 - 2) | ilog2(B->cpu_div) << 6;

	printf("CPU PLL 0x%08x -> 0x%08x (%u MHz)\n", rd(CPU_PLL), val, s->cpu_mhz);
	wr(CPU_CKSE, 0);
	udelay(1);
	wr(CPU_PLL, val);
	udelay(40);
	wr(CPU_CKSE, 4);
	udelay(1);
	printf("CPU PLL 0x%08x, the CPU runs\n", rd(CPU_PLL));
}

/* Indexed by (MHz - 250) / 25 */
static const u32 mpll_lf[] = {
	0x26222400, 0x26222400, 0x26222520, 0x26222520, 0x26222520, 0x26622520, 0x26622520, 0x26a23720,
	0x26a23720, 0x26a23740, 0x26a23740, 0x26a33840, 0x26a33840, 0x26a33860, 0x26a33860,
};

static void mem_pll(const struct luna_setting *s)
{
	u32 i = (s->mem_mhz - 250) / 25;

	wr(MPLL_CTRL, 0);
	wr(MPLL_PI, B->mpll_pi[i < 9 ? 0 : i < 13 ? 1 : 2]);
	wr(MPLL_CP, B->mpll_cp | (i >= 2 ? BIT(30) : 0));
	wr(MPLL_LF, mpll_lf[i]);
	wr(MPLL_N, (s->mem_mhz * 2 / 25 - 2) << 24 | 0x0f0000);
	wr(0x18000248, 0);
	wr(0x1800024c, 0);
	wr(MPLL_CTRL, 0x3f);
	udelay(200);
	printf("MEM PLL %u MHz: 0x%08x 0x%08x 0x%08x 0x%08x ctrl 0x%08x\n", s->mem_mhz, rd(MPLL_PI), rd(MPLL_CP),
	       rd(MPLL_LF), rd(MPLL_N), rd(MPLL_CTRL));
}

static void mrs(u32 v)
{
	wr(DMCR, v);
	poll(DMCR, DMCR_BUSY, 0, LF_MRS);
}

/* The PHY latches its delay registers on this sequence */
static void phy_update(void)
{
	mrs(rd(DMCR) & ~DMCR_BUSY);
	wr(PHY_CTRL, 0x80000020);
	udelay(1);
	wr(PHY_CTRL, 0x80000030);
}

/* The refresh interval is a count of memory clocks: scaled to a slower clock, so the rows are still refreshed in time */
static u32 dtr0(u32 v, const struct luna_setting *s)
{
	u32 refi = ((v & DTR0_REFI) >> 8) + 1;

	refi = refi * s->mem_mhz / s->nom_mem;
	return (v & ~DTR0_REFI) | (refi ? refi - 1 : 0) << 8;
}

static void zq(u32 dmcr, u32 prog)
{
	u32 st;

	wr(DMCR, dmcr | DMCR_DIS_REF);
	wr(ZQ_CTRL, prog | BIT(31));
	poll(ZQ_CTRL, BIT(31), 0, LF_ZQ);
	st = rd(ZQ_STATUS);
	wr(DMCR, dmcr);
	printf("ZQ 0x%08x: odt p %u n %u, ocd p %u n %u%s\n", st, st >> 27 & 3, st >> 25 & 3, st >> 23 & 3,
	       st >> 21 & 3, st & ZQ_FAIL ? ", FAILED" : "");
	if (st & ZQ_FAIL)
		luna_spl_fail(LF_ZQ, st);
}

static u32 pat(u32 i)
{
	u32 v = (i >> 1) * 0x9e3779b9 ^ 0x5aa5c33c;

	return i & 1 ? ~v : v;
}

/* Data bits that read back wrong from a burst of complementary pairs */
static u32 pattern_fails(void)
{
	u32 i, fail = 0;

	for (i = 0; i < PAT_WORDS; i++)
		writel(pat(i), (void __iomem *)(TEST_BASE + 4 * i));
	wr(SYNC_WB, BIT(31));
	poll(SYNC_WB, BIT(31), 0, LF_POLL);
	for (i = 0; i < PAT_WORDS; i++)
		fail |= readl((void __iomem *)(TEST_BASE + 4 * i)) ^ pat(i);
	return fail;
}

/* A DQ delay register's data bit: rising DQ k is bit 16 + k of a word, falling DQ k bit k */
static u32 dq_bit(u32 k)
{
	return BIT(k ^ 16);
}

static void set_dq(u32 w, const u8 *lo, const u8 *hi)
{
	u32 k;

	for (k = 0; k < DQ_REGS; k++)
		wr(DQ_DLY + 4 * k, w << 24 | hi[k] << 16 | ((lo[k] + hi[k]) / 2) << 8 | lo[k]);
	phy_update();
}

/*
 * Every read tap at write tap w: pass[r] holds the data bits that read right at tap r. Each register's window is
 * its longest passing run; returns the narrowest width over the registers, 0 when one has none.
 */
static u32 scan(u32 w, u32 *pass, u8 *lo, u8 *hi)
{
	u8 t[DQ_REGS];
	u32 k, r, narrowest = TAPS;

	for (r = 0; r < TAPS; r++) {
		memset(t, r, sizeof(t));
		set_dq(w, t, t);
		pass[r] = ~pattern_fails();
	}
	for (k = 0; k < DQ_REGS; k++) {
		u32 best = 0, run = 0;

		lo[k] = 1;
		hi[k] = 0;
		for (r = 0; r < TAPS; r++) {
			run = pass[r] & dq_bit(k) ? run + 1 : 0;
			if (run > best) {
				best = run;
				lo[k] = r + 1 - run;
				hi[k] = r;
			}
		}
		narrowest = min(narrowest, best);
	}
	return narrowest;
}

static void print_map(u32 w, const u32 *pass, const u8 *lo, const u8 *hi)
{
	u32 k, r;

	printf("DQ read windows at write tap %u ('+' passes), register: taps 0..31\n", w);
	for (k = 0; k < DQ_REGS; k++) {
		printf("%s%2u ", k < 16 ? "r" : "f", k % 16);
		for (r = 0; r < TAPS; r++)
			putc(pass[r] & dq_bit(k) ? '+' : '.');
		if (lo[k] <= hi[k])
			printf(" %u..%u\n", lo[k], hi[k]);
		else
			puts(" NONE\n");
	}
}

static void set_dqs(u32 v)
{
	u32 i;

	for (i = 0; i < 4; i++)
		wr(DQS_EN + 4 * i, v * 0x01010101);
}

static void train(const struct luna_setting *s)
{
	u32 pass[TAPS], best_pass[TAPS], w, k, v, width, best = 0, best_w = B->wtap, dead = 0, fails;
	u8 lo[DQ_REGS], hi[DQ_REGS], best_lo[DQ_REGS], best_hi[DQ_REGS];

	if (B->dqs_en)
		set_dqs(B->dqs_en);
	for (w = s->wscan ? 0 : B->wtap; w < TAPS; w += 2) {
		width = scan(w, pass, lo, hi);
		if (width > best || (w == B->wtap && width == best)) {
			best = width;
			best_w = w;
			memcpy(best_pass, pass, sizeof(pass));
			memcpy(best_lo, lo, sizeof(lo));
			memcpy(best_hi, hi, sizeof(hi));
		}
		if (!s->wscan)
			break;
	}
	if (!best && B->dqs_en) {
		puts("no window on some DQ at the board's DQS enable delay: scanning it\n");
		for (v = 0; v < TAPS && !best; v += 2) {
			set_dqs(v);
			best = scan(best_w, best_pass, best_lo, best_hi);
			printf("DQS enable %u: narrowest window %u\n", v, best);
		}
		if (best) {
			luna_spl_warn(LW_DQS);
		} else {
			set_dqs(B->dqs_en);
			scan(best_w, best_pass, best_lo, best_hi);
		}
	}
	print_map(best_w, best_pass, best_lo, best_hi);
	for (k = 0; k < DQ_REGS; k++)
		if (best_lo[k] > best_hi[k])
			dead |= dq_bit(k);
	if ((dead & LANE0) == LANE0 || (dead & LANE1) == LANE1)
		luna_spl_fail(LF_LANE, dead);
	if (dead)
		luna_spl_fail(LF_DQ, dead);
	if (best < NARROW)
		luna_spl_warn(LW_NARROW);
	set_dq(best_w, best_lo, best_hi);
	fails = pattern_fails();
	printf("trained: write tap %u, narrowest read window %u, pattern %s\n", best_w, best, fails ? "FAILS" : "passes");
	if (fails)
		luna_spl_fail(LF_DATA, fails);
}

/* Walking one and zero over the data bus, then the size: what the DRAM keeps apart up to twice the board's size */
static void test(const struct luna_setting *s)
{
	u32 b, bad = 0, size;

	for (b = 0; b < 32; b++) {
		writel(BIT(b), (void __iomem *)TEST_BASE);
		writel(~BIT(b), (void __iomem *)(TEST_BASE + 4));
		bad |= readl((void __iomem *)TEST_BASE) ^ BIT(b);
		writel(~BIT(b), (void __iomem *)TEST_BASE);
		writel(BIT(b), (void __iomem *)(TEST_BASE + 4));
		bad |= readl((void __iomem *)TEST_BASE) ^ ~BIT(b);
	}
	printf("data bus: %s 0x%08x\n", bad ? "FAILING bits" : "ok", bad);
	if (bad)
		luna_spl_fail(LF_DATA, bad);
	size = get_ram_size((long *)TEST_BASE, 2 * B->dram_bytes);
	printf("size: %u MiB found, %u MiB on the board\n", size >> 20, B->dram_bytes >> 20);
	if (size < B->dram_bytes) {
		if (!s->half_ok || size != B->dram_bytes / 2)
			luna_spl_fail(LF_ADDR, size);
		luna_spl_warn(LW_HALF);
	}
	luna_rec->dram_bytes = min(size, B->dram_bytes);
	luna_spl_seal();
}

void luna_run(const struct luna_op *op, const struct luna_setting *s)
{
	u32 i;

	for (; op->kind != LO_END; op++) {
		switch (op->kind) {
		case LO_STEP:
			luna_spl_step(op->val);
			break;
		case LO_SPIF:
			if (s->slow_spi)
				break;
			fallthrough;
		case LO_W:
			wr(op->addr, op->val);
			break;
		case LO_RMW:
			wr(op->addr, (rd(op->addr) & ~op->mask) | op->val);
			break;
		case LO_FILL:
			for (i = 0; i < op->mask; i++)
				wr(op->addr + 4 * i, op->val);
			break;
		case LO_POLL:
			poll(op->addr, op->mask, op->val, LF_POLL);
			break;
		case LO_DELAY:
			udelay(op->val);
			break;
		case LO_SHOW:
			for (i = 0; i < op->mask; i++)
				printf("0x%08x = 0x%08x\n", op->addr + 4 * i, rd(op->addr + 4 * i));
			break;
		case LO_CPU_PLL:
			if (IS_ENABLED(CONFIG_LUNA_FIX_CPU_RESET_CLOCK))
				puts("CPU PLL kept at its reset clock (corrective)\n");
			else
				cpu_pll(s);
			break;
		case LO_MEM_PLL:
			mem_pll(s);
			break;
		case LO_GO:
			wr(op->addr, op->val | MCR_GO);
			poll(op->addr, MCR_GO, 0, LF_GO);
			break;
		case LO_MRS:
			mrs(op->val);
			break;
		case LO_DTR0:
			wr(DTR0, dtr0(op->val, s));
			break;
		case LO_ZQ:
			zq(op->mask, op->val);
			break;
		case LO_PHY:
			phy_update();
			break;
		case LO_TRAIN:
			train(s);
			break;
		case LO_TEST:
			test(s);
			break;
		case LO_HOOK:
			B->hook(op->val);
			break;
		default:
			printf("unknown operation %u\n", op->kind);
			luna_spl_fail(LF_POLL, op->kind);
		}
	}
}
