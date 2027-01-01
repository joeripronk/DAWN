#include <stdbool.h>
#include <stdio.h>
#include <ubusmsg.h>

#include "memory_utils.h"
#include "dawn_iwinfo.h"
#include "dawn_uci.h"
#include "mac_utils.h"
#include "ieee80211_utils.h"

#include "datastorage.h"
#include "test_storage.h"
#include "msghandler.h"
#include "ubus.h"

struct probe_metric_s dawn_metric;
struct network_config_s network_config;
struct time_config_s timeout_config;
struct local_config_s local_config;

static client* client_array_get_client_for_bssid(struct dawn_mac bssid_mac, struct dawn_mac client_mac);

static void beacon_request_done(struct dawn_mac bssid_addr, struct dawn_mac client_addr, int status);

static void rssi_history_add(client* c, int rssi, time_t when);

static int client_filtered_signal(client* c);

static int compare_station_count(ap* ap_entry_own, ap* ap_entry_to_compare, struct dawn_mac client_addr);

static int band_min_rssi(int band);


// ---------------- Global variables ----------------
// config section name
const char *band_config_name[__DAWN_BAND_MAX] = {
    "802_11g",
    "802_11a",
    "802_11ax"
};

// Upper edge of each band, in MHz. Keep this sorted to match dawn_bands.
const int max_band_freq[__DAWN_BAND_MAX] = {
    2500,
    /* 5 GHz centers top out at 5885. 6 GHz channel 2 is 5935. */
    5925,
    7125 /* 6 GHz channel 233 is 7115 */
};

// Skip list ratio.  The test harness lowers it to exercise skip handling in a
// small network, real use wants 32, 64 or 128 depending on the network size.
struct probe_head_s probe_set = { 0, 0, 32, NULL, NULL };
pthread_mutex_t probe_array_mutex;

struct ap_s *ap_set = NULL;
int ap_entry_last = 0;
pthread_mutex_t ap_array_mutex;

struct client_s* client_set_bc = NULL; // Ordered by BSSID + client MAC
pthread_mutex_t client_array_mutex;

// User-managed kick-exclusion list: grows only when MACs are added via the
// ubus add_mac method, and is reloaded from /tmp/dawn_mac_list at startup.
// No mutex here: every mutator (insert_macs_from_file at startup,
// insert_to_maclist from the ubus add_mac method) and every reader
// (mac_find_entry in the kick path) runs in the uloop thread, so the
// list is only ever touched from one thread.
// Persisted path of the kick-exclusion list, read at startup by
// insert_macs_from_file() and appended to by insert_mac_and_persist().
#define DAWN_MAC_LIST_FILE "/tmp/dawn_mac_list"

// Bound on the excluded-MAC list: it is user-managed via the ubus add_mac
// method and never shrinks while running, so without this the list and the
// file would grow without limit.
#define MAX_MAC_LIST_LEN 1024

struct mac_entry_s* mac_set = NULL;
int mac_set_last = 0;

/*
** The ..._find_first() functions perform an efficient search of the core storage linked lists.
** "Skipping" linear searches and binary searches are used depending on anticipated array size.
** The return is a pointer to the linked list field that references the element indicated by the
** target parameters. In this context "indicated by" means the first element in the list that matches
** the search parameters, or if the element is not in the list the position where it would be inserted.
** In other words, if A precedes B and B is sought then a pointer to the field in A that references B
** is returned.  If A links to C and B would be positioned between then the same pointer is returned.
** Hence the return should be checked to see if the element it references is the target or not.  If not
** then the target element does not exist, but can be inserted by using the returned reference.
*/

// Probe entries are ordered by client MAC and BSSID so that all APs for a client appear in a block.
// Search the skip list and then the main list.  Returns a pointer to the field which references the
// first entry >= (client, bssid), sets *cmp to its comparison (0 = exact match) and, if skip_ref is
// not NULL, points it at the matching skip list position.  Used to find, insert and delete entries.
static probe_entry** probe_find_pos(struct dawn_mac client_mac, struct dawn_mac bssid_mac,
                                    int do_bssid, int *cmp, probe_entry*** skip_ref)
{
    struct probe_entry_s** node_ref = &probe_set.first_probe;
    struct probe_entry_s** skip_pos = &probe_set.first_probe_skip;
    int this_cmp = 0;

    while ((*skip_pos) != NULL) {
        this_cmp = mac_compare_bb((*skip_pos)->client_addr, client_mac);

        if (this_cmp == 0 && do_bssid)
            this_cmp = mac_compare_bb((*skip_pos)->bssid_addr, bssid_mac);

        if (this_cmp >= 0) {
            break;
        }
        else {
            node_ref = &((*skip_pos)->next_probe);
            skip_pos = &((*skip_pos)->next_probe_skip);
        }
    }

    while ((*node_ref) != NULL) {
        this_cmp = mac_compare_bb((*node_ref)->client_addr, client_mac);

        if (this_cmp == 0 && do_bssid)
            this_cmp = mac_compare_bb((*node_ref)->bssid_addr, bssid_mac);

        if (this_cmp >= 0) {
            break;
        }
        else {
            node_ref = &((*node_ref)->next_probe);
        }
    }

    if (cmp)
        *cmp = this_cmp;
    if (skip_ref)
        *skip_ref = skip_pos;

    return node_ref;
}

probe_entry* probe_array_find_first_entry(struct dawn_mac client_mac, struct dawn_mac bssid_mac, int do_bssid)
{
    dawnlog_debug_func("Entering...");

    dawn_mutex_require(&probe_array_mutex);

    int this_cmp = 0;
    probe_entry* curr_node = *probe_find_pos(client_mac, bssid_mac, do_bssid, &this_cmp, NULL);

    // Search including BSSID means that an exact match is required
    if (do_bssid && curr_node && this_cmp != 0)
        curr_node = NULL;

    return curr_node;
}

// Manage a list of client entries sorted by BSSID and client MAC
client** client_find_first_bc_entry(struct dawn_mac bssid_mac, struct dawn_mac client_mac, int do_client)
{
    dawnlog_debug_func("Entering...");

    dawn_mutex_require(&client_array_mutex);
    client** ret = &client_set_bc;

    while ((*ret != NULL))
    {
        int this_cmp = mac_compare_bb((*ret)->bssid_addr, bssid_mac);

        if (this_cmp == 0 && do_client)
            this_cmp = mac_compare_bb((*ret)->client_addr, client_mac);

        if (this_cmp >= 0)
            break;

        ret = &((*ret)->next_entry_bc);
    }

    return ret;
}

static client* client_array_get_client_for_bssid(struct dawn_mac bssid_mac, struct dawn_mac client_mac) {
    dawnlog_debug_func("Entering...");

    client* i = *client_find_first_bc_entry(bssid_mac, client_mac, true);

    if (i != NULL)
        if (!mac_is_equal_bb((i)->bssid_addr, bssid_mac) || !mac_is_equal_bb((i)->client_addr, client_mac))
            i = NULL;

    return i;
}

struct mac_entry_s* mac_find_entry(struct dawn_mac mac)
{
    dawnlog_debug_func("Entering...");

    struct mac_entry_s* ret = mac_set;

    while (ret && mac_compare_bb(ret->mac, mac) != 0)
    {
        ret = ret->next_mac;
    }

    return ret;
}

static uint32_t beacon_refusal_count(struct dawn_mac bssid_mac, struct dawn_mac client_mac);

// Delay before retrying a failed BEACON request: doubles with each failure,
// capped at beacon_report_refresh (or an hour when that is disabled).
static time_t beacon_retry_delay(int failures) {
    time_t delay = timeout_config.update_beacon_reports > 0 ? timeout_config.update_beacon_reports : 20;
    time_t cap = timeout_config.beacon_report_refresh > 0 ? timeout_config.beacon_report_refresh : 3600;

    for (int n = 1; n < failures && delay < cap; n++) {
        // Stop before doubling past the cap so a large refresh time
        // cannot overflow time_t
        if (delay > cap / 2) {
            delay = cap;
            break;
        }
        delay *= 2;
    }

    return delay < cap ? delay : cap;
}

// The rrm_beacon_req finished: update the hysteresis / backoff state of the
// client, which may have gone away in the meantime.
static void beacon_request_done(struct dawn_mac bssid_addr, struct dawn_mac client_addr, int status) {
    dawn_mutex_lock(&client_array_mutex);

    client* c = client_array_get_client_for_bssid(bssid_addr, client_addr);
    if (c != NULL) {
        time_t now = time(0);

        c->beacon_pending = 0;

        if (status) {
            c->beacon_failures++;
            c->beacon_time = now;
            dawnlog_warning("Client / BSSID = " MACSTR " / " MACSTR ": BEACON REQUEST failed, retry in %ld s\n",
                MAC2STR(c->client_addr.u8), MAC2STR(bssid_addr.u8),
                (long)beacon_retry_delay(c->beacon_failures));
        }
        else {
            c->beacon_failures = 0;
        }
    }

    dawn_mutex_unlock(&client_array_mutex);
}

// Time after which an outstanding BEACON request is assumed lost.  The ubus
// call itself times out after a second, the reply is handled deferred.
#define BEACON_PENDING_TIMEOUT 30

// After this many consecutive failed BEACON requests the client is left alone
// entirely: its exponential backoff has reached the cap, so further requests
// would only cost airtime without ever being answered.  A success resets the
// counter, but once the cap is reached no request is sent any more, so the
// only remaining reset is reassociation (a new client entry).
#define BEACON_MAX_FAILURES 8

// Last BEACON request per client and target AP, so every target is refreshed
// on its own schedule instead of sharing the client's single timestamp.
// Entries are dropped when stale or when their client is gone.  Protected by
// client_array_mutex, like kick_request_set.
struct beacon_request {
    struct beacon_request* next;
    struct dawn_mac bssid_addr;
    struct dawn_mac client_addr;
    time_t time;
    int rssi; // serving AP RSSI when the request was sent, 0 = unknown
};

static struct beacon_request* beacon_request_set = NULL;

static struct beacon_request** beacon_request_find(struct dawn_mac bssid_mac, struct dawn_mac client_mac) {
    dawn_mutex_require(&client_array_mutex);

    struct beacon_request** i = &beacon_request_set;
    while (*i != NULL && !(mac_is_equal_bb((*i)->bssid_addr, bssid_mac) && mac_is_equal_bb((*i)->client_addr, client_mac)))
        i = &((*i)->next);

    return i;
}

// Fresh state for this client / target, or NULL.  A stale entry is dropped.
static struct beacon_request* beacon_request_get(struct dawn_mac bssid_mac, struct dawn_mac client_mac, time_t now) {
    struct beacon_request** i = beacon_request_find(bssid_mac, client_mac);

    if (*i != NULL && timeout_config.beacon_report_refresh > 0 &&
            now - (*i)->time >= timeout_config.beacon_report_refresh) {
        struct beacon_request* old = *i;
        *i = old->next;
        dawn_free(old);
        return NULL;
    }

    return *i;
}

static void beacon_request_record(struct dawn_mac bssid_mac, struct dawn_mac client_mac, int rssi, time_t now) {
    struct beacon_request** i = beacon_request_find(bssid_mac, client_mac);

    if (*i == NULL) {
        *i = dawn_calloc(1, sizeof(struct beacon_request));
        if (*i == NULL)
            return;

        (*i)->bssid_addr = bssid_mac;
        (*i)->client_addr = client_mac;
    }

    (*i)->time = now;
    (*i)->rssi = rssi;
}

// Test only: pretend a BEACON request to this target was sent at this time
void beacon_request_test_seed(struct dawn_mac client_mac, struct dawn_mac bssid_mac, int rssi, time_t when) {
    beacon_request_record(bssid_mac, client_mac, rssi, when);
}

// Drop entries that expired or whose client has left
static void beacon_request_prune(time_t now) {
    dawn_mutex_require(&client_array_mutex);

    struct beacon_request** i = &beacon_request_set;
    while (*i != NULL) {
        bool stale = timeout_config.beacon_report_refresh > 0 &&
                     now - (*i)->time >= timeout_config.beacon_report_refresh;

        if (stale || client_array_get_client((*i)->client_addr) == NULL) {
            struct beacon_request* old = *i;
            *i = old->next;
            dawn_free(old);
        }
        else {
            i = &((*i)->next);
        }
    }
}

// Send one BEACON request for this client / target unless a reply is still
// outstanding or the failure backoff is active.  Returns true when sent.
// ignore_pending skips the per-client outstanding-reply gate: the signal
// triggered sweep asks for several targets at once and must not be starved by
// an unrelated request the periodic rotation left pending.
static bool beacon_request_send(client* c, ap* target_ap, int sub_id, bool ignore_pending) {
    time_t now = time(0);

    // The reply of the last request is still outstanding, unless its
    // completion was lost (dropped deferred work, dawn_calloc failure)
    if (c->beacon_pending && !ignore_pending)
    {
        if (now - c->beacon_pending < BEACON_PENDING_TIMEOUT)
            return false;

        dawnlog_warning("Client " MACSTR ": BEACON REQUEST pending for %ld s, assuming it was lost\n",
            MAC2STR(c->client_addr.u8), (long)(now - c->beacon_pending));
        c->beacon_pending = 0;
    }

    if (c->beacon_failures >= BEACON_MAX_FAILURES)
    {
        dawnlog_debug("Client " MACSTR ": BEACON REQUEST skipped, %d consecutive failures\n",
            MAC2STR(c->client_addr.u8), c->beacon_failures);
        return false;
    }

    if (c->beacon_failures > 0)
    {
        time_t retry = beacon_retry_delay(c->beacon_failures);
        if (c->beacon_time <= now && now - c->beacon_time < retry)
        {
            dawnlog_debug("Client " MACSTR ": BEACON REQUEST skipped for %ld s after %d failures\n",
                MAC2STR(c->client_addr.u8), (long)(retry - (now - c->beacon_time)), c->beacon_failures);
            return false;
        }
    }

    // Set before sending: in the test harness the callback runs inline
    c->beacon_pending = now;

    int ubus_status = ubus_send_beacon_request(c, target_ap, dawn_metric.duration, sub_id, beacon_request_done);
    if (ubus_status)
    {
        // The request was not sent, so no callback will come
        c->beacon_pending = 0;
        c->beacon_failures++;
        c->beacon_time = now;
        dawnlog_warning("Client / BSSID = " MACSTR " / " MACSTR ": BEACON REQUEST failed, retry in %ld s\n",
            MAC2STR(c->client_addr.u8), MAC2STR(target_ap->bssid_addr.u8),
            (long)beacon_retry_delay(c->beacon_failures));
        return false;
    }

    if (timeout_config.beacon_report_refresh > 0)
        beacon_request_record(target_ap->bssid_addr, c->client_addr, client_filtered_signal(c), now);

    return true;
}

// While a kick is pending (the min_number_to_kick evaluations) ask once for a
// fresh BEACON of the best target, so those evaluations can use the client's
// own measurement instead of stale data.  This does not delay the kick.
static void request_kick_target_beacon(client* c, struct kicking_nr* nr_list, ap* kicking_ap, int sub_id) {
    if (!(c->rrm_enabled_capa & dawn_metric.rrm_mode_mask))
        return;

    ap* target_ap = NULL;
    for (struct kicking_nr* n = nr_list; n; n = n->next) {
        if (n->nr_ap != kicking_ap) {
            target_ap = n->nr_ap;
            break;
        }
    }

    // Without a neighbor report of the target the op class / channel are unknown
    if (!target_ap || !target_ap->op_class || !target_ap->channel)
        return;

    // One request per kick window is enough
    time_t now = time(0);
    struct beacon_request* last = beacon_request_get(target_ap->bssid_addr, c->client_addr, now);
    time_t window = timeout_config.update_client * (dawn_metric.min_number_to_kick > 0 ? dawn_metric.min_number_to_kick : 1);

    if (last && now - last->time < window)
        return;

    beacon_request_send(c, target_ap, sub_id, false);
}

// True when a BEACON request to this target can be skipped because the
// client's serving RSSI barely changed since the last request and the refresh
// interval has not elapsed.  Shared by the periodic rotation
// (send_beacon_requests) and the signal-triggered per-client sweep.
// Caller holds the client array lock.
static bool beacon_request_freshness_skip(client* c, ap* target_ap, int signal, time_t now) {
    if (c->beacon_failures != 0 || signal == 0 || timeout_config.beacon_report_refresh <= 0)
        return false;

    struct beacon_request* last = beacon_request_get(target_ap->bssid_addr, c->client_addr, now);
    if (last && last->rssi) {
        int rssi_delta = signal - last->rssi;
        if (rssi_delta < 0)
            rssi_delta = -rssi_delta;

        if (rssi_delta < dawn_metric.beacon_report_rssi_delta) {
            dawnlog_debug("Client " MACSTR ": BEACON REQUEST to " MACSTR " skipped, RSSI %d is within %d dB of %d\n",
                MAC2STR(c->client_addr.u8), MAC2STR(target_ap->bssid_addr.u8),
                signal, dawn_metric.beacon_report_rssi_delta, last->rssi);
            return true;
        }
    }

    return false;
}

void send_beacon_requests(ap* target_ap, ap* host_ap, int sub_id) {
    dawnlog_debug_func("Entering...");

    // Without a neighbor report of the target the op class / channel are unknown
    if (!target_ap->op_class || !target_ap->channel) {
        dawnlog_debug("BEACON REQUEST for " MACSTR " skipped: op_class / channel unknown\n",
            MAC2STR(target_ap->bssid_addr.u8));
        return;
    }

    dawn_mutex_require(&client_array_mutex);

    beacon_request_prune(time(0));

    // Seach for BSSID
    client* i = *client_find_first_bc_entry(host_ap->bssid_addr, dawn_mac_null, false);

    // Go through clients to request BEACON
    while (i != NULL && mac_is_equal_bb(i->bssid_addr, host_ap->bssid_addr)) {
        if (dawnlog_showing(DAWNLOG_DEBUG))
            dawnlog_debug("Client " MACSTR ": rrm_enabled_capa=%02x: PASSIVE=%d, ACTIVE=%d, TABLE=%d\n",
                MAC2STR(i->client_addr.u8), i->rrm_enabled_capa,
                !!(i->rrm_enabled_capa & WLAN_RRM_CAPS_BEACON_REPORT_PASSIVE),
                !!(i->rrm_enabled_capa & WLAN_RRM_CAPS_BEACON_REPORT_ACTIVE),
                !!(i->rrm_enabled_capa & WLAN_RRM_CAPS_BEACON_REPORT_TABLE));

        // A client in the MAC list is not steered, so there is no use for its reports
        if (mac_find_entry(i->client_addr)) {
            dawnlog_debug("Client " MACSTR ": No BEACON REQUEST due to MAC list entry\n", MAC2STR(i->client_addr.u8));
        }
        // A client which keeps refusing is left alone
        else if (dawn_metric.max_beacon_refusals > 0 &&
                 beacon_refusal_count(host_ap->bssid_addr, i->client_addr) >= (uint32_t)dawn_metric.max_beacon_refusals) {
            dawnlog_debug("Client " MACSTR ": No BEACON REQUEST as it refused %d of them\n",
                MAC2STR(i->client_addr.u8), dawn_metric.max_beacon_refusals);
        }
        // Bitwise AND to check for overlap in RRM capabilities
        else if (i->rrm_enabled_capa & dawn_metric.rrm_mode_mask)
        {
            time_t now = time(0);

            // A client that does not move sees no new neighbours, so only ask it
            // again for a target when its RSSI changed or that target's last
            // request is too old.  An unknown RSSI (0) never suppresses it.
            int signal = client_filtered_signal(i);

            if (!beacon_request_freshness_skip(i, target_ap, signal, now))
                beacon_request_send(i, target_ap, sub_id, false);
        }

        i = i->next_entry_bc;
    }
}

int get_band(int freq) {
    int band;

    dawnlog_debug_func("Entering...");

    for (band=0; band < __DAWN_BAND_MAX; band++)
        if (freq <= max_band_freq[band])
            return band;
    band--;
    dawnlog_info("frequency %d is beyond the last known band, "
                 "using '%s' band parameters\n", freq, band_config_name[band]);
    return band;
}

/* 20 MHz channel numbers used when a beacon report has no operating class.
 * The search returns the first listed channel that is >= the requested one. */
static int channel_to_freq_legacy(int channel) {
    static const int band_freq_map[] = {
        1, 2412,
        2, 2417,
        3, 2422,
        4, 2427,
        5, 2432,
        6, 2437,
        7, 2442,
        8, 2447,
        9, 2452,
        10, 2457,
        11, 2462,
        12, 2467,
        13, 2472,
        14, 2484,
        36, 5180,
        40, 5200,
        44, 5220,
        48, 5240,
        52, 5260,
        56, 5280,
        60, 5300,
        64, 5320,
        100, 5500,
        104, 5520,
        108, 5540,
        112, 5560,
        116, 5580,
        120, 5600,
        124, 5620,
        128, 5640,
        132, 5660,
        136, 5680,
        140, 5700,
        149, 5745,
        153, 5765,
        157, 5785,
        161, 5805,
        165, 5825
    };

    for (int pos = 0; pos < (int)(sizeof(band_freq_map) / sizeof(band_freq_map[0])); pos += 2) {
        if (channel <= band_freq_map[pos])
            return band_freq_map[pos + 1];
    }

    return 0;
}

int freq_from_op_class(int op_class, int channel) {
    dawnlog_debug_func("Entering...");

    if (channel <= 0)
        return 0;

    /* Global operating classes. The channel is the primary 20 MHz channel. */
    /* 83 and 84 are the 40 MHz classes of the same channels. */
    if ((op_class == 81 || op_class == 83 || op_class == 84) && channel >= 1 && channel <= 13)
        return 2407 + 5 * channel;
    if (op_class == 82 && channel == 14)
        return 2484;
    if (op_class >= 115 && op_class <= 130 && channel <= 200)
        return 5000 + 5 * channel;
    if (op_class >= 131 && op_class <= 137) {
        if (channel == 2)
            return 5935;
        if (channel <= 233)
            return 5950 + 5 * channel;
        return 0;
    }

    /* Any other global class, e.g. 60 GHz or one not assigned yet, is not a
     * band DAWN knows.  Guessing from the channel number would map it to
     * 2.4 or 5 GHz. */
    if (op_class >= 81)
        return 0;

    /* Country-specific classes, and reports that omit op-class, keep the
     * 2.4/5 GHz table. Channel numbers alone are not treated as 6 GHz,
     * because 1-14 are also 2.4 GHz. */
    return channel_to_freq_legacy(channel);
}

// Median of five values (insertion sort, it is only five)
static int median5(int a, int b, int c, int d, int e) {
    int v[5] = { a, b, c, d, e };

    for (int i = 1; i < 5; i++) {
        int x = v[i];
        int j = i - 1;

        while (j >= 0 && v[j] > x) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = x;
    }

    return v[2];
}

// Median of the five newest samples of a ring buffer (len >= 5)
static int history_median5(const int* history, size_t len, size_t next) {
    int v[5];

    for (int n = 0; n < 5; n++)
        v[n] = history[(next + len - 1 - n) % len];

    return median5(v[0], v[1], v[2], v[3], v[4]);
}

// Add one RSSI sample to the probe entry's recent history.  The accepted
// value only follows the median of five, so a sudden dip is ignored until
// three of the recent samples agree on it.
static void probe_entry_add_signal(probe_entry* entry, int signal) {
    if (signal == 0)
        return; // unknown

    entry->signal_history[entry->signal_history_next] = signal;
    entry->signal_history_next = (entry->signal_history_next + 1) % PROBE_SIGNAL_HISTORY_LEN;
    if (entry->signal_history_count < PROBE_SIGNAL_HISTORY_LEN)
        entry->signal_history_count++;

    if (entry->signal_history_count >= PROBE_SIGNAL_HISTORY_LEN) {
        entry->signal_filtered = history_median5(entry->signal_history,
            PROBE_SIGNAL_HISTORY_LEN, entry->signal_history_next);
    }
    else if (entry->signal_filtered == 0) {
        entry->signal_filtered = signal;
    }
}

// Accepted RSSI of the entry, or its raw signal without history
static int probe_entry_filtered_signal(probe_entry* entry) {
    return entry->signal_filtered ? entry->signal_filtered : (int)entry->signal;
}

// True when the signal of the entry is the RCPI fallback of a BEACON report
static bool probe_entry_signal_from_rcpi(probe_entry* entry) {
    return probe_entry_filtered_signal(entry) == 0 && entry->rcpi <= 220;
}

// Signal of a probe entry in dBm: the filtered PROBE / station signal, or the
// RCPI of a BEACON report if that is unknown.  0 if neither is known.
static int probe_entry_get_signal(probe_entry *entry)
{
    int signal = probe_entry_filtered_signal(entry);

    if (signal == 0 && entry->rcpi <= 220)
    {
        signal = rcpi_to_rssi(entry->rcpi);
        dawnlog_trace("Using beacon report RCPI %u as signal %d dBm\n", entry->rcpi, signal);
    }

    return signal;
}

// After a successful kick the client update is re-run after a fraction of the
// normal interval, so the next steering decision sees fresh data soon.
#define KICK_RETRY_DIVISOR 4

uint32_t dawn_score_version = 0;

void dawn_score_version_bump(void) {
    dawn_score_version++;
}

// The score of a (probe, AP) pair is cached on the probe entry.  It is
// dropped when the signal changes, when a different AP is scored, or when
// dawn_score_version bumps (metric / network config or AP array changed).
int eval_probe_metric(struct probe_entry_s* probe_entry, ap* ap_entry) {
    dawnlog_debug_func("Entering...");
    int score = 0;
    int signal = probe_entry_get_signal(probe_entry);

    if (signal != 0)
    {
        if (probe_entry->score_cache_valid &&
            probe_entry->score_cache_ap == ap_entry &&
            probe_entry->score_cache_signal == signal &&
            probe_entry->score_cache_version == dawn_score_version)
        {
            dawnlog_debug("Cached score = %d\n", probe_entry->score_cache);
            return probe_entry->score_cache;
        }
        // Documented lock order is client -> probe -> AP (datastorage.h)
        dawn_mutex_require(&probe_array_mutex);
        dawn_mutex_require(&ap_array_mutex);

        int band = get_band(probe_entry->freq);
        score = dawn_metric.initial_score[band];

        score += signal >= dawn_metric.rssi_val[band] ? dawn_metric.rssi[band] : 0;
        score += signal <= dawn_metric.low_rssi_val[band] ? dawn_metric.low_rssi[band] : 0;
        score += (signal - dawn_metric.rssi_center[band]) * dawn_metric.rssi_weight[band];

        // check if ap entry is available
        if (ap_entry != NULL) {
            score += probe_entry->ht_capabilities && ap_entry->ht_support ? dawn_metric.ht_support[band] : 0;
            score += !probe_entry->ht_capabilities && !ap_entry->ht_support ? dawn_metric.no_ht_support[band] : 0;

            // VHT scoring is applied only on high-bandwidth links (or when unset).
            if (network_config.bandwidth >= 1000 || network_config.bandwidth == -1) {
                score += probe_entry->vht_capabilities && ap_entry->vht_support ? dawn_metric.vht_support[band] : 0;
            }

            score += !probe_entry->vht_capabilities && !ap_entry->vht_support ? dawn_metric.no_vht_support[band] : 0;
            score += ap_entry->channel_utilization <= dawn_metric.chan_util_val[band] ? dawn_metric.chan_util[band] : 0;
            score += ap_entry->channel_utilization > dawn_metric.max_chan_util_val[band] ? dawn_metric.max_chan_util[band] : 0;

            score += ap_entry->ap_weight;
        }
    }

    // Clamp extreme negative scores to a single floor value.
    if (score < 0)
        score = -2;

    if (signal != 0) {
        probe_entry->score_cache = score;
        probe_entry->score_cache_ap = ap_entry;
        probe_entry->score_cache_signal = signal;
        probe_entry->score_cache_version = dawn_score_version;
        probe_entry->score_cache_valid = true;
    }

    return score;
}


static int compare_station_count(ap* ap_entry_own, ap* ap_entry_to_compare, struct dawn_mac client_addr) {

    dawnlog_debug_func("Entering...");

    dawnlog_debug("Comparing own %d to %d\n", ap_entry_own->station_count, ap_entry_to_compare->station_count);

    dawn_mutex_require(&ap_array_mutex);
    int sta_count = ap_entry_own->station_count;
    int sta_count_to_compare = ap_entry_to_compare->station_count;

    dawn_mutex_require(&client_array_mutex);
    if (client_array_get_client_for_bssid(ap_entry_own->bssid_addr, client_addr)) {
        dawnlog_debug("Own is already connected! Decrease counter!\n");
        sta_count--;
    }

    if (client_array_get_client_for_bssid(ap_entry_to_compare->bssid_addr, client_addr)) {
        dawnlog_debug("Comparing station is already connected! Decrease counter!\n");
        sta_count_to_compare--;
    }

    dawnlog_debug("Comparing own station count %d to %d\n", sta_count, sta_count_to_compare);

    return sta_count - sta_count_to_compare;
}

static void remove_kicking_nr_list(struct kicking_nr *nr_list) {
    dawnlog_debug_func("Entering...");

    while(nr_list) {
        struct kicking_nr* next = nr_list->next;
        dawn_free(nr_list);
        nr_list = next;
    }
}

static void prune_kicking_nr_list(struct kicking_nr **nr_list, int min_score) {
    dawnlog_debug_func("Entering...");

    while (*nr_list) {
        if ((*nr_list)->score <= min_score)
        {
            struct kicking_nr* next = (*nr_list)->next;
            dawn_free(*nr_list);
            *nr_list = next;
        }
        else
        {
            nr_list = &((*nr_list)->next);
        }
    }

    return;
}

static  void insert_kicking_nr_by_bssid(struct kicking_nr** nrlist, ap* nr_ap) {
    dawnlog_debug_func("Entering...");
    dawn_mutex_require(&ap_array_mutex);

    //  Look for the proposed BSSID in the current list
    while (*nrlist && mac_compare_bb((*nrlist)->nr_ap->bssid_addr, nr_ap->bssid_addr) < 0) {
        nrlist = &((*nrlist)->next);
    }

    // If it isn't there then add it
    if (!*nrlist || mac_compare_bb((*nrlist)->nr_ap->bssid_addr, nr_ap->bssid_addr) != 0)
    {
        // we are giving no error information here (not really critical)
        struct kicking_nr* new_entry = dawn_malloc(sizeof(struct kicking_nr));

        if (new_entry)
        {
            new_entry->nr_ap = nr_ap;
            new_entry->score = 0;
            new_entry->rssi = 0;
            new_entry->rssi_from_rcpi = false;

            new_entry->next = *nrlist;
            *nrlist = new_entry;
        }
    }

    return;
}

static  void insert_kicking_nr_by_score(struct kicking_nr** nrlist, ap* nr_ap, int score, int rssi, bool rssi_from_rcpi) {
    dawnlog_debug_func("Entering...");
    dawn_mutex_require(&ap_array_mutex);

    // we are giving no error information here (not really critical)
    struct kicking_nr* new_entry = dawn_malloc(sizeof(struct kicking_nr));

    if (!new_entry)
        return;

    new_entry->nr_ap = nr_ap;
    new_entry->score = score;
    new_entry->rssi = rssi;
    new_entry->rssi_from_rcpi = rssi_from_rcpi;

    // Order entries high-low score so we can read first N highest values
    while (*nrlist && (*nrlist)->score > score) {
        nrlist = &((*nrlist)->next);
    }

    new_entry->next = *nrlist;
    *nrlist = new_entry;

    return;
}

int better_ap_available(ap *kicking_ap, probe_entry *own_probe, int own_score, bool can_6ghz, struct kicking_nr **neighbor_report) {

    dawnlog_debug_func("Entering...");
    // Documented lock order is client -> probe -> AP (datastorage.h)
    dawn_mutex_require(&probe_array_mutex);
    dawn_mutex_require(&ap_array_mutex);

    int tgt_score = own_score + dawn_metric.kicking_threshold;
    int better_ap_found = 0;
    int ap_count = 0;
    // Now go through all probe entries for this client looking for better score
    probe_entry* i = probe_array_find_first_entry(own_probe->client_addr, dawn_mac_null, false);

    while (i != NULL && mac_is_equal_bb(i->client_addr, own_probe->client_addr)) {
        if (i == own_probe) {
            dawnlog_trace("Own Score! Skipping!\n");
            i = i->next_probe;
            continue;
        }

        dawn_mutex_require(&ap_array_mutex);
        ap* candidate_ap = ap_array_get_ap(i->bssid_addr);

        if (candidate_ap == NULL) {
            dawnlog_trace("Candidate AP not in array\n");
            i = i->next_probe;
            continue;
        }

        // check if same ssid!
        if (strcmp((char*)kicking_ap->ssid, (char*)candidate_ap->ssid) != 0) {
            dawnlog_trace("Candidate AP has different SSID\n");
            i = i->next_probe;
            continue;
        }

        // Only a client that advertises HT or VHT can reach 6 GHz.  A plain
        // 11a/g client refuses a BSS TM request for a 6 GHz BSS and roams back
        // to its 5 GHz AP, churning both (duplicate ICMP / FDB flap), so never
        // propose a 6 GHz target to it.
        // HT-only gap: per 802.11ax 6 GHz is HE-only, so ht/vht is not a strict
        // proxy; the gate reads ht/vht and ignores the per-station he flag
        // hostapd reports, so a pure HT client (HT, no VHT, no HE) passes here
        // and could be proposed a 6 GHz BSS it cannot use.  No CLIENT_HE field
        // was added; this holds only for clients advertising HT but neither
        // VHT nor HE.
        if (!can_6ghz && get_band(candidate_ap->freq) == DAWN_BAND_80211AX) {
            dawnlog_trace("Candidate AP " MACSTR " is 6 GHz, client has no HT/VHT\n",
                MAC2STR(candidate_ap->bssid_addr.u8));
            i = i->next_probe;
            continue;
        }

        int candidate_signal = probe_entry_get_signal(i);

        // A target that is already below its band floor would be kicked off
        // again right away
        if (candidate_signal != 0 && candidate_signal < band_min_rssi(get_band(candidate_ap->freq))) {
            dawnlog_trace("Candidate AP " MACSTR " at %d dBm is below its band floor\n",
                MAC2STR(i->bssid_addr.u8), candidate_signal);
            i = i->next_probe;
            continue;
        }

        ap_count++;

        int score_to_compare = eval_probe_metric(i, candidate_ap);
        dawnlog_trace("Candidate score = %d from:\n", score_to_compare);
        print_probe_entry(DAWNLOG_TRACE, i);

        int ap_outcome = 0; // No kicking

        // Find better score...
        if (score_to_compare > tgt_score) {
            ap_outcome = 2; // Add and prune
            // Keep the current AP's score as the threshold so any selected
            // candidate is strictly better than where the client is now.
            tgt_score = score_to_compare;
        }
        // Break score ties by preferring a less-loaded candidate when enabled.
        // Station counts are compared as absolute counts against max_station_diff.
        else if (score_to_compare == tgt_score && dawn_metric.use_station_count > 0 ) {
            int compare = compare_station_count(kicking_ap, candidate_ap, own_probe->client_addr);
            if (compare > dawn_metric.max_station_diff) {
                ap_outcome = 2; // Add and prune
            }
            else if (compare == 0) {
                ap_outcome = 1; // Add but no prune
            }
        }
        else if (score_to_compare == tgt_score) {
            ap_outcome = 1; // Add but no prune
        }

        if (ap_outcome == 0)
        {
            dawnlog_trace("Not a better AP after full evaluation\n");
        }
        else
        {
            dawnlog_trace("Better AP after full evaluation\n");
            better_ap_found = 1;
        }

        // NR is NULL if we're only testing for a better AP without actually using it
        if (better_ap_found && neighbor_report == NULL)
        {
            // Short circuit loop if we're only finding a better AP without actually using it
            i = NULL;
        }
        else
        {
            // Always add the NR as we use it to adjust the "own AP" semi-static NR as well
            if (neighbor_report != NULL)
            {
                dawnlog_trace("Add to NR (%s pruning)\n", ap_outcome == 2 ? "with" : "without");
                // Keep the list to the candidates that are within the threshold
                // of the best one found so far
                if (ap_outcome == 2)
                    prune_kicking_nr_list(neighbor_report, score_to_compare - dawn_metric.kicking_threshold);

                insert_kicking_nr_by_score(neighbor_report, candidate_ap, score_to_compare,
                    probe_entry_get_signal(i), probe_entry_signal_from_rcpi(i));
            }

            i = i->next_probe;
        }
    }

    if (neighbor_report != NULL)
        dawnlog_info("Client " MACSTR ": Compared %d alternate AP candidates\n", MAC2STR(own_probe->client_addr.u8), ap_count);

    return better_ap_found;
}

// Number of BSS transition requests each client of an AP of this DAWN instance
// has been sent in a row.  A BTM response does not clear it: an accepted request
// does not prove that the client moved, and a rejected one should not earn it
// more requests.  It is cleared by a (re)association or when the client leaves
// the AP.  This is not kept in the client entry, which is deleted by a kick and
// created again from the next client list of hostapd if the client stayed.
struct client_count {
    struct client_count* next;
    struct dawn_mac bssid_addr;
    struct dawn_mac client_addr;
    uint32_t count;
    time_t time; // of the last one counted: client_count_remove_old()
    uint32_t failures; // consecutive steering requests hostapd rejected
    bool missing; // not in the client list at the last evaluation
};

// Number of BSS transition requests each client has left unanswered in a row.
// A response of the client, also one that rejects the request, starts the
// count again.
static struct client_count* kick_request_set = NULL;

// Number of BEACON requests each client has refused in a row, or was incapable
// of.  A report with a measurement, or one that says the BSS was not heard,
// starts the count again.
static struct client_count* beacon_refusal_set = NULL;

static struct client_count** client_count_find(struct client_count** set, struct dawn_mac bssid_mac, struct dawn_mac client_mac) {
    dawn_mutex_require(&client_array_mutex);

    struct client_count** i = set;
    while (*i != NULL && !(mac_is_equal_bb((*i)->bssid_addr, bssid_mac) && mac_is_equal_bb((*i)->client_addr, client_mac)))
        i = &((*i)->next);

    return i;
}

static uint32_t client_count_get(struct client_count** set, struct dawn_mac bssid_mac, struct dawn_mac client_mac) {
    struct client_count* i = *client_count_find(set, bssid_mac, client_mac);

    return i ? i->count : 0;
}

static uint32_t client_count_add(struct client_count** set, struct dawn_mac bssid_mac, struct dawn_mac client_mac, time_t count_time) {
    struct client_count** i = client_count_find(set, bssid_mac, client_mac);

    if (*i == NULL) {
        *i = dawn_calloc(1, sizeof(struct client_count));
        if (*i == NULL)
            return 0;

        (*i)->bssid_addr = bssid_mac;
        (*i)->client_addr = client_mac;
    }

    (*i)->time = count_time;

    // The request went through: a run of failures ends here
    (*i)->failures = 0;

    return ++(*i)->count;
}

// Consecutive steering requests hostapd rejected for this client.  A host that
// keeps rejecting must not be asked again on every update_client tick: the
// caller suppresses through the kick history once the configured limit is
// reached.  Protected by client_array_mutex.
static uint32_t kick_request_fail(struct dawn_mac bssid_mac, struct dawn_mac client_mac) {
    struct client_count** i = client_count_find(&kick_request_set, bssid_mac, client_mac);

    if (*i == NULL) {
        *i = dawn_calloc(1, sizeof(struct client_count));
        if (*i == NULL)
            return 0;

        (*i)->bssid_addr = bssid_mac;
        (*i)->client_addr = client_mac;
    }

    return ++(*i)->failures;
}

// A request that went through ends the run of consecutive failures, whether or
// not an unanswered limit is configured.  Protected by client_array_mutex.
static void kick_request_succeeded(struct dawn_mac bssid_mac, struct dawn_mac client_mac) {
    struct client_count** i = client_count_find(&kick_request_set, bssid_mac, client_mac);

    if (*i != NULL)
        (*i)->failures = 0;
}

static void client_count_forget(struct client_count** set, struct dawn_mac bssid_mac, struct dawn_mac client_mac) {
    struct client_count** i = client_count_find(set, bssid_mac, client_mac);

    if (*i != NULL) {
        struct client_count* old = *i;
        *i = old->next;
        dawn_free(old);
    }
}

// Forget the clients whose count was last added to before the threshold
static void client_count_remove_old(struct client_count** set, time_t current_time, long long int threshold) {
    dawn_mutex_require(&client_array_mutex);

    if (threshold <= 0)
        return;

    struct client_count** i = set;
    while (*i != NULL) {
        if ((*i)->time < current_time - threshold) {
            struct client_count* old = *i;
            *i = old->next;
            dawn_free(old);
        }
        else {
            i = &((*i)->next);
        }
    }
}

// Forget the clients that are no longer associated to the AP.  A kick deletes
// the client entry, and the next client list of hostapd creates it again if
// the client stayed, so only a client that is missing twice in a row is gone.
static void client_count_prune(struct client_count** set, struct dawn_mac bssid_mac) {
    dawn_mutex_require(&client_array_mutex);

    struct client_count** i = set;
    while (*i != NULL) {
        if (mac_is_equal_bb((*i)->bssid_addr, bssid_mac)) {
            client* c = *client_find_first_bc_entry(bssid_mac, (*i)->client_addr, true);

            if (c != NULL && mac_is_equal_bb(c->bssid_addr, bssid_mac) && mac_is_equal_bb(c->client_addr, (*i)->client_addr)) {
                (*i)->missing = false;
            }
            else if (!(*i)->missing) {
                (*i)->missing = true;
            }
            else {
                struct client_count* old = *i;
                *i = old->next;
                dawn_free(old);
                continue;
            }
        }

        i = &((*i)->next);
    }
}

void kick_request_forget(struct dawn_mac bssid_mac, struct dawn_mac client_mac) {
    client_count_forget(&kick_request_set, bssid_mac, client_mac);
}

// Forget the clients whose last request is older than the threshold, so a
// client that did not answer is asked again after a while.  It may have been
// asleep, or see another AP by now.
void remove_old_kick_requests(time_t current_time, long long int threshold) {
    dawnlog_debug_func("Entering...");

    client_count_remove_old(&kick_request_set, current_time, threshold);
}

static uint32_t beacon_refusal_count(struct dawn_mac bssid_mac, struct dawn_mac client_mac) {
    return client_count_get(&beacon_refusal_set, bssid_mac, client_mac);
}

void beacon_refusal_add(struct dawn_mac bssid_mac, struct dawn_mac client_mac, time_t refusal_time) {
    if (dawn_metric.max_beacon_refusals <= 0)
        return;

    if (client_count_add(&beacon_refusal_set, bssid_mac, client_mac, refusal_time) == (uint32_t)dawn_metric.max_beacon_refusals) {
        if (timeout_config.remove_beacon_refusal > 0)
            dawnlog_always("Client " MACSTR ": BEACON request %d refused, the last one for %lld seconds unless the client reconnects\n",
                MAC2STR(client_mac.u8), dawn_metric.max_beacon_refusals, (long long)timeout_config.remove_beacon_refusal);
        else
            dawnlog_always("Client " MACSTR ": BEACON request %d refused, the last one unless the client reconnects\n",
                MAC2STR(client_mac.u8), dawn_metric.max_beacon_refusals);
    }
}

void beacon_refusal_forget(struct dawn_mac bssid_mac, struct dawn_mac client_mac) {
    client_count_forget(&beacon_refusal_set, bssid_mac, client_mac);
}

// Forget the clients whose last refusal is older than the threshold, so a
// client that refused is asked again after a while
void remove_old_beacon_refusals(time_t current_time, long long int threshold) {
    dawnlog_debug_func("Entering...");

    client_count_remove_old(&beacon_refusal_set, current_time, threshold);
}

// Band name in GHz for log lines, from the frequency.
static const char* band_name(int freq) {
    switch (get_band(freq)) {
    case 0: return "2.4";
    case 1: return "5";
    case 2: return "6";
    default: return "?";
    }
}

// Every BSS transition request of the last pingpong_window() seconds.  A
// kick that would repeat or undo a recent one is skipped: this damps ping-pong
// between BSSIDs of the same DAWN instance (e.g. 5 <-> 6 GHz on one AP), which
// the per-BSSID kick_request counter does not see.  Protected by
// client_array_mutex.
struct kick_history {
    struct kick_history* next;
    struct dawn_mac client_addr;
    struct dawn_mac from_addr;
    struct dawn_mac to_addr;
    time_t time;
};

static struct kick_history* kick_history_set = NULL;

// Window in which a repeated or reverse kick is suppressed; 0 disables it
static time_t pingpong_window(void) {
    return dawn_metric.pingpong_window;
}

// The recent kick of this client that this one would repeat or undo, or NULL
static struct kick_history* kick_history_match(struct dawn_mac client_mac, struct dawn_mac from_mac, struct dawn_mac to_mac) {
    dawn_mutex_require(&client_array_mutex);

    time_t window = pingpong_window();
    if (window <= 0)
        return NULL;

    time_t now = time(0);

    for (struct kick_history* h = kick_history_set; h != NULL; h = h->next) {
        if (!mac_is_equal_bb(h->client_addr, client_mac))
            continue;

        if (now - h->time >= window)
            continue;

        if ((mac_is_equal_bb(h->from_addr, from_mac) && mac_is_equal_bb(h->to_addr, to_mac)) ||
                (mac_is_equal_bb(h->from_addr, to_mac) && mac_is_equal_bb(h->to_addr, from_mac)))
            return h;
    }

    return NULL;
}

static void kick_history_store(struct dawn_mac client_mac, struct dawn_mac from_mac, struct dawn_mac to_mac, time_t when) {
    dawn_mutex_require(&client_array_mutex);

    struct kick_history* h = dawn_calloc(1, sizeof(struct kick_history));
    if (h == NULL)
        return;

    h->client_addr = client_mac;
    h->from_addr = from_mac;
    h->to_addr = to_mac;
    h->time = when;
    h->next = kick_history_set;
    kick_history_set = h;
}

static void kick_history_record(struct dawn_mac client_mac, struct dawn_mac from_mac, struct dawn_mac to_mac) {
    kick_history_store(client_mac, from_mac, to_mac, time(0));
}

// Test only: replace this client's history with one entry of this age
void kick_history_test_seed(struct dawn_mac client_mac, struct dawn_mac from_mac, struct dawn_mac to_mac, time_t when) {
    struct kick_history** i = &kick_history_set;
    while (*i != NULL) {
        if (mac_is_equal_bb((*i)->client_addr, client_mac)) {
            struct kick_history* old = *i;
            *i = old->next;
            dawn_free(old);
        }
        else {
            i = &((*i)->next);
        }
    }

    kick_history_store(client_mac, from_mac, to_mac, when);
}

// Entries are only dropped when they expire: a kick deletes the client entry
// for a moment, so its absence is no proof that the client left.
static void kick_history_prune(void) {
    dawn_mutex_require(&client_array_mutex);

    time_t now = time(0);
    time_t window = pingpong_window();
    struct kick_history** i = &kick_history_set;
    while (*i != NULL) {
        bool expired = window <= 0 || now - (*i)->time >= window;

        if (expired) {
            struct kick_history* old = *i;
            struct dawn_mac from_addr = old->from_addr;
            struct dawn_mac client_addr = old->client_addr;
            *i = old->next;
            dawn_free(old);

            // The expired entry was the suppression of a run of failures.  With
            // the window gone, the run is over: reset the consecutive-failure
            // counter of the kick_request that the entry was recorded for, so the
            // pre-send limit check does not keep suppressing after the window
            // has expired.  The next evaluation asks again; a request that goes
            // through ends the run for good.
            struct client_count** req = client_count_find(&kick_request_set, from_addr, client_addr);
            if (req && *req)
                (*req)->failures = 0;
        }
        else {
            i = &((*i)->next);
        }
    }
}

// Time after an association during which a client is not steered.  A client
// that just (re)connected, e.g. as the result of DAWN's own kick, may still be
// settling, and kicking it again right away only causes churn.  Protected by
// client_array_mutex.
struct kick_cooldown {
    struct kick_cooldown* next;
    struct dawn_mac client_addr;
    time_t time;
};

static struct kick_cooldown* kick_cooldown_set = NULL;

static struct kick_cooldown** kick_cooldown_find(struct dawn_mac client_mac) {
    dawn_mutex_require(&client_array_mutex);

    struct kick_cooldown** i = &kick_cooldown_set;
    while (*i != NULL && !mac_is_equal_bb((*i)->client_addr, client_mac))
        i = &((*i)->next);

    return i;
}

static void kick_cooldown_set_at(struct dawn_mac client_mac, time_t when) {
    struct kick_cooldown** i = kick_cooldown_find(client_mac);

    if (*i == NULL) {
        *i = dawn_calloc(1, sizeof(struct kick_cooldown));
        if (*i == NULL)
            return;

        (*i)->client_addr = client_mac;
    }

    (*i)->time = when;
}

// Called on every (re)association
void kick_cooldown_start(struct dawn_mac client_addr) {
    // A (re)association is a fresh start: evaluations from before it do not
    // count towards the next kick
    // A client may temporarily have entries for more than one BSSID; reset the
    // counter on all of them, not just the first in list order.
    for (client* c = client_set_bc; c != NULL; c = c->next_entry_bc) {
        if (mac_is_equal_bb(c->client_addr, client_addr))
            c->kick_count = 0;
    }

    if (dawn_metric.kick_cooldown > 0)
        kick_cooldown_set_at(client_addr, time(0));
}

// Test only: pretend the client associated at this time
void kick_cooldown_test_seed(struct dawn_mac client_addr, time_t when) {
    kick_cooldown_set_at(client_addr, when);
}

// Seconds left of the cooldown, 0 when none
static int kick_cooldown_remaining(struct dawn_mac client_mac) {
    if (dawn_metric.kick_cooldown <= 0)
        return 0;

    struct kick_cooldown* c = *kick_cooldown_find(client_mac);
    if (c == NULL)
        return 0;

    time_t elapsed = time(0) - c->time;
    if (elapsed < 0 || elapsed >= dawn_metric.kick_cooldown)
        return 0;

    return (int)(dawn_metric.kick_cooldown - elapsed);
}

static void kick_cooldown_prune(void) {
    dawn_mutex_require(&client_array_mutex);

    time_t now = time(0);
    struct kick_cooldown** i = &kick_cooldown_set;
    while (*i != NULL) {
        bool expired = dawn_metric.kick_cooldown <= 0 || now - (*i)->time >= dawn_metric.kick_cooldown;

        if (expired) {
            struct kick_cooldown* old = *i;
            *i = old->next;
            dawn_free(old);
        }
        else {
            i = &((*i)->next);
        }
    }
}

// A BEACON report burst (hearing-map fragment(s)) just arrived for a client on
// its serving AP.  kick_clients() uses a fresh entry to act on the new map at
// once instead of waiting for min_number_to_kick polls.  One entry per
// (serving AP, client); protected by client_array_mutex like the kick sets.
struct hearing_map_event {
    struct hearing_map_event* next;
    struct dawn_mac bssid_addr;
    struct dawn_mac client_addr;
    time_t time;
};

static struct hearing_map_event* hearing_map_event_set = NULL;

// A map is "fresh" only for this long after its last report: the debounced
// kick scan runs about a second later, and a stale map must not bypass the
// streak on a later periodic scan.
#define HEARING_MAP_EVENT_TTL 5

static struct hearing_map_event** hearing_map_event_find(struct dawn_mac bssid_mac, struct dawn_mac client_mac) {
    dawn_mutex_require(&client_array_mutex);

    struct hearing_map_event** i = &hearing_map_event_set;
    while (*i != NULL && !(mac_is_equal_bb((*i)->bssid_addr, bssid_mac) &&
                           mac_is_equal_bb((*i)->client_addr, client_mac)))
        i = &((*i)->next);

    return i;
}

void hearing_map_event_note(struct dawn_mac serving_bssid, struct dawn_mac client_mac, time_t when) {
    dawn_mutex_lock(&client_array_mutex);

    struct hearing_map_event** i = hearing_map_event_find(serving_bssid, client_mac);
    if (*i == NULL) {
        *i = dawn_calloc(1, sizeof(struct hearing_map_event));
        if (*i == NULL) {
            dawn_mutex_unlock(&client_array_mutex);
            return;
        }
        (*i)->bssid_addr = serving_bssid;
        (*i)->client_addr = client_mac;
    }
    (*i)->time = when;

    dawn_mutex_unlock(&client_array_mutex);
}

// Test entry: note an event at an explicit time.
void hearing_map_event_test_note(struct dawn_mac serving_bssid, struct dawn_mac client_mac, time_t when) {
    hearing_map_event_note(serving_bssid, client_mac, when);
}

static bool hearing_map_event_fresh(struct dawn_mac bssid_mac, struct dawn_mac client_mac, time_t now) {
    dawn_mutex_require(&client_array_mutex);

    struct hearing_map_event* e = *hearing_map_event_find(bssid_mac, client_mac);
    return e != NULL && e->time <= now && now - e->time <= HEARING_MAP_EVENT_TTL;
}

static void hearing_map_event_prune(time_t now) {
    dawn_mutex_require(&client_array_mutex);

    struct hearing_map_event** i = &hearing_map_event_set;
    while (*i != NULL) {
        bool expired = now - (*i)->time > HEARING_MAP_EVENT_TTL;
        bool gone = client_array_get_client((*i)->client_addr) == NULL;

        if (expired || gone) {
            struct hearing_map_event* old = *i;
            *i = old->next;
            dawn_free(old);
        }
        else {
            i = &((*i)->next);
        }
    }
}

// Median of three values
static int median3(int a, int b, int c) {
    if (a > b) { int t = a; a = b; b = t; }
    if (b > c) { int t = b; b = c; c = t; }
    if (a > b) { int t = a; a = b; b = t; }

    return b;
}

// Serving AP RSSI with dips filtered out: the accepted value only follows the
// median of the newest five samples, so up to two consecutive bad values are
// ignored.  Falls back to the raw signal when the sampling is disabled.
static int client_filtered_signal(client* c) {
    int interval = dawn_metric.rssi_sample_interval;

    if (interval <= 0)
        return c->signal;

    // Stale samples must not mask the current signal
    if (c->rssi_history_count == 0 || time(0) - c->rssi_history_time > 3 * interval)
        return c->signal;

    return c->rssi_filtered ? c->rssi_filtered : c->signal;
}

// Lowest RSSI allowed on this band: the configured steering floor, or the
// scoring midpoint when no floor is set
static int band_min_rssi(int band) {
    return dawn_metric.kick_min_rssi[band] != 0 ? dawn_metric.kick_min_rssi[band] : dawn_metric.rssi_center[band];
}

// Short AP label for log lines: hostname when known, otherwise the BSSID.
// The hostname field is not guaranteed to be NUL terminated by every caller,
// so always copy it into the caller's buffer with an explicit bound.
static const char* ap_log_label(ap* a, char* buf, size_t len) {
    size_t host_len = strnlen(a->hostname, sizeof(a->hostname));
    if (host_len != 0)
        snprintf(buf, len, "%.*s", (int)host_len, a->hostname);
    else
        snprintf(buf, len, MACSTR, MAC2STR(a->bssid_addr.u8));

    return buf;
}

// Select the target AP from a kicking_nr list: the first candidate that is not
// the current AP and carries a usable neighbor report.  Counts the candidates
// that are not the current AP.  A candidate without a neighbor report is not
// the target, so it is counted but not selected.
static void kick_target_select(struct kicking_nr* kick_nr_list, ap* kicking_ap,
    ap** target_ap, int* target_score, int* target_rssi,
    bool* target_rssi_from_rcpi, int* nr_count)
{
    *target_ap = NULL;
    *target_score = 0;
    *target_rssi = 0;
    *target_rssi_from_rcpi = false;
    *nr_count = 0;

    for (struct kicking_nr* n = kick_nr_list; n; n = n->next) {
        if (n->nr_ap == kicking_ap)
            continue;

        (*nr_count)++;
        // A candidate without a neighbor report cannot be proposed to the
        // client, so it is not the target
        if (*target_ap == NULL && n->nr_ap->neighbor_report[0]) {
            *target_ap = n->nr_ap;
            *target_score = n->score;
            *target_rssi = n->rssi;
            *target_rssi_from_rcpi = n->rssi_from_rcpi;
        }
    }
}

int kick_clients(struct dawn_mac bssid_mac, uint32_t id) {
    dawnlog_debug_func("Entering...");

    dawn_mutex_lock(&client_array_mutex);
    dawn_mutex_lock(&probe_array_mutex);
    dawn_mutex_lock(&ap_array_mutex);

    dawn_mutex_require(&ap_array_mutex);
    ap* kicking_ap = ap_array_get_ap(bssid_mac);

    if (kicking_ap == NULL) {
        dawn_mutex_unlock(&ap_array_mutex);
        dawn_mutex_unlock(&probe_array_mutex);
        dawn_mutex_unlock(&client_array_mutex);
        return 0;
    }

    int kicked_clients = 0;

    // Keep a list of nearby APs to update local AP Neighbor Report from
    struct kicking_nr* ap_nr_list = NULL;

    // The assoclist of this AP is read once, on first use
    bool bandwidth_batched = false;

    dawnlog_info("kick scan " MACSTR " (%s)\n", MAC2STR(kicking_ap->bssid_addr.u8), (char*)kicking_ap->ssid);

    client_count_prune(&kick_request_set, kicking_ap->bssid_addr);
    client_count_prune(&beacon_refusal_set, kicking_ap->bssid_addr);
    kick_history_prune();
    kick_cooldown_prune();
    hearing_map_event_prune(time(0));

    // Seach for BSSID
    client *j = *client_find_first_bc_entry(kicking_ap->bssid_addr, dawn_mac_null, false);

    // Go through clients: only kick one each time (not sure why, was in original algorithm...)
    while (kicked_clients == 0 && j  != NULL && mac_is_equal_bb(j->bssid_addr, kicking_ap->bssid_addr)) {
        struct kicking_nr *kick_nr_list = NULL;

        // Leave a client alone right after an association: it may still be
        // settling and another kick only causes churn
        int cooldown = kick_cooldown_remaining(j->client_addr);
        if (cooldown > 0) {
            dawnlog_info("kick " MACSTR " skip: associated recently, %d s cooldown left\n",
                MAC2STR(j->client_addr.u8), cooldown);

            j = j->next_entry_bc;
            continue;
        }

        // A moving client's RSSI is noisy and it usually roams on its own.
        // Expire the state here as well: the sample path may have stopped.
        if (j->moving && time(0) - j->moving_time >= RSSI_MOVE_TIMEOUT)
            j->moving = false;

        if (j->moving) {
            dawnlog_info("kick " MACSTR " skip: client is moving\n", MAC2STR(j->client_addr.u8));

            j = j->next_entry_bc;
            continue;
        }

        int kick_type = 0;
        int own_score = 0;
        probe_entry* own_probe = NULL;
        // hostapd reports the client's own HT/VHT capability with every client
        // list: gate 6 GHz candidates on it, a plain 11a/g client cannot use them
        bool can_6ghz = j->ht || j->vht;

        if (mac_find_entry(j->client_addr)) {
            // mac_set needs no lock: all mutators and readers run in the
            // uloop thread (see the declaration comment above mac_set)
            dawnlog_info("kick " MACSTR " skip: MAC list\n", MAC2STR(j->client_addr.u8));
        }
        else {
            dawn_mutex_require(&probe_array_mutex);
            own_probe = probe_array_get_entry(j->client_addr, kicking_ap->bssid_addr);

            if (own_probe == NULL) {
                // no entry for own ap - may happen if DAWN is started after client has connected, and then "sleeps" so sends no BEACON / PROBE
                dawnlog_info("kick " MACSTR " no probe entry for " MACSTR "\n", MAC2STR(j->client_addr.u8), MAC2STR(kicking_ap->bssid_addr.u8));
                print_probe_array();

                // Reluctant clients are not force-kicked without evidence.  Their
                // BEACON requests back off exponentially and stop entirely after
                // BEACON_MAX_FAILURES, so DAWN never becomes a DoS for them; the
                // client stays on its AP until it shares a PROBE or BEACON report.
            }
           
            if ((kick_type == 0) && own_probe && (dawn_metric.kicking & 1) == 1) {
                own_score = eval_probe_metric(own_probe, kicking_ap);
                dawnlog_trace("Current AP score = %d for:\n", own_score);
                print_probe_entry(DAWNLOG_TRACE, own_probe);

                kick_type = better_ap_available(kicking_ap, own_probe, own_score, can_6ghz, &kick_nr_list);

                // If we found any candidates by evaluating PROBEs (even if too low to kick to) add the highest scoring one to local AP NR set
                if (kick_type != 0 && dawn_metric.set_hostapd_nr == 2 && kick_nr_list)
                {
                    dawnlog_trace("Adding " MACSTR "as local NR entry candidate\n", MAC2STR(kick_nr_list->nr_ap->bssid_addr.u8));
                    insert_kicking_nr_by_bssid(&ap_nr_list, kick_nr_list->nr_ap);
                }
            }
           
            if ((kick_type == 0) && own_probe && (dawn_metric.kicking & 2) == 2) {
                int band = get_band(kicking_ap->freq);

                // Use the filtered movement samples when available, so a single
                // blip does not steer.  signal is unsigned and 0 if unknown,
                // which used to count as low.
                int signal = client_filtered_signal(j);
                if (signal == 0)
                    signal = probe_entry_get_signal(own_probe);

                int min_rssi = dawn_metric.kick_min_rssi[band] != 0 ? dawn_metric.kick_min_rssi[band] : dawn_metric.rssi_center[band];

                if (signal != 0 && signal < min_rssi)
                {
                    dawnlog_info("kick " MACSTR " low rssi %d, propose others\n", MAC2STR(j->client_addr.u8), signal);
                    dawn_mutex_require(&ap_array_mutex);

                    // Prefer the current AP's neighbour set; fall back to all APs
                    // when its neighbor report is empty (neighbours unknown).
                    for (ap* candidate_ap = ap_set; candidate_ap != NULL; candidate_ap = candidate_ap->next_ap) {
                        // Check is same SSID< but is not the current AP
                        if (candidate_ap == kicking_ap || strcmp((char*)kicking_ap->ssid, (char*)candidate_ap->ssid) != 0)
                            continue;

                        if (kicking_ap->neighbor_report[0] && !ap_nr_contains(kicking_ap, &candidate_ap->bssid_addr))
                            continue;

                        // Same gate as better_ap_available(): a client without
                        // HT/VHT cannot reach 6 GHz, proposing it only churns
                        if (!can_6ghz && get_band(candidate_ap->freq) == DAWN_BAND_80211AX)
                            continue;

                        // Rank the candidates the client was heard at by their score,
                        // so the strongest ones are proposed first.  A candidate
                        // without a measurement goes last.
                        probe_entry* candidate_probe = probe_array_get_entry(j->client_addr, candidate_ap->bssid_addr);
                        int candidate_signal = candidate_probe ? probe_entry_get_signal(candidate_probe) : 0;

                        // A target that is already below its band floor would be
                        // kicked off again right away
                        if (candidate_signal != 0 && candidate_signal < band_min_rssi(get_band(candidate_ap->freq)))
                            continue;

                        if (candidate_probe)
                            insert_kicking_nr_by_score(&kick_nr_list, candidate_ap,
                                eval_probe_metric(candidate_probe, candidate_ap),
                                candidate_signal,
                                probe_entry_signal_from_rcpi(candidate_probe));
                        else
                            insert_kicking_nr_by_score(&kick_nr_list, candidate_ap, INT_MIN, 0, false);
                    }

                    // A BSS transition request without candidates gives the client nowhere to go
                    if (kick_nr_list) {
                        // We don't know if one of the other APs is better for the client.
                        // Propose the current AP as well, ahead of them, so that the client
                        // can stay if it finds none.
                        struct kicking_nr* own_entry = dawn_calloc(1, sizeof(struct kicking_nr));

                        if (own_entry) {
                            own_entry->nr_ap = kicking_ap;
                            own_entry->score = 0;
                            own_entry->rssi = signal;
                            own_entry->rssi_from_rcpi = false;
                            own_entry->next = kick_nr_list;
                            kick_nr_list = own_entry;
                        }

                        kick_type = 2;
                    }
                    else
                        dawnlog_info("kick " MACSTR " no other AP\n", MAC2STR(j->client_addr.u8));
                }
            }
        }

        // better ap available
        if (kick_type > 0) {

            // Select the primary target up front: the fresh-hearing-map
            // bypass below needs to know whether a measured viable target
            // exists before deciding to wait for min_number_to_kick.
            ap* target_ap = NULL;
            int target_score = 0;
            int target_rssi = 0;
            bool target_rssi_from_rcpi = false;
            int nr_count = 0;

            kick_target_select(kick_nr_list, kicking_ap,
                &target_ap, &target_score, &target_rssi,
                &target_rssi_from_rcpi, &nr_count);

            // A fresh hearing map that itself confirms the weak serving signal
            // and a measured, floor-valid target is enough consistent evidence
            // to act at once, past min_number_to_kick.  Every other gate below
            // (cooldown, moving, bandwidth, request/failure limits, ping-pong)
            // still applies.
            int immediate_signal = client_filtered_signal(j);
            if (immediate_signal == 0 && own_probe)
                immediate_signal = probe_entry_get_signal(own_probe);

            int immediate_band = get_band(kicking_ap->freq);
            bool fresh_map = dawn_metric.kick_on_hearing_map >= 2 &&
                hearing_map_event_fresh(kicking_ap->bssid_addr, j->client_addr, time(0));
            bool serving_below_floor = immediate_signal != 0 &&
                immediate_signal < band_min_rssi(immediate_band);
            bool target_measured_viable = target_ap != NULL && target_rssi != 0 &&
                target_rssi >= band_min_rssi(get_band(target_ap->freq));
            bool immediate_kick = fresh_map && serving_below_floor && target_measured_viable;

            // kick after algorithm decided to kick several times
            // + rssi is changing a lot
            // + chan util is changing a lot
            // + ping pong behavior of clients will be reduced
            j->kick_count++;
            if (j->kick_count < dawn_metric.min_number_to_kick && !immediate_kick) {
                // Ask for a fresh BEACON of the target while we wait, so the
                // next evaluations can use the client's own measurement
                request_kick_target_beacon(j, kick_nr_list, kicking_ap, id);

                dawnlog_info("kick " MACSTR " pending %d/%d\n", MAC2STR(j->client_addr.u8), j->kick_count,
                    dawn_metric.min_number_to_kick);
            }
            else {
                if (immediate_kick && j->kick_count < dawn_metric.min_number_to_kick)
                    dawnlog_info("kick " MACSTR " fresh hearing map: act now (%d/%d)\n",
                        MAC2STR(j->client_addr.u8), j->kick_count, dawn_metric.min_number_to_kick);

                float rx_rate, tx_rate;
                if (!bandwidth_batched) {
                    assoclist_begin(kicking_ap->bssid_addr);
                    bandwidth_batched = true;
                }
                bool have_bandwidth_iwinfo = assoclist_rates(j->client_addr, &rx_rate, &tx_rate);
                if (!have_bandwidth_iwinfo && dawn_metric.bandwidth_threshold > 0) {
                    dawnlog_info("kick " MACSTR " skip: no rate data\n", MAC2STR(j->client_addr.u8));
                }
                else
                {
                    // only use rx_rate for indicating if transmission is going on
                    // <= 6MBits <- probably no transmission
                    // tx_rate has always some weird value so don't use ist
                    if (have_bandwidth_iwinfo && dawn_metric.bandwidth_threshold != 0 && rx_rate > dawn_metric.bandwidth_threshold) {
                        dawnlog_info("kick " MACSTR " skip: rx %f > %d\n", MAC2STR(j->client_addr.u8), rx_rate, dawn_metric.bandwidth_threshold);
                    }
                    else if (dawn_metric.max_kick_requests > 0 &&
                             client_count_get(&kick_request_set, j->bssid_addr, j->client_addr) >= (uint32_t)dawn_metric.max_kick_requests) {
                        // The client does not answer.  It is not counted as kicked, so the
                        // clients after it are evaluated.  These evaluations do not count
                        // towards the next kick: if the client answers, it has to be found
                        // min_number_to_kick times again.
                        j->kick_count = 0;
                        dawnlog_info("kick " MACSTR " skip: %d unanswered\n", MAC2STR(j->client_addr.u8), dawn_metric.max_kick_requests);
                    }
                    else
                    {
                        // target_ap / target_score / target_rssi / nr_count were
                        // selected before the streak gate above.

                        // Do not repeat a recent kick or send the client back
                        // where it just came from while that is still in progress
                        struct kick_history* recent = target_ap ? kick_history_match(j->client_addr, kicking_ap->bssid_addr, target_ap->bssid_addr) : NULL;

                        if (recent) {
                            dawnlog_info("kick " MACSTR " skip: recent kick " MACSTR "=>" MACSTR "\n",
                                MAC2STR(j->client_addr.u8), MAC2STR(recent->from_addr.u8), MAC2STR(recent->to_addr.u8));

                            remove_kicking_nr_list(kick_nr_list);
                            kick_nr_list = NULL;
                            j = j->next_entry_bc;
                            continue;
                        }

                        char from_buf[sizeof(MACSTR)], to_buf[sizeof(MACSTR)];
                        // Labels are hostnames (up to HOST_NAME_MAX) or BSSIDs,
                        // plus room for the "#xxxx" BSSID suffix below
                        char from[HOST_NAME_MAX + 8], to[HOST_NAME_MAX + 8];

                        snprintf(from, sizeof(from), "%s", ap_log_label(kicking_ap, from_buf, sizeof from_buf));
                        snprintf(to, sizeof(to), "%s", target_ap ? ap_log_label(target_ap, to_buf, sizeof to_buf) : "none");

                        // Two BSSIDs of the same AP share the hostname, so add the last octets
                        if (target_ap && strcmp(from, to) == 0) {
                            size_t len = strlen(from);
                            snprintf(from + len, sizeof(from) - len, "#%02x%02x",
                                kicking_ap->bssid_addr.u8[4], kicking_ap->bssid_addr.u8[5]);
                            len = strlen(to);
                            snprintf(to + len, sizeof(to) - len, "#%02x%02x",
                                target_ap->bssid_addr.u8[4], target_ap->bssid_addr.u8[5]);
                        }

                        const char* from_band = band_name(kicking_ap->freq);
                        const char* to_band = target_ap ? band_name(target_ap->freq) : "?";
                        int own_rssi = probe_entry_get_signal(own_probe);
                        // (rcpi) marks a value derived from a BEACON report, not a probe
                        const char* own_src = probe_entry_signal_from_rcpi(own_probe) ? "(rcpi)" : "";
                        const char* target_src = target_rssi_from_rcpi ? "(rcpi)" : "";
                        // Hex length of the target's neighbor report; 0 means the
                        // client gets no usable candidate for this AP
                        int target_nr_len = target_ap ? (int)strlen(target_ap->neighbor_report) : 0;

                        if (kick_type == 1)
                            dawnlog_always("kick " MACSTR " ssid %s band %s=>%s %s=>%s rssi %d%s=>%d%s score %d=>%d threshold %d tnr %d\n",
                                MAC2STR(j->client_addr.u8), (char*)kicking_ap->ssid,
                                from_band, to_band, from, to,
                                own_rssi, own_src, target_rssi, target_src, own_score, target_score, dawn_metric.kicking_threshold, target_nr_len);
                        else
                            dawnlog_always("kick " MACSTR " ssid %s band %s=>%s %s=>%s rssi %d%s floor %d nr %d tnr %d\n",
                                MAC2STR(j->client_addr.u8), (char*)kicking_ap->ssid,
                                from_band, to_band, from, to, own_rssi, own_src,
                                band_min_rssi(get_band(kicking_ap->freq)), nr_count, target_nr_len);

                        if (dawn_metric.bandwidth_threshold != 0) {
                            if (have_bandwidth_iwinfo)
                                dawnlog_info("  bw rx %f <= %d\n", rx_rate, dawn_metric.bandwidth_threshold);
                            else
                                dawnlog_info("  bw n/a, limit %d\n", dawn_metric.bandwidth_threshold);
                        }

                        print_client_entry(DAWNLOG_TRACE, j);

                        if (dawnlog_showing(DAWNLOG_INFO))
                        {
                            for (struct kicking_nr* n = kick_nr_list; n; n = n->next) {
                                const char* role = n->nr_ap == kicking_ap ? " cur" : (n->nr_ap == target_ap ? " tgt" : "");

                                if (kick_type == 1)
                                    dawnlog_info("nr " MACSTR " %s s=%d r=%d%s\n",
                                        MAC2STR(n->nr_ap->bssid_addr.u8), (char*)n->nr_ap->ssid, n->score, n->rssi, role);
                                else
                                    dawnlog_info("nr " MACSTR " %s%s\n",
                                        MAC2STR(n->nr_ap->bssid_addr.u8), (char*)n->nr_ap->ssid, role);
                            }
                        }

                        // here we should send a messsage to set the probe.count for all aps to the min that there is no delay between switching
                        // the hearing map is full...
                        send_set_probe(j->client_addr, kicking_ap->bssid_addr);

                        // don't deauth station? <- deauth is better!
                        // maybe we can use handovers...
                        //del_client_interface(id, client_array[j].client_addr, NO_MORE_STAS, 1, 1000);
                        bool request_sent = false;
                        bool request_failed = false;
                        struct dawn_mac kick_client_mac = j->client_addr;
                        struct dawn_mac kick_from_mac = kicking_ap->bssid_addr;
                        time_t kick_time = j->time;

                        int wnm_threshold = own_score + dawn_metric.kicking_threshold;
                        uint32_t kick_disassoc_timer = dawn_metric.wnm_disassoc_timer;
                        uint32_t kick_validity_period = dawn_metric.wnm_validity_period;

                        // Consult the failure limit before sending, not after: a
                        // client whose steering requests hostapd rejected
                        // kick_failure_limit times in a row is not asked again
                        // while that run holds. The post-send path records the
                        // attempt in the kick history at the limit; this check
                        // skips the request itself, so hostapd is not invoked on
                        // every update_client tick. Same condition as the
                        // post-send record: a target AP must exist, or there is
                        // nowhere to send the client and the history never
                        // starts.
                        uint32_t kick_failures = 0;
                        struct client_count** kick_req_slot = client_count_find(&kick_request_set, kick_from_mac, kick_client_mac);
                        if (kick_req_slot && *kick_req_slot)
                            kick_failures = (*kick_req_slot)->failures;

                        if (dawn_metric.kick_failure_limit > 0 &&
                            kick_failures >= (uint32_t)dawn_metric.kick_failure_limit &&
                            target_ap != NULL)
                        {
                            dawnlog_info("kick " MACSTR " skip: %d consecutive rejections, limit %d\n",
                                MAC2STR(kick_client_mac.u8), (int)kick_failures, (int)dawn_metric.kick_failure_limit);

                            remove_kicking_nr_list(kick_nr_list);
                            kick_nr_list = NULL;
                            j = j->next_entry_bc;
                            continue;
                        }

                        // These calls use synchronous ubus_invoke(), which
                        // dispatches incoming ubus methods nested on this thread.
                        // Those methods take the array mutexes, so release all
                        // three in documented order (A -> P -> C) first.
                        // kick_nr_list points into ap_set, which nested handlers
                        // only read (deferred work does not run nested).
                        dawn_mutex_unlock(&ap_array_mutex);
                        dawn_mutex_unlock(&probe_array_mutex);
                        dawn_mutex_unlock(&client_array_mutex);

                        int sync_kick = 0;
                        int btm_ret = -1;
                        if (kick_type == 1)
                            sync_kick = wnm_disassoc_imminent(id, kick_client_mac, kick_nr_list, wnm_threshold, kick_disassoc_timer, kick_validity_period);
                        else if (kick_type == 2)
                            btm_ret = bss_transition_request(id, kick_client_mac, kick_nr_list, kick_disassoc_timer, kick_validity_period);

                        dawn_mutex_lock(&client_array_mutex);
                        dawn_mutex_lock(&probe_array_mutex);
                        dawn_mutex_lock(&ap_array_mutex);

                        // Re-resolve the client: nested ubus dispatch may have
                        // changed the arrays while the locks were released.
                        client* kick_client = *client_find_first_bc_entry(kick_from_mac, kick_client_mac, true);
                        if (kick_client && !mac_is_equal_bb(kick_client->bssid_addr, kick_from_mac))
                            kick_client = NULL;
                        if (kick_client == NULL) {
                            dawnlog_warning("kick " MACSTR " aborted: client disappeared during ubus call\n",
                                MAC2STR(kick_client_mac.u8));
                            remove_kicking_nr_list(kick_nr_list);
                            kick_nr_list = NULL;
                            j = NULL;
                            break;
                        }
                        j = kick_client;

                        if (kick_type == 1)
                        {
                            if (!sync_kick)
                            {
                                if (kick_client)
                                    client_array_delete(kick_client, false);

                                // Re-run the client update after a kick instead of
                                // waiting a full cycle: a quarter of the normal
                                // interval lets the next steering decision (and the
                                // refreshed chan_util / station counts it needs)
                                // happen soon, without hammering the update path.
                                add_client_update_timer(timeout_config.update_client * 1000 / KICK_RETRY_DIVISOR);
                                request_sent = true;
                            }
                            else
                                request_failed = true;
                        }
                        else if (kick_type == 2)
                        {
                            // As after the 802.11v kick, which deletes the entry: a client
                            // that stays has to be found again min_number_to_kick times.
                            // Only restart the count when the request was really sent.
                            if (btm_ret == 0) {
                                if (kick_client)
                                    kick_client->kick_count = 0;
                                request_sent = true;
                            }
                            else
                                request_failed = true;
                        }

                        if (request_sent) {
                            // A request that went through ends the run of failures
                            kick_request_succeeded(kick_from_mac, kick_client_mac);

                            // Only requests that were really sent count as unanswered.  j
                            // may be deleted already, so use the saved MACs.
                            if (dawn_metric.max_kick_requests > 0 &&
                                client_count_add(&kick_request_set, kick_from_mac, kick_client_mac, kick_time) == (uint32_t)dawn_metric.max_kick_requests) {
                                if (timeout_config.remove_kick_request > 0)
                                    dawnlog_always("Client " MACSTR ": Request %d without an answer, the last one for %lld seconds unless the client answers or reconnects\n", MAC2STR(kick_client_mac.u8), dawn_metric.max_kick_requests, (long long)timeout_config.remove_kick_request);
                                else
                                    dawnlog_always("Client " MACSTR ": Request %d without an answer, the last one unless the client answers or reconnects\n", MAC2STR(kick_client_mac.u8), dawn_metric.max_kick_requests);
                            }

                            if (target_ap)
                                kick_history_record(kick_client_mac, kick_from_mac, target_ap->bssid_addr);
                            kicked_clients++;
                        }
                        else if (request_failed)
                        {
                            // hostapd rejected the request.  One that keeps being rejected
                            // must not be retried on every update_client tick: after
                            // kick_failure_limit consecutive failures, record the attempt
                            // in the kick history so the ping-pong window suppresses
                            // further identical requests.  Every further failure renews
                            // the entry, so a host that keeps rejecting is asked again
                            // only once per window until the client reconnects or a
                            // request goes through.
                            int status = (kick_type == 1) ? sync_kick : btm_ret;

                            if (status == UBUS_STATUS_NOT_FOUND)
                            {
                                // hostapd has no entry for this client: the state is
                                // stale, not rejected.  Start fresh when it returns.
                                dawnlog_info("kick " MACSTR " request: hostapd does not know the client, forgot the kick state\n",
                                    MAC2STR(kick_client_mac.u8));
                                kick_request_forget(kick_from_mac, kick_client_mac);
                            }
                            else
                            {
                                uint32_t failures = kick_request_fail(kick_from_mac, kick_client_mac);

                                if (dawn_metric.kick_failure_limit > 0 &&
                                    failures >= (uint32_t)dawn_metric.kick_failure_limit &&
                                    target_ap != NULL)
                                {
                                    kick_history_record(kick_client_mac, kick_from_mac, target_ap->bssid_addr);

                                    // One always-level line per burst, not per retry
                                    if (failures == (uint32_t)dawn_metric.kick_failure_limit)
                                        dawnlog_always("kick " MACSTR " request rejected %d times in a row, suppressed for %d s\n",
                                            MAC2STR(kick_client_mac.u8), (int)failures, (int)pingpong_window());
                                }
                                else
                                    dawnlog_info("kick " MACSTR " request rejected: %d\n", MAC2STR(kick_client_mac.u8), status);
                            }
                        }
                    }
                }
            }
        }
        else {
            dawnlog_info("keep " MACSTR " " MACSTR " best\n", MAC2STR(j->client_addr.u8), MAC2STR(kicking_ap->bssid_addr.u8));
            print_client_entry(DAWNLOG_TRACE, j);
            // set kick counter to 0 again
            j->kick_count = 0;
        }

        remove_kicking_nr_list(kick_nr_list);
        kick_nr_list = NULL;

        /* A successful 802.11v kick deletes j; do not dereference it below. */
        if (kicked_clients)
            break;

        j = j->next_entry_bc;
    }

    dawnlog_trace("kick scan done\n");

    dawn_mutex_unlock(&ap_array_mutex);
    dawn_mutex_unlock(&probe_array_mutex);
    dawn_mutex_unlock(&client_array_mutex);

    // Outside the array locks: these ubus calls can block for a second each.
    // ap_nr_list stays valid: the AP array is only changed by deferred ubus
    // work, which never runs nested inside a synchronous ubus_invoke().
    if (dawn_metric.set_hostapd_nr == 2)
        ubus_set_nr_from_clients(ap_nr_list);

    // The kick NR list is only used to publish this scan's candidates.
    remove_kicking_nr_list(ap_nr_list);
    ap_nr_list = NULL;

    if (bandwidth_batched)
        assoclist_end();

    return kicked_clients;
}

// Send the BEACON requests that build one client's hearing map: a request to
// every eligible neighbour of its serving AP.  This is the per-client
// transpose of send_beacon_requests(), used when the serving signal approaches
// the band floor.  The per-target freshness / failure-backoff gates in
// beacon_request_send() still apply; the per-client pending gate does not, so
// a rotation request left outstanding cannot starve the sweep.  Caller holds
// the client and AP locks.
static int hearing_map_request_for_client(client* c, ap* host_ap, uint32_t id, time_t now) {
    dawn_mutex_require(&client_array_mutex);
    dawn_mutex_require(&ap_array_mutex);

    int sent = 0;

    for (ap* target_ap = ap_set; target_ap != NULL; target_ap = target_ap->next_ap) {
        if (target_ap == host_ap)
            continue;

        if (strcmp((char*)host_ap->ssid, (char*)target_ap->ssid) != 0)
            continue;

        // Same neighbour restriction as the periodic rotation: a target the
        // host does not list is only used when the host NR is empty (unknown).
        if (host_ap->neighbor_report[0] && !ap_nr_contains(host_ap, &target_ap->bssid_addr))
            continue;

        // Without the target op class / channel the BEACON request cannot be built.
        if (!target_ap->op_class || !target_ap->channel)
            continue;

        int signal = client_filtered_signal(c);
        if (beacon_request_freshness_skip(c, target_ap, signal, now))
            continue;

        beacon_request_send(c, target_ap, id, true);
        sent++;
    }

    return sent;
}

// Request a fresh hearing map for a client whose serving RSSI is approaching
// its band's steering floor, so the steering decision can use the client's own
// measurements of the neighbours instead of stale data.  The gates are
// deliberately conservative: kicking enabled, a positive interval, RRM
// support, not moving, a per-client interval throttle and the same per-target
// freshness / backoff as the rotation.  Caller holds the client and AP locks.
static void maybe_request_hearing_map(client* c, ap* host_ap, uint32_t id, time_t now) {
    if (!dawn_metric.kicking)
        return;

    if (timeout_config.hearing_map_interval <= 0)
        return;

    if (!(c->rrm_enabled_capa & dawn_metric.rrm_mode_mask))
        return;

    // A moving client is not steered anyway and usually roams on its own: do
    // not spend airtime measuring for a decision that will be skipped.
    if (c->moving)
        return;

    if (c->hearing_map_time != 0 &&
        now - c->hearing_map_time < timeout_config.hearing_map_interval)
        return;

    int signal = client_filtered_signal(c);
    if (signal == 0)
        return;

    int band = get_band(host_ap->freq);
    int floor = band_min_rssi(band);

    // A zero floor means "unconfigured" in the host test harness (its
    // rssi_center stays 0); real configs always carry a negative floor.
    if (floor >= 0)
        return;

    int trigger = floor + dawn_metric.hearing_map_margin;

    // RSSI is negative and degrades towards the floor (more negative).  Request
    // once the signal is at or below the floor+margin approach line.
    if (signal > trigger)
        return;

    int sent = hearing_map_request_for_client(c, host_ap, id, now);

    // Only throttle when a request actually went out: if every target was
    // skipped (fresh / pending / backoff) the next sweep must not wait a full
    // interval.
    if (sent > 0) {
        c->hearing_map_time = now;

        dawnlog_info("Client " MACSTR ": signal %d approaching %s GHz floor %d, requesting hearing map\n",
            MAC2STR(c->client_addr.u8), signal, band_name(host_ap->freq), floor);
    }
}

// Test / explicit entry: run the signal-approach hearing-map check for one
// client on one host AP.  Takes the locks itself, like the update_iw_info()
// call site does.
void hearing_map_dynamic_request(struct dawn_mac client_mac, struct dawn_mac host_bssid, uint32_t id) {
    time_t now = time(0);

    dawn_mutex_lock(&client_array_mutex);
    dawn_mutex_lock(&ap_array_mutex);

    client* c = client_array_get_client_for_bssid(host_bssid, client_mac);
    ap* host_ap = ap_array_get_ap(host_bssid);

    if (c != NULL && host_ap != NULL)
        maybe_request_hearing_map(c, host_ap, id, now);

    dawn_mutex_unlock(&ap_array_mutex);
    dawn_mutex_unlock(&client_array_mutex);
}

// Test only: set the last signal-triggered sweep time of a client.
void hearing_map_request_test_seed(struct dawn_mac client_mac, time_t when) {
    dawn_mutex_lock(&client_array_mutex);

    client* c = client_array_get_client(client_mac);
    if (c != NULL)
        c->hearing_map_time = when;

    dawn_mutex_unlock(&client_array_mutex);
}

void update_iw_info(struct dawn_mac bssid_mac, uint32_t id) {
    dawnlog_debug_func("Entering...");

    dawn_mutex_lock(&client_array_mutex);
    dawn_mutex_lock(&probe_array_mutex);
    dawn_mutex_lock(&ap_array_mutex);

    dawn_mutex_require(&ap_array_mutex);
    ap* this_ap = ap_array_get_ap(bssid_mac);

    if (this_ap) {
        dawnlog_trace("IW info update for AP " MACSTR "\n", MAC2STR(bssid_mac.u8));

        // Go through clients for BSSID.  The assoclist of the serving
        // interface is read once for all of them.
        assoclist_begin(bssid_mac);
        for (client* j = *client_find_first_bc_entry(bssid_mac, dawn_mac_null, false);
                j != NULL && mac_is_equal_bb(j->bssid_addr, bssid_mac); j = j->next_entry_bc) {
            int rssi = INT_MIN;
            int throughput = INT_MIN;

            if (!assoclist_entry(j->client_addr, &rssi, &throughput))
                continue;

            if (dawnlog_showing(DAWNLOG_TRACE))
                dawnlog_trace("Expected throughput %f Mbit/sec\n",
                        iee80211_calculate_expected_throughput_mbit(throughput));

            // Raw RSSI first: client_filtered_signal() falls back to it when
            // sampling is disabled or there is no accepted value yet
            j->signal = rssi;
            // Use the median of the recent samples: one bad iwinfo value should
            // not skew the hearing map or the kick decisions
            rssi_history_add(j, rssi, time(0));
            int filtered = client_filtered_signal(j);
            if (probe_array_update_rssi(j->client_addr, this_ap, (uint32_t)filtered, true) == NULL) {
                dawnlog_warning("Failed to update RSSI for client " MACSTR " on " MACSTR "\n",
                                MAC2STR(j->client_addr.u8), MAC2STR(bssid_mac.u8));
            }
            else {
                dawnlog_trace("Updated rssi: %d (filtered %d)\n", rssi, filtered);
            }

            // Signal approaching the band floor: ask for a fresh hearing map now
            // so the kick decision that follows this client-list cycle (or the
            // beacon-report event) has current neighbour measurements.
            maybe_request_hearing_map(j, this_ap, id, time(0));
        }
        assoclist_end();
    } else {
        dawnlog_warning("IW info update: AP " MACSTR " not found in storage, skipping client update\n",
                MAC2STR(bssid_mac.u8));
    }

    dawnlog_trace("---------------------------\n");

    dawn_mutex_unlock(&ap_array_mutex);
    dawn_mutex_unlock(&probe_array_mutex);
    dawn_mutex_unlock(&client_array_mutex);
}

// Add one serving AP RSSI sample and update the moving state.  The median of
// three samples on each side rejects single-sample blips, and the enter / exit
// hysteresis keeps a body blocking dip from toggling the state.
static void rssi_history_add(client* c, int rssi, time_t when) {
    dawn_mutex_require(&client_array_mutex);

    if (rssi == 0)
        return; // unknown

    c->rssi_history_time = when;
    c->rssi_history[c->rssi_history_next] = rssi;
    c->rssi_history_next = (c->rssi_history_next + 1) % RSSI_HISTORY_LEN;
    if (c->rssi_history_count < RSSI_HISTORY_LEN)
        c->rssi_history_count++;

    // Accepted value: median of five once there are five samples, so a sudden
    // dip is ignored until three of them agree
    if (c->rssi_history_count >= 5) {
        c->rssi_filtered = history_median5(c->rssi_history,
            RSSI_HISTORY_LEN, c->rssi_history_next);
    }
    else if (c->rssi_filtered == 0) {
        c->rssi_filtered = rssi;
    }

    if (c->rssi_history_count < 6)
        return;

    int recent[3], older[3];
    for (int n = 0; n < 3; n++) {
        recent[n] = c->rssi_history[(c->rssi_history_next + RSSI_HISTORY_LEN - 1 - n) % RSSI_HISTORY_LEN];
        older[n]  = c->rssi_history[(c->rssi_history_next + RSSI_HISTORY_LEN - 4 - n) % RSSI_HISTORY_LEN];
    }

    int delta = median3(recent[0], recent[1], recent[2]) - median3(older[0], older[1], older[2]);
    if (delta < 0)
        delta = -delta;

    time_t now = when;

    if (!c->moving) {
        if (delta >= RSSI_MOVE_ENTER) {
            if (++c->rssi_move_hits >= RSSI_MOVE_HITS) {
                c->moving = true;
                c->moving_time = now;
                c->rssi_move_hits = 0;
                c->rssi_still_hits = 0;
            }
        }
        else {
            c->rssi_move_hits = 0;
        }
    }
    else {
        if (delta < RSSI_MOVE_EXIT) {
            if (++c->rssi_still_hits >= RSSI_STILL_HITS) {
                // Reset both so the next episode needs its full hits again
                c->moving = false;
                c->rssi_still_hits = 0;
                c->rssi_move_hits = 0;
            }
        }
        else {
            c->rssi_still_hits = 0;
            c->moving_time = now;
        }

        // A detector that stays stuck would suppress steering forever
        if (now - c->moving_time >= RSSI_MOVE_TIMEOUT)
            c->moving = false;
    }
}

// Refresh the serving AP RSSI samples of the clients of this AP.  Runs from its
// own timer (rssi_sample_interval): no kick evaluation, no probe broadcast and
// no per-sample logging, so a 1 s rate is cheap.
void update_rssi_samples(struct dawn_mac bssid_mac) {
    dawnlog_debug_func("Entering...");

    dawn_mutex_lock(&client_array_mutex);

    client* j = *client_find_first_bc_entry(bssid_mac, dawn_mac_null, false);
    if (j == NULL || !mac_is_equal_bb(j->bssid_addr, bssid_mac)) {
        dawn_mutex_unlock(&client_array_mutex);
        return;
    }

    assoclist_begin(bssid_mac);

    while (j != NULL && mac_is_equal_bb(j->bssid_addr, bssid_mac)) {
        int rssi = INT_MIN;

        if (assoclist_entry(j->client_addr, &rssi, NULL)) {
            // Raw RSSI, the fallback of client_filtered_signal()
            j->signal = rssi;
            rssi_history_add(j, rssi, time(0));
        }

        j = j->next_entry_bc;
    }

    assoclist_end();

    dawn_mutex_unlock(&client_array_mutex);
}

// Test only: add one serving AP RSSI sample, as seen at this time
void rssi_sample_test_add(struct dawn_mac client_addr, int rssi, time_t when) {
    client* c = client_array_get_client(client_addr);

    if (c != NULL)
        rssi_history_add(c, rssi, when);
}

client *client_array_get_client(const struct dawn_mac client_addr)
{
    dawnlog_debug_func("Entering...");

    dawn_mutex_require(&client_array_mutex);
    client* ret = client_set_bc;
    while (ret != NULL && !mac_is_equal_bb(client_addr, ret->client_addr))
    {
        ret = ret->next_entry_bc;
    }

    return ret;
}

static client* client_array_unlink_entry(client** ref_bc, int unlink_only)
{
    dawnlog_debug_func("Entering...");
    client* entry = *ref_bc;

    *ref_bc = entry->next_entry_bc;

    if (unlink_only)
    {
        entry->next_entry_bc = NULL;
    }
    else
    {
        dawn_free(entry);
        entry = NULL;
    }

    return entry;
}

client* client_array_delete_bc(struct dawn_mac bssid_mac, struct dawn_mac client_mac) {
    dawnlog_debug_func("Entering...");

    client* ret = NULL;
    client** client_entry = client_find_first_bc_entry(bssid_mac, client_mac, true);

    dawn_mutex_require(&client_array_mutex);
    if (*client_entry && mac_is_equal_bb(bssid_mac, (*client_entry)->bssid_addr) && mac_is_equal_bb(client_mac, (*client_entry)->client_addr))
        ret = client_array_unlink_entry(client_entry, false);

    return ret;
}

client* client_array_delete(client* entry, int unlink_only) {
    dawnlog_debug_func("Entering...");

    client* ret = NULL;
    client** ref_bc = NULL;

    if (entry == NULL)
        return NULL;

    // Bodyless for-loop: test done in control logic
    dawn_mutex_require(&client_array_mutex);
    for (ref_bc = &client_set_bc; (*ref_bc != NULL) && (*ref_bc != entry); ref_bc = &((*ref_bc)->next_entry_bc));

    // Should never fail, but better to be safe...
    if (*ref_bc == entry)
        ret = client_array_unlink_entry(ref_bc, unlink_only);

    return ret;
}

int probe_array_delete(struct dawn_mac client_mac, struct dawn_mac bssid_mac) {
    int found_in_array = false;
    dawn_mutex_require(&probe_array_mutex);

    int cmp = 0;
    struct probe_entry_s** skip_ref = NULL;
    struct probe_entry_s** node_ref = probe_find_pos(client_mac, bssid_mac, 1, &cmp, &skip_ref);

    if (*node_ref && cmp == 0) {
        struct probe_entry_s* victim = *node_ref;

        *node_ref = victim->next_probe;
        probe_set.node_count--;

        if (*skip_ref == victim)
        {
            *skip_ref = victim->next_probe_skip;
            probe_set.skip_count--;
        }

        dawn_free(victim);
        victim = NULL;
        found_in_array = true;
    }

    return found_in_array;
}

int probe_array_set_all_probe_count(struct dawn_mac client_addr, uint32_t probe_count) {

    int updated = 0;

    dawnlog_debug_func("Entering...");

    dawn_mutex_lock(&probe_array_mutex);
    dawn_mutex_require(&probe_array_mutex);
    for (probe_entry *i = probe_array_find_first_entry(client_addr, dawn_mac_null, false);
            i != NULL && mac_is_equal_bb(client_addr, i->client_addr); 
            i = i->next_probe) {
        dawnlog_debug("Setting probecount for given mac!\n");
        i->counter = probe_count;
        updated++;
    }
    dawn_mutex_unlock(&probe_array_mutex);

    return updated;
}

probe_entry* probe_array_update_rssi(struct dawn_mac client_addr, ap* connected_ap, uint32_t rssi, int send_network)
{
    dawnlog_debug_func("Entering...");

    if (!connected_ap) {
        dawnlog_error("probe_array_update_rssi called with NULL connected_ap for client " MACSTR "\n",
                      MAC2STR(client_addr.u8));
        return NULL;
    }

    dawn_mutex_require(&probe_array_mutex);
    probe_entry* probe_req_new = dawn_calloc(1, sizeof(probe_entry));
    probe_entry* probe_req_updated = NULL;

    if (probe_req_new) {
        // Fields we will update
        probe_req_new->client_addr = client_addr;
        probe_req_new->bssid_addr = connected_ap->bssid_addr;
        probe_req_new->signal = rssi;
        probe_req_new->freq = connected_ap->freq;

        // Other fields in case entry is new
        probe_req_new->ht_capabilities = false;
        probe_req_new->vht_capabilities = false;
        probe_req_new->rcpi = -1;
        probe_req_new->rsni = -1;

        probe_req_updated = insert_to_probe_array(probe_req_new, false, false, time(0));
        if (probe_req_new != probe_req_updated)
        {
            dawnlog_info("RSSI PROBE used to update client / BSSID = " MACSTR " / " MACSTR " \n", MAC2STR(probe_req_updated->client_addr.u8), MAC2STR(probe_req_updated->bssid_addr.u8));

            dawn_free(probe_req_new);
            probe_req_new = NULL;
        }
        else
        {
            dawnlog_info("RSSI PROBE is new for client / BSSID = " MACSTR " / " MACSTR " \n", MAC2STR(probe_req_updated->client_addr.u8), MAC2STR(probe_req_updated->bssid_addr.u8));
        }

        if (send_network)
            ubus_send_probe_via_network(probe_req_updated, false);
    }

    return probe_req_updated;
}

probe_entry *probe_array_get_entry(struct dawn_mac client_mac, struct dawn_mac bssid_mac) {
    dawnlog_debug_func("Entering...");

    dawn_mutex_require(&probe_array_mutex);
    probe_entry* ret = probe_array_find_first_entry(client_mac, bssid_mac, true);

    return ret;
}

void print_probe_array() {
    if (dawnlog_showing(DAWNLOG_DEBUG))
    {
        dawnlog_debug("------------------\n");
        // dawnlog_debug("Probe Entry Last: %d\n", probe_entry_last);
        dawn_mutex_require(&probe_array_mutex);
        for (probe_entry* i = probe_set.first_probe; i != NULL; i = i->next_probe) {
            print_probe_entry(DAWNLOG_DEBUG, i);
        }
        dawnlog_debug("------------------\n");
    }
}

probe_entry* insert_to_probe_array(probe_entry* entry, int inc_probe_count, int is_beacon, time_t expiry) {
    dawnlog_debug_func("Entering...");

    dawn_mutex_require(&probe_array_mutex);

    int cmp = 0;
    struct probe_entry_s** skip_ref = NULL;
    struct probe_entry_s** node_ref = probe_find_pos(entry->client_addr, entry->bssid_addr, 1, &cmp, &skip_ref);

    if (*node_ref && cmp == 0) {
        dawnlog_debug("Updating...\n");

        if (entry->freq)
            (*node_ref)->freq = entry->freq;

        if (!is_beacon)
        {
            if (inc_probe_count)
                (*node_ref)->counter++;

            (*node_ref)->rssi_timestamp = expiry;

            // BEACON reports don't have these fields, so only update them from PROBE
            (*node_ref)->signal = entry->signal;
            probe_entry_add_signal(*node_ref, entry->signal);

            // Some "synthetic" PROBE entries have FALSE for these which would overwrite genuine values
            if (entry->ht_capabilities)
                (*node_ref)->ht_capabilities = entry->ht_capabilities;

            if (entry->vht_capabilities)
                (*node_ref)->vht_capabilities = entry->vht_capabilities;
        }
        else
        {
            // BEACON-sourced entry: a report proves the client is present, so it
            // meets the probe count check at once (same as the BEACON report path
            // in ubus.c), like a client that has sent min_probe_count PROBEs.
            (*node_ref)->counter = dawn_metric.min_probe_count;

            (*node_ref)->rcpi_timestamp = expiry;

            // PROBE reports don't have these fields, so only update them from BEACOM
            if (entry->rcpi != -1)
                (*node_ref)->rcpi = entry->rcpi;

            if (entry->rsni != -1)
                (*node_ref)->rsni = entry->rsni;
        }

        entry = *node_ref;
    }
    else
    {
        dawnlog_debug("Adding...\n");

        if (is_beacon)
            // BEACON callers already set counter to min_probe_count
            entry->counter = dawn_metric.min_probe_count;
        else if (inc_probe_count)
            entry->counter = 1;
        else
            entry->counter = 0;

        entry->rssi_timestamp = expiry;
        entry->rcpi_timestamp = expiry;

        // Entries are created from malloc'd memory with only some fields set,
        // so start the RSSI history from a known state
        entry->signal_history_count = 0;
        entry->signal_history_next = 0;
        entry->signal_filtered = 0;
        probe_entry_add_signal(entry, entry->signal);

        entry->next_probe = *node_ref;
        *node_ref = entry;

        probe_set.node_count++;

        if (probe_set.node_count > (probe_set.skip_count * probe_set.skip_ratio))
        {
            probe_set.skip_count++;

            entry->next_probe_skip = *skip_ref;
            *skip_ref = entry;
        }
        else
        {
            entry->next_probe_skip = NULL;
        }
    }

    return entry;  // return pointer to what we used, which may not be what was passed in
}

static __inline__ ap* ap_array_unlink_entry(ap** i)
{
    ap* entry = *i;
    *i = entry->next_ap;
    ap_entry_last--;

    return entry;
}

static ap* ap_array_update_entry(ap* entry) {
    dawnlog_debug_func("Entering...");

    ap* old_entry = NULL;
    dawn_mutex_require(&ap_array_mutex);
    ap** i = &ap_set;
    while (*i != NULL && mac_compare_bb(entry->bssid_addr, (*i)->bssid_addr) != 0) {
        i = &((*i)->next_ap);
    }

    // Check that the SSID has not changed
    if (*i && strcmp((char*)(*i)->ssid, (char*)entry->ssid) == 0)
    {
        // Swap entries if same SSID...
        old_entry = *i;
        entry->next_ap = old_entry->next_ap;
        old_entry->next_ap = NULL;
        *i = entry;
    }
    else
    {
        // ... otherwise find new position
        if (*i)
            old_entry = ap_array_unlink_entry(i);

        ap_array_insert(entry);
    }

    return old_entry;
}

#if 0 // Delete pending if no longer required
int ap_get_collision_count(int col_domain) {

    int ret_sta_count = 0;

    dawnlog_debug_func("Entering...");;

    pthread_mutex_lock(&ap_array_mutex);

    for (ap* i = ap_set; i != NULL; i = i->next_ap) {
        if (i->collision_domain == col_domain)
            ret_sta_count += i->station_count;
    }
    pthread_mutex_unlock(&ap_array_mutex);

    return ret_sta_count;
}
#endif

ap *insert_to_ap_array(ap* entry, time_t expiry) {
    dawnlog_debug_func("Entering...");

    // AP entries are replaced wholesale on every client-table update, so any
    // cached score may refer to a freed or changed AP entry.
    dawn_score_version_bump();

    entry->time = expiry;

    dawn_mutex_lock(&ap_array_mutex);

    dawn_mutex_require(&ap_array_mutex);
    ap* old_entry = ap_array_update_entry(entry);
    if (old_entry)
        dawn_free(old_entry);

    print_ap_array();

    dawn_mutex_unlock(&ap_array_mutex);

    return entry;
}


// AP entries are sorted by SSID and BSSID to simplify display of network tree
 void ap_array_insert(ap* entry) {
    dawnlog_debug_func("Entering...");;

    dawn_mutex_require(&ap_array_mutex);
    ap** insert_pos = &ap_set;

    while (*insert_pos != NULL)
    {
        int this_cmp = strcmp((char*)entry->ssid, (char*)(*insert_pos)->ssid);

        if (this_cmp == 0)
        {
            this_cmp = mac_compare_bb(entry->bssid_addr, (*insert_pos)->bssid_addr);
        }

        if (this_cmp <= 0)
            break;

        insert_pos = &((*insert_pos)->next_ap);
    }

    entry->next_ap = *insert_pos;
    *insert_pos = entry;
    ap_entry_last++;
}

ap* ap_array_get_ap(struct dawn_mac bssid_mac) {

    dawnlog_debug_func("Entering...");;

    dawn_mutex_require(&ap_array_mutex);
    ap* ret = ap_set;

    while (ret && mac_compare_bb(bssid_mac, ret->bssid_addr) != 0) {
        ret = ret->next_ap;
    }

    return ret;
}

// The neighbor report is a hex string of elements (BSSID, BSSID info, op
// class, channel, PHY type, operational subelements); the element ID and
// length bytes are not stored, and the subelements vary in length, so the
// BSSID is searched for at every offset rather than at a fixed element
// stride.  Comparison is case-insensitive.  An empty report means the
// neighbours are unknown and the caller should fall back to the full AP set.
bool ap_nr_contains(const ap* ap_entry, const struct dawn_mac* bssid) {
    if (ap_entry == NULL || ap_entry->neighbor_report[0] == '\0')
        return false;

    char hex[13]; // 12 hex chars plus the NUL sprintf() writes
    for (int i = 0; i < 6; i++)
        sprintf(hex + 2 * i, "%02x", bssid->u8[i]);

    const char* nr = ap_entry->neighbor_report;
    size_t len = strlen(nr);

    for (size_t off = 0; off + 12 <= len; off++) {
        bool match = true;
        for (int i = 0; i < 12 && match; i++) {
            char c = nr[off + i];
            if (c >= 'A' && c <= 'F')
                c = c - 'A' + 'a';
            if (c != hex[i])
                match = false;
        }
        if (match)
            return true;
    }

    return false;
}

int ap_array_delete(ap* entry) {
    int not_found = 1;

    dawnlog_debug_func("Entering...");;

    dawn_mutex_require(&ap_array_mutex);
    ap** i = &ap_set;
    while (*i != NULL) {
        if (*i == entry) {
            dawn_free(ap_array_unlink_entry(i));
            not_found = 0;
            break;
        }

        i = &((*i)->next_ap);
    }

    return not_found;
}

void remove_old_client_entries(time_t current_time, long long int threshold) {
    dawnlog_debug_func("Entering...");

    dawn_mutex_require(&client_array_mutex);
    client **i = &client_set_bc;
    while (*i  != NULL) {
        if ((*i)->time < current_time - threshold) {
            client_array_unlink_entry(i, false);
        }
        else {
            i = &((*i)->next_entry_bc);
        }
    }
}

// A client list of an AP is complete: drop the clients of that AP which the
// list did not refresh.  list_time is the time just before the list was applied.
void remove_stale_client_entries(struct dawn_mac bssid_mac, time_t list_time) {
    dawnlog_debug_func("Entering...");

    dawn_mutex_require(&client_array_mutex);
    client **i = &client_set_bc;
    while (*i != NULL) {
        if (mac_is_equal_bb((*i)->bssid_addr, bssid_mac) && (*i)->time < list_time) {
            dawnlog_info("Client " MACSTR ": no longer in the client list of " MACSTR "\n",
                MAC2STR((*i)->client_addr.u8), MAC2STR(bssid_mac.u8));
            kick_request_forget((*i)->bssid_addr, (*i)->client_addr);
            client_array_unlink_entry(i, false);
        }
        else {
            i = &((*i)->next_entry_bc);
        }
    }
}

// A client (re)associated to keep_bssid_mac: remove its stale entries on other
// BSSIDs so the old AP does not keep steering a client that has roamed away.
// Returns how many entries were removed.  deleted_bssids receives their BSSIDs
// (up to max_deleted) so the caller can clear local hostapd state for them.
int client_array_delete_other_bssids(struct dawn_mac client_mac, struct dawn_mac keep_bssid_mac,
                                     struct dawn_mac *deleted_bssids, int max_deleted) {
    dawnlog_debug_func("Entering...");
    dawn_mutex_require(&client_array_mutex);

    int n = 0;
    client **i = &client_set_bc;
    while (*i != NULL) {
        if (mac_is_equal_bb((*i)->client_addr, client_mac) && !mac_is_equal_bb((*i)->bssid_addr, keep_bssid_mac)) {
            if (deleted_bssids && n < max_deleted)
                deleted_bssids[n] = (*i)->bssid_addr;
            n++;
            dawnlog_info("Client " MACSTR ": roamed to " MACSTR ", removing stale entry on " MACSTR "\n",
                MAC2STR(client_mac.u8), MAC2STR(keep_bssid_mac.u8), MAC2STR((*i)->bssid_addr.u8));
            kick_request_forget((*i)->bssid_addr, client_mac);
            client_array_unlink_entry(i, false);
        }
        else {
            i = &((*i)->next_entry_bc);
        }
    }

    return n;
}


void remove_old_probe_entries(time_t current_time, long long int threshold) {
    dawnlog_debug_func("Entering...");

    dawn_mutex_require(&probe_array_mutex);
    probe_entry** i = &(probe_set.first_probe);
    probe_entry** s = &(probe_set.first_probe_skip);

    dawn_mutex_lock(&client_array_mutex);

    while (*i != NULL ) {
        int rssi_expired = 0;
        int rcpi_expired = 0;

        // Entries of still-associated clients are kept even when stale: deleting
        // them would lose the client's signal history and kick state, and legacy
        // clients may be slow to send another PROBE / BEACON.
        if (((*i)->rssi_timestamp < current_time - threshold) && !client_array_get_client_for_bssid((*i)->bssid_addr, (*i)->client_addr))
        {
            // Drop the median history as well: the accepted value must not
            // outlive the samples it was derived from
            (*i)->signal = 0;
            (*i)->signal_filtered = 0;
            (*i)->signal_history_count = 0;
            (*i)->signal_history_next = 0;
            rssi_expired = 1;
        }

        if (((*i)->rcpi_timestamp < current_time - threshold))
        {
            rcpi_expired = 1;
        }

        if (rssi_expired && rcpi_expired) {
            probe_entry* victim = *i;

            *i = victim->next_probe;
            probe_set.node_count--;

            if (*s == victim)
            {
                *s = victim->next_probe_skip;
                probe_set.skip_count--;
            }

            dawn_free(victim);
            victim = NULL;
        }
        else {
            if ((*i)->next_probe_skip != NULL)
            {
                s = &((*i)->next_probe_skip);
            }

            i = &((*i)->next_probe);
        }
    }

    dawn_mutex_unlock(&client_array_mutex);
}

void remove_old_ap_entries(time_t current_time, long long int threshold) {
    dawn_mutex_require(&ap_array_mutex);
    ap **i = &ap_set;
    while (*i != NULL) {
        if (((*i)->time) < (current_time - threshold)) {
            dawn_free(ap_array_unlink_entry(i));
        }
        else {
            i = &((*i)->next_ap);
        }
    }
}

client* client_array_update_entry(client* entry, time_t expiry) {
    dawnlog_debug_func("Entering...");
    dawn_mutex_require(&client_array_mutex);

    client* old_entry = NULL;
    client** entry_pos = client_find_first_bc_entry(entry->bssid_addr, entry->client_addr, true);

    entry->time = expiry;

	    if (*entry_pos != NULL &&
	            mac_compare_bb(entry->bssid_addr, (*entry_pos)->bssid_addr) == 0 && 
	            mac_compare_bb(entry->client_addr, (*entry_pos)->client_addr) == 0)
    {
        dawnlog_debug_func("Replacing entry...");
        // Swap entries if same BSSID + MAC...
        old_entry = *entry_pos;
        // Keep the pending kick state: kick_count drives min_number_to_kick and
        // is reset on success or failure, not on entry replacement.
        entry->kick_count = old_entry->kick_count;
        // Keep the BEACON request state of the client while it stays on this AP
        entry->signal = old_entry->signal;
        entry->beacon_time = old_entry->beacon_time;
        entry->beacon_failures = old_entry->beacon_failures;
        entry->beacon_pending = old_entry->beacon_pending;
        entry->hearing_map_time = old_entry->hearing_map_time;
        // Keep the movement detection state as well
        memcpy(entry->rssi_history, old_entry->rssi_history, sizeof(entry->rssi_history));
        entry->rssi_history_count = old_entry->rssi_history_count;
        entry->rssi_history_next = old_entry->rssi_history_next;
        entry->rssi_move_hits = old_entry->rssi_move_hits;
        entry->rssi_still_hits = old_entry->rssi_still_hits;
        entry->moving = old_entry->moving;
        entry->moving_time = old_entry->moving_time;
        entry->rssi_history_time = old_entry->rssi_history_time;
        entry->rssi_filtered = old_entry->rssi_filtered;

        entry->next_entry_bc = old_entry->next_entry_bc;
        old_entry->next_entry_bc = NULL;
        *entry_pos = entry;
    }
    else
    {
        dawnlog_debug_func("Adding entry...");
        // ... or add if new
        entry->kick_count = 0;

        entry->next_entry_bc = *entry_pos;
        *entry_pos = entry;
    }

    return old_entry;
}

client *insert_client_to_array(client *entry, time_t expiry) {
    dawnlog_debug_func("Entering...");
    dawn_mutex_require(&client_array_mutex);

    client * ret = NULL;

    client **client_tmp = client_find_first_bc_entry(entry->bssid_addr, entry->client_addr, true);

    if (*client_tmp == NULL || !mac_is_equal_bb(entry->bssid_addr, (*client_tmp)->bssid_addr) || !mac_is_equal_bb(entry->client_addr, (*client_tmp)->client_addr)) {
        entry->kick_count = 0;
        entry->time = expiry;

        entry->next_entry_bc = *client_tmp;
        *client_tmp = entry;

        ret = entry;
    }
    else {
        (*client_tmp)->time = expiry;
    }

    return ret;
}

void insert_macs_from_file() {
    FILE *fp;
    char *line = NULL;
    size_t len = 0;
    ssize_t read;

    dawnlog_debug_func("Entering...");

    fp = fopen(DAWN_MAC_LIST_FILE, "r");
    if (fp == NULL)
    {
        // The MAC list is optional: it is only created on the first ubus
        // add_mac call, so a missing file just means no persisted MACs yet.
        dawnlog_warning("Could not open MAC list file %s - starting without it\n", DAWN_MAC_LIST_FILE);
        return;
    }

    dawn_regmem(fp);

    read = getline(&line, &len, fp);
#ifdef DAWN_MEMORY_AUDITING
    if (line)
        dawn_regmem(line);
#endif

    while (read != -1) {

        dawnlog_debug("Retrieved line of length %zu :\n", read);
        dawnlog_debug("%s", line);

        insert_to_maclist(str2mac(line));

#ifdef DAWN_MEMORY_AUDITING
        char* old_line = line;
#endif
        read = getline(&line, &len, fp);
#ifdef DAWN_MEMORY_AUDITING
        if (old_line != line)
        {
            dawn_unregmem(old_line);
            dawn_regmem(line);
        }
#endif
    }

    if (dawnlog_showing(DAWNLOG_DEBUG))
    {
        dawnlog_debug("Printing MAC list:\n");
        for (struct mac_entry_s* i = mac_set; i != NULL; i = i->next_mac) {
            dawnlog_debug(MACSTR "\n", MAC2STR(i->mac.u8));
        }
    }

    dawn_unregmem(fp);
    fclose(fp);
    if (line)
    {
        // Unregister before freeing: the audit list is keyed by pointer
        // value, and a concurrent allocation could reuse the block.
        dawn_unregmem(line);
        free(line);
    }

    //exit(EXIT_SUCCESS);
}


// The list only shrinks on restart: entries are never removed while running,
// so a MAC stays excluded until the daemon restarts and the file is reloaded.
struct mac_entry_s *insert_to_maclist(struct dawn_mac mac) {
    dawnlog_debug_func("Entering...");

    struct mac_entry_s* new_mac = NULL;

    if (mac_set_last >= MAX_MAC_LIST_LEN)
    {
        dawnlog_warning("MAC list full (%d entries), ignoring " MACSTR "\n",
            mac_set_last, MAC2STR(mac.u8));
        return NULL;
    }

    if (mac_find_entry(mac) == NULL)
    {
        new_mac = dawn_malloc(sizeof(struct mac_entry_s));
        if (new_mac == NULL)
        {
            dawnlog_error("malloc of MAC struct failed!\n");
        }
        else
        {
            new_mac->mac = mac;

            new_mac->next_mac = mac_set;
            mac_set = new_mac;
            mac_set_last++;
        }
    }

    return new_mac;
}

// Single point of access for the persisted MAC list: insert and append in one
// step, so the file and mac_set cannot drift apart.  Returns the new entry,
// or NULL when the MAC was already present or the list is full.
struct mac_entry_s *insert_mac_and_persist(struct dawn_mac mac) {
    struct mac_entry_s* entry = insert_to_maclist(mac);

    if (entry != NULL) {
        FILE* f = fopen(DAWN_MAC_LIST_FILE, "a");
        if (f == NULL)
            dawnlog_error("Error opening mac file!\n");
        else {
            fprintf(f, MACSTR "\n", MAC2STR(mac.u8));
            fclose(f);
        }
    }

    return entry;
}

void print_probe_entry(int level, probe_entry *entry) {
    dawn_mutex_require(&probe_array_mutex);
    if (dawnlog_showing(level))
    {
        dawnlog(level,
            "bssid_addr: " MACSTR ", client_addr: " MACSTR ", signal : % d, freq : "
            "%d, counter: %d, vht: %d, min_rate: %d, max_rate: %d\n",
            MAC2STR(entry->bssid_addr.u8), MAC2STR(entry->client_addr.u8),
            entry->signal, entry->freq, entry->counter, entry->vht_capabilities,
            entry->min_supp_datarate, entry->max_supp_datarate);
    }
}

void print_client_req_entry(int level, client_req_entry *entry) {
    if (dawnlog_showing(DAWNLOG_INFO))
    {
        dawnlog_info(
            "bssid_addr: " MACSTR ", client_addr: " MACSTR ", signal : % d, freq : %d\n",
            MAC2STR(entry->bssid_addr.u8), MAC2STR(entry->client_addr.u8), entry->signal, entry->freq);
    }
}

void print_client_entry(int level, client *entry) {
    dawn_mutex_require(&client_array_mutex);
    if (dawnlog_showing(level))
    {
        dawnlog(level, "bssid_addr: " MACSTR ", client_addr: " MACSTR ", freq: %d, ht_supported: %d, vht_supported: %d, ht: %d, vht: %d, kick: %d\n",
            MAC2STR(entry->bssid_addr.u8), MAC2STR(entry->client_addr.u8), entry->freq, entry->ht_supported, entry->vht_supported, entry->ht, entry->vht,
            entry->kick_count);
    }
}

void print_client_array() {
    if (dawnlog_showing(DAWNLOG_DEBUG))
    {
        dawnlog_debug("--------Clients------\n");
        //dawnlog_debug("Client Entry Last: %d\n", client_entry_last);
        dawn_mutex_require(&client_array_mutex);
        for (client* i = client_set_bc; i != NULL; i = i->next_entry_bc) {
            print_client_entry(DAWNLOG_DEBUG, i);
        }
        dawnlog_debug("------------------\n");
    }
}

static void print_ap_entry(int level, ap *entry) {
    dawn_mutex_require(&ap_array_mutex);
    if (dawnlog_showing(level))
    {
        dawnlog(level,"ssid: %s, bssid_addr: " MACSTR ", freq: %d, ht: %d, vht: %d, chan_utilz: %d, neighbor_report: %s\n",
            entry->ssid, MAC2STR(entry->bssid_addr.u8), entry->freq, entry->ht_support, entry->vht_support, entry->channel_utilization,
            entry->neighbor_report
            );
    }
}

void print_ap_array() {
    if (dawnlog_showing(DAWNLOG_TRACE))
    {
        dawnlog_trace("--------APs------\n");
        dawn_mutex_require(&ap_array_mutex);
        for (ap* i = ap_set; i != NULL; i = i->next_ap) {
            print_ap_entry(DAWNLOG_TRACE, i);
        }
        dawnlog_debug("------------------\n");
    }
}

void destroy_mutex() {

    // free resources
    dawnlog_info("Freeing mutex resources\n");
    pthread_mutex_destroy(&probe_array_mutex);
    pthread_mutex_destroy(&client_array_mutex);
    pthread_mutex_destroy(&ap_array_mutex);

    return;
}

int init_mutex() {

    if (pthread_mutex_init(&probe_array_mutex, NULL) != 0) {
        dawnlog_error("probe_array_mutex init failed!\n");
        return 1;
    }

    if (pthread_mutex_init(&client_array_mutex, NULL) != 0) {
        dawnlog_error("client_array_mutex init failed!\n");
        pthread_mutex_destroy(&probe_array_mutex);
        return 1;
    }

    if (pthread_mutex_init(&ap_array_mutex, NULL) != 0) {
        dawnlog_error("ap_array_mutex init failed!\n");
        pthread_mutex_destroy(&client_array_mutex);
        pthread_mutex_destroy(&probe_array_mutex);
        return 1;
    }

    return 0;
}
