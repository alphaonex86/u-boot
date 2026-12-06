// SPDX-License-Identifier: GPL-2.0+
/* Realtek Luna (RTL960x) SPI-F controller, programmed I/O: the register facts are in mach/luna_spif.h. */
#include <dm.h>
#include <spi.h>
#include <mach/luna_spif.h>

struct luna_spif_priv {
	void __iomem *regs;
};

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
		ret = luna_spif_cs_assert(priv->regs);
	for (i = 0; !ret && i < bitlen / 8; i++)
		ret = luna_spif_byte(priv->regs, out ? out + i : NULL, in ? in + i : NULL);
	if (ret || (flags & SPI_XFER_END)) {
		int rel = luna_spif_cs_release(priv->regs);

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
