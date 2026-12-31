#!/usr/bin/env bash
set -euo pipefail

SDK_DIR="/opt/openwrt-sdk"
SDK_URL="https://downloads.openwrt.org/releases/25.12.7/targets/mediatek/filogic/openwrt-sdk-25.12.7-mediatek-filogic_gcc-14.3.0_musl.Linux-x86_64.tar.zst"
SHA_URL="https://downloads.openwrt.org/releases/25.12.7/targets/mediatek/filogic/sha256sums"
SDK_TAR="openwrt-sdk-25.12.7-mediatek-filogic_gcc-14.3.0_musl.Linux-x86_64.tar.zst"

echo "[1/4] Installing WSL2 build prerequisites..."
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq build-essential gawk unzip file libncurses-dev zlib1g-dev libssl-dev libelf-dev bc flex bison rsync zstd curl wget ca-certificates

mkdir -p "$SDK_DIR"
cd "$SDK_DIR"

echo "[2/4] Downloading OpenWrt 25.12.7 checksums and SDK..."
curl -fL --retry 3 -o sha256sums "$SHA_URL"
if [ ! -f "$SDK_TAR" ] || ! grep "$SDK_TAR" sha256sums | sha256sum -c -; then
  curl -fL --retry 3 -C - -o "$SDK_TAR" "$SDK_URL"
  grep "$SDK_TAR" sha256sums | sha256sum -c -
fi

echo "[3/4] Extracting SDK..."
rm -rf "$SDK_DIR/sdk"
mkdir -p "$SDK_DIR/sdk"
tar --zstd -xf "$SDK_TAR" -C "$SDK_DIR/sdk" --strip-components=1

echo "[4/4] Inspecting SDK kernel headers and configuration..."
cd "$SDK_DIR/sdk"
ls -la
find build_dir -maxdepth 4 -name "linux-*" -o -name "Module.symvers"
if [ -f .config ]; then
  grep -E "CONFIG_LINUX|CONFIG_TARGET|CONFIG_REALTEK|CONFIG_VERSION" .config | head -n 30 || true
fi
