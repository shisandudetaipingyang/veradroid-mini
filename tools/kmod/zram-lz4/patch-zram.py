#!/usr/bin/env python3
"""patch-zram.py <zram-src-dir> [lz4-src-dir]: add vendored lz4 v1.12.0 to a staging zram copy
(3.0.35 xvmalloc or 3.10.53 zsmalloc) with per-device vd_algo and mutex/rw_semaphore detection."""
import os
import re
import shutil
import sys

if len(sys.argv) < 2:
    sys.exit("Usage: patch-zram.py <zram-src-dir> [lz4-src-dir]")

z = sys.argv[1]
here = os.path.dirname(os.path.abspath(__file__))
lz4_dir = sys.argv[2] if len(sys.argv) >= 3 else os.path.join(here, "third_party", "lz4")


def sub(path, old, new, count=1, regex=False):
    with open(path) as f:
        s = f.read()
    n = len(re.findall(old, s)) if regex else s.count(old)
    if n < count:
        sys.exit("%s: %r found %d times, want >= %d" % (path, old, n, count))
    s = re.sub(old, new, s) if regex else s.replace(old, new)
    with open(path, "w") as f:
        f.write(s)


# 1. Add per-device vd_algo to struct zram and detect init_lock type (mutex vs rw_semaphore).
hdr = os.path.join(z, "zram_drv.h")
with open(hdr) as f:
    hs = f.read()
if "int vd_algo;" not in hs:
    m = re.search(r"(int\s+init_done\s*;)", hs)
    if not m:
        sys.exit("%s: init_done field not found in struct zram" % hdr)
    hs = hs.replace(m.group(1), m.group(1) + "\n\tint vd_algo;", 1)
    with open(hdr, "w") as f:
        f.write(hs)

if re.search(r"struct\s+rw_semaphore\s+init_lock\s*;", hs):
    lock_enter = "down_write(&zram->init_lock);"
    lock_exit = "up_write(&zram->init_lock);"
    rd_enter = "down_read(&zram->init_lock);"
    rd_exit = "up_read(&zram->init_lock);"
elif re.search(r"struct\s+mutex\s+init_lock\s*;", hs):
    lock_enter = "mutex_lock(&zram->init_lock);"
    lock_exit = "mutex_unlock(&zram->init_lock);"
    rd_enter = "mutex_lock(&zram->init_lock);"
    rd_exit = "mutex_unlock(&zram->init_lock);"
else:
    # Fallback for older trees that rely on down_write/mutex_lock elsewhere
    lock_enter = ""
    lock_exit = ""
    rd_enter = ""
    rd_exit = ""

# 2. Patch zram_drv.c to use per-device zram->vd_algo.
d = os.path.join(z, "zram_drv.c")
sub(d, "#include <linux/lzo.h>", '#include <linux/lzo.h>\n#include "vd_lz4.h"')
sub(d, "lzo1x_1_compress(", "vd_zcompress_dev(zram->vd_algo, ")
sub(d, "lzo1x_decompress_safe(", "vd_zdecompress_dev(zram->vd_algo, ")
sub(d, "LZO1X_MEM_COMPRESS", "VD_ZWORKMEM")

# 3. Patch zram_sysfs.c with locked per-device comp_algorithm show/store.
s = os.path.join(z, "zram_sysfs.c")
sysfs_snippet = """#include "vd_lz4.h"
static ssize_t comp_algorithm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
\tstruct zram *zram = dev_to_zram(dev);
\tssize_t ret;
\t%s
\tret = vd_comp_algorithm_show(zram->init_done, zram->vd_algo, buf);
\t%s
\treturn ret;
}
static ssize_t comp_algorithm_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len)
{
\tstruct zram *zram = dev_to_zram(dev);
\tssize_t ret;
\t%s
\tret = vd_comp_algorithm_store(zram->init_done, &zram->vd_algo, buf, len);
\t%s
\treturn ret;
}
static DEVICE_ATTR(comp_algorithm, S_IRUGO | S_IWUSR, comp_algorithm_show, comp_algorithm_store);
static DEVICE_ATTR(disksize,""" % (rd_enter, rd_exit, lock_enter, lock_exit)
sub(s, "static DEVICE_ATTR(disksize,", sysfs_snippet)
sub(s, "\t&dev_attr_disksize.attr,", "\t&dev_attr_disksize.attr,\n\t&dev_attr_comp_algorithm.attr,")

# 4. Copy glue and vendored lz4 v1.12.0 sources.
for f in ("vd_lz4.h", "vd_lz4_glue.c", "vd_lz4_impl.c"):
    shutil.copy(os.path.join(here, f), z)

dst_lz4 = os.path.join(z, "third_party", "lz4")
os.makedirs(dst_lz4, exist_ok=True)
for f in ("lz4.c", "lz4.h"):
    shutil.copy(os.path.join(lz4_dir, f), os.path.join(dst_lz4, f))

# 5. Update Makefile.
m = os.path.join(z, "Makefile")
with open(m) as f:
    mt = f.read()
mt = re.sub(r"^(zram-y\s*:=.*)$", r"\1 vd_lz4_glue.o vd_lz4_impl.o", mt, flags=re.M)
with open(m, "w") as f:
    f.write(mt)
print("patched", z)
