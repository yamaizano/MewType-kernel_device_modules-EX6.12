// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2015 MediaTek Inc.
 */

#include <linux/delay.h>
#include <linux/of.h>
#include <linux/io.h>
#include <linux/kdebug.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/panic_notifier.h>
#include <linux/reboot.h>
#include <linux/sched/clock.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <asm/cacheflush.h>
#include <asm/kexec.h>
#include <asm/memory.h>
#include <asm/stacktrace.h>
#include <asm/system_misc.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/of_fdt.h>
#include <linux/of_reserved_mem.h>

#include <debug_kinfo.h>
#include <mrdump.h>
#include <mt-plat/mboot_params.h>
#include <mt-plat/mtk_system_reset.h>
#include "mrdump_mini.h"
#include "mrdump_private.h"

void mrdump_regist_hang_bt(void (*fn)(void))
{
}
EXPORT_SYMBOL_GPL(mrdump_regist_hang_bt);

int mrdump_common_die(int reboot_reason, const char *msg,
		      struct pt_regs *regs)
{
	if (reboot_reason != AEE_REBOOT_MODE_KERNEL_PANIC &&
	    reboot_reason != AEE_REBOOT_MODE_KERNEL_OOPS)
		panic("%s", msg ? msg : "Unknown error");

	return NOTIFY_DONE;
}
EXPORT_SYMBOL(mrdump_common_die);

int ipanic(struct notifier_block *this, unsigned long event, void *ptr)
{
	return NOTIFY_DONE;
}

static int ipanic_die(struct notifier_block *self, unsigned long cmd, void *ptr)
{
	return NOTIFY_DONE;
}

static struct notifier_block panic_blk = {
	.notifier_call = ipanic,
};

static struct notifier_block die_blk = {
	.notifier_call = ipanic_die,
};

static __init int mrdump_parse_chosen(struct mrdump_params *mparams)
{
	struct device_node *node;
	u32 reg[2];
	const char *lkver, *ddr_rsv, *aee_enable;

	memset(mparams, 0, sizeof(struct mrdump_params));

	node = of_find_node_by_path("/chosen");
	if (node) {
		if (of_property_read_string(node, "aee,enable", &aee_enable) == 0) {
			if (strncmp(aee_enable, "mini", 4) == 0)
				mparams->aee_enable = 1;
			else if (strncmp(aee_enable, "full", 4) == 0)
				mparams->aee_enable = 2;
		}

		if (of_property_read_u32_array(node, "mrdump,cblock",
					       reg, ARRAY_SIZE(reg)) == 0) {
			mparams->cb_addr = reg[0];
			mparams->cb_size = reg[1];
			pr_notice("%s: mrdump_cbaddr=%pa, mrdump_cbsize=%pa\n",
				  __func__, &mparams->cb_addr, &mparams->cb_size);
		}

		if (of_property_read_string(node, "mrdump,lk", &lkver) == 0) {
			strscpy(mparams->lk_version, lkver,
				sizeof(mparams->lk_version));
			pr_notice("%s: lk version %s\n", __func__, lkver);
		}

		if (of_property_read_string(node, "mrdump,ddr_rsv",
					    &ddr_rsv) == 0) {
			if (strcmp(ddr_rsv, "yes") == 0)
				mparams->drm_ready = true;
			pr_notice("%s: ddr reserve mode %s\n", __func__,
				  ddr_rsv);
		}

		return 0;
	}
	of_node_put(node);
	pr_notice("%s: Can't find chosen node\n", __func__);
	return -1;
}

#ifdef CONFIG_MODULES
/* Module notifier call back, update module info list */
static int mrdump_module_callback(struct notifier_block *nb,
				  unsigned long val, void *data)
{
	struct module *mod = data;

	if (val == MODULE_STATE_LIVE)
		load_ko_addr_list(mod);
	else if (val == MODULE_STATE_GOING)
		unload_ko_addr_list(mod);

	return NOTIFY_DONE;
}

static struct notifier_block mrdump_module_nb = {
	.notifier_call = mrdump_module_callback,
};
#endif

static int __init mrdump_panic_init(void)
{
	struct mrdump_params mparams = {};
	struct device_node *rmem_node;
	struct reserved_mem *rmem;
	void *kinfo_vaddr;

#ifdef MODULE
	mrdump_module_init_mboot_params();
#endif

	if (mrdump_parse_chosen(&mparams) < 0)
		return 0;
	if ((mparams.aee_enable != 1) && (mparams.aee_enable != 2)) {
		pr_info("[mrdump] disabled\n");
		return 0;
	}

	/* Get reserved memory */
	rmem_node = of_find_compatible_node(NULL, NULL, DEBUG_COMPATIBLE);
	if (!rmem_node) {
		pr_info("[mrdump] no node for reserved memory\n");
		return -EINVAL;
	}

	rmem = of_reserved_mem_lookup(rmem_node);
	if (!rmem) {
		pr_info("[mrdump] cannot lookup reserved memory\n");
		return -EINVAL;
	}

	pr_info("[mrdump] phys:0x%llx - 0x%llx (0x%llx)\n",
		(unsigned long long)rmem->base,
		(unsigned long long)rmem->base + (unsigned long long)rmem->size,
		(unsigned long long)rmem->size);

	kinfo_vaddr = memremap(rmem->base, rmem->size, MEMREMAP_WB);
	if (!kinfo_vaddr) {
		pr_info("[mrdump] failed to map debug-kinfo\n");
		return -ENOMEM;
	}

	memset(kinfo_vaddr, 0, sizeof(struct kernel_all_info));
	rmem->priv = kinfo_vaddr;
	pr_info("[mrdump] rmem->priv = %lx\n", (unsigned long)rmem->priv);


	mrdump_cblock_init(&mparams);
	if (mrdump_cblock == NULL) {
		pr_notice("%s: MT-RAMDUMP no control block\n", __func__);
		return -EINVAL;
	}
	mrdump_mini_init(&mparams);

#ifdef MODULE
	mrdump_mini_add_misc_pa((unsigned long)rmem->priv, rmem->base,
			rmem->size, 0, MRDUMP_MINI_MISC_LOAD);
	mrdump_ka_init(rmem->priv);
#endif

	atomic_notifier_chain_register(&panic_notifier_list, &panic_blk);
	register_die_notifier(&die_blk);
#ifdef CONFIG_MODULES
	register_module_notifier(&mrdump_module_nb);
#endif
	pr_debug("ipanic: startup\n");
	return 0;
}

arch_initcall(mrdump_panic_init);

#ifdef MODULE
static void __exit mrdump_panic_exit(void)
{
	atomic_notifier_chain_unregister(&panic_notifier_list, &panic_blk);
	unregister_die_notifier(&die_blk);
#ifdef CONFIG_MODULES
	unregister_module_notifier(&mrdump_module_nb);
#endif
	pr_debug("ipanic: exit\n");
}
module_exit(mrdump_panic_exit);
#endif
