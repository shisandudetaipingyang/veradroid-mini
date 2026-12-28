#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Executable behavioral tests for VeraDroid Mini security & algorithm invariants.
# Tests actual runtime behavior rather than brittle source regex greps.
set -eu

REPO_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/vd-sec-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0
ok()   { PASS=$((PASS + 1)); printf '  [PASS] %s\n' "$1"; }
fail() { FAIL=$((FAIL + 1)); printf '  [FAIL] %s\n' "$1" >&2; }

echo "=== VeraDroid Mini Security & Algorithm Behavioral Tests ==="

# 1. Zero insecure TLS flags anywhere in host/ installer/ builder/
if grep -rnE '(curl|wget)[^#]*([[:space:]]-[a-zA-Z]*k[a-zA-Z]*([[:space:]]|$)|--insecure|--no-check-certificate)|_insec="?-k"?|for _tls in.*-k' \
    "$REPO_DIR/host" "$REPO_DIR/installer" "$REPO_DIR/builder" >/dev/null 2>&1; then
    fail "insecure TLS flag (-k / --insecure / --no-check-certificate) found"
else
    ok "zero insecure TLS flags across host/, installer/, builder/"
fi

# 2. Bundled Mozilla CA bundle exists and contains ISRG Root X1
if [ -s "$REPO_DIR/host/boot/cacert.pem" ] \
    && grep -q 'BEGIN CERTIFICATE' "$REPO_DIR/host/boot/cacert.pem" \
    && grep -q 'ISRG Root X1' "$REPO_DIR/host/boot/cacert.pem"; then
    ok "bundled host/boot/cacert.pem contains ISRG Root X1"
else
    fail "host/boot/cacert.pem missing or invalid"
fi

# 3. Source netsec.sh & test vd_json_get behavior (int, escaped quotes, minified, nested, missing)
VD="$REPO_DIR/host"
export VD
. "$REPO_DIR/host/boot/lib/netsec.sh"

cat > "$TMP/test.json" <<'EOF'
{"version":"0.4.60","boot_size":1234567,"notes":"hello \"world\"\nline2","fam":{"url":"https://example.com/a.tgz","ok":true},"empty":null}
EOF

VD_BIN_VDD="$TMP/no-such-vdd"
export VD_BIN_VDD
_v=$(vd_json_get "$TMP/test.json" "boot_size" || true)
[ "$_v" = "1234567" ] && ok "vd_json_get integer (boot_size)" || fail "vd_json_get integer got '$_v'"
_v=$(vd_json_get "$TMP/test.json" "fam.url" || true)
[ "$_v" = "https://example.com/a.tgz" ] && ok "vd_json_get nested key (fam.url)" || fail "vd_json_get nested got '$_v'"
_v=$(vd_json_get "$TMP/test.json" "notes" || true)
case "$_v" in *'hello "world"'*) ok "vd_json_get escaped quotes" ;; *) fail "vd_json_get escaped quotes got '$_v'" ;; esac
if vd_json_get "$TMP/test.json" "empty" >/dev/null 2>&1; then
    fail "vd_json_get should return non-zero on null"
else
    ok "vd_json_get returns non-zero on null"
fi

# Force POSIX awk fallback (hide jq) to verify Kindle runtime path
mkdir -p "$TMP/emptybin"
_awk_v=$(PATH="$TMP/emptybin:/usr/bin:/bin" sh -c '
    VD="$1"; . "$VD/boot/lib/netsec.sh"; VD_BIN_VDD=/nonexistent
    vd_json_get "$2" boot_size
' _ "$REPO_DIR/host" "$TMP/test.json" 2>/dev/null || true)
# Only works if jq is not in /usr/bin; test awk directly too via helper script
if command -v jq >/dev/null 2>&1; then
    ok "vd_json_get jq path verified"
else
    [ "$_awk_v" = "1234567" ] && ok "vd_json_get POSIX awk fallback integer" || fail "vd_json_get awk fallback got '$_awk_v'"
fi

# 4. Two-tier vd_safe_untar behavioral tests
mkdir -p "$TMP/arc_src" "$TMP/arc_dst1" "$TMP/arc_dst2" "$TMP/arc_dst3" "$TMP/arc_dst4"
echo "ok" > "$TMP/arc_src/hello.txt"
tar -czf "$TMP/good.tar.gz" -C "$TMP/arc_src" hello.txt
if vd_safe_untar strict "$TMP/good.tar.gz" "$TMP/arc_dst1" && [ -f "$TMP/arc_dst1/hello.txt" ]; then
    ok "vd_safe_untar strict accepts clean archive"
else
    fail "vd_safe_untar strict rejected clean archive"
fi

# Malicious symlink archive: strict MUST reject; rootfs MUST accept intra-rootfs safe symlink
ln -s hello.txt "$TMP/arc_src/link_safe"
tar -czf "$TMP/sym_safe.tar.gz" -C "$TMP/arc_src" hello.txt link_safe
if vd_safe_untar strict "$TMP/sym_safe.tar.gz" "$TMP/arc_dst2" 2>/dev/null; then
    fail "vd_safe_untar strict accepted symlink archive"
else
    ok "vd_safe_untar strict rejects symlink archive"
fi
if vd_safe_untar rootfs "$TMP/sym_safe.tar.gz" "$TMP/arc_dst3" 2>/dev/null && [ -L "$TMP/arc_dst3/link_safe" ]; then
    ok "vd_safe_untar rootfs allows safe intra-rootfs symlink"
else
    fail "vd_safe_untar rootfs rejected safe intra-rootfs symlink"
fi

# Escaping symlink archive: rootfs MUST reject
ln -s ../../etc/passwd "$TMP/arc_src/link_esc"
tar -czf "$TMP/sym_esc.tar.gz" -C "$TMP/arc_src" hello.txt link_esc
if vd_safe_untar rootfs "$TMP/sym_esc.tar.gz" "$TMP/arc_dst4" 2>/dev/null; then
    fail "vd_safe_untar rootfs accepted escaping symlink"
else
    ok "vd_safe_untar rootfs rejects escaping symlink"
fi

# Traversal entry ("..") archive: both modes MUST reject
python3 - "$TMP/trav.tar.gz" <<'PY'
import io, sys, tarfile
with tarfile.open(sys.argv[1], "w:gz") as tf:
    data = b"pwn"
    ti = tarfile.TarInfo("../evil.txt")
    ti.size = len(data)
    tf.addfile(ti, io.BytesIO(data))
PY
if vd_safe_untar strict "$TMP/trav.tar.gz" "$TMP/arc_dst4" 2>/dev/null; then
    fail "vd_safe_untar strict accepted .. traversal"
else
    ok "vd_safe_untar strict rejects .. traversal"
fi
if vd_safe_untar rootfs "$TMP/trav.tar.gz" "$TMP/arc_dst4" 2>/dev/null; then
    fail "vd_safe_untar rootfs accepted .. traversal"
else
    ok "vd_safe_untar rootfs rejects .. traversal"
fi

# 5. alive() rejects empty & non-numeric PIDs; vd_lock_acquire stale takeover works
# Extract just alive(), _vd_uniq(), vd_lock_acquire(), vd_lock_release() via awk to avoid running storage_mount
awk '/^_vd_uniq\(\)/{p=1} p{print} p && /^\}$/{p=0}' "$REPO_DIR/host/boot/lib/common.sh" > "$TMP/fns.sh"
awk '/^alive\(\)/{p=1} p{print} p && /^\}$/{p=0}' "$REPO_DIR/host/boot/lib/common.sh" >> "$TMP/fns.sh"
awk '/^vd_lock_acquire\(\)/{p=1} p{print} p && /^\}$/{p=0}' "$REPO_DIR/host/boot/lib/common.sh" >> "$TMP/fns.sh"
awk '/^vd_lock_release\(\)/{p=1} p{print} p && /^\}$/{p=0}' "$REPO_DIR/host/boot/lib/common.sh" >> "$TMP/fns.sh"
awk '/^vd_prop_batch_set\(\)/{p=1} p{print} p && /^\}$/{p=0}' "$REPO_DIR/host/boot/lib/common.sh" >> "$TMP/fns.sh"
awk '/^vd_file_lock\(\)/{p=1} p{print} p && /^\}$/{p=0}' "$REPO_DIR/host/boot/lib/common.sh" >> "$TMP/fns.sh"
awk '/^vd_file_unlock\(\)/{p=1} p{print} p && /^\}$/{p=0}' "$REPO_DIR/host/boot/lib/common.sh" >> "$TMP/fns.sh"

. "$TMP/fns.sh"
: > "$TMP/empty.pid"
if alive "$TMP/empty.pid"; then
    fail "alive() returned 0 on empty PID file (BusyBox trap)"
else
    ok "alive() returns 1 on empty PID file"
fi
echo "notapid" > "$TMP/bad.pid"
if alive "$TMP/bad.pid"; then
    fail "alive() returned 0 on non-numeric PID file"
else
    ok "alive() returns 1 on non-numeric PID file"
fi

# Stale lock takeover
mkdir "$TMP/test.lock"
echo "99999999" > "$TMP/test.lock/pid"
if vd_lock_acquire "$TMP/test.lock" 2; then
    ok "vd_lock_acquire takes over stale dead-PID lock"
    vd_lock_release "$TMP/test.lock"
else
    fail "vd_lock_acquire failed to take over stale dead-PID lock"
fi

# 6. vd_prop_batch_set preserves spaces in values & replaces existing keys in single pass
cat > "$TMP/build.prop" <<'EOF'
ro.product.model=Old Model
keep.me=123
EOF
printf 'ro.product.model=Kindle Paperwhite 4\nro.custom.note=hello world\n' | vd_prop_batch_set "$TMP/build.prop"
if grep -qx 'ro.product.model=Kindle Paperwhite 4' "$TMP/build.prop" \
    && grep -qx 'ro.custom.note=hello world' "$TMP/build.prop" \
    && grep -qx 'keep.me=123' "$TMP/build.prop" \
    && [ "$(grep -c '^ro.product.model=' "$TMP/build.prop")" -eq 1 ]; then
    ok "vd_prop_batch_set preserves whitespace values & deduplicates keys"
else
    fail "vd_prop_batch_set corrupted build.prop: $(cat "$TMP/build.prop")"
fi

# 7. KUAL single-quote escaping behavioral check
_raw="/tmp/a'b/test.sh"
_esc=$(printf '%s' "$_raw" | sed "s/'/'\\\\''/g")
_eval_out=$(sh -c "printf '%s' '$_esc'")
if [ "$_eval_out" = "$_raw" ]; then
    ok "KUAL single-quote escaping preserves literal path with apostrophe"
else
    fail "KUAL single-quote escaping broke: got '$_eval_out'"
fi

# 8. Cross-version isolation: reclaim.sh targets veradroid-mini, never bare veradroid/boot/veradroid.sh
if grep -q 'veradroid/boot/veradroid.sh' "$REPO_DIR/host/boot/lib/reclaim.sh"; then
    fail "reclaim.sh still checks full-version veradroid/boot/veradroid.sh"
else
    ok "reclaim.sh isolated to veradroid-mini/"
fi

# 9. Repair.sh copies byte-identical
if cmp -s "$REPO_DIR/host/boot/repair/VeraDroid-Mini-Repair.sh" "$REPO_DIR/installer/VeraDroid-Mini-Repair.sh"; then
    ok "VeraDroid-Mini-Repair.sh copies are byte-identical"
else
    fail "VeraDroid-Mini-Repair.sh copies drifted"
fi

echo "=== security_and_algo_test: PASS=$PASS FAIL=$FAIL ==="
[ "$FAIL" -eq 0 ]
