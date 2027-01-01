# BEACON REPORT requests

## Current behaviour

`update_beacon_reports()` (`src/utils/ubus.c`) runs every
`update_beacon_reports` seconds (default 20) divided by the number of APs and
rotates through the APs.  For the selected target AP it calls
`send_beacon_requests()` (`src/storage/datastorage.c`), which sends an 802.11k
BEACON REQUEST (`rrm_beacon_req`) to every client of every local AP with the
same SSID that has a matching RRM capability.  The calls are asynchronous ubus
requests (`ubus_invoke_async()` with a completion callback), so they do not
block the main loop.

A client that is not moving sees the same neighbours with about the same signal
every time, so most of these requests repeat measurements without any new
information.

## Goal

Ask a client again only when its situation can have changed:

* request immediately if the client RSSI at its serving AP changed by
  `beacon_report_rssi_delta` dB (default 4) or more since the last request;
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
| `beacon_time` | time of the last failed request while `beacon_failures > 0` |
| `beacon_failures` | consecutive failed requests, 0 = none |
| `beacon_pending` | time the outstanding request was sent, 0 = none |

The last request per (client, target AP) is kept in a separate list
(`beacon_request_set`, like `kick_request_set`), so it survives the client
entry rebuild and every target is refreshed on its own schedule:

| field | meaning |
|---|---|
| `time` | time the request to this target was sent |
| `rssi` | serving AP RSSI when it was sent, 0 = unknown |

A request to a target is skipped when both RSSI values are known,
`|signal - last rssi| < beacon_report_rssi_delta` and that target's last
request is younger than `beacon_report_refresh`.

* Unknown RSSI never suppresses a request (e.g. when kicking is disabled).
* A client that connects to another AP gets a new entry and is asked at once.
* `beacon_report_refresh = 0` disables the optimisation (request as before).
* A target's entry expires after `beacon_report_refresh` and is pruned when
  the client leaves, so the list stays bounded by the targets actually asked.
* An outstanding request older than 30 s is assumed lost (its completion was
  dropped, for example when deferred ubus work could not be queued) and is
  cleared instead of blocking the client forever.

### Configuration

* `@times.beacon_report_refresh`, default 3600: longest time between requests
  while the client RSSI is stable; 0 = always request.
* `@metric.global.beacon_report_rssi_delta`, default 4: RSSI change in dB that
  makes a new request worth sending before the refresh time has elapsed.

### Kick window

When a client is a kick candidate, `kick_clients()` has to see it
`min_number_to_kick` times before it sends the BSS transition request.  On the
first of those evaluations it asks once for a fresh BEACON of the best target
(the same pending / backoff checks as the rotation apply, but not the RSSI
hysteresis).  The report arrives well before the last evaluation, so the kick
is decided on the client's own measurement of the target instead of stale
data.  No request is sent when the client has no RRM support, the target has no
op class / channel, or the target was measured within the kick window.

## Signal-triggered hearing-map sweep

The periodic rotation asks one target AP at a time.  When a client's serving
signal starts to degrade, waiting for the rotation can leave the steering
decision without fresh neighbour measurements.  `update_iw_info()` therefore
calls `maybe_request_hearing_map()` for each client after its RSSI is updated:

* trigger: filtered serving RSSI `<= band_min_rssi(band) + hearing_map_margin`
  (default margin 10 dB), i.e. while the signal approaches the steering floor;
* one `rrm_beacon_req` per eligible neighbour of the serving AP (same SSID,
  present in the serving AP's neighbour report when that report is non-empty,
  with a known op class / channel);
* throttled per client by `hearing_map_interval` (default 10 s; `0` disables);
* the same per-target RSSI-delta / refresh gate
  (`beacon_request_freshness_skip()`), pending timeout and failure backoff as
  the rotation;
* skipped for clients without the matching RRM capability and for moving
  clients (a moving client is not steered anyway).

The per-band floor is `kick_min_rssi[band]`, falling back to `rssi_center`
when zero.  The shipped defaults are -90 (2.4 GHz), -80 (5 GHz) and -70
(6 GHz), so a 6 GHz client is asked for a map while still comparatively strong.

## Steering when the map arrives

A BEACON report notification is one measured neighbour; a full hearing map is a
burst of them.  `handle_beacon_rep()` records a per-(serving AP, client)
timestamp (`hearing_map_event_set`), and `hostapd_notify()` schedules a
debounced kick scan (`schedule_beacon_kick()`, ~1 s after the last report) so
the burst produces one `kick_clients()` run per AP instead of one per fragment.

Inside `kick_clients()`, with `kick_on_hearing_map = 2` (default), a client
whose event is fresh (within `HEARING_MAP_EVENT_TTL`, 5 s) may bypass
`min_number_to_kick` when all of these hold:

* the serving filtered/probe RSSI is below the serving band floor;
* a primary target was selected that carries a neighbour report;
* that target has a real measurement (`rssi != 0`, normally the report RCPI)
  at or above the target band's floor.

Every other gate still runs: cooldown, moving, bandwidth,
`max_kick_requests`, `kick_failure_limit`, ping-pong history and the 6 GHz
capability gate.  `kick_on_hearing_map = 1` only adds the debounced evaluation
and keeps the streak; `0` disables the event trigger (the periodic client-list
kick is unchanged).

The report's own `bssid` is the *measured* AP: hostapd includes it and DAWN
appends the serving AP as a second `bssid` attribute, and this libubox keeps
the first duplicate.  The serving BSSID is therefore passed explicitly from
the hostapd subscriber entry rather than re-parsed.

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

## Rejected steering requests and kick_failure_limit

`kick_failure_limit` counts consecutive steering requests (BTM / WNM
disassociation imminent) that hostapd rejects for a client.  Below the limit a
failed request leaves the client entry alone and the next evaluation may ask
again.  At the limit the attempt is recorded in the kick history, so the
ping-pong window suppresses identical requests: one retry per window until the
client reconnects or a request goes through.  A successful request ends the run.

This is separate from the BEACON-request backoff above and from
`max_kick_requests`: those count unanswered requests, this counts requests
hostapd answered with an error — typically `UBUS_STATUS_INVALID_ARGUMENT`, e.g.
a `wnm_validity_period` above the u8 validity_period range, which a hostapd
build that validates the field rejects on every request.  The clamps in
`uci_get_dawn_metric()` remove that cause; the limit only stops the retry loop
while a rejection lasts.

## Decisions

* The RSSI window is a UCI metric (`beacon_report_rssi_delta`), default 4 dB, so
  it can be tuned without a rebuild.
* Freshness is tracked per (client, target AP) in a dedicated list.  A
  stationary client is asked once per target per refresh time, so no target
  starves while the rotation moves on.  The cost is more requests than the
  older per-client scheme (one per target per hour instead of one in total).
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
- [x] per-(client, target) freshness
