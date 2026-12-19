# Review fixes

Issues from the repo review. All fixed unless noted.

## Memory safety

- [x] `tcpsocket.c`: `client_to_server_state()` used the wrong `container_of` type
- [x] `tcpsocket.c`: close a pending connection without `uloop_fd_delete()`
- [x] `crypto.c`: encrypt read past the caller's buffer; leaked `out` on error
- [x] `crypto.c`: decrypt used `strlen()` on unbounded data
- [x] `networksocket.c`: unterminated datagram, unvalidated `b64_decode()` result
- [x] `msghandler.c`: unchecked attributes in `parse_to_hostapd_notify()`, ignored result in `handle_deauth_req()`
- [x] `msghandler.c`: unchecked HT/VHT attributes in `parse_to_clients()`
- [x] `msghandler.c`: `ap_entry` unchecked and partly uninitialised
- [x] `msghandler.c`: unchecked JSON parse and UCI tables/fields
- [x] `ubus.c`: `strcpy()` into `neighbor_report`
- [x] `ubus.c`: string-buffer allocations could overflow by the NUL
- [x] `tcpsocket.c`: unaligned `uint32_t` access on stack buffers
- [x] `datastorage.c`: shadowed variable made `insert_to_maclist()` return NULL

## Logic / concurrency

- [x] `ubus.c`: `has_content` not reset per interface
- [x] `main.c`: unsafe work in the signal handler; double `close()`
- [x] `memory_utils.c`: unlocked audit list, unterminated file name
- [x] `msghandler.c`: static blob buffers shared between threads
- [x] `crypto.c`: one cipher handle shared between threads
- [x] `utils.c`: `dawnlog()` switched on the level including flags
- [x] `broadcastsocket.c` / `networksocket.c`: unchecked socket setup
- [x] `multicastsocket.c`: returned a closed socket

## Minor / robustness

- [x] `dawn_uci.c`: NULL `uci_pkg`, unterminated copies
- [x] `dawn_iwinfo.c`: survey counter underflow, `get_ssid()` termination
- [x] `ubus.c`: `inter_ap_delay` could become 0
- [x] `datastorage.c`: `probe_array_set_all_probe_count()` always returned 0

## Network message handling

- [x] `msghandler.c`: `handle_uci_config()` ran in the UDP receive thread and
  wrote `dawn_metric`, `timeout_config` and the shared UCI context. Received
  UDP messages are now queued (eventfd + uloop fd) and handled in the uloop
  thread, so all message handling and config access is single threaded. The
  queue is bounded to 1024 messages.
- [x] The receive thread is stopped and joined on shutdown (receive timeout +
  stop flag), so the wakeup fd is not closed under it.

## Optimisations

- [x] `update_iw_info()`: the assoclist of the serving interface is read once
  per AP (`assoclist_begin()` / `assoclist_entry()` / `assoclist_end()`)
  instead of once per client
- [x] `update_iw_info()`: the iwinfo expected-throughput scan is only done when
  the trace message will be logged
- [x] Hearing map: array + `qsort()` instead of insertion into a linked list
- [x] `probe_set.skip_ratio`: 32 in production, the test harness keeps 4 so the
  skip list paths stay exercised
- [x] Memory auditing is now a CMake option (`DAWN_MEMORY_AUDIT`, default ON;
  turn it OFF to remove its per-allocation overhead)
- [x] `send_beacon_requests()`: `rrm_beacon_req` is asynchronous
  (`ubus_invoke_async()` + completion callback + 1 s abort timer), so it no
  longer blocks the uloop thread. A `beacon_pending` flag stops a client from
  being asked twice while its reply is outstanding; the completion updates the
  hysteresis / backoff state by looking the client up again.

## Verification

- `src/**/*.c` compiles with `-Wall -Werror` on the OpenWrt SDK cross compiler
- the full `dawn` binary cross-links against the SDK libraries
- `src/test/run_tests.sh`: all 6 scripts pass
- the async BEACON request was run on meterkast (OpenWrt 25.12.6, aarch64):
  request sent, completion recorded the RSSI, later requests were skipped by
  the hysteresis, no failures or timeouts, clean shutdown
