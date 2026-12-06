// SPDX-License-Identifier: GPL-2.0+
/*
 * Realtek Luna (RTL960x) SoC timer/counter: the second unit runs free as the
 * time base (the RLX core's CP0 Count is not usable). Registers: DATA +0,
 * CNT +4, CTRL +8 (bit 28 enable, bit 24 periodic, [15:0] divider).
 */
#include <dm.h>
#include <timer.h>
#include <asm/io.h>

#define TC_DATA		0x0
#define TC_CNT		0x4
#define TC_CTRL		0x8
#define TC_ENABLE	BIT(28)
#define TC_PERIODIC	BIT(24)
#define TC_DIV		200		/* 1 MHz from the 200 MHz LX bus */
#define TC_TOP		0x0fffffff	/* 28-bit counter */

struct luna_timer_priv {
	void __iomem *base;
	u32 last;
	u64 high;
};

static u64 luna_timer_get_count(struct udevice *dev)
{
	struct luna_timer_priv *priv = dev_get_priv(dev);
	u32 now = readl(priv->base + TC_CNT) & TC_TOP;

	if (now < priv->last)
		priv->high += TC_TOP;
	priv->last = now;
	return priv->high + now;
}

static int luna_timer_probe(struct udevice *dev)
{
	struct timer_dev_priv *uc_priv = dev_get_uclass_priv(dev);
	struct luna_timer_priv *priv = dev_get_priv(dev);
	u32 lx_hz = dev_read_u32_default(dev, "clock-frequency", 0);

	if (!lx_hz)
		return log_msg_ret("no clock-frequency", -EINVAL);
	/* The second unit of the block: the first stays the kernel's tick. */
	priv->base = dev_remap_addr_index(dev, 1);
	if (!priv->base)
		return log_msg_ret("no second unit", -EINVAL);
	uc_priv->clock_rate = lx_hz / TC_DIV;
	writel(0, priv->base + TC_CTRL);
	writel(TC_TOP, priv->base + TC_DATA);
	writel(TC_ENABLE | TC_PERIODIC | TC_DIV, priv->base + TC_CTRL);
	return 0;
}

static const struct timer_ops luna_timer_ops = {
	.get_count = luna_timer_get_count,
};

static const struct udevice_id luna_timer_ids[] = {
	{ .compatible = "realtek,otto-timer" },
	{ }
};

U_BOOT_DRIVER(luna_timer) = {
	.name = "luna_timer",
	.id = UCLASS_TIMER,
	.of_match = luna_timer_ids,
	.priv_auto = sizeof(struct luna_timer_priv),
	.probe = luna_timer_probe,
	.ops = &luna_timer_ops,
	.flags = DM_FLAG_PRE_RELOC,
};
