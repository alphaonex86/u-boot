/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Realtek Luna (RTL9601D/RTL9602C) SPL. A board is data: one ordered list of operations from reset to a trained DRAM
 * (struct luna_op), its clocks and its bond-id table. The record of the boot attempts lives at the top of the on-chip
 * SRAM; with CONFIG_LUNA_SPL_ATTEMPT_LOG its events are also appended to flash, so a reset that loses the SRAM still
 * advances the ladder.
 */
#ifndef __MACH_LUNA_SPL_H
#define __MACH_LUNA_SPL_H

#define LUNA_SRAM		0xbf000000	/* uncached; 32 KiB used */
#define LUNA_SRAM_MAP		0x1f000001	/* segment base 0x1f000000, enabled */
#define LUNA_SRAM_SEG0		0x18004000	/* base, size code at +4 */
#define LUNA_SRAM_UNMAP		0x18001300	/* the DRAM controller's copy of the segment */
#define LUNA_SPL_REC		0xbf007f00	/* the record; the stack grows down from it */
/*
 * Chain-load from a running boot loader: LUNA_SPL_CHAIN_MAGIC here, then the uncached DRAM address of U-Boot proper's
 * legacy image. The SPL consumes it at entry, takes U-Boot proper from there instead of flash and never writes flash.
 */
#define LUNA_SPL_CHAIN		0xbf007ff0
#define LUNA_SPL_CHAIN_MAGIC	0x4c52414d	/* "LRAM" */
/* Enable, scale 0, phase 1 of 32 ticks of 2^25 LX clocks: 5.4 s at LX 200 MHz, longer than any step */
#define LUNA_SPL_WDT_WORD	0x87c00000

#ifndef __ASSEMBLY__
#include <linux/stddef.h>
#include <linux/types.h>
#include <u-boot/crc.h>

enum luna_op_kind {
	LO_END,
	LO_SPIF,	/* write val, skipped on a rung that keeps the SPI-F at its reset clock */
	LO_STEP,	/* val: enum luna_spl_step reached */
	LO_W,		/* write val */
	LO_RMW,		/* replace the mask's bits by val's */
	LO_FILL,	/* write val to mask (a count) words from addr */
	LO_POLL,	/* wait until (read & mask) == val, at most 10 ms, else the step's fault, detail the last read */
	LO_DELAY,	/* val microseconds */
	LO_SHOW,	/* print mask (a count) words from addr: raw evidence */
	LO_CPU_PLL,	/* the CPU PLL for the attempt's setting */
	LO_MEM_PLL,	/* the memory PLL for the attempt's setting */
	LO_GO,		/* MCR (addr) = val with bit 14, which the controller clears once the DRAM is initialised */
	LO_MRS,		/* a mode register: DMCR = val, then its busy bit polled */
	LO_DTR0,	/* DTR0 = val, refresh interval rescaled to the attempt's memory clock */
	LO_ZQ,		/* one ZQ calibration of the program val, refresh off around it (DMCR = mask) */
	LO_PHY,		/* re-latch the DRAM PHY's delay registers */
	LO_TRAIN,	/* the DQ read windows (and write tap, DQS enable when the setting/board asks) */
	LO_TEST,	/* the DRAM data bus, address bus and size */
	LO_HOOK,	/* the board's hook(val) */
};

struct luna_op {
	u32 kind, addr, mask, val;
};

#define OP_STEP(s)		{ LO_STEP, 0, 0, s }
#define OP_W(a, v)		{ LO_W, a, 0, v }
#define OP_SPIF(a, v)		{ LO_SPIF, a, 0, v }
#define OP_RMW(a, m, v)		{ LO_RMW, a, m, v }
#define OP_FILL(a, n, v)	{ LO_FILL, a, n, v }
#define OP_POLL(a, m, v)	{ LO_POLL, a, m, v }
#define OP_DELAY(us)		{ LO_DELAY, 0, 0, us }
#define OP_SHOW(a, n)		{ LO_SHOW, a, n, 0 }
#define OP_CPU_PLL		{ LO_CPU_PLL, 0, 0, 0 }
#define OP_MEM_PLL		{ LO_MEM_PLL, 0, 0, 0 }
#define OP_GO(v)		{ LO_GO, 0x18001000, 0, v }
#define OP_MRS(v)		{ LO_MRS, 0, 0, v }
#define OP_DTR0(v)		{ LO_DTR0, 0, 0, v }
#define OP_ZQ(dmcr, v)		{ LO_ZQ, 0, dmcr, v }
#define OP_PHY			{ LO_PHY, 0, 0, 0 }
#define OP_TRAIN		{ LO_TRAIN, 0, 0, 0 }
#define OP_TEST			{ LO_TEST, 0, 0, 0 }
#define OP_HOOK(v)		{ LO_HOOK, 0, 0, v }
#define OP_END			{ LO_END, 0, 0, 0 }

struct luna_spl_board {
	const char *name;
	const struct luna_op *seq;	/* reset to trained DRAM */
	void (*hook)(u32 arg);		/* what a list cannot say (an efuse-derived trim); NULL: none */
	/*
	 * The chip's bond-id table as its stock boot loader holds it, indexed by the id: 6 words, [1] the chip type
	 * (0x4e41 "NA": no such bond), [2]/[3] CPU/memory MHz for that type, [5] unknown, shown. NULL: no bond id.
	 */
	const u16 (*bonds)[6];
	u8 nbonds;
	u32 bond_en;			/* bits set in 0x1b010008 while the id is read */
	u16 bond_type;			/* the type this board's tables are for */
	u16 cpu_mhz, mem_mhz;		/* nominal; a bond row of the board's type overrides them */
	u16 lx_mhz;			/* the bus clock as the stock boot loader counts it: UART and timer divisors */
	u8 cpu_div;			/* the CPU runs at its PLL / cpu_div (1, 2 or 4) */
	u32 mpll_pi[3];			/* 0x18000234 below 475 MHz, to 550 MHz, above */
	u32 mpll_cp;			/* 0x18000238 (bit 30 set from 300 MHz) */
	u8 wtap;			/* the DQ write tap the stock firmware settles on */
	u8 dqs_en;			/* its DQS enable delay (0x180015d0..dc, one per byte); 0: the PHY has none */
	u32 dram_bytes;
	u32 jedec;			/* the SPI-NOR's RDID answer */
};

extern const struct luna_spl_board luna_spl_board;

#define LUNA_MONITORS_OFF \
	OP_W(0x18005100, 0), OP_W(0x18005200, 0), OP_W(0x18005210, 0), OP_W(0x18005220, 0), OP_W(0x18005230, 0), \
	OP_W(0x18005240, 0), OP_W(0x18005250, 0), OP_W(0x18005260, 0), OP_W(0x18005270, 0), OP_W(0x18005280, 0), \
	OP_W(0x18005290, 0), OP_W(0x180052a0, 0)

/* Steps of an attempt, in order; the record keeps the last one started */
enum luna_spl_step {
	LS_NONE, LS_ENTRY, LS_SPIF, LS_PRE, LS_CPU_PLL, LS_CLK, LS_MEM_PLL, LS_DRAM, LS_ZQ, LS_TRAIN, LS_TEST,
	LS_FINAL, LS_LOAD, LS_UBOOT, LS_COUNT
};

/* How an attempt ended; a hang or a reset has no code of its own: the next boot finds the attempt still running */
enum luna_spl_fault {
	LF_NONE, LF_HANG, LF_EXC, LF_POLL, LF_GO, LF_MRS, LF_ZQ, LF_DQ, LF_LANE, LF_DATA, LF_ADDR, LF_SPI,
	LF_PAYLOAD, LF_RAM, LF_COUNT
};

/* A ladder rung: each reset moves one rung down, none is tried twice in a run */
struct luna_setting {
	u16 cpu_mhz, mem_mhz;
	u16 nom_mem;		/* the memory clock the board's timings are written for */
	bool wscan;		/* scan the write tap too */
	bool slow_spi;		/* leave the SPI-F at its reset clock */
	bool half_ok;		/* boot on half the DRAM if the upper half aliases */
};

#define LUNA_LADDER	5

struct luna_spl_try {
	u8 step, fault;		/* last step started, how it ended */
	u32 detail;
};

/* HANDED_OFF found at reset: U-Boot proper never relocated, which ACCEPTED (set by U-Boot proper) would say */
enum luna_spl_state { LR_RUNNING = 1, LR_FAILED, LR_HANDED_OFF, LR_ACCEPTED, LR_EXHAUSTED };

#define LUNA_SPL_REC_MAGIC	0x4c535031	/* "LSP1" */

struct luna_spl_rec {
	u32 magic;
	u32 boots;			/* boots seen by this record */
	u8 setting, state, good, warn;	/* rung of this attempt, enum luna_spl_state, rung last handed off, warnings */
	u32 dram_bytes;			/* what the size probe accepted, read by U-Boot proper */
	u32 id_reads;			/* boots in a row whose flash id read never returned */
	struct luna_spl_try tries[LUNA_LADDER];
	u32 crc;			/* crc32 of every field above */
};

/* Warnings: kept in the record, none stops the boot */
#define LW_JEDEC	BIT(0)	/* the flash answers another id than the board's */
#define LW_BOND		BIT(1)	/* the bond id names another chip type than the board's */
#define LW_NARROW	BIT(2)	/* a DQ read window narrower than 4 taps */
#define LW_LOG		BIT(3)	/* the flash attempt log is full, unreadable or refused a write */
#define LW_HALF		BIT(4)	/* booted on half the DRAM */
#define LW_REPLAY	BIT(5)	/* the SRAM record was lost: rebuilt from the flash log */
#define LW_DQS		BIT(6)	/* the DQS enable delay moved off the board's value */
#define LW_UART		BIT(7)	/* the UART's loopback byte never came back: this console may be silent */

#define luna_rec	((struct luna_spl_rec *)LUNA_SPL_REC)

static inline u32 luna_spl_rec_crc(void)
{
	return crc32(0, (const void *)luna_rec, offsetof(struct luna_spl_rec, crc));
}

/* Shared with U-Boot proper, which accepts the hand-off and takes the DRAM size from it */
static inline bool luna_spl_rec_valid(void)
{
	return luna_rec->magic == LUNA_SPL_REC_MAGIC && luna_rec->crc == luna_spl_rec_crc();
}

static inline void luna_spl_seal(void)
{
	luna_rec->crc = luna_spl_rec_crc();
}

/* spl.c */
void luna_spl_step(enum luna_spl_step step);
void __noreturn luna_spl_fail(enum luna_spl_fault fault, u32 detail);
void luna_spl_warn(u8 bit);

/* spl_dram.c */
void luna_run(const struct luna_op *op, const struct luna_setting *s);
u32 luna_efuse(u32 idx);

/* spl_spif.c: the flash by programmed I/O */
u32 luna_spif_rdid(void);
int luna_spif_read(u32 off, void *buf, u32 len);
int luna_spif_program(u32 off, const void *buf, u32 len);
#endif

#endif
