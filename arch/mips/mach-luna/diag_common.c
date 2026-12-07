// SPDX-License-Identifier: GPL-2.0+
/*
 * The refurb diagnosis' shared half (our SPL and U-Boot proper): the SPL's rows decided from its record, and the
 * summary both print last, from the generated check and verdict tables. The step and fault names are the SPL's own.
 */
#include <vsprintf.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <mach/luna_diag.h>

const char *const luna_step_name[LS_COUNT] = {
	"none", "entry", "spif", "pre", "cpu-pll", "clk", "mem-pll", "dram", "zq", "train", "test", "final", "load",
	"uboot",
};

const char *const luna_fault_name[LF_COUNT] = {
	"none", "hang", "exception", "poll", "go", "mrs", "zq", "dq", "lane", "data", "addr", "spi", "payload", "ram",
};

#if IS_ENABLED(CONFIG_LUNA_DIAG)
#define X(n, ...) #n,
const char *const luna_dc_name[DC_COUNT] = { LUNA_DIAG_CHECKS(X) };
#undef X

const char *const luna_dverdict_name[DV_COUNT] = { "ok", "FAULT", "HUNG", "SKIPPED" };

static const struct {
	u8 spl, full, fault, hung;
	const char *text;
} row[DC_COUNT] = {
#define X(n, spl, full, f, h, t) { spl, full, f, h, t },
	LUNA_DIAG_CHECKS(X)
#undef X
};

static const struct {
	const char *line;
	u8 kind, next;		/* parameter: 0 none, 1 number, 2 the row's text, 3 the skipped names */
} verdict[LV_COUNT] = {
#define X(k, l, kind, next) { l, kind, next },
	LUNA_DIAG_VERDICTS(X)
#undef X
};

static const char *const next_name[] = LUNA_DIAG_NEXT;
static bool spl_final;	/* the SPL's own summary: no rung booted, an SPL row takes its second verdict */

static const struct {
	u8 step, fault, check;
} owns[] = {
#define X(s, f, c) { s, f, c },
	LUNA_DIAG_OWNS(X)
#undef X
};

int luna_diag_put(struct luna_diag_res *r, int v, u32 param, const char *sig)
{
	r->verdict = v;
	r->param = param;
	strlcpy(r->sig, sig, sizeof(r->sig));
	return v;
}

bool luna_diag_spl_row(u8 c)
{
	return row[c].spl;
}

bool luna_diag_full_row(u8 c)
{
	return row[c].full;
}

/* The check an SPL failure belongs to: an exact fault first, else the step's catch-all */
static u8 owner(u8 step, u8 fault)
{
	u8 any = DC_COUNT;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(owns); i++) {
		if (owns[i].step != step)
			continue;
		if (owns[i].fault == fault)
			return owns[i].check;
		if (owns[i].fault == 0xff && any == DC_COUNT)
			any = owns[i].check;
	}
	return any;
}

/* The first step a check needs reached; none (the UART): always reached */
static u8 first_step(u8 c)
{
	u8 s = LS_COUNT;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(owns); i++)
		if (owns[i].check == c && owns[i].step < s)
			s = owns[i].step;
	return s == LS_COUNT ? LS_NONE : s;
}

void luna_diag_spl_rows(struct luna_diag_res *r, bool final)
{
	const struct luna_spl_rec *rec = luna_rec;
	u8 reached = final ? LS_NONE : LS_UBOOT, c, i;	/* U-Boot proper runs: every step was reached */

	spl_final = final;
	for (c = 0; c < DC_COUNT; c++)
		if (!row[c].spl && final)
			luna_diag_put(&r[c], DV_SKIPPED, 0, "needs U-Boot proper");
	if (!luna_spl_rec_valid()) {
		for (c = 0; c < DC_COUNT; c++)
			if (row[c].spl)
				luna_diag_put(&r[c], DV_SKIPPED, 0, "no SPL record");
		return;
	}
	for (i = 0; i < LUNA_LADDER; i++)
		if (rec->tries[i].step < LS_COUNT && rec->tries[i].step > reached)
			reached = rec->tries[i].step;
	for (c = 0; c < DC_COUNT; c++)
		if (row[c].spl)
			luna_diag_put(&r[c], first_step(c) <= reached ? DV_OK : DV_SKIPPED, 0, first_step(c) <= reached ? "" : "never reached");
	for (i = 0; i < LUNA_LADDER; i++) {
		const struct luna_spl_try *t = &rec->tries[i];

		if (!t->step || t->step >= LS_COUNT || !t->fault || t->fault >= LF_COUNT)
			continue;
		c = owner(t->step, t->fault);
		if (c < DC_COUNT)
			luna_diag_set(&r[c], t->fault == LF_HANG ? DV_HUNG : DV_FAULT,
				      IS_ENABLED(CONFIG_XPL_BUILD) || final ? 0 : rec->good,
				      "rung %u: %s at %s, 0x%08x", i,
				      luna_fault_name[t->fault], luna_step_name[t->step], t->detail);
	}
	if (rec->id_reads > LUNA_LADDER)
		luna_diag_put(&r[DC_spi_id], DV_HUNG, 0, "the id read never returned");
	if (rec->warn & LW_UART)
		luna_diag_put(&r[DC_uart], DV_FAULT, 0, "the loopback byte never came back");
	if ((rec->warn & LW_NARROW) && r[DC_dram_train].verdict == DV_OK)
		luna_diag_put(&r[DC_dram_train], DV_FAULT, 0, "a DQ read window under 4 taps");
	if (rec->warn & LW_HALF)
		luna_diag_set(&r[DC_dram_size], DV_FAULT, rec->dram_bytes >> 20, "the upper half aliases: %u MiB",
			      rec->dram_bytes >> 20);
}

/* A verdict whose next action is the worst one: the unit is lost, the other lines are moot */
static bool lost(u8 k)
{
	return verdict[k].next == ARRAY_SIZE(next_name) - 1;
}

static u8 key_of(const struct luna_diag_res *r, u8 c)
{
	if (r[c].verdict == DV_SKIPPED)
		return LV_partial;
	/* U-Boot proper runs: a later rung booted past this SPL fault, the unit is that rung's (the fault stays listed) */
	if (row[c].spl && !IS_ENABLED(CONFIG_XPL_BUILD) && !spl_final && lost(row[c].fault))
		return LV_rung_booted;
	if (row[c].spl)
		return spl_final ? row[c].hung : row[c].fault;
	return r[c].verdict == DV_FAULT ? row[c].fault : LV_partial;
}

static void verdict_line(char *line, size_t n, u8 k, u32 param, const char *text)
{
	char num[12];

	if (verdict[k].kind == 1) {
		snprintf(num, sizeof(num), "%u", param);
		text = num;
	}
	snprintf(line, n, verdict[k].line, text);
}

/* Appends @s, or "..." once when it would not fit (the SPL's snprintf ignores the size) */
static void put(char *buf, u32 *at, u32 size, const char *s)
{
	if (*at >= size)
		return;
	if (*at + strlen(s) + 4 > size) {
		strcpy(buf + *at, "...");
		*at = size;
		return;
	}
	strcpy(buf + *at, s);
	*at += strlen(s);
}

static bool unasked(const struct luna_diag_res *r, u8 c)
{
	return r[c].verdict != DV_OK && key_of(r, c) == LV_partial;
}

/* The checks left unverified, grouped by why: "a, b (needs U-Boot proper); c (never reached)" */
static void unasked_names(const struct luna_diag_res *r, char *names, u32 size)
{
	u32 at = 0, c, d;

	for (c = 0; c < DC_COUNT; c++) {
		if (!unasked(r, c))
			continue;
		for (d = 0; d < c; d++)
			if (unasked(r, d) && !strcmp(r[d].sig, r[c].sig))
				break;
		if (d < c)
			continue;	/* its reason's group is already written */
		for (d = c; d < DC_COUNT; d++) {
			if (!unasked(r, d) || strcmp(r[d].sig, r[c].sig))
				continue;
			put(names, &at, size, d == c ? (at ? "; " : "") : ", ");
			put(names, &at, size, luna_dc_name[d]);
		}
		put(names, &at, size, " (");
		put(names, &at, size, r[c].sig[0] ? r[c].sig : luna_dverdict_name[r[c].verdict]);
		put(names, &at, size, ")");
	}
}

void luna_diag_summary(const struct luna_diag_res *r, void (*out)(const char *line, bool bold))
{
	u32 n[DV_COUNT] = { 0 }, c, d;
	char line[160], names[160 - sizeof("partial verification: ")] = "";
	bool dead = false;
	u8 k, worst = 0;

	for (c = 0; c < DC_COUNT; c++) {
		n[r[c].verdict]++;
		dead |= r[c].verdict != DV_OK && lost(key_of(r, c));
	}
	snprintf(line, sizeof(line), "DIAG SUMMARY: %u ok, %u fault, %u hung, %u skipped (could not ask)", n[DV_OK],
		 n[DV_FAULT], n[DV_HUNG], n[DV_SKIPPED]);
	out(line, false);
	for (c = 0; c < DC_COUNT; c++) {
		if (r[c].verdict == DV_OK)
			continue;
		snprintf(line, sizeof(line), "DIAG %s %s %s", luna_dc_name[c], luna_dverdict_name[r[c].verdict], r[c].sig);
		out(line, false);
	}
	unasked_names(r, names, sizeof(names));
	for (c = 0; c < DC_COUNT; c++) {
		k = key_of(r, c);
		if (r[c].verdict == DV_OK || k == LV_partial || (dead && !lost(k)))
			continue;
		for (d = 0; d < c; d++)		/* the same line already printed */
			if (r[d].verdict != DV_OK && key_of(r, d) == k && r[d].param == r[c].param &&
			    ((!IS_ENABLED(CONFIG_XPL_BUILD) && verdict[k].kind != 2) || row[d].text == row[c].text))
				break;
		if (d < c)
			continue;
		verdict_line(line, sizeof(line), k, r[c].param, row[c].text);
		out(line, true);
		worst = max(worst, verdict[k].next);
	}
	if (names[0] && !dead) {
		verdict_line(line, sizeof(line), LV_partial, 0, names);
		out(line, true);
		worst = max(worst, verdict[LV_partial].next);
	}
	if (n[DV_OK] == DC_COUNT) {
		verdict_line(line, sizeof(line), LV_healthy, 0, "");
		out(line, true);
		worst = verdict[LV_healthy].next;
	}
	snprintf(line, sizeof(line), "next: %s", next_name[worst]);
	out(line, true);
}
#endif
