#!/usr/bin/env bash
set -euo pipefail

export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
export FORCE_UNSAFE_CONFIGURE=1

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC_DIR="$REPO_ROOT/kmod-rtl8221b-gigalite"
DIST_DIR="$REPO_ROOT/dist"
SDK_DIR="/opt/openwrt-sdk/sdk"
PKG_DST="$SDK_DIR/package/kernel/rtl8221b-gigalite"

if [ ! -d "$SDK_DIR" ]; then
    echo "ERROR: OpenWrt SDK not found at $SDK_DIR" >&2
    exit 1
fi

if [ ! -d "$SRC_DIR" ]; then
    echo "ERROR: Package source not found at $SRC_DIR" >&2
    exit 1
fi

echo "==> Syncing package source to $PKG_DST"
rm -rf "$PKG_DST"
mkdir -p "$PKG_DST"
cp -a "$SRC_DIR"/. "$PKG_DST"/
find "$PKG_DST" -type f \( -name '*.c' -o -name '*.h' -o -name 'Makefile' \) -exec sed -i 's/\r$//' {} +

cd "$SDK_DIR"

echo "==> Refreshing OpenWrt SDK package metadata"
rm -rf tmp
make defconfig >/dev/null

if grep -q 'CONFIG_PACKAGE_kmod-rtl8221b-gigalite' .config; then
    sed -i 's/^# CONFIG_PACKAGE_kmod-rtl8221b-gigalite is not set/CONFIG_PACKAGE_kmod-rtl8221b-gigalite=m/' .config
    sed -i 's/^CONFIG_PACKAGE_kmod-rtl8221b-gigalite=.*/CONFIG_PACKAGE_kmod-rtl8221b-gigalite=m/' .config
else
    echo 'CONFIG_PACKAGE_kmod-rtl8221b-gigalite=m' >> .config
fi
yes "" | make oldconfig >/dev/null 2>&1 || true

echo "==> Building package/kernel/rtl8221b-gigalite"
make package/kernel/rtl8221b-gigalite/clean V=s
make package/kernel/rtl8221b-gigalite/compile V=s

mkdir -p "$DIST_DIR"
rm -f "$DIST_DIR"/*.ko "$DIST_DIR"/*.apk "$DIST_DIR"/*.ipk

KO_PATH=$(find "$SDK_DIR/build_dir" "$SDK_DIR/staging_dir" -type f -name 'rtl8221b_gigalite.ko' | head -n 1 || true)
PKG_PATHS=$(find "$SDK_DIR/bin" -type f \( -name 'kmod-rtl8221b-gigalite*.apk' -o -name 'kmod-rtl8221b-gigalite*.ipk' \) || true)

if [ -z "$KO_PATH" ]; then
    echo "ERROR: Built rtl8221b_gigalite.ko not found under $SDK_DIR/build_dir" >&2
    exit 1
fi

cp -f "$KO_PATH" "$DIST_DIR/"
if [ -n "$PKG_PATHS" ]; then
    for p in $PKG_PATHS; do
        cp -f "$p" "$DIST_DIR/"
    done
fi

echo "==> Built artifacts in $DIST_DIR:"
ls -lh "$DIST_DIR"

echo "==> ELF & modinfo verification:"
file "$DIST_DIR/rtl8221b_gigalite.ko"
if command -v modinfo >/dev/null 2>&1; then
    modinfo "$DIST_DIR/rtl8221b_gigalite.ko"
else
    strings "$DIST_DIR/rtl8221b_gigalite.ko" | grep -E '^(vermagic=|license=|author=|description=|parm)' || true
fi

NM_BIN=$(find "$SDK_DIR/staging_dir" -type f -name 'aarch64-openwrt-linux*-nm' | head -n 1 || true)
SYMVERS_FILE=$(find "$SDK_DIR/build_dir" -maxdepth 4 -type f -name 'Module.symvers' -path '*/linux-*/*' | head -n 1 || true)
if [ -n "$NM_BIN" ]; then
    echo "==> Checking undefined symbols against Module.symvers:"
    missing=0
    while read -r _ sym; do
        [ -z "$sym" ] && continue
        if [ -n "$SYMVERS_FILE" ] && grep -qE "[[:space:]]${sym}[[:space:]]" "$SYMVERS_FILE"; then
            line=$(grep -E "[[:space:]]${sym}[[:space:]]" "$SYMVERS_FILE" | head -n 1)
            echo "  OK: $sym ($line)"
        else
            echo "  MISSING: $sym"
            missing=1
        fi
    done < <("$NM_BIN" -u "$DIST_DIR/rtl8221b_gigalite.ko")
    if [ "$missing" -ne 0 ]; then
        echo "ERROR: Unresolved kernel symbols detected!" >&2
        exit 1
    fi
fi

APK_BIN="$SDK_DIR/staging_dir/host/bin/apk"
if [ -x "$APK_BIN" ] && [ -n "$PKG_PATHS" ]; then
    echo "==> APK package metadata & file list:"
    for apk in "$DIST_DIR"/*.apk; do
        [ -f "$apk" ] || continue
        "$APK_BIN" adbdump "$apk" | grep -E '^(  path:|  name:|  version:|  arch:|  depends:|  install-if:|    - name:)' || true
    done
fi
