// SPDX-License-Identifier: GPL-2.0+
/*
 * Realtek Luna (RTL960x) SPI-F controller, programmed I/O. SFCSR +0x08:
 * bit 31/30 chip select 0/1 (active low), [29:28] bytes per SFDR access - 1,
 * bit 27 ready, [26:25] I/O width, bit 11/10 chip select status, bit 4 idle.
 * SFDR +0x0c carries data MSB first. Single I/O, one byte per access.
 */
#include <dm.h>
#include <spi.h>
#include <time.h>
#include <asm/io.h>
#include <linux/delay.h>

#define SFCSR		0x08
#define SFCSR_CSB0	BIT(31)
#define SFCSR_CSB1	BIT(30)
#define SFCSR_LEN	GENMASK(29, 28)
#define SFCSR_RDY	BIT(27)
#define SFCSR_IO_WIDTH	GENMASK(26, 25)
#define SFCSR_CSB0_STS	BIT(11)
#define SFCSR_CSB1_STS	BIT(10)
#define SFCSR_IDLE	BIT(4)
#define SFDR		0x0c
#define TIMEOUT_MS	20

struct luna_spif_priv {
	void __iomem *regs;
};

static int wait_bits(struct luna_spif_priv *priv, u32 bits, bool set)
{
	ulong start = get_timer(0);

	for (;;) {
		u32 v = readl(priv->regs + SFCSR) & bits;

		if (set ? v == bits : v != bits)
			return 0;
		if (get_timer(start) > TIMEOUT_MS) {
			log_err("SPI-F: SFCSR 0x%08x never %s 0x%08x\n",
				readl(priv->regs + SFCSR), set ? "had" : "left", bits);
			return -ETIMEDOUT;
		}
	}
}

static int cs_release(struct luna_spif_priv *priv)
{
	u32 v = readl(priv->regs + SFCSR);

	writel(v & ~(SFCSR_CSB0 | SFCSR_CSB1), priv->regs + SFCSR);
	ndelay(200);
	writel(v | SFCSR_CSB0 | SFCSR_CSB1, priv->regs + SFCSR);
	ndelay(200);
	return wait_bits(priv, SFCSR_CSB0_STS | SFCSR_CSB1_STS | SFCSR_RDY | SFCSR_IDLE, true);
}

static int cs_assert(struct luna_spif_priv *priv)
{
	int ret = wait_bits(priv, SFCSR_RDY | SFCSR_IDLE, true);

	if (!ret)
		ret = cs_release(priv);
	if (ret)
		return ret;
	writel(readl(priv->regs + SFCSR) & ~(SFCSR_CSB0 | SFCSR_LEN | SFCSR_IO_WIDTH),
	       priv->regs + SFCSR);
	return wait_bits(priv, SFCSR_CSB0_STS | SFCSR_CSB1_STS, false);
}

static int luna_spif_xfer(struct udevice *dev, unsigned int bitlen,
			  const void *dout, void *din, unsigned long flags)
{
	struct luna_spif_priv *priv = dev_get_priv(dev->parent);
	const u8 *out = dout;
	u8 *in = din;
	unsigned int i;
	int ret = 0;

	if (bitlen % 8 || (dout && din))
		return log_msg_ret("half-duplex bytes only", -EINVAL);
	if (flags & SPI_XFER_BEGIN)
		ret = cs_assert(priv);
	for (i = 0; !ret && i < bitlen / 8; i++) {
		if (out) {
			writel((u32)out[i] << 24, priv->regs + SFDR);
		} else {
			in[i] = readl(priv->regs + SFDR) >> 24;
		}
		ret = wait_bits(priv, SFCSR_RDY | SFCSR_IDLE, true);
	}
	if (ret || (flags & SPI_XFER_END)) {
		int rel = cs_release(priv);

		ret = ret ? ret : rel;
	}
	return ret;
}

/* The controller's clock is set by the boot loader that ran before us; kept as found. */
static int luna_spif_set_speed(struct udevice *bus, uint hz)
{
	return 0;
}

/* Mode 0/3 single I/O is all the controller drives; it has no mode to set. */
static int luna_spif_set_mode(struct udevice *bus, uint mode)
{
	return 0;
}

static int luna_spif_probe(struct udevice *bus)
{
	struct luna_spif_priv *priv = dev_get_priv(bus);

	priv->regs = dev_remap_addr_index(bus, 1);
	return priv->regs ? 0 : log_msg_ret("no SPI-F registers", -EINVAL);
}

static const struct dm_spi_ops luna_spif_ops = {
	.xfer = luna_spif_xfer,
	.set_speed = luna_spif_set_speed,
	.set_mode = luna_spif_set_mode,
};

static const struct udevice_id luna_spif_ids[] = {
	{ .compatible = "realtek,luna-spif" },
	{ }
};

U_BOOT_DRIVER(luna_spif) = {
	.name = "luna_spif",
	.id = UCLASS_SPI,
	.of_match = luna_spif_ids,
	.priv_auto = sizeof(struct luna_spif_priv),
	.probe = luna_spif_probe,
	.ops = &luna_spif_ops,
};
