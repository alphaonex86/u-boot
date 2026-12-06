/* SPDX-License-Identifier: GPL-2.0+ */
#ifndef __CONFIG_LUNA_H
#define __CONFIG_LUNA_H

#define CFG_SYS_SDRAM_BASE	0x80000000

/* The SPL's console (no driver model): the device tree's UART, same clock (the stock boot loader's divisor 107) */
#define CFG_SYS_NS16550_COM1	0xb8002000
#define CFG_SYS_NS16550_CLK	197235200

#endif
