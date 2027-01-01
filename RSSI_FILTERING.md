# RSSI filtering and movement detection

DAWN makes steering decisions from noisy RSSI values.  Two small filters keep a
single bad measurement from changing a decision, and a movement detector keeps
DAWN from steering a client whose signal is already changing.

## Where the samples come from

| source | rate | feeds |
|---|---|---|
| `update_rssi_samples()` (1 s timer, `rssi_sample_interval`) | 1/s per local BSSID | client history, `client->signal` |
| `update_iw_info()` (hostapd client list) | `update_client` (10 s) | client history, probe entry, peers, signal-triggered hearing-map sweep |
| PROBE frames of the client | irregular | probe entry history |
| BEACON report RCPI | irregular | probe entry `rcpi` (separate fallback, not in the median) |

The samples come from iwinfo (the driver's own smoothed station signal), so the
filter removes outliers, not the driver's averaging.

## Two histories

* **Client entry** (`client.rssi_history`, 8 samples) - per (client, BSSID).
  Rebuilt by hostapd every `update_client` tick, the state is carried over in
  `client_array_update_entry()`.
* **Probe entry** (`probe_entry.signal_history`, 5 samples) - per
  (client, target BSSID).  Every new entry starts with an empty history.

## Sticky acceptance

The value used for decisions is not the newest sample but an accepted value:

1. while there are fewer than five samples, the accepted value is the first
   sample (it is initialised, then held);
2. from five samples on, it is the **median of the five newest**;
3. it never falls back to the raw value while sampling is enabled - a sudden
   drop is ignored until **three of the five** samples agree on it;
4. with `rssi_sample_interval = 0` (sampling disabled) the raw value is used.

The median rejects up to two consecutive outliers, and the "three agree" rule
matches the observed reality that RSSI does not drop that fast when a person
walks around - a dip is normally one or two samples long.

`probe_entry_get_signal()` then falls back to the BEACON report RCPI when the
accepted PROBE value is unknown, and `client_filtered_signal()` to the raw client
signal when there is no accepted value yet.

## Sample: a real capture

45 samples at 1 Hz of a stationary 6 GHz client (`44:38:E8:F6:C8:36` on
`woonkamer phy0.2-ap0`, iwinfo):

```
-62 -62 -62 -62 -63 -63 -62 -62 -62 -62 -62 -62 -62 -63 -63 -63
-63 -63 -63 -62 -62 -63 -63 -63 -62 -62 -62 -62 -62 -62 -62 -62
-62 -62 -62 -62 -62 -62 -62 -62 -63 -63 -62 -62 -62
```

The raw values jitter by 1 dB, the accepted median stays at -62 and moves to
-63 only after three of the last five are -63:

| n | raw | accepted |
|---|---|---|
| 4 | -62 | -62 |
| 5 | -63 | -62 |
| 6 | -63 | -62 |
| 14 | -63 | -62 |
| 15 | -63 | -62 |
| 16 | -63 | -63 |

## Sample: a dip (constructed, typical body blocking)

Starting from a stable -62, a client drops to -78 (16 dB, the usual order for a
hand or a wall).  The window is the five newest samples:

| n | raw | window | accepted |
|---|---|---|---|
| 5 | -62 | -62 -62 -62 -62 -62 | -62 |
| 6 | -78 | -78 -62 -62 -62 -62 | -62 |
| 7 | -78 | -78 -78 -62 -62 -62 | -62 |
| 8 | -78 | -78 -78 -78 -62 -62 | **-78** |
| 9 | -78 | -78 -78 -78 -78 -62 | -78 |

The two first bad samples are ignored, the third one flips the median.  A dip
that lasts only a second or two never reaches a decision.

## Target selection

`better_ap_available()` and the low-RSSI candidate list only propose an AP
whose measured RSSI for the client is at or above that band's floor
(`kick_min_rssi`, or `rssi_center` when no floor is set).  A target below its
floor would be kicked off again right away, so proposing it only starts a
ping-pong loop.  Candidates with no measurement are kept, since nothing proves
they are bad.

## Movement detection

On the client history the same median is used for a trend:

* recent = median of the newest 3 samples, older = median of the 3 before them;
* `delta = |recent - older|`;
* `moving` starts after 2 consecutive `delta >= 8 dB` and stops after 6
  consecutive `delta < 4 dB` (or 120 s without movement).  A stuck state
  expires when a kick is evaluated, even if no new sample arrives.

A moving client is not steered (`kick <mac> skip: client is moving`): its RSSI
is noisy and it normally roams on its own.

## Configuration

| option | default | meaning |
|---|---|---|
| `rssi_sample_interval` | 1 | seconds between RSSI samples, 0 = disable sampling (raw values) |
| `beacon_report_rssi_delta` | 4 | RSSI change that makes a new BEACON request worth sending |
| `beacon_report_refresh` | 3600 | longest time between BEACON requests while the RSSI is stable |
| `hearing_map_margin` | 10 | dB above the band floor at which a degrading client gets a fresh hearing-map sweep |
| `hearing_map_interval` | 10 | minimum seconds between signal-triggered sweeps per client, 0 = off |
| `kick_on_hearing_map` | 2 | 0 = poll-only steering; 1 = extra evaluation on a map; 2 = immediate kick on a fresh qualifying map |
| `kick_min_rssi` (per band) | -90 / -80 / -70 | steering floor for 2.4 / 5 / 6 GHz; 0 = use `rssi_center` |

## Limitations

* The histories are local to each DAWN instance; they are not exchanged over
  the peer protocol, each instance builds its own from the updates it receives.
* The accepted value lags a genuine step change by up to three samples
  (~3 s for the 1 Hz client stream, up to ~30 s for sparse candidate entries).
* Five samples reject at most two consecutive outliers; a longer obstruction
  moves the median.
* A client history whose newest sample is older than three sample intervals is
  treated as stale and the raw signal is used instead.
* BEACON report RCPI is only a fallback and is never median-filtered.
