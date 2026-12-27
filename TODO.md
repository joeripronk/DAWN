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
- `src/test/run_tests.sh`: all 13 self-checking scripts pass (also clean under ASan/UBSan/LSan)
- the async BEACON request was run on meterkast (OpenWrt 25.12.6, aarch64):
  request sent, completion recorded the RSSI, later requests were skipped by
  the hysteresis, no failures or timeouts, clean shutdown

# Review: optimisations and deduplications

## Deduplication

- [x] AUTH / ASSOC / PROBE evaluation -> one `evaluate_client_req()` helper
- [x] Probe list search in one helper (find / insert / delete)
- [ ] iwinfo interface / assoclist boilerplate -> helpers
      (the duplicated per-client wrappers were removed; what is left is a few
      three-line prologues, low value)
- [x] TCP send framing built once, one send loop
- [ ] Shared message encoding for UDP and TCP (small; the two paths only
      share the encrypt-or-not step)
- [x] blob_buf init/free helper (`dawn_blob_buf_init()` / `dawn_blob_buf_free()`)
- [x] Remove dead duplicates (`insert_to_mac_array`, `mac_array_delete`,
      `string_is_greater`, `compare_essid_iwinfo`, unused iwinfo getters)
- [ ] Remove never-read struct fields (low value: several are still sent
      over the wire or printed)

## Optimisation

- [x] Copy client-list attributes directly instead of a JSON round trip
- [x] Neighbor report update ordered after the client lists of the cycle
      (`set_nr_pending` / `get_clients_outstanding`), with a warning if a
      reply ever arrives after the update
- [x] Async ubus calls: `rrm_beacon_req` and `get_clients`.  Deferred ubus
      work: a completion is only queued and runs from a uloop timeout, because
      `ubus_invoke()` processes ubus messages nested (verified on meterkast:
      timers do not run nested) and the handlers could deadlock on the array
      mutexes.  Tested on meterkast, 60 s: no errors, clients still evaluated
- [ ] Async ubus calls for the rest (`rrm_nr_get_own`, `rrm_nr_set`,
      `notify_response`, `del_client`): low frequency, and some use the return
      value
- [x] Batch the bandwidth iwinfo scan
- [ ] Binary search / index for `ap_array_get_ap()`: not done.  The AP set is
      a handful of entries, and a client index would be ambiguous (one MAC can
      have an entry per BSSID, and `client_array_get_client()` returns the
      first in list order), so it would change semantics for little gain
- [x] `blobmsg_add_macaddr()`: stack buffer + `blobmsg_add_string()`
- [x] Do not lock the client / AP arrays just to print under DEBUG
- [ ] Byte-compare MACs instead of formatting them in loops (main offender,
      compare_essid_iwinfo(), was removed)
- [ ] Avoid the second JSON conversion when sending: the `data` field is a
      JSON string by protocol, so it cannot be embedded as a blob without
      breaking older DAWN peers
- [ ] Memory audit hash table (or leave auditing off; DAWN_MEMORY_AUDIT=OFF exists)
- [ ] Reuse the beacon request blob buffer: libubox has no public way to reset
      a blob_buf without freeing it (blob_buf_init() drops the old buffer)
- [x] Deferred ubus work: at most 32 messages per uloop callback, so a burst
      cannot starve the rest of the loop
- [x] Minor: empty blob buffers
- [ ] Minor: unconditional triple lock in kick_clients()

# Steering improvements — 2026-12-27 fleet log review

From /var/log/openwrt.log (00:45–11:44): 12 `dawn: kick` lines, two clients.
Two correct weak-signal pushes (64:B5:F2 on oprit) and one 10-kick loop
(98:D8:63 on studeerkamer, exactly every 10 s = update_client).

- [x] W0: committed the log-hygiene WIP first (d77ccbf), so the steering
      patch is a clean diff. The WIP carried a pre-existing -Werror break
      (unused `cl` in tcpsocket.c client_notify_state()) — fixed as part of it
- [x] W1: failure backoff — done. Per-client consecutive-failure counter on
      the kick_request entry; new knob `kick_failure_limit` (default 3). At
      the limit the attempt is recorded in kick_history, so the ping-pong
      window suppresses identical retries until the client reconnects or a
      request goes through; one always-level line per burst. A successful
      request ends the run (kick_request_succeeded()); UBUS_STATUS_NOT_FOUND
      purges the kick state as stale. bss_transition_request() now logs
      failures like wnm_disassoc_imminent() does.
      Test: kick_failure_backoff.script (6 checks); kick_request_failure.script
      keeps passing (limit >= 2)
- [x] W2: root-cause confirmed in the SDK sources — the gcc-15.3.0 hostapd
      rejects `valid_period > 0xff` with UBUS_STATUS_INVALID_ARGUMENT while
      the 25.12.6 hostapd truncates silently; duration feeds validity_period
      as u32, so every steering request on a host with duration > 255 fails.
      Clamp duration to 255 at config load with a warning. Fleet-side check
      still worth running: `uci show dawn` duration on studeerkamer (the
      clamp makes it moot either way)
- [x] W3: BEACON `op-class 81/137 channel 0` warnings rate-limited per
      client (one per 60 s window, warn_beacon_no_freq()). No serving-AP
      frequency fallback: a report with no frequency cannot be scored, and
      dropping the entry stays correct — the warning was the only noise
- [ ] W4: fleet notes (not DAWN code): overstek handle_probe_req send
      failed ~1000/h all day (hostapd/driver on that AP); oprit
      blacknoise24 38:a5:c9 did-not-acknowledge-auth 1345x steady ~2/min
      (client-side auth loop); meterkast named wpad.win.equinix.com
      timeouts (DNS noise).
- [ ] W5: observability — fleet runs loglevel 0 (ALWAYS), so every
      `kick scan` / `pending X/Y` / `skip: ...` info line is invisible;
      dampers fire silently. The W1 suppression line is always-level;
      optionally promote the first skip-per-burst to always, or document
      loglevel=1 for diagnosis windows.
- [x] W6: untie the timing knobs — `duration` sized three things at once:
      the 802.11k BEACON measurement window, the 802.11v disassociation
      timer, and the ping-pong suppression window. Wire widths differ per
      field (BEACON duration le16, disassoc_timer le16, validity_interval
      u8 — confirmed in wnm_ap.c of both SDK builds), so one knob could not
      serve them. Now four independent knobs: `duration` (BEACON window,
      255, clamp 65535), `wnm_disassoc_timer` (255, clamp 65535),
      `wnm_validity_period` (255, clamp 255 — the validating hostapd's
      ceiling), `pingpong_window` (120 seconds, 0 = disabled, no more
      "0 = use duration" fallback). bss_transition_request() and
      wnm_disassoc_imminent() take both WNM timers; the UCI, ubus dump and
      network-metric paths carry the new names. dawn-config and the
      .script suites updated: the suppression scenarios now set
      pingpong_window explicitly, and one of them proves duration no longer
      drives it.
- [x] W7: 6 GHz capability gate — a client that advertises neither HT nor
      VHT cannot reach 6 GHz, so 6 GHz candidates are filtered for it in
      both kick paths: better_ap_available() skips them, and the absolute-
      RSSI candidate loop skips them. `can_6ghz` is derived from the client
      entry's own ht/vht flags (hostapd reports them per station with every
      client list), threaded through the signature at all three call sites
      (kick path, assoc-deny path, harness). An 11a/g client proposed a 6
      GHz BSS refuses (target_bssid all zeros) and roams back, churning
      both APs with duplicate ICMP; the gate stops that loop at the source.
      Test: kick_6ghz_gate.script (7 checks) — the gated candidate list goes
      empty on the kick path (expect_btm 0) while an HT client still gets a
      request.

Verify: cmake -S . -B build && cmake --build build, then
src/test/run_tests.sh build/test_storage. Fleet: ./deploy-fleet.sh, then
watch studeerkamer: an IOT-type loop must become <= limit warnings per
burst plus one suppression line, then silence until the client moves.
