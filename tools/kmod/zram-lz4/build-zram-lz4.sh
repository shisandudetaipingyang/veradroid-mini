#!/bin/sh
# build-zram-lz4.sh <out-dir>: zram.ko with vendored lz4 v1.12.0 for the 3.0.35 and 3.10.53 sets (runs ON the build host).
# Same zram sources as the shipped zram.ko of each set (build30.sh / build-zram.sh / build-kt3-extra.sh), patched by
# patch-zram.py. Without the module parameter vd_lz4=1 the module behaves like the stock one (comp_algorithm shows only [lzo]);
# kmod.sh passes vd_lz4=1 only when ZRAM_LZ4=1.
set -eu
OUT=$1
HERE=$(cd "$(dirname "$0")" && pwd)
B=${B:-$WORK/ld-build}
K=$AOSP_WORK/kmod
TC=$AOSP_WORK/src/prebuilts/gcc/linux-x86/arm/arm-linux-androideabi-4.9/bin/arm-linux-androideabi-
L=$HERE/third_party/lz4

check_kmod_div() {
    _ko=$1; _name=$2
    if ${TC}nm -u "$_ko" | grep -qE '__aeabi_(ul|l)divmod'; then
        echo "$_name: 64-bit division helper referenced" >&2
        return 1
    fi
    _idiv=$(${TC}objdump -d "$_ko" | grep -cE '\b[su]div\b' || true)
    if [ "$_idiv" -ne 0 ]; then
        echo "$_name: IDIV_COUNT=$_idiv (must be 0)" >&2
        return 1
    fi
    return 0
}

one() { # name tree zram-src-dir out-rel
    z=$B/zlz4-$1
    rm -rf "$z" && mkdir -p "$z"
    cp "$3"/*.[ch] "$3/Makefile" "$z/"
    rm -f "$z"/*.mod.c "$z"/vd_*
    python3 "$HERE/patch-zram.py" "$z" "$L" >/dev/null
    docker run --rm --cpus=2 --memory=3g \
        -v "$AOSP_WORK:$AOSP_WORK" -v "$WORK/aosp:$WORK/aosp" -v "$B:$B" -w "$2" vdaosp:7.1 \
        sh -c "export ARCH=arm CROSS_COMPILE='$TC'; nice -n 12 make M='$z' modules > '$z/build.log' 2>&1" \
        || { grep -E "error" "$z/build.log" | head; return 1; }
    check_kmod_div "$z/zram.ko" "$1"
    mkdir -p "$OUT/$4"
    cp "$z/zram.ko" "$OUT/$4/zram.ko"
    "${TC}strip" --strip-debug "$OUT/$4/zram.ko"
    echo "$4/zram.ko $(strings "$OUT/$4/zram.ko" | grep '^vermagic=')"
}

# generic 3.0.35 (PW3 config): zram source straight from the tree, as build-zram.sh
G=$B/zsrc-pw3-30
rm -rf "$G" && mkdir -p "$G"
cp "$K/linux-3.0.35-amazon/drivers/staging/zram"/*.[ch] "$G/"
printf 'obj-m := zram.o\nzram-y := zram_drv.o zram_sysfs.o xvmalloc.o\nccflags-y := -I$(src) -fno-pic -UCONFIG_ZRAM_DEBUG\n' > "$G/Makefile"

rm -rf "$OUT" && mkdir -p "$OUT"
pids=""
one pw3-30 "$K/linux-3.0.35-amazon" "$G" "3.0.35-lab126" & pids="$pids $!"
one kv-565 "$K/old30/src-kv-565" "$K/old30/zram-kv-565" "3.0.35-lab126/kv-565" & pids="$pids $!"
one pw2-5451 "$K/old30/src-pw2-5451" "$K/old30/zram-pw2-5451" "3.0.35-lab126/pw2-5451" & pids="$pids $!"
one kt3-5162 "$K/kt3/amz" "$K/kt3/out-zram" "3.10.53-lab126/kt3-5162" & pids="$pids $!"

fail=0
for p in $pids; do
    wait "$p" || fail=1
done
[ "$fail" -eq 0 ] || exit 1
find "$OUT" -name zram.ko | wc -l
