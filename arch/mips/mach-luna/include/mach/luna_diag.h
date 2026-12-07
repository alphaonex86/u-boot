/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * The refurb diagnosis' shared half, in our SPL and in U-Boot proper: a check's result, the SPL's rows decided from
 * its record, and the summary block both print last. The checks and verdict lines are generated
 * (luna_diag_table.h, from dev/uboot/diag_cases.py).
 */
#ifndef __MACH_LUNA_DIAG_H
#define __MACH_LUNA_DIAG_H

#include <linux/types.h>
#include <mach/luna_spl.h>
#include <mach/luna_diag_table.h>

enum luna_dverdict { DV_OK, DV_FAULT, DV_HUNG, DV_SKIPPED, DV_COUNT };

struct luna_diag_res {
	u8 verdict;		/* enum luna_dverdict */
	u32 param;		/* what the verdict line measures: MiB, a bank */
	char sig[48];		/* the signal the check saw */
};

extern const char *const luna_step_name[LS_COUNT];
extern const char *const luna_fault_name[LF_COUNT];
extern const char *const luna_dc_name[DC_COUNT];
extern const char *const luna_dverdict_name[DV_COUNT];

bool luna_diag_spl_row(u8 check);
bool luna_diag_full_row(u8 check);
/* -> verdict; a fixed signal */
int luna_diag_put(struct luna_diag_res *r, int verdict, u32 param, const char *sig);
/* -> verdict; a formatted signal that fits sig (the SPL's snprintf ignores the size) */
#define luna_diag_set(r, v, p, ...) \
	({ luna_diag_put(r, v, p, ""); snprintf((r)->sig, sizeof((r)->sig), __VA_ARGS__); (v); })
/* The SPL's rows from its record; final: the SPL ends the run, so U-Boot proper's rows are skipped */
void luna_diag_spl_rows(struct luna_diag_res *r, bool final);
/* The block, line by line without the newline: bold for the operator's verdict lines */
void luna_diag_summary(const struct luna_diag_res *r, void (*out)(const char *line, bool bold));

#endif
