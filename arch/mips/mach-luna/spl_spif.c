// SPDX-License-Identifier: GPL-2.0+
/* The SPL's flash access: SPI-NOR commands over the controller's programmed I/O, 3-byte addresses. */
#include <linux/kernel.h>
#include <linux/string.h>
#include <mach/luna.h>
#include <mach/luna_spif.h>
#include <mach/luna_spl.h>

#define REGS		((void __iomem *)LUNA_KSEG1(LUNA_SPIF_BASE))
#define NOR_RDID	0x9f
#define NOR_RDSR	0x05
#define NOR_WREN	0x06
#define NOR_PP		0x02
#define NOR_READ	0x03
#define NOR_WIP		BIT(0)
#define NOR_WEL		BIT(1)
#define PAGE		256
#define PP_TIMEOUT_MS	10

/* One command: its opcode, an optional 3-byte address, then len bytes out (out) or in (in) */
static int nor_cmd(u8 op, int addr, const u8 *out, u8 *in, u32 len)
{
	u8 hdr[4] = { op, addr >> 16, addr >> 8, addr };
	u32 i, n = addr < 0 ? 1 : 4;
	int ret = luna_spif_cs_assert(REGS);

	for (i = 0; !ret && i < n; i++)
		ret = luna_spif_byte(REGS, hdr + i, NULL);
	for (i = 0; !ret && i < len; i++)
		ret = luna_spif_byte(REGS, out ? out + i : NULL, in ? in + i : NULL);
	i = luna_spif_cs_release(REGS);
	return ret ? ret : i;
}

u32 luna_spif_rdid(void)
{
	u8 id[3];

	if (nor_cmd(NOR_RDID, -1, NULL, id, sizeof(id)))
		return 0;
	return id[0] << 16 | id[1] << 8 | id[2];
}

int luna_spif_read(u32 off, void *buf, u32 len)
{
	return nor_cmd(NOR_READ, off, NULL, buf, len);
}

static int wait_ready(void)
{
	ulong start = get_timer(0);
	u8 sr;

	do {
		if (nor_cmd(NOR_RDSR, -1, NULL, &sr, 1))
			return -EIO;
		if (!(sr & NOR_WIP))
			return 0;
	} while (get_timer(start) <= PP_TIMEOUT_MS);
	return -ETIMEDOUT;
}

/* Programs without an erase (bits only go 1 -> 0), page by page, and reads every page back */
int luna_spif_program(u32 off, const void *buf, u32 len)
{
	const u8 *p = buf;
	u8 back[PAGE];
	int ret = 0;

	while (!ret && len) {
		u32 n = min(len, PAGE - off % PAGE);
		u8 sr;

		ret = nor_cmd(NOR_WREN, -1, NULL, NULL, 0);
		if (!ret)
			ret = nor_cmd(NOR_RDSR, -1, NULL, &sr, 1);
		if (!ret && !(sr & NOR_WEL))
			ret = -EROFS;
		if (!ret)
			ret = nor_cmd(NOR_PP, off, p, NULL, n);
		if (!ret)
			ret = wait_ready();
		if (!ret)
			ret = luna_spif_read(off, back, n);
		if (!ret && memcmp(back, p, n))
			ret = -EIO;
		off += n;
		p += n;
		len -= n;
	}
	return ret;
}
