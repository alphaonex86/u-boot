// SPDX-License-Identifier: GPL-2.0+
/*
 * Realtek Luna (RTL960x) watchdog. CNT +0 (bit 31 kick), CTRL +8: bit 31
 * enable, [30:29] scale, [26:22] phase-1 ticks - 1, [19:15] phase-2, [1:0]
 * reset mode (0 = full chip). One tick is 2^(25 + scale) bus clocks.
 */
#include <dm.h>
#include <wdt.h>
#include <asm/io.h>
#include <linux/delay.h>
#include <mach/luna.h>

#define WDT_CNT		0x0
#define WDT_CTRL	0x8
#define WDT_EN		BIT(31)
#define WDT_SCALE_SHIFT	29
#define WDT_PH1_SHIFT	22
#define WDT_TICKS	32
#define WDT_TICK_SHIFT	25

struct luna_wdt_priv {
	void __iomem *base;
	u32 rate;
};

static int luna_wdt_kick(struct udevice *dev)
{
	struct luna_wdt_priv *priv = dev_get_priv(dev);

	writel(readl(priv->base + WDT_CNT) | LUNA_WDT_KICK, priv->base + WDT_CNT);
	return 0;
}

/* The finest scale that holds the timeout; a longer one is clamped to the hardware's 42 s. */
static int luna_wdt_start(struct udevice *dev, u64 timeout_ms, ulong flags)
{
	struct luna_wdt_priv *priv = dev_get_priv(dev);
	u64 cycles = timeout_ms * priv->rate / 1000;
	u32 scale, ticks = WDT_TICKS;

	for (scale = 0; scale < 3; scale++) {
		u32 shift = WDT_TICK_SHIFT + scale;

		if (cycles <= ((u64)WDT_TICKS << shift)) {
			ticks = max_t(u32, 1, (cycles + (1ULL << shift) - 1) >> shift);
			break;
		}
	}
	luna_wdt_kick(dev);
	writel(WDT_EN | scale << WDT_SCALE_SHIFT | (ticks - 1) << WDT_PH1_SHIFT,
	       priv->base + WDT_CTRL);
	return 0;
}

static int luna_wdt_stop(struct udevice *dev)
{
	struct luna_wdt_priv *priv = dev_get_priv(dev);

	writel(readl(priv->base + WDT_CTRL) & ~WDT_EN, priv->base + WDT_CTRL);
	return 0;
}

static int luna_wdt_expire_now(struct udevice *dev, ulong flags)
{
	luna_reset_chip();
}

static int luna_wdt_probe(struct udevice *dev)
{
	struct luna_wdt_priv *priv = dev_get_priv(dev);

	priv->base = dev_remap_addr(dev);
	if (!priv->base)
		return log_msg_ret("no registers", -EINVAL);
	priv->rate = dev_read_u32_default(dev, "clock-frequency", 0);
	if (!priv->rate)
		return log_msg_ret("no clock-frequency", -EINVAL);
	return 0;
}

static const struct wdt_ops luna_wdt_ops = {
	.start = luna_wdt_start,
	.stop = luna_wdt_stop,
	.reset = luna_wdt_kick,
	.expire_now = luna_wdt_expire_now,
};

static const struct udevice_id luna_wdt_ids[] = {
	{ .compatible = "realtek,rtl960x-wdt" },
	{ }
};

U_BOOT_DRIVER(luna_wdt) = {
	.name = "luna_wdt",
	.id = UCLASS_WDT,
	.of_match = luna_wdt_ids,
	.priv_auto = sizeof(struct luna_wdt_priv),
	.probe = luna_wdt_probe,
	.ops = &luna_wdt_ops,
};
