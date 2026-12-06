# SPDX-License-Identifier: GPL-2.0+

obj-y += cache.o exception.o
ifdef CONFIG_XPL_BUILD
obj-y += spl.o spl_dram.o spl_spif.o
else
obj-y += rlx.o
obj-$(CONFIG_LUNA_DIAG) += diag.o
endif
