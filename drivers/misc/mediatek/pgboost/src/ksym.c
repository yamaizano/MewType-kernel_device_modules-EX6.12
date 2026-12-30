// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2023 MediaTek Inc.
 */

#include <inc/ksym.h>

static int *tools_ko;
static unsigned long *tools_krb;
static unsigned int *tools_kns;
static u8 *tools_kn;
static unsigned int *tools_km;
static u8 *tools_ktt;
static u16 *tools_kti;

void __init *tools_abt_addr(void *ssa)
{
	unsigned long limit = KV + S_MAX;
	void *pos;
	u8 abt[SM_SIZE];
	int i;
	unsigned long s_left;

	for (i = 0; i < SM_SIZE; i++) {
		if (i & 0x1)
			abt[i] = 0;
		else
			abt[i] = 0x61 + i / 2;
	}

	if ((unsigned long)ssa >= limit) {
		pr_info("out of range: 0x%lx\n", (unsigned long)ssa);
		return NULL;
	}

	pos = ssa;
	s_left = limit - (unsigned long)ssa;
	while ((unsigned long)pos < limit) {
		pos = memchr(pos, 'a', s_left);

		if (!pos) {
			pr_info("fail at: 0x%lx @ 0x%lx\n",
				(unsigned long)ssa, s_left);
			return NULL;
		}
		s_left = limit - (unsigned long)pos;
		if (s_left < sizeof(abt))
			return NULL;

		if (!memcmp(pos, (const void *)abt, sizeof(abt)))
			return pos;

		pos = (char *)pos + 1;
		s_left--;
	}

	pr_info("fail at end: 0x%lx @ 0x%lx\n", (unsigned long)ssa, s_left);
	return NULL;
}

static bool __init tools_find_names_table(unsigned long kimage,
					  unsigned int cand, u8 *ktt,
					  unsigned int **out_kns, u8 **out_kn,
					  unsigned int **out_km)
{
	unsigned int markers_cnt = (cand + 255) / 256;
	unsigned long km_bytes = round_up(markers_cnt * sizeof(unsigned int), 8);
	unsigned int *km;
	unsigned int last_off, rem;
	unsigned long scan_start, scan_min, cur;

	if (!cand || (unsigned long)ktt < kimage + km_bytes)
		return false;

	km = (unsigned int *)(ktt - km_bytes);
	if (km[0] != 0 || (markers_cnt > 1 && km[1] == 0))
		return false;

	last_off = km[markers_cnt - 1];
	rem = cand - (markers_cnt - 1) * 256;
	if ((unsigned long)km < kimage + last_off + 8)
		return false;

	scan_start = round_down((unsigned long)km - last_off, 8);
	scan_min = kimage + 8;
	if (scan_start > scan_min + SZ_128K)
		scan_min = scan_start - SZ_128K;

	for (cur = scan_start; cur >= scan_min; cur -= 8) {
		const u8 *p;
		unsigned int j;

		if (*(unsigned int *)(cur - 8) != cand)
			continue;

		p = (const u8 *)cur + last_off;
		for (j = 0; j < rem && p < (const u8 *)km; j++) {
			unsigned int len = *p++;

			if (len & 0x80) {
				if (p >= (const u8 *)km)
					break;
				len = (len & 0x7F) | (*p++ << 7);
			}
			p += len;
		}
		if (j == rem && round_up((unsigned long)p, 8) == (unsigned long)km) {
			*out_kns = (unsigned int *)(cur - 8);
			*out_kn = (u8 *)cur;
			*out_km = km;
			return true;
		}
	}

	return false;
}

int __init tools_ka_init(void)
{
	unsigned long kimage = mtk_kimage_vaddr();
	unsigned long limit;
	void *ssa;

	if (!kimage)
		return -EINVAL;

	limit = KV + S_MAX;
	ssa = (void *)KV;

	while ((unsigned long)ssa < limit) {
		void *abt = tools_abt_addr(ssa);
		const u8 *pch;
		u16 *kti;
		u8 *ktt;
		int *ko;
		unsigned long *pos, *end_pos;
		int loop;

		if (!abt)
			return -EINVAL;

		ssa = (u8 *)abt + 1;
		pch = abt;
		loop = TT_SIZE - 'a';
		while (loop-- && (unsigned long)pch < limit) {
			while ((unsigned long)pch < limit && *pch)
				pch++;
			pch++;
		}
		if (loop >= 0)
			continue;

		kti = (u16 *)round_up((unsigned long)pch, 8);
		if ((unsigned long)(kti + TT_SIZE) >= limit)
			continue;
		if (kti[0] != 0 || kti['a'] + 2 != kti['b'] ||
		    kti['y'] + 2 != kti['z'])
			continue;
		if ((unsigned long)abt < kimage + kti['a'])
			continue;

		ktt = (u8 *)abt - kti['a'];
		if (!IS_ALIGNED((unsigned long)ktt, 8))
			continue;

		ko = (int *)(kti + TT_SIZE);
		end_pos = (unsigned long *)min(limit - sizeof(unsigned long),
					       (unsigned long)ko + SZ_2M);
		for (pos = (unsigned long *)ko; pos < end_pos; pos++) {
			unsigned int max_kns, cand;
			int delta;

			if (*pos != kimage)
				continue;

			max_kns = ((unsigned long)pos - (unsigned long)ko) /
				  sizeof(int);
			for (delta = 0; delta <= 1; delta++) {
				cand = max_kns - delta;
				if (tools_find_names_table(kimage, cand, ktt,
							   &tools_kns, &tools_kn,
							   &tools_km)) {
					tools_ktt = ktt;
					tools_kti = kti;
					tools_ko = ko;
					tools_krb = pos;
					return 0;
				}
			}
		}
	}

	return -EINVAL;
}

unsigned int __init tools_checking_names(unsigned int off,
					   char *namebuf, size_t buflen)
{
	int len, skipped_first = 0;
	const u8 *tptr, *data;

	data = tools_kn + off;
	len = *data;
	data++;
	off++;

	if ((len & 0x80) != 0) {
		len = (len & 0x7F) | (*data << 7);
		data++;
		off++;
	}

	off += len;

	while (len) {
		tptr = tools_ktt + *(tools_kti + *data);
		data++;
		len--;

		while (*tptr) {
			if (skipped_first) {
				if (buflen <= 1)
					goto tail;
				*namebuf = *tptr;
				namebuf++;
				buflen--;
			} else
				skipped_first = 1;
			tptr++;
		}
	}

tail:
	if (buflen)
		*namebuf = '\0';

	return off;
}

unsigned long __init tools_idx2addr(int idx)
{
	if (!IS_ENABLED(CONFIG_KALLSYMS_ABSOLUTE_PERCPU))
		return *tools_krb + (u32)(*(tools_ko + idx));

	if (*(tools_ko + idx) >= 0)
		return *(tools_ko + idx);

	return *tools_krb - 1 - *(tools_ko + idx);
}

unsigned long __init tools_addr_find(const char *name)
{
	char strbuf[NAME_LEN];
	unsigned long i;
	unsigned int off;

	for (i = 0, off = 0; i < *tools_kns; i++) {
		off = tools_checking_names(off, strbuf, ARRAY_SIZE(strbuf));

		if (strcmp(strbuf, name) == 0)
			return tools_idx2addr(i);
	}
	return 0;
}
