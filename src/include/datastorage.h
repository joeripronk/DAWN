#ifndef __DAWN_DATASTORAGE_H
#define __DAWN_DATASTORAGE_H

#include <pthread.h>
#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include <limits.h>

#include "ieee80211_utils.h"
#include "mac_utils.h"
#include "utils.h"

/* Mac */

// ---------------- Defines -------------------

// ---------------- Global variables ----------------
extern struct mac_entry_s *mac_set;

struct mac_entry_s {
    struct mac_entry_s* next_mac;
    struct dawn_mac mac;
};

// ---------------- Functions ----------
void insert_macs_from_file();

struct mac_entry_s* insert_to_maclist(struct dawn_mac mac);
struct mac_entry_s* insert_mac_and_persist(struct dawn_mac mac);

struct mac_entry_s* mac_find_entry(struct dawn_mac mac);

int get_band(int freq);

/* Center frequency in MHz for a beacon-report operating class and primary channel.
 * Returns 0 when the pair cannot be mapped. */
int freq_from_op_class(int op_class, int channel);

// ---------------- Global variables ----------------
/*** Metrics and configuration data ***/

#ifndef DAWN_CONFIG_VERSION
#define DAWN_CONFIG_VERSION "3"
#endif

// Band definitions
// Keep them sorted by frequency, in ascending order
enum dawn_bands {
    DAWN_BAND_80211G,
    DAWN_BAND_80211A,
    /* 6 GHz (Wi-Fi 6E/7). The name matches the 802_11g / 802_11a UCI sections.
     * It is not every 802.11ax radio: 802.11ax on 2.4 and 5 GHz stays in the
     * bands above. */
    DAWN_BAND_80211AX,
    __DAWN_BAND_MAX
};

// config section name
extern const char *band_config_name[__DAWN_BAND_MAX];

// Upper band edge (MHz) for each band; see max_band_freq[] in datastorage.c.
extern const int max_band_freq[__DAWN_BAND_MAX];

// ---------------- Structs ----------------
struct probe_metric_s {
    // Global Configuration
    int min_probe_count;
    int bandwidth_threshold; // kick_clients()
    int use_station_count; // better_ap_available()
    int max_station_diff; // compare_station_count() <- better_ap_available()
    int eval_probe_req;
    int eval_auth_req;
    int eval_assoc_req;
    int deny_auth_reason;
    int deny_assoc_reason;
    int min_number_to_kick; // kick_clients()
    int max_kick_requests; // kick_clients()
    int max_beacon_refusals; // send_beacon_requests()
    int kick_failure_limit; // kick_clients(): consecutive failed steering requests tolerated before the ping-pong window suppresses retries, 0 = no failure suppression
    int kick_cooldown; // kick_clients(): seconds after an association during which a client is not steered
    int pingpong_window; // kick_clients(): seconds in which a repeated or reverse kick is suppressed, 0 = disabled
    int rssi_sample_interval; // update_rssi_samples(): seconds between serving AP RSSI samples, 0 = off
    int beacon_report_rssi_delta; // send_beacon_requests(): RSSI change that makes a new BEACON request worth sending
    int hearing_map_margin; // maybe_request_hearing_map(): dB above the band floor at which a fresh hearing map is requested
    int chan_util_avg_period;
    int set_hostapd_nr;
    int disassoc_nr_length; // No 802.11 standard for the count; 6 by default to suit iOS
    int kicking;
    int kicking_threshold;
    int kick_on_hearing_map; // kick_clients(): act on a freshly received hearing map: 0 = off, 1 = extra evaluation, 2 = allow immediate kick past the streak
    int duration; // send_beacon_requests(): 802.11k BEACON measurement window (TU); some clients refuse 0
    int wnm_disassoc_timer; // bss_transition_request()/wnm_disassoc_imminent(): 802.11v BSS-TM disassociation timer (TU), u16 on the wire
    int wnm_validity_period; // bss_transition_request()/wnm_disassoc_imminent(): 802.11v BSS-TM validity interval (TU), u8 on the wire
    int rrm_mode_mask;
    int rrm_mode_order[__RRM_BEACON_RQST_MODE_MAX];

    // Per-band Configuration
    int initial_score[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int ap_weight[__DAWN_BAND_MAX]; // eval_probe_metric()
    int ht_support[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int vht_support[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int no_ht_support[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int no_vht_support[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int rssi[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int low_rssi[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int chan_util[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int max_chan_util[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int rssi_val[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int low_rssi_val[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int chan_util_val[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int max_chan_util_val[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int rssi_weight[__DAWN_BAND_MAX]; // eval_probe_metric()()
    int rssi_center[__DAWN_BAND_MAX]; // eval_probe_metric()
    int kick_min_rssi[__DAWN_BAND_MAX]; // kick_clients(): below this RSSI the client is always steered, 0 = use rssi_center
    struct mac_entry_s* neighbors[__DAWN_BAND_MAX]; // ap_get_nr()
};

struct time_config_s {
    time_t update_client; // Query locally connected clients
    time_t remove_client; // Delete aged client records
    time_t remove_probe; // Delete aged PROBE / BEACON records
    time_t remove_ap; // Delete aged AP records
    time_t update_hostapd; // Refresh wifi radio / SSID data from hostapd
    time_t update_tcp_con; // Refresh network connections
    time_t update_chan_util; // Refresh per radio / SSID channel util info
    time_t update_beacon_reports; // Request BEACON from capable clients
    time_t beacon_report_refresh; // Longest time between BEACON requests while the client RSSI is stable; 0 = always request
    time_t hearing_map_interval; // Minimum seconds between signal-triggered full hearing-map sweeps for one client; 0 = off
    time_t con_timeout; // Check for connection timeouts.
    time_t remove_kick_request; // Forget the BSS transition requests a client left unanswered
    time_t remove_beacon_refusal; // Forget the BEACON requests a client refused
    time_t iface_state_check; // Poll each managed interface's carrier and signal up/error to peers
};

struct local_config_s {
    int loglevel; // Select the level of messgae in syslog
};

// Values exclude the NUL; the arrays below are +1 and zero-initialised, and
// the strncpy() calls copy at most this many bytes, so the NUL always fits.
#define MAX_IP_LENGTH 46
#define MAX_KEY_LENGTH 65

struct network_config_s {
    char broadcast_ip[MAX_IP_LENGTH + 1];
    int broadcast_port;
    char server_ip[MAX_IP_LENGTH + 1];
    char tcp_ip[MAX_IP_LENGTH + 1];
    int tcp_port;
    int tcp_local; // restrict TCP sync to the local network
    int network_option; // 0:Broadcast; 1:Multicast; 2:TCP+UMDNS; 3:TCP
    char shared_key[MAX_KEY_LENGTH + 1];
    char iv[MAX_KEY_LENGTH + 1];
    int use_symm_enc;
    int enc_mode; // 0: legacy AES-128-ECB; 1: AES-128-GCM (authenticated)
    int collision_domain;
    int bandwidth;
};

extern struct network_config_s network_config;
extern struct time_config_s timeout_config;
extern struct local_config_s local_config;
extern struct probe_metric_s dawn_metric;

// Bumped whenever a score input that is not on the probe entry changes
// (metric config, network config, AP array contents).  eval_probe_metric()
// caches its result per probe entry and drops it when this changes.
extern uint32_t dawn_score_version;
void dawn_score_version_bump(void);

/*** Core DAWN data structures for tracking network devices and status ***/

// Notes:
//    Some fields are populated from hostapd/ubus messages and kept for
//    telemetry, logging, or test-harness use, but not consulted by steering.

/* Probe, Auth, Assoc */

#define SSID_MAX_LEN 32

// ---------------- Structs ----------------
#define PROBE_SIGNAL_HISTORY_LEN 5 // recent RSSI samples kept per probe entry
#if PROBE_SIGNAL_HISTORY_LEN < 5
#error "PROBE_SIGNAL_HISTORY_LEN must be at least 5 for the median filter"
#endif

typedef struct probe_entry_s {
// List admin fields
    struct probe_entry_s* next_probe;
    struct probe_entry_s* next_probe_skip;
    time_t rssi_timestamp; // remove_old...entries
    time_t rcpi_timestamp; // remove_old...entries

// Connection accept / reject decision fields
    int counter; // Probe count; set at insertion only, never reset — entry deletion is the reset

// Client status reporting fields
    struct dawn_mac client_addr;
    struct dawn_mac bssid_addr;
    uint32_t signal; // eval_probe_metric()
    uint32_t freq; // eval_probe_metric()
    uint8_t ht_capabilities; // eval_probe_metric()
    uint8_t vht_capabilities; // eval_probe_metric()
    uint32_t rcpi;
    uint32_t rsni;
    // Recent PROBE / iwinfo RSSI samples, see probe_entry_get_signal()
    int signal_history[PROBE_SIGNAL_HISTORY_LEN];
    uint8_t signal_history_count;
    uint8_t signal_history_next;
    int signal_filtered; // accepted RSSI, see probe_entry_get_signal()

// eval_probe_metric() score cache: valid only while all four fields below
// still match the inputs the score was computed from.  dawn_score_version
// bumps on any metric, network-config or AP-array change.
    int score_cache;
    struct ap_s* score_cache_ap;
    int score_cache_signal;
    uint32_t score_cache_version;
    bool score_cache_valid;

    struct dawn_mac target_addr; // Stored from probe messages and echoed to peers
    uint8_t max_supp_datarate; // Reported in probe diagnostics; not used in steering decisions
    uint8_t min_supp_datarate; // Reported in probe diagnostics; not used in steering decisions
    int deny_counter; // Test-harness/diagnostic field; not used in steering decisions
} probe_entry;

//struct probe_entry_s {
//    struct dawn_mac client_addr;
//    struct dawn_mac bssid_addr;
//    struct probe_entry_s* entry;
//};

typedef struct client_req_entry_s {
    struct dawn_mac bssid_addr;
    struct dawn_mac client_addr;
    struct dawn_mac target_addr; // Optional; present in auth/assoc messages when hostapd sends it
    uint32_t signal; // Reported signal from auth/assoc request
    uint32_t freq; // Reported frequency from auth/assoc request
    time_t time;
    int counter;
} client_req_entry;

typedef struct hostapd_notify_entry_s {
    struct dawn_mac bssid_addr;
    struct dawn_mac client_addr;
    // Only present in a BSS transition response, 0 / false otherwise
    int dialog_token;
    int status_code;
    int bss_termination_delay;
    bool has_target_bssid;
    struct dawn_mac target_bssid;
} hostapd_notify_entry;

// ---------------- Defines ----------------
// Sized for the neighbor reports dawn currently builds; 802.11 NR elements can be larger.
#define NEIGHBOR_REPORT_LEN 200
/* Neighbor report string elements
 * [Elemen ID|1][LENGTH|1][BSSID|6][BSSID INFORMATION|4][Operating Class|1][Channel Number|1][PHY Type|1][Operational Subelements]
 * first two bytes are not stored
 */
#define NR_BSSID         0
#define NR_BSSID_INFO   12
#define NR_OP_CLASS     20
#define NR_CHANNEL      22
#define NR_PHY          24

// ---------------- Global variables ----------------
struct probe_head_s {
    int node_count;
    int skip_count;
    int skip_ratio;

    struct probe_entry_s* first_probe;
    struct probe_entry_s* first_probe_skip;
};

extern struct probe_head_s probe_set;
extern pthread_mutex_t probe_array_mutex;

/* AP, Client */

#define SIGNATURE_LEN 1024
#define MAX_INTERFACE_NAME 64

// Movement detection from the serving AP RSSI samples, see update_rssi_samples()
#define RSSI_HISTORY_LEN 8
#if RSSI_HISTORY_LEN < 5
#error "RSSI_HISTORY_LEN must be at least 5 for the median filter"
#endif
#define RSSI_MOVE_ENTER 8    // dB change of the filtered trend that suggests movement
#define RSSI_MOVE_EXIT 4     // dB change below which the client counts as still again
#define RSSI_MOVE_HITS 2     // consecutive trend changes above RSSI_MOVE_ENTER to start
#define RSSI_STILL_HITS 6    // consecutive trend changes below RSSI_MOVE_EXIT to stop
#define RSSI_MOVE_TIMEOUT 120 // seconds without movement before a client is considered still

// ---------------- Structs ----------------
typedef struct client_s {
    struct client_s* next_entry_bc;
    struct dawn_mac bssid_addr;
    struct dawn_mac client_addr;
    char signature[SIGNATURE_LEN]; // Reported by ubus telemetry; not used in steering decisions
    uint8_t ht_supported; // Reported by hostapd/ubus; not used in steering decisions
    uint8_t vht_supported; // Reported by hostapd/ubus; not used in steering decisions
    uint32_t freq; // ap_get_nr()
    uint8_t auth; // Reported client capability/state; not used in steering decisions
    uint8_t assoc; // Reported client capability/state; not used in steering decisions
    uint8_t authorized; // Reported client capability/state; not used in steering decisions
    uint8_t preauth; // Reported client capability/state; not used in steering decisions
    uint8_t wds; // Reported client capability/state; not used in steering decisions
    uint8_t wmm;  // Reported client capability/state; not used in steering decisions
    uint8_t ht; // Reported client capability/state; not used in steering decisions
    uint8_t vht; // Reported client capability/state; not used in steering decisions
    uint8_t wps; // Reported client capability/state; not used in steering decisions
    uint8_t mfp; // Reported client capability/state; not used in steering decisions
    time_t time; // remove_old...entries
    uint32_t aid; // Reported by hostapd/ubus; not used in steering decisions
    uint32_t kick_count; // kick_clients()
    uint8_t rrm_enabled_capa; //the first byte is enough
    int signal; // Serving AP RSSI from the last iwinfo update, 0 = unknown
    time_t beacon_time; // Time of the last failed BEACON request while beacon_failures > 0
    int beacon_failures; // Consecutive failed BEACON requests, 0 = none
    time_t beacon_pending; // Time the outstanding rrm_beacon_req was sent, 0 = none
    time_t hearing_map_time; // Last signal-triggered full hearing-map sweep for this client, 0 = none
    // Movement detection from the serving AP RSSI samples, carried over updates
    int rssi_history[RSSI_HISTORY_LEN];
    uint8_t rssi_history_count;
    uint8_t rssi_history_next;
    uint8_t rssi_move_hits;
    uint8_t rssi_still_hits;
    bool moving;
    time_t moving_time;
    time_t rssi_history_time; // time of the newest sample
    int rssi_filtered; // accepted RSSI, see client_filtered_signal()
} client;

// (1) Set in parse_to_clients()
// (2) Set by list insert operations
typedef struct ap_s {
    struct ap_s* next_ap; // (2)
    struct dawn_mac bssid_addr; // (1)
    uint32_t freq; // ap_get_nr() // (1)
    uint8_t ht_support; // eval_probe_metric() // (1)
    uint8_t vht_support; // eval_probe_metric() // (1)
    uint32_t channel_utilization; // eval_probe_metric() // (1)
    time_t time; // remove_old...entries // (2)
    uint32_t station_count; // compare_station_count() <- better_ap_available() // (1)
    uint8_t ssid[SSID_MAX_LEN + 1]; // compare_sid() < -better_ap_available() // (1)
    char neighbor_report[NEIGHBOR_REPORT_LEN + 1]; // (1)  // This is the self-NR of the AP
    uint32_t op_class; // ubus_send_beacon_report() // (1)
    uint32_t channel; // ubus_send_beacon_report() // (1)
    uint32_t ap_weight; // eval_probe_metric() // (1)
    char iface[MAX_INTERFACE_NAME]; // (1)
    char hostname[HOST_NAME_MAX]; // (1)
} ap;

// ---------------- Defines ----------------
#define TIME_THRESHOLD_AP 30

#define TIME_THRESHOLD_CLIENT 30
#define TIME_THRESHOLD_CLIENT_UPDATE 10
#define TIME_THRESHOLD_CLIENT_KICK 60

// ---------------- Global variables ----------------
extern struct ap_s* ap_set;
extern int ap_entry_last;
extern pthread_mutex_t ap_array_mutex;

extern struct client_s *client_set_bc;
extern pthread_mutex_t client_array_mutex;

/*
 * Lock order: client_array_mutex -> probe_array_mutex -> ap_array_mutex
 * (C -> P -> A), e.g. kick_clients() and the PROBE / AUTH / ASSOC handlers.
 * Older code takes them in another order, this list is not exhaustive:
 * update_beacon_reports() and get_network() A -> C,
 * build_hearing_map_sort_client() P -> A -> C,
 * remove_probe_array_cb() / remove_old_probe_entries() P -> C.
 * That is only deadlock free because all array mutations and every holder of
 * more than one of these mutexes run in the uloop main thread: received UDP
 * messages are queued to that thread, and the UDP receiver thread touches no
 * array mutexes at all.  New code should use C -> P -> A, and release all
 * three before any synchronous ubus_invoke() (see kick_clients()).
 */

// ---------------- Functions ----------------
probe_entry *insert_to_probe_array(probe_entry *entry, int inc_probe_count, int is_beacon, time_t expiry);

int probe_array_delete(struct dawn_mac client_addr, struct dawn_mac bssid_addr);

probe_entry* probe_array_find_first_entry(struct dawn_mac client_mac, struct dawn_mac bssid_mac, int do_bssid);

probe_entry *probe_array_get_entry(struct dawn_mac client_addr, struct dawn_mac bssid_addr);

void remove_old_probe_entries(time_t current_time, long long int threshold);

void print_probe_array();

void print_probe_entry(int level, probe_entry *entry);

int eval_probe_metric(struct probe_entry_s * probe_entry, ap *ap_entry);

void print_client_req_entry(int level, client_req_entry *entry);

// ---------------- Functions ----------------

probe_entry* probe_array_update_rssi(struct dawn_mac client_addr, ap* this_ap, uint32_t rssi, int send_network);

void remove_old_client_entries(time_t current_time, long long int threshold);

void remove_stale_client_entries(struct dawn_mac bssid_mac, time_t list_time);

int client_array_delete_other_bssids(struct dawn_mac client_mac, struct dawn_mac keep_bssid_mac,
                                     struct dawn_mac *deleted_bssids, int max_deleted);

client* client_array_update_entry(client* entry, time_t expiry);

client *insert_client_to_array(client *entry, time_t expiry);

int kick_clients(struct dawn_mac bssid, uint32_t id);

void kick_cooldown_start(struct dawn_mac client_addr);

void update_rssi_samples(struct dawn_mac bssid_mac);

void update_iw_info(struct dawn_mac bssid, uint32_t id);

// Record that a BEACON report (one hearing-map fragment) just arrived for a
// client on its serving AP.  kick_clients() may act on the fresh map at once
// when kick_on_hearing_map allows it.
void hearing_map_event_note(struct dawn_mac serving_bssid, struct dawn_mac client_mac, time_t when);

// BSS transition requests a client left unanswered: forget them on an answer,
// and when the client leaves or (re)associates
void kick_request_forget(struct dawn_mac bssid_mac, struct dawn_mac client_mac);

// ... and when the last of them is older than the threshold, unless that is 0
void remove_old_kick_requests(time_t current_time, long long int threshold);

// A client refused a BEACON request, or is incapable of the measurement:
// count it.  Once it has refused max_beacon_refusals of them in a row it gets
// no more...
void beacon_refusal_add(struct dawn_mac bssid_mac, struct dawn_mac client_mac, time_t refusal_time);

// ... until it sends a report which is no refusal, deauthenticates or
// (re)associates ...
void beacon_refusal_forget(struct dawn_mac bssid_mac, struct dawn_mac client_mac);

// ... or its last refusal is older than the threshold, unless that is 0
void remove_old_beacon_refusals(time_t current_time, long long int threshold);

client** client_find_first_bc_entry(struct dawn_mac bssid_mac, struct dawn_mac client_mac, int do_client);

client *client_array_get_client(const struct dawn_mac client_addr);

client *client_array_delete_bc(struct dawn_mac bssid_mac, struct dawn_mac client_mac);

client *client_array_delete(client *entry, int unlink_only);

void print_client_array();

void print_client_entry(int level, client *entry);

ap *insert_to_ap_array(ap *entry, time_t expiry);

void remove_old_ap_entries(time_t current_time, long long int threshold);

void print_ap_array();

ap *ap_array_get_ap(struct dawn_mac bssid_mac);
bool ap_nr_contains(const ap* ap_entry, const struct dawn_mac* bssid);

int probe_array_set_all_probe_count(struct dawn_mac client_addr, uint32_t probe_count);

//int ap_get_collision_count(int col_domain);
void send_beacon_requests(ap* h, ap* a, int id);

/* Utils */
struct kicking_nr {
    ap *nr_ap;
    int score;
    int rssi; // 0 = unknown
    bool rssi_from_rcpi; // rssi came from a BEACON report RCPI, not a probe
    struct kicking_nr *next;
};

// ---------------- Functions -------------------
int better_ap_available(ap *kicking_ap, probe_entry *own_probe, int own_score, bool can_6ghz, struct kicking_nr** neighbor_report);

// All users of datastorage should call init_ / destroy_mutex at initialisation and termination respectively
int init_mutex();
void destroy_mutex();

// Returns and clears a SIGHUP audit request.  The signal handler only sets a
// flag, the uloop thread calls this to run dawn_memory_audit().
int dawn_take_audit_request(void);
#endif
