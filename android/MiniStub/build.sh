#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Build com.veradroid.mini (MiniStub.apk) in an isolated temp dir using vdaosp:7.1.
# Never modifies $AOSP_WORK/src (mounted read-only as /aosp:ro).
set -eu

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
OUT_APK="$SCRIPT_DIR/MiniStub.apk"
AOSP_DIR="${AOSP_DIR:-${AOSP_WORK:-}}"
DOCKER_IMAGE="${DOCKER_IMAGE:-vdaosp:7.1}"
NAS_HELPER="${NAS_HELPER:-$HOME/src}"

WORK=""
TMP_OUT=""
cleanup() {
    [ -n "$WORK" ] && rm -rf "$WORK"
    [ -n "$TMP_OUT" ] && rm -f "$TMP_OUT"
}
trap cleanup EXIT INT TERM

build_local_nas() {
    WORK=$(mktemp -d "${TMPDIR:-/tmp}/ministub-build.XXXXXX")
    mkdir -p "$WORK/src"
    cp "$SCRIPT_DIR/AndroidManifest.xml" "$WORK/"
    cp -a "$SCRIPT_DIR/src/." "$WORK/src/"
    chmod -R u+rwX,go-w "$WORK"

    docker run --rm -u 0 \
        -v "$AOSP_DIR:/aosp:ro" \
        -v "$WORK:/work" \
        "$DOCKER_IMAGE" \
        sh -ec '
            AAPT=/aosp/out/host/linux-x86/bin/aapt
            DX=/aosp/out/host/linux-x86/bin/dx
            ZIPALIGN=/aosp/out/host/linux-x86/bin/zipalign
            SIGNAPK=/aosp/out/host/linux-x86/framework/signapk.jar
            LIB64=/aosp/out/host/linux-x86/lib64
            FW_JAR=/aosp/out/target/common/obj/JAVA_LIBRARIES/framework_intermediates/classes.jar
            FW_RES=/aosp/out/target/product/kindle/system/framework/framework-res.apk
            CERT=/aosp/src/build/target/product/security/platform.x509.pem
            KEY=/aosp/src/build/target/product/security/platform.pk8

            cd /work
            mkdir -p classes
            javac -source 1.7 -target 1.7 -encoding UTF-8 \
                -classpath "$FW_JAR" \
                -d classes \
                $(find src -name "*.java" | sort)

            "$DX" --dex --output=classes.dex classes

            "$AAPT" package -f -M AndroidManifest.xml -I "$FW_RES" -F unsigned.apk
            "$AAPT" add -f unsigned.apk classes.dex >/dev/null

            "$ZIPALIGN" -f 4 unsigned.apk aligned.apk

            java -Djava.library.path="$LIB64" -jar "$SIGNAPK" -a 4 "$CERT" "$KEY" aligned.apk MiniStub.apk

            echo "=== aapt dump badging ==="
            "$AAPT" dump badging MiniStub.apk | head -n 10
            echo "=== zipalign -c 4 ==="
            "$ZIPALIGN" -c -v 4 MiniStub.apk | tail -n 5
            echo "=== APK Sig Block 42 ==="
            grep -aob "APK Sig Block 42" MiniStub.apk
        '

    TMP_OUT=$(mktemp "${OUT_APK}.tmp.XXXXXX")
    cp -f "$WORK/MiniStub.apk" "$TMP_OUT"
}

if [ -n "$AOSP_DIR" ] && [ -d "$AOSP_DIR/out" ] && command -v docker >/dev/null 2>&1; then
    build_local_nas
elif [ -x "$NAS_HELPER" ]; then
    echo "Delegating MiniStub build to build host..."
    REMOTE_DIR="/tmp/ministub-src.$$"
    TMP_OUT=$(mktemp "${OUT_APK}.tmp.XXXXXX")
    "$NAS_HELPER" "rm -rf '$REMOTE_DIR' && mkdir -p '$REMOTE_DIR'"
    COPYFILE_DISABLE=1 tar -C "$SCRIPT_DIR" -cf - AndroidManifest.xml src build.sh | "$NAS_HELPER" "tar -C '$REMOTE_DIR' -xf -"
    "$NAS_HELPER" "sh '$REMOTE_DIR/build.sh'"
    "$NAS_HELPER" "cat '$REMOTE_DIR/MiniStub.apk'" > "$TMP_OUT"
    "$NAS_HELPER" "rm -rf '$REMOTE_DIR'"
else
    echo "ERROR: Neither local \$AOSP_DIR/out + docker nor NAS_HELPER ($NAS_HELPER) available." >&2
    exit 1
fi

[ -s "$TMP_OUT" ] || { echo "ERROR: MiniStub.apk build produced an empty file!" >&2; exit 1; }
SIZE=$(wc -c < "$TMP_OUT" | tr -d ' ')
case "$SIZE" in
    ''|*[!0-9]*) echo "ERROR: invalid APK size: $SIZE" >&2; exit 1 ;;
esac
if [ "$SIZE" -le 0 ] || [ "$SIZE" -ge 102400 ]; then
    echo "ERROR: MiniStub.apk ($SIZE bytes) must be strictly between 1 and 102399 bytes!" >&2
    exit 1
fi
mv -f "$TMP_OUT" "$OUT_APK"
TMP_OUT=""
echo "Built $OUT_APK ($SIZE bytes)"
