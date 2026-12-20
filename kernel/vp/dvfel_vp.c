// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 djnice <djnice@freemail.hu>
/*
 * dvfel_vp - the video processor of dvfel as a module of its own (Amlogic S5, Android 5.4 kernels): dynamic tone
 * mapping (HDR10, HDR10+, Dolby Vision after the Dolby core), the scene's colour, the live black bars, the black
 * level - dvfel_dtm.c, which dvfel.ko carried in 2026.12.13.1 .. 2026.12.18.x. Apart from the FEL compositor it can be
 * loaded beside a firmware's own dvfel (Dune HD r25: the plugin s928x_dvfel) and updated on its own; a fault in it
 * cannot take Dolby Vision FEL down.
 *
 * /dev/dvfel_vp takes the same commands as dvfel's /dev/dvfel did: "dtm 1|3|5 <nits>", "dtm 2", "dtm 0",
 * "dtmp <name> <value>"; closing the file ends what it asked. Its state: /sys/module/dvfel_vp/parameters/dtm_*.
 *
 * Never two video processors: a dvfel with the video processor built in (2026.12.13.1 .. 2026.12.18.x: its parameter
 * dtm_on) already loaded - this module is not loaded (-EBUSY), the player keeps that dvfel's /dev/dvfel. A dvfel of
 * those loaded after this one stays idle unless told on its /dev/dvfel: a player uses /dev/dvfel_vp whenever it exists.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/delay.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/string.h>
#include <linux/amlogic/media/vfm/vframe.h>
#include <linux/amlogic/media/codec_mm/codec_mm.h>
#include "../dvfel_compat.h"
#include "dvfel_vp_version.h"

#define DRV_NAME	"dvfel_vp"

#include "../dvfel_dtm.c"

/*
 * a dvfel with the video processor built in is loaded: its parameter dtm_on (sysfs), else its tone mapping's start
 * by the module's own symbol (find_module and module_mutex are not exported to modules on these GKI kernels)
 */
static bool vp_in_dvfel(void)
{
	struct file *f = filp_open("/sys/module/dvfel/parameters/dtm_on", O_RDONLY, 0);

	if (!IS_ERR(f)) {
		filp_close(f, NULL);
		return true;
	}
	return kallsyms_lookup_name("dvfel:dtm_start") != 0;
}

static int vp_release(struct inode *inode, struct file *f)
{
	dtm_release(f);
	return 0;
}

static const struct file_operations vp_fops = {
	.owner = THIS_MODULE,
	.write = dvfel_write,
	.release = vp_release,
};

static struct miscdevice vp_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = DRV_NAME,
	.fops = &vp_fops,
	.mode = 0666,
};

static int __init vp_init(void)
{
	int ret;

	if (vp_in_dvfel()) {
		pr_warn(DRV_NAME ": the loaded dvfel has the video processor built in: not loaded (its /dev/dvfel has it)\n");
		return -EBUSY;
	}
	dtm_init();
	ret = misc_register(&vp_misc);
	if (ret) {
		dtm_exit();
		return ret;
	}
	pr_info(DRV_NAME ": %s loaded\n", DVFEL_VP_VERSION);
	return 0;
}

static void __exit vp_exit(void)
{
	misc_deregister(&vp_misc);	/* no new writer: then the tone mapping ends */
	dtm_exit();
}

module_init(vp_init);
module_exit(vp_exit);

MODULE_DESCRIPTION("dvfel video processor: dynamic tone mapping and scene measurement for Amlogic S5");
MODULE_LICENSE("GPL");
MODULE_VERSION(DVFEL_VP_VERSION);
