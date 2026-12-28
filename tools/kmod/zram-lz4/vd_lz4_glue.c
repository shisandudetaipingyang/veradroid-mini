/* VeraDroid: per-device comp_algorithm for the staging zram of 3.0.35 / 3.10.53. GPL-2.0. */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include "vd_lz4.h"

int vd_lz4_allowed;
module_param_named(vd_lz4, vd_lz4_allowed, int, 0444);
MODULE_PARM_DESC(vd_lz4, "offer lz4 in comp_algorithm (default 0: lzo only, like the stock driver)");

ssize_t vd_comp_algorithm_show(int init_done, int use_lz4, char *buf)
{
	(void)init_done;
	if (!vd_lz4_allowed)
		return sprintf(buf, "[lzo]\n");
	return sprintf(buf, use_lz4 ? "lzo [lz4]\n" : "[lzo] lz4\n");
}

ssize_t vd_comp_algorithm_store(int init_done, int *use_lz4, const char *buf, size_t len)
{
	size_t n = len;
	while (n && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
		n--;
	if (init_done)
		return -EBUSY;
	if (n == 3 && !strncmp(buf, "lzo", 3))
		*use_lz4 = 0;
	else if (n == 3 && !strncmp(buf, "lz4", 3) && vd_lz4_allowed)
		*use_lz4 = 1;
	else
		return -EINVAL;
	return len;
}
