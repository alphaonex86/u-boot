/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Realtek Luna (RTL960x) SPI-F controller, programmed I/O, shared by the SPI driver and the SPL. SFCSR +0x08:
 * bit 31/30 chip select 0/1 (active low), [29:28] bytes per SFDR access - 1, bit 27 ready, [26:25] I/O width,
 * bit 11/10 chip select status, bit 4 idle. SFDR +0x0c carries data MSB first. Single I/O, one byte per access.
 */
#ifndef __MACH_LUNA_SPIF_H
#define __MACH_LUNA_SPIF_H

#include <log.h>
#include <time.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/errno.h>

#define LUNA_SPIF_BASE		0x18001200
#define SFCSR			0x08
#define SFCSR_CSB0		BIT(31)
#define SFCSR_CSB1		BIT(30)
#define SFCSR_LEN		GENMASK(29, 28)
#define SFCSR_RDY		BIT(27)
#define SFCSR_IO_WIDTH		GENMASK(26, 25)
#define SFCSR_CSB0_STS		BIT(11)
#define SFCSR_CSB1_STS		BIT(10)
#define SFCSR_IDLE		BIT(4)
#define SFDR			0x0c
#define SFCSR_TIMEOUT_MS	20

static inline int luna_spif_wait(void __iomem *regs, u32 bits, bool set)
{
	ulong start = get_timer(0);

	for (;;) {
		u32 v = readl(regs + SFCSR) & bits;

		if (set ? v == bits : v != bits)
			return 0;
		if (get_timer(start) > SFCSR_TIMEOUT_MS) {
			log_err("SPI-F: SFCSR 0x%08x never %s 0x%08x\n", readl(regs + SFCSR), set ? "had" : "left", bits);
			return -ETIMEDOUT;
		}
	}
}

static inline int luna_spif_cs_release(void __iomem *regs)
{
	u32 v = readl(regs + SFCSR);

	writel(v & ~(SFCSR_CSB0 | SFCSR_CSB1), regs + SFCSR);
	ndelay(200);
	writel(v | SFCSR_CSB0 | SFCSR_CSB1, regs + SFCSR);
	ndelay(200);
	return luna_spif_wait(regs, SFCSR_CSB0_STS | SFCSR_CSB1_STS | SFCSR_RDY | SFCSR_IDLE, true);
}

static inline int luna_spif_cs_assert(void __iomem *regs)
{
	int ret = luna_spif_wait(regs, SFCSR_RDY | SFCSR_IDLE, true);

	if (!ret)
		ret = luna_spif_cs_release(regs);
	if (ret)
		return ret;
	writel(readl(regs + SFCSR) & ~(SFCSR_CSB0 | SFCSR_LEN | SFCSR_IO_WIDTH), regs + SFCSR);
	return luna_spif_wait(regs, SFCSR_CSB0_STS | SFCSR_CSB1_STS, false);
}

/* One byte each way of a half-duplex transfer: out when in is NULL */
static inline int luna_spif_byte(void __iomem *regs, const u8 *out, u8 *in)
{
	if (out)
		writel((u32)*out << 24, regs + SFDR);
	else
		*in = readl(regs + SFDR) >> 24;
	return luna_spif_wait(regs, SFCSR_RDY | SFCSR_IDLE, true);
}

#endif
