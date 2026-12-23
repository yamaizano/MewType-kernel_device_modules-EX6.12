/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2023 MediaTek Inc.
 */

#ifndef _TOOLS_KSYM_H_
#define _TOOLS_KSYM_H_

#include <linux/types.h> // for phys_addr_t
#include <linux/random.h>

#include <linux/err.h>

#include <linux/module.h>
#include <linux/printk.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>

#include <linux/ioport.h>
#include <linux/string.h>
#include <asm/memory.h>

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

#define KV		(mtk_kimage_vaddr()+64*1024)
#define S_MAX		SZ_128M
#define SM_SIZE		28
#define TT_SIZE		256
#define NAME_LEN	128

int __init tools_ka_init(void);
unsigned long __init tools_addr_find(const char *name);
#endif /* _TOOLS_KSYM_H */
