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
`.script` and a check to `run_tests.sh` when fixing steering behaviour. `build/src/test_header`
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

`build-openwrt.sh [--release|--snapshot|--all] [sdk-dir]` links `openwrt/` into the SDK as
`dawn-local` and builds this working tree. It uses the shared SDK setup in
`../openwrt-controller/deploy/package-lib.sh` (set `OWC_DIR` if the controller checkout is
elsewhere). With no arguments it uses the 25.12.x release SDK; `--all` builds the release and
snapshot SDKs. The package version is the last commit date with the commit count as release,
so every commit is newer than the previous package.

Publish the printed `.apk` with the controller's repository script (or deploy owc, which
publishes both trees):

```sh
../openwrt-controller/repo-update.sh --tree release \
    --sign-key ../openwrt-controller/keys/repo.pem <dawn-local.apk>
../openwrt-controller/repo-update.sh --tree snapshot \
    --sign-key ../openwrt-controller/keys/repo.pem <dawn-local.apk>
```

Then upgrade on an AP from the owc feed (`apk upgrade dawn-local`) or let the agent's package
list do it.
