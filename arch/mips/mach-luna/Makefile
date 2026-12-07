# SPDX-License-Identifier: GPL-2.0+

obj-y += cache.o exception.o
ifdef CONFIG_XPL_BUILD
obj-y += spl.o spl_dram.o spl_spif.o diag_common.o
# Cold code, run only when the SPL halts with its summary: MIPS16 (the RLX core runs it, the stock preloader is MIPS16)
CFLAGS_diag_common.o += -mips16
else
obj-y += rlx.o
obj-$(CONFIG_LUNA_DIAG) += diag.o diag_common.o
endif
