#!/bin/sh
# Build, publish and deploy dawn-local to the whole AP fleet.
#
# Usage: ./deploy-fleet.sh
#
# Steps:
#   1. owc pkg build dawn-local --tree all --config "$OWC_CONFIG"   (release + snapshot SDKs)
#   2. owc pkg publish dawn-local --tree all --config "$OWC_CONFIG" (signed repo trees + manifest)
#   3. rsync the source repo into the live repo the APs fetch from
#   4. owc pkg upgrade dawn-local --all --config "$OWC_CONFIG"      (install/upgrade every device)
#
# OWC_DIR selects the openwrt-controller checkout (default: ../openwrt-controller).
# OWC_CONFIG selects the controller config dir (default: /opt/owc/config, the
# live owc service config; the repo carries no config/ tree).
set -eu

DAWN_DIR=$(cd "$(dirname "$0")" && pwd)
OWC_DIR=${OWC_DIR:-$(cd "$DAWN_DIR/../openwrt-controller" && pwd)}
OWC_CONFIG=${OWC_CONFIG:-/opt/owc/config}
LIVE_REPO=${OWC_REPO_LIVE:-$OWC_CONFIG/repo}

OWC="$OWC_DIR/target/release/owc"
if [ ! -x "$OWC" ] || ! "$OWC" pkg --help >/dev/null 2>&1; then
    OWC="$OWC_DIR/target/debug/owc"
fi
if [ ! -x "$OWC" ] || ! "$OWC" pkg --help >/dev/null 2>&1; then
    echo "owc with 'pkg' support not found; run 'cargo build -p owc' in $OWC_DIR" >&2
    exit 1
fi

# owc resolves relative config paths (ssh keys) against its working directory.
cd "$OWC_DIR"

echo "== building dawn-local (release + snapshot)"
"$OWC" pkg build dawn-local --tree all --config "$OWC_CONFIG"

echo "== publishing to the repository trees"
"$OWC" pkg publish dawn-local --tree all --config "$OWC_CONFIG"

echo "== refreshing the live repo $LIVE_REPO"
if [ ! -f "$OWC_CONFIG/repo/manifest.json" ]; then
    echo "repo is missing its manifest; refusing to sync with --delete" >&2
    exit 1
fi
if [ "$OWC_CONFIG/repo" = "$LIVE_REPO" ]; then
    echo "live repo is the source repo; no sync needed"
elif [ -d "$LIVE_REPO" ]; then
    rsync -a --delete "$OWC_CONFIG/repo/" "$LIVE_REPO/"
else
    echo "live repo not present; skipping (APs will see the new packages after the next deploy)" >&2
fi

echo "== upgrading the fleet"
"$OWC" pkg upgrade dawn-local --all --config "$OWC_CONFIG"

echo "== restarting dawn so the new daemon actually runs"
# pkg upgrade swaps the binary but nothing restarts the running daemon, so
# the old image keeps serving until something restarts it. Do it here, once.
failed=0
for f in "$OWC_CONFIG/device/"*.yaml; do
    [ -e "$f" ] || continue   # no matches: skip instead of using the literal glob
    name=$(basename "$f" .yaml)
    host=$(sed -n 's/^ssh_alias:[[:space:]]*//p' "$f" | head -1)
    host=${host:-$name}
    if ssh -o BatchMode=yes -o ConnectTimeout=8 -o StrictHostKeyChecking=accept-new "$host" '/etc/init.d/dawn restart' 2>/dev/null; then
        echo "$host: dawn restarted"
    else
        echo "$host: restart failed; package is installed, restart it manually" >&2
        failed=$((failed + 1))
    fi
done

if [ "$failed" -gt 0 ]; then
    echo "$failed device(s) did not restart" >&2
    exit 1
fi
