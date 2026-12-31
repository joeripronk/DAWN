# DAWN agent notes

## Layout

- `src/` is the daemon: `storage/` (AP/client data and steering decisions), `network/`,
  `crypto/`, `utils/`, `include/`.
- `src/test/` is the host test harness: `test_storage.c` plus `*.script` scenarios;
  `run_tests.sh` runs the self-checking ones.
- `openwrt/Makefile` is the OpenWrt package (`dawn-local`, conflicts with the released
  `dawn`). Never edit the copy linked into an SDK; edit this file.

## Native build and test

```sh
cmake -S . -B build
cmake --build build -j"$(nproc)"
src/test/run_tests.sh build/src/test_storage
```

`test_storage` takes a scenario script (`-q --script src/test/<name>.script`); add a new
`.script` and `run_tests.sh` picks up every self-checking one automatically (it discovers
scripts by name, no per-script check to add). `build/src/test_header`
is a compile-only header check. Host builds need libubox/ubus/json-c/blobmsg/uci/gcrypt/iwinfo
headers; the test binaries need fewer.

### Host dependencies

The daemon compiles against OpenWrt headers for libubox, ubus, json-c/blobmsg, uci, gcrypt and
iwinfo, and links those libraries plus pthread. Debian/Ubuntu package json-c and gcrypt
(`apt install build-essential cmake libjson-c-dev libgcrypt20-dev`), but libubox/libubus/uci/
iwinfo are not packaged. On this host the headers in an OpenWrt SDK staging dir are enough for
`test_storage`, which stubs the ubus/iwinfo calls in `src/test/test_storage.c`:

```sh
SDK=../openwrt-sdk-25.12.6-mediatek-filogic_gcc-14.3.0_musl.Linux-x86_64
cmake -S . -B build-sdk \
    -DCMAKE_C_FLAGS="-I$PWD/$SDK/staging_dir/target-aarch64_cortex-a53_musl/usr/include"
cmake --build build-sdk --target test_storage -j"$(nproc)"
src/test/run_tests.sh build-sdk/src/test_storage
```

The SDK libraries are target (aarch64/musl) builds, so this does not link the `dawn` binary for
the host; that needs libubox/libubus/uci/iwinfo built for the host (or the OpenWrt package
build below).

## OpenWrt package

Build with an OpenWrt SDK (both release 25.12.x and snapshot by default):

```sh
./build-openwrt.sh              # both SDKs (default) -> prints each dawn-local-*.apk
./build-openwrt.sh --release    # release SDK only
./build-openwrt.sh --snapshot   # snapshot SDK only
```

`build-openwrt.sh` links `openwrt/Makefile` into the SDK as package `dawn-local` (conflicts
with released `dawn`) and builds this working tree (`SRC_DIR=$PWD`). It uses SDK/repo helpers
in `../openwrt-controller/deploy/package-lib.sh` (override with `OWC_DIR`, `OWC_SDK_RELEASE`,
`OWC_SDK_SNAPSHOT`). The package version is the last commit date and the commit count, so
every commit produces a newer package.

Publish the built `.apk` into the controller's repo (the owc feed APs upgrade from). Use the
matching tree and the repo signing key:

```sh
../openwrt-controller/repo-update.sh --tree release \
    --sign-key ../openwrt-controller/keys/repo.pem <release-dawn-local.apk>
../openwrt-controller/repo-update.sh --tree snapshot \
    --sign-key ../openwrt-controller/keys/repo.pem <snapshot-dawn-local.apk>
```

`repo-update.sh` copies the package into `../openwrt-controller/config/repo[/snapshot]`
(`OWC_REPO` overrides), re-indexes the architecture (`packages.adb`/manifest) and signs when a
key is given. With no package argument it picks the newest `dawn-local` (and owc-agent/ha-dhcpc)
from the selected SDK.

Upgrade on an AP: `apk update && apk upgrade dawn-local` (or let the owc agent's package list
do it). A full controller deploy (`../openwrt-controller/deploy/deploy.sh`) also rebuilds and
publishes the fleet packages.
