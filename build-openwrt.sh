#!/bin/sh
# Build the DAWN OpenWrt package from this source tree with an OpenWrt SDK.
#
# Usage: ./build-openwrt.sh [sdk-dir]   (or OPENWRT_SDK=/path/sdk ./build-openwrt.sh)
#
# The SDK only has to be extracted once; on the first run this script installs
# its feeds if needed. openwrt/Makefile is linked into the SDK as the
# dawn-local package, which builds this working tree and conflicts with the
# released dawn package.
set -eu

REPO=$(cd "$(dirname "$0")" && pwd)
PKG=dawn-local

if [ $# -ge 1 ]; then
	SDK=$1
elif [ -n "${OPENWRT_SDK:-}" ]; then
	SDK=$OPENWRT_SDK
elif [ -d "$HOME/src/openwrt-sdk-25.12.6-mediatek-filogic_gcc-14.3.0_musl.Linux-x86_64" ]; then
	SDK=$HOME/src/openwrt-sdk-25.12.6-mediatek-filogic_gcc-14.3.0_musl.Linux-x86_64
else
	SDK=$HOME/src/openwrt-sdk-snapshot-mediatek-filogic_gcc-15.3.0_musl.Linux-x86_64
fi

[ -d "$SDK" ] || { echo "SDK not found: $SDK" >&2; exit 1; }
[ -f "$SDK/rules.mk" ] || { echo "Not an OpenWrt SDK: $SDK" >&2; exit 1; }

if [ ! -d "$SDK/package/feeds/packages" ]; then
	echo "Installing feeds in $SDK (first run, this takes a while)..."
	( cd "$SDK" && umask 022 && ./scripts/feeds update -a && ./scripts/feeds install -a )
fi

ln -sfn "$REPO/openwrt" "$SDK/package/$PKG"

if [ ! -f "$SDK/.config" ]; then
	( cd "$SDK" && umask 022 && make defconfig )
fi

if ! grep -q "^CONFIG_PACKAGE_$PKG=" "$SDK/.config"; then
	echo "CONFIG_PACKAGE_$PKG=m" >> "$SDK/.config"
	( cd "$SDK" && umask 022 && make defconfig > /dev/null )
fi

# Force re-prepare so the current source tree is always what gets built.
rm -rf "$SDK"/build_dir/target-*/"$PKG"-* \
       "$SDK"/staging_dir/target-*/stamp/."$PKG"_installed
if [ -d "$SDK/bin/packages" ]; then
	find "$SDK/bin/packages" \( -name "$PKG*.apk" -o -name "$PKG*.ipk" \) -delete -print
fi

( cd "$SDK" && umask 022 && make -j"$(nproc)" package/$PKG/compile V="${V:-s}" SRC_DIR="$REPO" )

if [ -d "$SDK/bin/packages" ]; then
	find "$SDK/bin/packages" \( -name "$PKG*.apk" -o -name "$PKG*.ipk" \) | sort | tail -1
fi
