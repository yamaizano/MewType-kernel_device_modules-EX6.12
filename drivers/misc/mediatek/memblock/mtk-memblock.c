// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2020 MediaTek Inc.
 */

#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of_fdt.h>
#include <linux/percpu.h>
#include <linux/string.h>
#include <linux/ioport.h>

#include <asm/memory.h>
#include <asm/pgtable.h>
#include <asm/sections.h>
#include <asm/smp_plat.h>
#include <asm/stacktrace.h>
#include <asm/system_misc.h>

struct module_sect_attr {
	struct bin_attribute battr;
	unsigned long address;
};

struct module_sect_attrs {
	struct attribute_group grp;
	unsigned int nsections;
	struct module_sect_attr attrs[];
};

static inline unsigned long mtk_iomem_find_kernel_code(struct resource *res)
{
	for (; res; res = res->sibling) {
		if (res->name && !strcmp(res->name, "Kernel code"))
			return (unsigned long)res->start;
		if (res->child) {
			unsigned long start = mtk_iomem_find_kernel_code(res->child);

			if (start)
				return start;
		}
	}
	return 0;
}

static inline unsigned long mtk_kimage_vaddr(void)
{
	unsigned long start = mtk_iomem_find_kernel_code(iomem_resource.child);

	return start ? __phys_to_kimg(start) : 0;
}

#define KV		mtk_kimage_vaddr()
#define S_MAX		SZ_32M
#define SM_SIZE		28
#define TT_SIZE		256
#define NAME_LEN	128

static int *mb_ko;
static unsigned long *mb_krb;
static unsigned int *mb_kns;
static u8 *mb_kn;
static unsigned int *mb_km;
static u8 *mb_ktt;
static u16 *mb_kti;

static void *mb_abt_addr(void *ssa, unsigned long limit)
{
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

	if ((unsigned long)ssa >= limit)
		return NULL;

	pos = ssa;
	s_left = limit - (unsigned long)pos;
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

static bool mb_find_names_table(unsigned long kimage, unsigned int cand,
				u8 *ktt, unsigned int **out_kns,
				u8 **out_kn, unsigned int **out_km)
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

int mb_ka_init(void)
{
	unsigned long kimage = KV;
	unsigned long limit;
	void *ssa;

	if (!kimage)
		return -EINVAL;

	limit = kimage + S_MAX;
	ssa = (void *)kimage;

	while ((unsigned long)ssa < limit) {
		void *abt = mb_abt_addr(ssa, limit);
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
				if (mb_find_names_table(kimage, cand, ktt,
							&mb_kns, &mb_kn, &mb_km)) {
					mb_ktt = ktt;
					mb_kti = kti;
					mb_ko = ko;
					mb_krb = pos;
					return 0;
				}
			}
		}
	}

	return -EINVAL;
}

static unsigned int mb_checking_names(unsigned int off,
					   char *namebuf, size_t buflen)
{
	int len, skipped_first = 0;
	const u8 *tptr, *data;

	data = mb_kn + off;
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
		tptr = mb_ktt + *(mb_kti + *data);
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

static unsigned long mb_idx2addr(int idx)
{
	if (!IS_ENABLED(CONFIG_KALLSYMS_ABSOLUTE_PERCPU))
		return *mb_krb + (u32)(*(mb_ko + idx));

	if (*(mb_ko + idx) >= 0)
		return *(mb_ko + idx);

	return *mb_krb - 1 - *(mb_ko + idx);
}

static unsigned long mb_addr_find(const char *name)
{
	char strbuf[NAME_LEN];
	unsigned long i;
	unsigned int off;

	for (i = 0, off = 0; i < *mb_kns; i++) {
		off = mb_checking_names(off, strbuf, ARRAY_SIZE(strbuf));

		if (strcmp(strbuf, name) == 0)
			return mb_idx2addr(i);
	}
	return 0;
}

static struct memblock *p_memblock;
static struct memblock *mb_get_memblock(void)
{
	if (p_memblock)
		return p_memblock;

	p_memblock = (void *)(mb_addr_find("memblock"));

	if (!p_memblock) {
		pr_info("%s failed", __func__);
		return NULL;
	}
	return p_memblock;
}

phys_addr_t mb_start_of_DRAM(void)
{
	struct memblock *memblockp = mb_get_memblock();

	if (!memblockp) {
		pr_info("%s failed", __func__);
		return 0;
	}

	return memblockp->memory.regions[0].base;
}
EXPORT_SYMBOL_GPL(mb_start_of_DRAM);

phys_addr_t mb_end_of_DRAM(void)
{
	struct memblock *memblockp = mb_get_memblock();
	int idx;

	if (!memblockp) {
		pr_info("%s failed", __func__);
		return 0;
	}

	idx = memblockp->memory.cnt - 1;

	return (memblockp->memory.regions[idx].base +
		memblockp->memory.regions[idx].size);
}
EXPORT_SYMBOL_GPL(mb_end_of_DRAM);

static int __init mb_init(void)
{
	int ret;

	return 0;
	ret = mb_ka_init();
	if (ret) {
		pr_info("mb_ka_init failed: %d", ret);
		return ret;
	}

	mb_get_memblock();
	return 0;
}

arch_initcall(mb_init);
MODULE_AUTHOR("Zhiyong Wang <zhiyong.wang@mediatek.com>");
MODULE_AUTHOR("Stanley Chu <stanley chu@mediatek.com>");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Memory Block");
