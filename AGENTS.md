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
