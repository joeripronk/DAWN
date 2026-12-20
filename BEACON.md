# BEACON REPORT requests

## Current behaviour

`update_beacon_reports()` (`src/utils/ubus.c`) runs every
`update_beacon_reports` seconds (default 20) divided by the number of APs and
rotates through the APs.  For the selected target AP it calls
`send_beacon_requests()` (`src/storage/datastorage.c`), which sends an 802.11k
BEACON REQUEST (`rrm_beacon_req`) to every client of every local AP with the
same SSID that has a matching RRM capability.  The calls are synchronous ubus
requests made while the AP and client arrays are locked, so they also block the
main loop.

A client that is not moving sees the same neighbours with about the same signal
every time, so most of these requests repeat measurements without any new
information.

## Goal

Ask a client again only when its situation can have changed:

* request immediately if the client RSSI at its serving AP changed by
  `beacon_report_rssi_delta` dB (default 2) or more since the last request;
* otherwise request again only after `beacon_report_refresh` seconds
  (default 3600 = one hour).

## Design

### Which RSSI

The RSSI of the *client at the AP it is connected to* (iwinfo).  It is the only
value that is known before a BEACON REPORT arrives.  The RCPI in the report is
the signal of the *target* AP and can only be known after requesting, so it
cannot be the trigger, and RSSI values of different bands must never be
compared: the value is kept in the client entry, which is per (client, BSSID).

`update_iw_info()` already reads it with iwinfo every `update_client` tick when
kicking is enabled.  It now also caches it in the client entry, so
`send_beacon_requests()` does not have to take the probe lock while holding the
client and AP locks (the documented lock order is kept).

### State

Per client entry, which hostapd rebuilds every `update_client` tick, so the
values are carried over in `client_array_update_entry()` like `kick_count`:

| field | meaning |
|---|---|
| `signal` | serving AP RSSI from the last iwinfo update, 0 = unknown |
| `beacon_rssi` | serving AP RSSI at the last BEACON request, 0 = none |
| `beacon_time` | time of the last request (the last failed one while `beacon_failures > 0`) |
| `beacon_failures` | consecutive failed requests, 0 = none |

A request is skipped when both RSSI values are known,
`|signal - beacon_rssi| < beacon_report_rssi_delta` and `beacon_time` is younger
than `beacon_report_refresh`.

* Unknown RSSI never suppresses a request (e.g. when kicking is disabled).
* A client that connects to another AP gets a new entry and is asked at once.
* `beacon_report_refresh = 0` disables the optimisation (request as before).

### Configuration

* `@times.beacon_report_refresh`, default 3600: longest time between requests
  while the client RSSI is stable; 0 = always request.
* `@metric.global.beacon_report_rssi_delta`, default 2: RSSI change in dB that
  makes a new request worth sending before the refresh time has elapsed.

## Failed BEACON requests and max_kick_requests

No, a failed BEACON request does not count towards `max_kick_requests`.

`max_kick_requests` counts 802.11v BSS transition requests sent to a client
and gates further kicks.  Its state is keyed by (client, BSSID) and is cleared
by a (re)association or when the client leaves the AP.  A BTM response is logged
(status, target, delay) but does not clear it: an accepted request does not
prove that the client moved, and a rejected one should not earn it more
requests.  A failing `rrm_beacon_req`
ubus call is usually a local hostapd problem, not client behaviour, and a client
that ignores BEACON requests can still follow a BTM request.  Mixing them would
suppress useful kicks and make the log misleading.

A failed request instead uses its own per-client backoff (`beacon_failures`):

* the delay doubles with each failure, starting at `update_beacon_reports`
  (20 s), capped at `beacon_report_refresh` (or one hour when that is 0);
* a successful request clears the counter and records the RSSI;
* the backoff is independent of the RSSI hysteresis above and also applies
  when `beacon_report_refresh` is 0, so a broken target is not asked every
  rotation.

## Decisions

* The RSSI window is a UCI metric (`beacon_report_rssi_delta`), default 2 dB, so
  it can be tuned without a rebuild.
* Freshness is tracked per client, not per (client, target AP).  A stationary
  client is asked once per hour in total and the target of that request
  rotates.  Per-target state would refresh every target hourly, but needs a
  dedicated list (like `kick_request_set`) or entries for targets that never
  answered.
* Clients that never answer get the separate backoff described above, never
  the `max_kick_requests` counter.

## TODO

- [x] client fields, carried over in `client_array_update_entry()`
- [x] cache serving RSSI in `update_iw_info()`
- [x] skip logic in `send_beacon_requests()`
- [x] configurable RSSI delta and refresh time
- [x] config plumbing: uci default/parse, ubus set/get, sample config, CONFIGURE.md
- [x] separate backoff for failed requests
- [x] tests in `test_storage` (`beacon_hysteresis.script`)
- [ ] per-(client, target) freshness, if the rotation ever turns out to starve a
  target in practice
