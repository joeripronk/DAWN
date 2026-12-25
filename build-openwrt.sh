#!/bin/sh
# Build the DAWN OpenWrt package from this source tree with an OpenWrt SDK.
#
# Usage: ./build-openwrt.sh [--release|--snapshot|--all] [sdk-dir]
#        OPENWRT_SDK=/path/sdk ./build-openwrt.sh
#
# With no arguments both SDKs are built (release and snapshot), matching the
# two repository trees. --release/--snapshot builds only one.
# openwrt/Makefile is linked into the SDK as the dawn-local package, which
# builds this working tree and conflicts with the released dawn package.
# deploy/package-lib.sh in the openwrt-controller checkout resolves the SDKs
# (OWC_DIR selects that checkout).
set -eu

REPO=$(cd "$(dirname "$0")" && pwd)
PKG=dawn-local
OWC_DIR=${OWC_DIR:-$REPO/../openwrt-controller}
# shellcheck source=../openwrt-controller/deploy/package-lib.sh
. "$OWC_DIR/deploy/package-lib.sh"

TREES=
SDK=
while [ $# -gt 0 ]; do
	case $1 in
	--release) TREES="$TREES release" ;;
	--snapshot) TREES="$TREES snapshot" ;;
	--all) TREES="release snapshot" ;;
	-h|--help)
		awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$0"
		exit 0
		;;
	-*) echo "unknown option: $1" >&2; exit 1 ;;
	*) SDK=$1 ;;
	esac
	shift
done

if [ -n "$SDK" ]; then
	owc_build_package "$PKG" "$SDK" "$REPO/openwrt" SRC_DIR="$REPO"
else
	[ -n "$TREES" ] || TREES="release snapshot"
	for tree in $TREES; do
		owc_build_package "$PKG" "$(owc_sdk "$tree")" "$REPO/openwrt" SRC_DIR="$REPO"
	done
fi
