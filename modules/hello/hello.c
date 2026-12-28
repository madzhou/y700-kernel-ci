// SPDX-License-Identifier: GPL-2.0
// Minimal external module used to validate the GKI 5.10.233 build environment.
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/utsname.h>

static int __init hello_init(void)
{
	pr_info("hello_gki: loaded on %s %s\n", utsname()->sysname,
		utsname()->release);
	return 0;
}

static void __exit hello_exit(void)
{
	pr_info("hello_gki: unloaded\n");
}

module_init(hello_init);
module_exit(hello_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("y700-kernel-ci");
MODULE_DESCRIPTION("Minimal build probe module for GKI 5.10.233");
MODULE_VERSION("0.1");
