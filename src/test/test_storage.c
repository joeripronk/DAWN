#include <inttypes.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "dawn_iwinfo.h"
#include "memory_utils.h"

#include "datastorage.h"
#include "mac_utils.h"
#include "msghandler.h"
#include "ubus.h"
#include "test_storage.h"

/*** Test Stub Functions - Called by SUT ***/

// It is an accident of Uni* / C history that the below is not stubbed in libc...
// By default the SUT sees the mutex as already held (EBUSY); a script can flip
// it with the "trylock" command to exercise the uncontended path.
static int trylock_busy = 1;
int pthread_mutex_trylock(pthread_mutex_t* m)
{
    return trylock_busy ? EBUSY : 0;  // Tell SUT that it was locked, so no errors, warnings, etc
}

void ubus_set_nr_from_clients(struct kicking_nr* ap_list) {
    printf("ubus_set_nr_from_clients() was called...\n");
}


// Calls of the stubs below, checked and reset by expect_btm / expect_beacon_requests
static int btm_requests = 0;
static int btm_ignore = 0; // clients stay on their AP after a BSS transition request
static int btm_failures = 0; // the next btm_failures requests fail like a ubus error
static int btm_answer = 0; // ... but answer it
static char btm_first[13] = ""; // BSSID of the first AP proposed by the last BSS transition request
// Copy of the last better_ap_available NR list: the ap entries may be deleted later
#define MAX_LAST_NR 16
static struct { struct dawn_mac bssid; int score; } last_nr[MAX_LAST_NR];
static int last_nr_count = 0; // entries in the list
static int last_nr_kept = 0; // entries copied to last_nr, at most MAX_LAST_NR
static int beacon_requests = 0;
static int beacon_failures = 0; // the next beacon_failures requests fail
static int beacon_defer_done = 0; // kick_clients holds the locks: defer the completion

int ubus_send_beacon_request(client *c, ap *a, int d, int id, beacon_request_done_cb done)
{
    printf("ubus_send_beacon_request() was called...\n");
    beacon_requests++;

    int status = 0;
    if (beacon_failures > 0)
    {
        beacon_failures--;
        status = -1;
    }

    // The real request completes later, from uloop.  Report it inline so that
    // the state handling in datastorage.c is still exercised - unless the
    // caller holds the client array (kick_clients), where the real callback is
    // deferred and a nested lock would deadlock.
    if (done && !beacon_defer_done)
        done(c->bssid_addr, c->client_addr, status);

    return 0;
}

int send_set_probe(struct dawn_mac client_addr, struct dawn_mac bssid)
{
    printf("send_set_probe() was called...\n");
    return 0;
}

int bss_transition_request(uint32_t id, const struct dawn_mac client_addr, struct kicking_nr* neighbor_list, uint32_t disassoc_timer, uint32_t validity_period)
{
    int ret = 0;

    printf("bss_transition_request() was called...\n");
    btm_requests++;

    if (btm_failures > 0) {
        btm_failures--;
        return -1; // like a ubus error: the request was not sent
    }

    if (neighbor_list)
        snprintf(btm_first, sizeof(btm_first), "%02x%02x%02x%02x%02x%02x",
            neighbor_list->nr_ap->bssid_addr.u8[0], neighbor_list->nr_ap->bssid_addr.u8[1],
            neighbor_list->nr_ap->bssid_addr.u8[2], neighbor_list->nr_ap->bssid_addr.u8[3],
            neighbor_list->nr_ap->bssid_addr.u8[4], neighbor_list->nr_ap->bssid_addr.u8[5]);
    else
        btm_first[0] = '\0';

    if (btm_answer) {
        client* answered = client_array_get_client(client_addr);
        if (!answered) {
            printf("bss_transition_request: no client " MACSTR " to answer - FAIL\n", MAC2STR(client_addr.u8));
            exit(EXIT_FAILURE);
        }
        kick_request_forget(answered->bssid_addr, client_addr);
    }

    if (neighbor_list != NULL && !btm_ignore)
    {
        // Fake a client being disassociated and then rejoining on the recommended neighbor
        client* mc = client_array_get_client(client_addr);
        if (!mc) {
            printf("bss_transition_request: no client " MACSTR " to transition - FAIL\n", MAC2STR(client_addr.u8));
            exit(EXIT_FAILURE);
        }
        mc = client_array_delete(mc, true);
        // Originally, there was only one AP, not a list of them; that AP is at the tail of the list
        // Use it to keep the results the same as before
        while (neighbor_list && neighbor_list->next)
            neighbor_list = neighbor_list->next;
        mc->bssid_addr = neighbor_list->nr_ap->bssid_addr;
        insert_client_to_array(mc, 0);
        printf("BSS TRANSITION TO " MACSTR "\n", MAC2STR(mc->bssid_addr.u8));

        // Tell caller not to change the arrays any further
        ret = 1;
    }

    return ret;
}


int wnm_disassoc_imminent(uint32_t id, const struct dawn_mac client_addr, struct kicking_nr* neighbor_list, int threshold, uint32_t disassoc_timer, uint32_t validity_period)
{
    printf("wnm_disassoc_imminent() was called...\n");
    btm_requests++;

    if (btm_failures > 0) {
        btm_failures--;
        return -1; // like a ubus error: the request was not sent
    }

    if (btm_answer) {
        client* answered = client_array_get_client(client_addr);
        if (!answered) {
            printf("wnm_disassoc_imminent: no client " MACSTR " to answer - FAIL\n", MAC2STR(client_addr.u8));
            exit(EXIT_FAILURE);
        }
        kick_request_forget(answered->bssid_addr, client_addr);
    }

    if (neighbor_list != NULL && !btm_ignore)
    {
        // Fake a client being disassociated and then rejoining on the recommended
        // neighbor.  Move a copy: like the real caller, the SUT deletes the
        // original entry after a successful request (return 0).
        client* mc = client_array_get_client(client_addr);
        if (!mc) {
            printf("wnm_disassoc_imminent: no client " MACSTR " to transition - FAIL\n", MAC2STR(client_addr.u8));
            exit(EXIT_FAILURE);
        }
        client* moved = dawn_calloc(1, sizeof(*moved));

        if (moved) {
            *moved = *mc;
            moved->next_entry_bc = NULL;

            // Originally, there was only one AP, not a list of them; that AP is at the tail of the list
            // Use it to keep the results the same as before
            while (neighbor_list && neighbor_list->next)
                neighbor_list = neighbor_list->next;
            moved->bssid_addr = neighbor_list->nr_ap->bssid_addr;
            insert_client_to_array(moved, 0);
        }

        printf("BSS TRANSITION TO " MACSTR "\n", MAC2STR(neighbor_list->nr_ap->bssid_addr.u8));
    }

    return 0;
}

void add_client_update_timer(time_t time)
{
    printf("add_client_update_timer() was called...\n");
}

void del_client_interface(uint32_t id, const struct dawn_mac client_addr, uint32_t reason, uint8_t deauth, uint32_t ban_time)
{
    printf("del_client_interface() was called...\n");
}

int ubus_send_probe_via_network(struct probe_entry_s *probe_entry, bool is_beacon)
{
    printf("send_probe_via_network() was called...\n");
    return 0;
}

void assoclist_begin(struct dawn_mac bssid_addr)
{
    printf("assoclist_begin() was called...\n");
}

int assoclist_entry(struct dawn_mac client_addr, int *signal, int *thr)
{
    printf("assoclist_entry() was called...\n");
    return 0;
}

int assoclist_rates(struct dawn_mac client_addr, float *rx_rate, float *tx_rate)
{
    printf("assoclist_rates() was called...\n");
    return 0;
}

void assoclist_end(void)
{
    printf("assoclist_end() was called...\n");
}

int send_add_mac(struct dawn_mac client_addr)
{
    printf("send_add_mac() was called...\n");
    return 0;
}

/*** Local Function Prototypes and Related Constants ***/
static int array_auto_helper(int action, int i0, int i1);

#define HELPER_ACTION_ADD 0x1000
#define HELPER_ACTION_DEL 0x2000
#define HELPER_ACTION_STRESS 0x4000
#define HELPER_ACTION_MASK 0x7000

#define HELPER_AP 0x0001
#define HELPER_CLIENT 0x0002
#define HELPER_AUTH_ENTRY 0x0004
#define HELPER_PROBE_ARRAY 0x0008

/*** Local globals ***/
static double base_time;
static double last_time;
static bool first_time = true;

static time_t faketime = 1000;
static bool faketime_auto = true; // true = increment every command; false = scripted updates

/*** Test harness code */
static void time_moves_on()
{
    // Sometimes move fake time on a second - about 1 in 5 chance
    if (((rand() & 0xFF) > 200))
    {
        faketime += 1;
    }

    return;
}

static void set_random_mac(uint8_t *mac)
{
int16_t r1 = rand();
int16_t r2 = rand();
int16_t r3 = rand();

    mac[0] = r1;
    mac[1] = r1 >> 4;
    mac[2] = r2;
    mac[3] = r2 >> 4;
    mac[4] = r3;
    mac[5] = r3 >> 4;

    return;
}

static int array_auto_helper(int action, int i0, int i1)
{
    int m = i0;
    int step = (i0 > i1) ? -1 : 1;
    int ret = 0;

    srand(time(0)); // For faketime incrementing

    int cont = 1;
    while (cont) {
        struct dawn_mac this_mac;

        uint64_t mac_src = m;
    memcpy(&this_mac.u8, &mac_src, ETH_ALEN < sizeof (uint64_t) ? ETH_ALEN : sizeof (uint64_t));
        switch (action & ~HELPER_ACTION_MASK)
        {
        case HELPER_AP:
            ; // Empty statement to allow label before declaration
            if ((action & HELPER_ACTION_MASK) == HELPER_ACTION_ADD)
            {
                ap* ap0 = dawn_calloc(1, sizeof(struct ap_s));
                if (!ap0) {
                    printf("HELPER error: out of memory\n");
                    ret = -1;
                    break;
                }
                ap0->bssid_addr = this_mac;

                insert_to_ap_array(ap0, 0);
            }
            else if ((action & HELPER_ACTION_MASK) == HELPER_ACTION_STRESS) {
                ap* ap0 = dawn_calloc(1, sizeof(struct ap_s));
                if (!ap0) {
                    printf("HELPER error: out of memory\n");
                    ret = -1;
                    break;
                }
                set_random_mac(ap0->bssid_addr.u8);

                insert_to_ap_array(ap0, faketime);
                remove_old_ap_entries(faketime, 10);
                time_moves_on();
            }
            else if ((action & HELPER_ACTION_MASK) == HELPER_ACTION_DEL)
                ap_array_delete(ap_array_get_ap(this_mac));
            break;
        case HELPER_CLIENT:
            ; // Empty statement to allow label before declaration
            if ((action & HELPER_ACTION_MASK) == HELPER_ACTION_ADD)
            {
                client* client0 = dawn_calloc(1, sizeof(struct client_s));
                if (!client0) {
                    printf("HELPER error: out of memory\n");
                    ret = -1;
                    break;
                }
                client0->bssid_addr = this_mac;
                client0->client_addr = this_mac;

                if (insert_client_to_array(client0, 0) == NULL)
                    dawn_free(client0);
            }
            else if ((action & HELPER_ACTION_MASK) == HELPER_ACTION_STRESS) {
                client* client0 = dawn_calloc(1, sizeof(struct client_s));
                if (!client0) {
                    printf("HELPER error: out of memory\n");
                    ret = -1;
                    break;
                }
                set_random_mac(client0->client_addr.u8);
                set_random_mac(client0->bssid_addr.u8);

                if (insert_client_to_array(client0, faketime) == NULL)
                    dawn_free(client0);
                remove_old_client_entries(faketime, 10);
                time_moves_on();
            }
            else if ((action & HELPER_ACTION_MASK) == HELPER_ACTION_DEL)
            {
                client* client0 = client_array_get_client(this_mac);

                if (client0 != NULL && mac_is_equal_bb(this_mac, client0->client_addr))
                    client_array_delete(client0, false);
            }
            break;
        case HELPER_PROBE_ARRAY:
            ; // Empty statement to allow label before declaration
            probe_entry* probe0 = NULL;

            if ((action & HELPER_ACTION_MASK) == HELPER_ACTION_ADD) {
                probe0 = dawn_calloc(1, sizeof(probe_entry));
                if (!probe0) {
                    printf("HELPER error: out of memory\n");
                    ret = -1;
                    break;
                }
                probe0->client_addr = this_mac;
                probe0->bssid_addr = this_mac;

                /* Stress/helper path: count the probe and treat it as a beacon-timed entry. */
                if (insert_to_probe_array(probe0, true, true, 0) != probe0)
                    dawn_free(probe0);
            }
            else if ((action & HELPER_ACTION_MASK) == HELPER_ACTION_STRESS) {
                probe0 = dawn_calloc(1, sizeof(probe_entry));
                if (!probe0) {
                    printf("HELPER error: out of memory\n");
                    ret = -1;
                    break;
                }
                set_random_mac(probe0->client_addr.u8);
                set_random_mac(probe0->bssid_addr.u8);

                if (insert_to_probe_array(probe0, true, true, faketime) != probe0)
                    dawn_free(probe0);
                remove_old_probe_entries(faketime, 10);
                time_moves_on();
            }
            else if ((action & HELPER_ACTION_MASK) == HELPER_ACTION_DEL) {
                probe_array_delete(this_mac, this_mac);
            }
            break;
        default:
            printf("HELPER error - which entity?\n");
            ret = -1;
        }

        if (m == i1)
            cont = 0;
        else
            m += step;
    }

    return ret;
}

static int load_u8(uint8_t* v, char* s);
static int load_u8(uint8_t* v, char* s)
{
    int ret = 0;
    sscanf(s, "%" SCNu8, v);
    return ret;
}

static int load_u32(uint32_t* v, char* s);
static int load_u32(uint32_t* v, char* s)
{
    int ret = 0;
    sscanf(s, "%" SCNu32, v);
    return ret;
}

static int load_int(int* v, char* s);
static int load_int(int* v, char* s)
{
    int ret = 0;
    sscanf(s, "%" "d", v);
    return ret;
}

static int load_int_band(int* v, char* s);
static int load_int_band(int* v, char* s)
{
  int ret = 0;
  int n = 0;
  char* tok = s;

  /* One value applies to every band. A comma-separated list sets bands in order. */
  while (n < __DAWN_BAND_MAX && tok && *tok) {
    sscanf(tok, "%d", &v[n]);
    n++;
    tok = strchr(tok, ',');
    if (tok)
      tok++;
  }

  if (n == 1) {
    for (int b = 1; b < __DAWN_BAND_MAX; b++)
      v[b] = v[0];
  }

  return ret;
}

static int load_string(size_t l, char* v, char* s);
static int load_string(size_t l, char* v, char* s)
{
    int ret = 0;
    strncpy(v, s, l);
    return ret;
}

static int load_ssid(uint8_t* v, char* s);
static int load_ssid(uint8_t* v, char* s)
{
    int ret = 0;
    strncpy((char*)v, s, SSID_MAX_LEN);
    return ret;
}

static int load_time(time_t* v, char* s);
static int load_time(time_t* v, char* s)
{
    int ret = 0;
    int64_t parsed = 0;
    sscanf(s, "%" SCNi64, &parsed);
    *v = (time_t)parsed;
    return ret;
}

static int consume_actions(int argc, char* argv[], int harness_verbosity);

static int consume_actions(int argc, char* argv[], int harness_verbosity)
{
    int ret = 0;
    int args_required = 0; // Suppress compiler warming by assigning initial value

    int curr_arg = 0;

    while (curr_arg < argc && ret == 0)
    {
        if ((strcmp(*argv, "time") == 0) || (strcmp(*argv, "elapsed") == 0) || (strcmp(*argv, "elapsed_msg") == 0)) // "time" is deprecated to avoid confusion with "faketime" commands
        {
            if (strcmp(*argv, "elapsed_msg") == 0)
            {
                args_required = 2;
            }
            else
            {
                args_required = 1;
            }

            if (curr_arg + args_required <= argc)
            {
                struct timespec spec;
                double curr_time;

                clock_gettime(CLOCK_REALTIME, &spec);
                curr_time = spec.tv_sec * 1000.0 + spec.tv_nsec / 1000000.0;

                // First call sets base time for script
                // Later calls report elapsed time since base, and from previous call
                if (first_time)
                {
                    first_time = false;
                    base_time = curr_time;
                    last_time = curr_time;
                }

                if (strcmp(*argv, "elapsed_msg") == 0)
                {
                    printf("Elapsed time (%s): base=%fms, last=%fms\n", *(argv + 1), curr_time - base_time, curr_time - last_time);
                }
                else
                {
                    printf("Elapsed time: base=%fms, last=%fms\n", curr_time - base_time, curr_time - last_time);
                }

                last_time = curr_time;
            }
        }
        else if (strcmp(*argv, "memleak") == 0)
        {
            args_required = 1;

            char* leaky = dawn_malloc(10);
            strcpy(leaky, "TRACKED"); // Force use of memory to avoid unused error

            leaky = malloc(10);
            strcpy(leaky, "UNTRACKED"); // Force use of memory to avoid unused error
        }
        else if (strcmp(*argv, "segv") == 0)
        {
            args_required = 1;

            char *badpointer = 0;
            *badpointer = 0;
        }
        else if (strcmp(*argv, "memaudit") == 0)
        {
            args_required = 1;

            dawn_memory_audit();
        }
        else if (strcmp(*argv, "faketime") == 0)
        {
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                if (strcmp(*(argv + 1), "auto") == 0)
                {
                    faketime_auto = true;
                }
                else if (strcmp(*(argv + 1), "show") == 0)
                {
                    printf("FAKETIME is currently: %" PRId64 "\n", (int64_t)faketime);
                }
                else
                {
                    args_required = 3;
                    if (curr_arg + args_required <= argc)
                    {
                        if (strcmp(*(argv + 1), "set") == 0)
                        {
                            faketime_auto = false;
                            faketime = atol(argv[2]);
                        }
                        else if (strcmp(*(argv + 1), "add") == 0)
                        {
                            faketime_auto = false;
                            faketime += atol(argv[2]);
                        }
                        else
                        {
                            printf("FAKETIME \"%s\": Unknown or mangled - stopping!\n", *(argv + 1));
                            ret = -1;
                        }
                    }
                }
            }
        }
        else if (strcmp(*argv, "trylock") == 0)
        {
            // trylock <0|1>: control whether the pthread_mutex_trylock stub
            // reports the mutex as held (1, default) or free (0).
            args_required = 2;
            if (curr_arg + args_required <= argc)
                trylock_busy = atoi(argv[1]) ? 1 : 0;
        }
        else if (strcmp(*argv, "seed") == 0)
        {
            // seed <n>: make the harness RNG deterministic for reproducible runs.
            args_required = 2;
            if (curr_arg + args_required <= argc)
                srand((unsigned int)atol(argv[1]));
        }
        else if (strcmp(*argv, "ap_show") == 0)
        {
            args_required = 1;

            print_ap_array();
        }
        else if (strcmp(*argv, "probe_show") == 0)
        {
            args_required = 1;

            if (dawnlog_showing(DAWNLOG_INFO))
                print_probe_array();
        }
        else if (strcmp(*argv, "client_show") == 0)
        {
            args_required = 1;

            print_client_array();
        }
        else if (strcmp(*argv, "ap_add_auto") == 0)
        {
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                ret = array_auto_helper(HELPER_AP | HELPER_ACTION_ADD, atoi(*(argv + 1)), atoi(*(argv + 2)));
            }
        }
        else if (strcmp(*argv, "ap_del_auto") == 0)
        {
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                ret = array_auto_helper(HELPER_AP | HELPER_ACTION_DEL, atoi(*(argv + 1)), atoi(*(argv + 2)));
            }
        }
        else if (strcmp(*argv, "ap_stress") == 0)
        {
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                ret = array_auto_helper(HELPER_AP | HELPER_ACTION_STRESS, 1, atoi(*(argv + 1)));
            }
        }
        else if (strcmp(*argv, "probe_add_auto") == 0)
        {
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                ret = array_auto_helper(HELPER_PROBE_ARRAY | HELPER_ACTION_ADD, atoi(*(argv + 1)), atoi(*(argv + 2)));
            }
        }
        else if (strcmp(*argv, "probe_del_auto") == 0)
        {
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                ret = array_auto_helper(HELPER_PROBE_ARRAY | HELPER_ACTION_DEL, atoi(*(argv + 1)), atoi(*(argv + 2)));
            }
        }
        else if (strcmp(*argv, "probe_stress") == 0)
        {
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                ret = array_auto_helper(HELPER_PROBE_ARRAY | HELPER_ACTION_STRESS, 1, atoi(*(argv + 1)));
            }
        }
        else if (strcmp(*argv, "client_add_auto") == 0)
        {
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                ret = array_auto_helper(HELPER_CLIENT | HELPER_ACTION_ADD, atoi(*(argv + 1)), atoi(*(argv + 2)));
            }
        }
        else if (strcmp(*argv, "client_del_auto") == 0)
        {
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                ret = array_auto_helper(HELPER_CLIENT | HELPER_ACTION_DEL, atoi(*(argv + 1)), atoi(*(argv + 2)));
            }
        }
        else if (strcmp(*argv, "client_stress") == 0)
        {
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                ret = array_auto_helper(HELPER_CLIENT | HELPER_ACTION_STRESS, 1, atoi(*(argv + 1)));
            }
        }
        else if (strcmp(*argv, "remove_old_ap_entries") == 0)
        {
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                remove_old_ap_entries(faketime, atol(argv[1]));
            }
        }
        else if (strcmp(*argv, "remove_old_client_entries") == 0)
        {
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                remove_old_client_entries(faketime, atol(argv[1]));
            }
        }
        else if (strcmp(*argv, "remove_stale_clients") == 0)
        {
            // remove_stale_clients <bssid> <list time>: as after a client list of the AP
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac bssid_mac;

                hwaddr_aton(argv[1], bssid_mac.u8);

                dawn_mutex_lock(&client_array_mutex);
                remove_stale_client_entries(bssid_mac, atol(argv[2]));
                dawn_mutex_unlock(&client_array_mutex);
            }
        }
        else if (strcmp(*argv, "remove_old_probe_entries") == 0)
        {
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                remove_old_probe_entries(faketime, atol(argv[1]));
            }
        }
        else if (strcmp(*argv, "dawn") == 0) // Load metrics that configure DAWN
        {
            args_required = 1;
            while (ret == 0 && curr_arg + args_required < argc)
            {
                char* fn = *(argv + args_required);

                if (!strcmp(fn, "default"))
                {
                    dawn_metric.ap_weight[0] = 0; // Sum component
                    dawn_metric.ap_weight[1] = 0; // Sum component
                    dawn_metric.ht_support[0] = 10; // Sum component
                    dawn_metric.ht_support[1] = 10; // Sum component
                    dawn_metric.vht_support[0] = 100; // Sum component
                    dawn_metric.vht_support[1] = 100; // Sum component
                    dawn_metric.no_ht_support[0] = 0; // Sum component
                    dawn_metric.no_ht_support[1] = 0; // Sum component
                    dawn_metric.no_vht_support[0] = 0; // Sum component
                    dawn_metric.no_vht_support[1] = 0; // Sum component
                    dawn_metric.rssi[0] = 10; // Sum component
                    dawn_metric.rssi[1] = 10; // Sum component
                    dawn_metric.low_rssi[0] = -500; // Sum component
                    dawn_metric.low_rssi[1] = -500; // Sum component
                    dawn_metric.initial_score[0] = 0; // Sum component
                    dawn_metric.initial_score[1] = 100; // Sum component
                    dawn_metric.initial_score[2] = 110; // 6 GHz base score
                    dawn_metric.chan_util[0] = 0; // Sum component
                    dawn_metric.chan_util[1] = 0; // Sum component
                    dawn_metric.max_chan_util[0] = -500; // Sum component
                    dawn_metric.max_chan_util[1] = -500; // Sum component
                    dawn_metric.rssi_val[0] = -60;
                    dawn_metric.rssi_val[1] = -60;
                    dawn_metric.low_rssi_val[0] = -80;
                    dawn_metric.low_rssi_val[1] = -80;
                    dawn_metric.chan_util_val[0] = 140;
                    dawn_metric.chan_util_val[1] = 140;
                    dawn_metric.max_chan_util_val[0] = 170;
                    dawn_metric.max_chan_util_val[1] = 170;
                    dawn_metric.ap_weight[2] = dawn_metric.ap_weight[1];
                    dawn_metric.ht_support[2] = dawn_metric.ht_support[1];
                    dawn_metric.vht_support[2] = dawn_metric.vht_support[1];
                    dawn_metric.no_ht_support[2] = dawn_metric.no_ht_support[1];
                    dawn_metric.no_vht_support[2] = dawn_metric.no_vht_support[1];
                    dawn_metric.rssi[2] = dawn_metric.rssi[1];
                    dawn_metric.low_rssi[2] = dawn_metric.low_rssi[1];
                    dawn_metric.chan_util[2] = dawn_metric.chan_util[1];
                    dawn_metric.max_chan_util[2] = dawn_metric.max_chan_util[1];
                    dawn_metric.rssi_val[2] = dawn_metric.rssi_val[1];
                    dawn_metric.low_rssi_val[2] = dawn_metric.low_rssi_val[1];
                    dawn_metric.chan_util_val[2] = dawn_metric.chan_util_val[1];
                    dawn_metric.max_chan_util_val[2] = dawn_metric.max_chan_util_val[1];
                    dawn_metric.min_probe_count = 2;
                    dawn_metric.bandwidth_threshold = 6;
                    dawn_metric.use_station_count = 1;
                    dawn_metric.max_station_diff = 1;
                    dawn_metric.eval_probe_req = 1;
                    dawn_metric.eval_auth_req = 1;
                    dawn_metric.eval_assoc_req = 1;
                    dawn_metric.deny_auth_reason = 1;
                    dawn_metric.deny_assoc_reason = 17;
                    dawn_metric.min_number_to_kick = 3;
                    dawn_metric.max_kick_requests = 3;
                    dawn_metric.max_beacon_refusals = 3;
                    dawn_metric.kick_failure_limit = 3;
                    dawn_metric.kick_cooldown = 60;
                    dawn_metric.pingpong_window = 0;
                    dawn_metric.rssi_sample_interval = 1;
                    dawn_metric.beacon_report_rssi_delta = 4;
                    dawn_metric.hearing_map_margin = 10;
                    dawn_metric.kick_on_hearing_map = 2;
                    dawn_metric.chan_util_avg_period = 3;
                    dawn_metric.set_hostapd_nr = 1;
                    dawn_metric.disassoc_nr_length = 6;
                    dawn_metric.kicking = 0;
                    dawn_metric.duration = 0;
                    dawn_metric.wnm_disassoc_timer = 0;
                    dawn_metric.wnm_validity_period = 0;
                    dawn_metric.rrm_mode_mask = WLAN_RRM_CAPS_BEACON_REPORT_PASSIVE |
                                                WLAN_RRM_CAPS_BEACON_REPORT_ACTIVE |
                                                WLAN_RRM_CAPS_BEACON_REPORT_TABLE;
                    dawn_metric.rrm_mode_order[0] = WLAN_RRM_CAPS_BEACON_REPORT_PASSIVE;
                    dawn_metric.rrm_mode_order[1] = WLAN_RRM_CAPS_BEACON_REPORT_ACTIVE;
                    dawn_metric.rrm_mode_order[2] = WLAN_RRM_CAPS_BEACON_REPORT_TABLE;
                }
                else if (!strncmp(fn, "ap_weight=", 10)) load_int_band(dawn_metric.ap_weight, fn + 10);
                else if (!strncmp(fn, "ht_support=", 11)) load_int_band(dawn_metric.ht_support, fn + 11);
                else if (!strncmp(fn, "vht_support=", 12)) load_int_band(dawn_metric.vht_support, fn + 12);
                else if (!strncmp(fn, "no_ht_support=", 14)) load_int_band(dawn_metric.no_ht_support, fn + 14);
                else if (!strncmp(fn, "no_vht_support=", 15)) load_int_band(dawn_metric.no_vht_support, fn + 15);
                else if (!strncmp(fn, "rssi=", 5)) load_int_band(dawn_metric.rssi, fn + 5);
                else if (!strncmp(fn, "low_rssi=", 9)) load_int_band(dawn_metric.low_rssi, fn + 9);
                else if (!strncmp(fn, "freq=", 5)) load_int(&dawn_metric.initial_score[1], fn + 5);
                else if (!strncmp(fn, "initial_score=", 14)) load_int_band(dawn_metric.initial_score, fn + 14);
                else if (!strncmp(fn, "rssi_center=", 12)) load_int_band(dawn_metric.rssi_center, fn + 12);
                else if (!strncmp(fn, "kick_min_rssi=", 14)) load_int_band(dawn_metric.kick_min_rssi, fn + 14);
                else if (!strncmp(fn, "chan_util=", 10)) load_int_band(dawn_metric.chan_util, fn + 10);
                else if (!strncmp(fn, "max_chan_util=", 14)) load_int_band(dawn_metric.max_chan_util, fn + 14);
                else if (!strncmp(fn, "rssi_val=", 9)) load_int_band(dawn_metric.rssi_val, fn + 9);
                else if (!strncmp(fn, "low_rssi_val=", 13)) load_int_band(dawn_metric.low_rssi_val, fn + 13);
                else if (!strncmp(fn, "chan_util_val=", 14)) load_int_band(dawn_metric.chan_util_val, fn + 14);
                else if (!strncmp(fn, "max_chan_util_val=", 18)) load_int_band(dawn_metric.max_chan_util_val, fn + 18);
                else if (!strncmp(fn, "min_probe_count=", 16)) load_int(&dawn_metric.min_probe_count, fn + 16);
                else if (!strncmp(fn, "bandwidth_threshold=", 20)) load_int(&dawn_metric.bandwidth_threshold, fn + 20);
                else if (!strncmp(fn, "use_station_count=", 18)) load_int(&dawn_metric.use_station_count, fn + 18);
                else if (!strncmp(fn, "max_station_diff=", 17)) load_int(&dawn_metric.max_station_diff, fn + 17);
                else if (!strncmp(fn, "eval_probe_req=", 15)) load_int(&dawn_metric.eval_probe_req, fn + 15);
                else if (!strncmp(fn, "eval_auth_req=", 14)) load_int(&dawn_metric.eval_auth_req, fn + 14);
                else if (!strncmp(fn, "eval_assoc_req=", 15)) load_int(&dawn_metric.eval_assoc_req, fn + 15);
                else if (!strncmp(fn, "deny_auth_reason=", 17)) load_int(&dawn_metric.deny_auth_reason, fn + 17);
                else if (!strncmp(fn, "deny_assoc_reason=", 18)) load_int(&dawn_metric.deny_assoc_reason, fn + 18);
                else if (!strncmp(fn, "min_number_to_kick=", 19)) load_int(&dawn_metric.min_number_to_kick, fn + 19);
                else if (!strncmp(fn, "max_kick_requests=", 18)) load_int(&dawn_metric.max_kick_requests, fn + 18);
                else if (!strncmp(fn, "max_beacon_refusals=", 20)) load_int(&dawn_metric.max_beacon_refusals, fn + 20);
                else if (!strncmp(fn, "kick_failure_limit=", 19)) load_int(&dawn_metric.kick_failure_limit, fn + 19);
                else if (!strncmp(fn, "kick_cooldown=", 14)) load_int(&dawn_metric.kick_cooldown, fn + 14);
                else if (!strncmp(fn, "pingpong_window=", 16)) load_int(&dawn_metric.pingpong_window, fn + 16);
                else if (!strncmp(fn, "rssi_sample_interval=", 21)) load_int(&dawn_metric.rssi_sample_interval, fn + 21);
                else if (!strncmp(fn, "beacon_report_rssi_delta=", 25)) load_int(&dawn_metric.beacon_report_rssi_delta, fn + 25);
                else if (!strncmp(fn, "hearing_map_margin=", 19)) load_int(&dawn_metric.hearing_map_margin, fn + 19);
                else if (!strncmp(fn, "kick_on_hearing_map=", 20)) load_int(&dawn_metric.kick_on_hearing_map, fn + 20);
                else if (!strncmp(fn, "btm_ignore=", 11)) load_int(&btm_ignore, fn + 11);
                else if (!strncmp(fn, "btm_answer=", 11)) load_int(&btm_answer, fn + 11);
                else if (!strncmp(fn, "chan_util_avg_period=", 21)) load_int(&dawn_metric.chan_util_avg_period, fn + 21);
                else if (!strncmp(fn, "set_hostapd_nr=", 15)) load_int(&dawn_metric.set_hostapd_nr, fn + 15);
                else if (!strncmp(fn, "disassoc_nr_length=", 19)) load_int(&dawn_metric.disassoc_nr_length, fn + 19);
                else if (!strncmp(fn, "kicking=", 8)) load_int(&dawn_metric.kicking, fn + 8);
                else if (!strncmp(fn, "duration=", 9)) load_int(&dawn_metric.duration, fn + 9);
                else if (!strncmp(fn, "wnm_disassoc_timer=", 19)) load_int(&dawn_metric.wnm_disassoc_timer, fn + 19);
                else if (!strncmp(fn, "wnm_validity_period=", 20)) load_int(&dawn_metric.wnm_validity_period, fn + 20);
                else if (!strncmp(fn, "rrm_mode=", 9)) dawn_metric.rrm_mode_mask = parse_rrm_mode(dawn_metric.rrm_mode_order, fn + 9);
                else if (!strncmp(fn, "beacon_report_refresh=", 22)) load_time(&timeout_config.beacon_report_refresh, fn + 22);
                else if (!strncmp(fn, "hearing_map_interval=", 21)) load_time(&timeout_config.hearing_map_interval, fn + 21);
                else if (!strncmp(fn, "update_beacon_reports=", 22)) load_time(&timeout_config.update_beacon_reports, fn + 22);
                else {
                    printf("ERROR: Loading DAWN control metrics, but don't recognise assignment \"%s\"\n", fn);
                    ret = 1;
                }

                if (ret == 0)
                    args_required++;
            }
        }
        else if (strcmp(*argv, "macadd") == 0)
        {

            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac mac0;

                hwaddr_aton(argv[1], mac0.u8);
                insert_to_maclist(mac0);
            }
        }
        else if (strcmp(*argv, "macget") == 0)
        {

            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac mac0;

                hwaddr_aton(argv[1], mac0.u8);
                printf("Looking for MAC %s - result %d\n", argv[1], mac_find_entry(mac0) == NULL);
            }
        }
        else if (strcmp(*argv, "ap") == 0)
        {
            ap *ap0 = dawn_calloc(1, sizeof(struct ap_s));
            if (!ap0) {
                printf("ERROR: Loading AP, out of memory\n");
                ret = 1;
                break;
            }

            ap0->freq = 0;
            ap0->ht_support = 0;
            ap0->vht_support = 0;
            ap0->channel_utilization = 0;
            ap0->time = faketime;
            ap0->station_count = 0;
            memset(ap0->ssid, '*', SSID_MAX_LEN);
            ap0->ssid[SSID_MAX_LEN] = '\0';
            ap0->neighbor_report[0] = 0;
            ap0->op_class = 0;
            ap0->channel = 0;
            //ap0->collision_domain = 0;
            //ap0->bandwidth = 0;
            ap0->ap_weight = 0;

            args_required = 1;
            while (ret == 0 && curr_arg + args_required < argc)
            {
                char* fn = *(argv + args_required);

                // Minimal key=value parsing for scenario scripts.
                if (false);  // Hack to allow easy paste of generated code
                else if (!strncmp(fn, "bssid=", 6)) hwaddr_aton(fn + 6, ap0->bssid_addr.u8);
                else if (!strncmp(fn, "freq=", 5)) load_u32(&ap0->freq, fn + 5);
                else if (!strncmp(fn, "ht_sup=", 7)) load_u8(&ap0->ht_support, fn + 7);
                else if (!strncmp(fn, "vht_sup=", 8)) load_u8(&ap0->vht_support, fn + 8);
                else if (!strncmp(fn, "util=", 5)) load_u32(&ap0->channel_utilization, fn + 5);
                else if (!strncmp(fn, "time=", 5)) load_time(&ap0->time, fn + 5);
                else if (!strncmp(fn, "stations=", 9)) load_u32(&ap0->station_count, fn + 9);
                else if (!strncmp(fn, "ssid=", 5)) load_ssid(ap0->ssid, fn + 5);
                else if (!strncmp(fn, "neighbors=", 10)) load_string(NEIGHBOR_REPORT_LEN, ap0->neighbor_report, fn + 10);
                else if (!strncmp(fn, "weight=", 7)) load_u32(&ap0->ap_weight, fn + 7);
                else if (!strncmp(fn, "op_class=", 9)) load_u32(&ap0->op_class, fn + 9);
                else if (!strncmp(fn, "channel=", 8)) load_u32(&ap0->channel, fn + 8);
                else {
                    printf("ERROR: Loading AP, but don't recognise assignment \"%s\"\n", fn);
                    ret = 1;
                }

                if (ret == 0)
                {
                    args_required++;
                }
            }

            if (ret == 0)
                insert_to_ap_array(ap0, ap0->time);
            else
                dawn_free(ap0);
        }
        else if (strcmp(*argv, "client") == 0)
        {
            client *cl0 = dawn_calloc(1, sizeof(struct client_s));
            if (!cl0) {
                printf("ERROR: Loading CLIENT, out of memory\n");
                ret = 1;
                break;
            }
            cl0->ht_supported = 0;
            cl0->vht_supported = 0;
            cl0->freq = 0;
            cl0->auth = 0;
            cl0->assoc = 0;
            cl0->authorized = 0;
            cl0->preauth = 0;
            cl0->wds = 0;
            cl0->wmm = 0;
            cl0->ht = 0;
            cl0->vht = 0;
            cl0->wps = 0;
            cl0->mfp = 0;
            cl0->time = faketime;
            cl0->aid = 0;
            cl0->kick_count = 0;
            cl0->rrm_enabled_capa = 0;
            cl0->signal = 0;
            cl0->beacon_time = 0;
            cl0->beacon_failures = 0;
            cl0->beacon_pending = 0;

            args_required = 1;
            while (ret == 0 && curr_arg + args_required < argc)
            {
                char* fn = *(argv + args_required);

                // Minimal key=value parsing for scenario scripts.
                if (false);  // Hack to allow easy paste of generated code
                else if (!strncmp(fn, "bssid=", 6)) hwaddr_aton(fn + 6, cl0->bssid_addr.u8);
                else if (!strncmp(fn, "client=", 7)) hwaddr_aton(fn + 7, cl0->client_addr.u8);
                else if (!strncmp(fn, "sig=", 4)) load_string(SIGNATURE_LEN, cl0->signature, fn + 4);
                else if (!strncmp(fn, "ht_sup=", 7)) load_u8(&cl0->ht_supported, fn + 7);
                else if (!strncmp(fn, "vht_sup=", 8)) load_u8(&cl0->vht_supported, fn + 8);
                else if (!strncmp(fn, "freq=", 5)) load_u32(&cl0->freq, fn + 5);
                else if (!strncmp(fn, "auth=", 5)) load_u8(&cl0->auth, fn + 5);
                else if (!strncmp(fn, "assoc=", 6)) load_u8(&cl0->assoc, fn + 6);
                else if (!strncmp(fn, "authz=", 6)) load_u8(&cl0->authorized, fn + 6);
                else if (!strncmp(fn, "preauth=", 8)) load_u8(&cl0->preauth, fn + 8);
                else if (!strncmp(fn, "wds=", 4)) load_u8(&cl0->wds, fn + 4);
                else if (!strncmp(fn, "wmm=", 4)) load_u8(&cl0->wmm, fn + 4);
                else if (!strncmp(fn, "ht_cap=", 7)) load_u8(&cl0->ht, fn + 7);
                else if (!strncmp(fn, "vht_cap=", 8)) load_u8(&cl0->vht, fn + 8);
                else if (!strncmp(fn, "wps=", 4)) load_u8(&cl0->wps, fn + 4);
                else if (!strncmp(fn, "mfp=", 4)) load_u8(&cl0->mfp, fn + 4);
                else if (!strncmp(fn, "time=", 5)) load_time(&cl0->time, fn + 5);
                else if (!strncmp(fn, "aid=", 4)) load_u32(&cl0->aid, fn + 4);
                else if (!strncmp(fn, "kick=", 5)) load_u32(&cl0->kick_count, fn + 5);
                else if (!strncmp(fn, "rrm=", 4)) load_u8(&cl0->rrm_enabled_capa, fn + 4);
                else if (!strncmp(fn, "rssi=", 5)) load_int(&cl0->signal, fn + 5);
                else if (!strncmp(fn, "beacon_time=", 12)) load_time(&cl0->beacon_time, fn + 12);
                else if (!strncmp(fn, "beacon_age=", 11)) cl0->beacon_time = time(0) - atol(fn + 11);
                else if (!strncmp(fn, "beacon_failures=", 16)) load_int(&cl0->beacon_failures, fn + 16);
                else if (!strncmp(fn, "beacon_pending=", 15)) cl0->beacon_pending = atoi(fn + 15) ? time(0) : 0;
                else if (!strncmp(fn, "beacon_pending_age=", 19)) cl0->beacon_pending = time(0) - atol(fn + 19);
                else if (!strncmp(fn, "moving=", 7)) cl0->moving = atoi(fn + 7) != 0;
                else if (!strncmp(fn, "moving_age=", 11)) cl0->moving_time = time(0) - atol(fn + 11);
                else {
                    printf("ERROR: Loading CLIENT, but don't recognise assignment \"%s\"\n", fn);
                    ret = 1;
                }

                if (ret == 0)
                    args_required++;
            }

            if (ret == 0)
            {
                // On a duplicate entry insert_client_to_array() keeps the old
                // one and does not take ownership of cl0.
                if (insert_client_to_array(cl0, cl0->time) == NULL)
                    dawn_free(cl0);
            }
            else
                dawn_free(cl0);
        }
        else if (strcmp(*argv, "probe") == 0)
        {
            probe_entry* pr0 = NULL;

            struct dawn_mac bmac;
            struct dawn_mac cmac;
            int key_check = 1 | 2;

            args_required = 1;
            while (ret == 0 && curr_arg + args_required < argc)
            {
                char* fn = *(argv + args_required);

                // Minimal key=value parsing for scenario scripts.
                // bssid and client must be specified first so we can locate/create the entry.
                if (false);  // Hack to allow easy paste of generated code
                else if (!strncmp(fn, "bssid=", 6)) { hwaddr_aton(fn + 6, bmac.u8); key_check ^= ~1; }
                else if (!strncmp(fn, "client=", 7)) { hwaddr_aton(fn + 7, cmac.u8); key_check ^= ~2; }
                else if (!pr0) {
                    printf("ERROR: Loading PROBE, bssid= and client= must come first\n");
                    ret = 1;
                }
                else if (!strncmp(fn, "target=", 7)) hwaddr_aton(fn + 7, pr0->target_addr.u8);
                else if (!strncmp(fn, "signal=", 7)) load_u32(&pr0->signal, fn + 7);
                else if (!strncmp(fn, "freq=", 5)) load_u32(&pr0->freq, fn + 5);
                else if (!strncmp(fn, "ht_cap=", 7)) load_u8(&pr0->ht_capabilities, fn + 7);
                else if (!strncmp(fn, "vht_cap=", 8)) load_u8(&pr0->vht_capabilities, fn + 8);
                else if (!strncmp(fn, "time=", 5)) load_time(&pr0->rssi_timestamp, fn + 5);
                else if (!strncmp(fn, "time2=", 6)) load_time(&pr0->rcpi_timestamp, fn + 6);
                else if (!strncmp(fn, "counter=", 8)) load_int(&pr0->counter, fn + 8);
                else if (!strncmp(fn, "deny=", 5)) load_int(&pr0->deny_counter, fn + 5);
                else if (!strncmp(fn, "max_rate=", 9)) load_u8(&pr0->max_supp_datarate, fn + 9);
                else if (!strncmp(fn, "min_rate=", 9)) load_u8(&pr0->min_supp_datarate, fn + 9);
                else if (!strncmp(fn, "rcpi=", 5)) load_u32(&pr0->rcpi, fn + 5);
                else if (!strncmp(fn, "rsni=", 5)) load_u32(&pr0->rsni, fn + 5);
                else {
                    printf("ERROR: Loading PROBE, but don't recognise assignment \"%s\"\n", fn);
                    ret = 1;
                }

                if (key_check == 0)
                {
                    key_check = -1;

                    // See if this entry already exists
                    pr0 = probe_array_get_entry(cmac, bmac);

                    // If not, create and initialise it
                    if (pr0 != NULL)
                    {
                        if (harness_verbosity > 1)
                            printf("probe: updating existing entry...\n");
                        pr0->counter++;
                    }
                    else
                    {
                        if (harness_verbosity > 1)
                            printf("probe: creating new entry...\n");
                        pr0 = dawn_calloc(1, sizeof(probe_entry));
                        if (!pr0) {
                            printf("ERROR: Loading PROBE, out of memory\n");
                            ret = 1;
                            break;
                        }

                        pr0->bssid_addr = bmac;
                        pr0->client_addr = cmac;

                        memset(pr0->target_addr.u8, 0, ETH_ALEN);
                        pr0->signal = 0;
                        pr0->freq = 0;
                        pr0->ht_capabilities = 0;
                        pr0->vht_capabilities = 0;
                        pr0->rssi_timestamp = faketime;
                        pr0->rcpi_timestamp = 0;
                        pr0->counter = 0;
                        pr0->deny_counter = 0;
                        pr0->max_supp_datarate = 0;
                        pr0->min_supp_datarate = 0;
                        pr0->rcpi = -1;
                        pr0->rsni = -1;

                        insert_to_probe_array(pr0, true, true, pr0->rssi_timestamp);
                    }
                }

                if (ret == 0)
                    args_required++;
            }
        }
        else if (strcmp(*argv, "probe_rssi") == 0) // Update an existing PROBE entry like update_iw_info() does
        {
            // probe_rssi <bssid> <client> <rssi>
            args_required = 4;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac bssid_mac;
                struct dawn_mac client_mac;
                int rssi;

                hwaddr_aton(argv[1], bssid_mac.u8);
                hwaddr_aton(argv[2], client_mac.u8);
                load_int(&rssi, argv[3]);

                ap* a = ap_array_get_ap(bssid_mac);
                if (a == NULL)
                {
                    printf("probe_rssi: unknown AP FAIL\n");
                    ret = -1;
                }
                else
                {
                    dawn_mutex_lock(&probe_array_mutex);
                    probe_array_update_rssi(client_mac, a, (uint32_t)rssi, false);
                    dawn_mutex_unlock(&probe_array_mutex);
                }
            }
        }
        else if (strcmp(*argv, "kick") == 0) // Perform kicking evaluation
        {
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                int safety_count = 1000;

                struct dawn_mac kick_mac;
                uint32_t kick_id;

                hwaddr_aton(argv[1], kick_mac.u8);
                load_u32(&kick_id, argv[2]);

                beacon_defer_done = 1;
                // kick_clients() returns 0 once no client was kicked; the cap
                // is a safety net for scripts that deliberately kick on every
                // evaluation (they assert the capped count, e.g. expect_btm
                // 1001), so reaching it is a valid terminal state, not a failure.
                while ((kick_clients(kick_mac, kick_id) != 0) && safety_count--);
                beacon_defer_done = 0;
            }
        }
        else if (strcmp(*argv, "remove_old_kick_requests") == 0)
        {
            // remove_old_kick_requests <threshold>: as the daemon does with remove_kick_request
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                dawn_mutex_lock(&client_array_mutex);
                remove_old_kick_requests(faketime, atol(argv[1]));
                dawn_mutex_unlock(&client_array_mutex);
            }
        }
        else if (strcmp(*argv, "kick_request_forget") == 0)
        {
            // kick_request_forget <bssid> <client>: as on an answer, deauth or (re)association of the client
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac bssid_mac;
                struct dawn_mac client_mac;

                hwaddr_aton(argv[1], bssid_mac.u8);
                hwaddr_aton(argv[2], client_mac.u8);

                dawn_mutex_lock(&client_array_mutex);
                kick_request_forget(bssid_mac, client_mac);
                dawn_mutex_unlock(&client_array_mutex);
            }
        }
        else if (strcmp(*argv, "beacon_refusal") == 0 || strcmp(*argv, "beacon_refusal_forget") == 0)
        {
            // beacon_refusal <bssid> <client>: the client refused a BEACON request, or is incapable
            // beacon_refusal_forget <bssid> <client>: as on a report which is no refusal, a deauth or (re)association
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac bssid_mac;
                struct dawn_mac client_mac;

                hwaddr_aton(argv[1], bssid_mac.u8);
                hwaddr_aton(argv[2], client_mac.u8);

                dawn_mutex_lock(&client_array_mutex);
                if (strcmp(*argv, "beacon_refusal") == 0)
                    beacon_refusal_add(bssid_mac, client_mac, faketime);
                else
                    beacon_refusal_forget(bssid_mac, client_mac);
                dawn_mutex_unlock(&client_array_mutex);
            }
        }
        else if (strcmp(*argv, "remove_old_beacon_refusals") == 0)
        {
            // remove_old_beacon_refusals <threshold>: as the daemon does with remove_beacon_refusal
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                dawn_mutex_lock(&client_array_mutex);
                remove_old_beacon_refusals(faketime, atol(argv[1]));
                dawn_mutex_unlock(&client_array_mutex);
            }
        }
        else if (strcmp(*argv, "roam") == 0)
        {
            // roam <client> <keep_bssid>: client roamed to keep_bssid, drop other stale assoc entries
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac client_mac;
                struct dawn_mac keep_bssid;

                hwaddr_aton(argv[1], client_mac.u8);
                hwaddr_aton(argv[2], keep_bssid.u8);

                dawn_mutex_lock(&client_array_mutex);
                client_array_delete_other_bssids(client_mac, keep_bssid, NULL, 0);
                dawn_mutex_unlock(&client_array_mutex);
            }
        }
        else if (strcmp(*argv, "better_ap_available") == 0)
        {
            args_required = 5;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac bssid_mac;
                struct dawn_mac client_mac;
                uint32_t autokick;
                uint32_t with_nr;

                int tr = 9999; // Tamper evident value

                hwaddr_aton(argv[1], bssid_mac.u8);
                hwaddr_aton(argv[2], client_mac.u8);
                load_u32(&autokick, argv[3]);
                load_u32(&with_nr, argv[4]);

                struct kicking_nr *neighbor_list = NULL;

                // Same derivation as the production call sites: the client's
                // own HT/VHT flags gate 6 GHz candidates.  No client entry
                // means no gate, which keeps the older scripts unchanged.
                bool can_6ghz = true;
                dawn_mutex_lock(&client_array_mutex);
                client* cl = *client_find_first_bc_entry(bssid_mac, client_mac, true);
                if (cl != NULL)
                    can_6ghz = cl->ht || cl->vht;
                dawn_mutex_unlock(&client_array_mutex);

                tr = better_ap_available(ap_array_get_ap(bssid_mac), probe_array_get_entry(client_mac, bssid_mac), 100, can_6ghz, with_nr ? &neighbor_list : NULL);

                printf("better_ap_available returned %d\n", tr);
                for (struct kicking_nr* n = neighbor_list; n; n = n->next)
                    printf("  nr " MACSTR " score %d\n", MAC2STR(n->nr_ap->bssid_addr.u8), n->score);

                // Keep the list for expect_nr / expect_nr_count
                last_nr_count = 0;
                last_nr_kept = 0;
                while (neighbor_list) {
                    struct kicking_nr* next = neighbor_list->next;

                    if (last_nr_kept < MAX_LAST_NR) {
                        last_nr[last_nr_kept].bssid = neighbor_list->nr_ap->bssid_addr;
                        last_nr[last_nr_kept].score = neighbor_list->score;
                        last_nr_kept++;
                    }
                    last_nr_count++;

                    dawn_free(neighbor_list);
                    neighbor_list = next;
                }
            }
        }
        else if (strcmp(*argv, "beacon_requests") == 0)
        {
            // beacon_requests <target bssid> <host bssid>: BEACON requests to the clients of host for target
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac target_mac;
                struct dawn_mac host_mac;

                hwaddr_aton(argv[1], target_mac.u8);
                hwaddr_aton(argv[2], host_mac.u8);

                ap* target_ap = ap_array_get_ap(target_mac);
                ap* host_ap = ap_array_get_ap(host_mac);

                if (target_ap == NULL || host_ap == NULL)
                {
                    printf("beacon_requests: unknown AP FAIL\n");
                    ret = -1;
                }
                else
                    send_beacon_requests(target_ap, host_ap, 0);
            }
        }
        else if (strcmp(*argv, "beacon_last") == 0)
        {
            // beacon_last <client> <target> [rssi=<n>] [age=<n>]: per-target BEACON request state
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac client_mac;
                struct dawn_mac target_mac;
                int rssi = 0;
                time_t when = time(0);

                hwaddr_aton(argv[1], client_mac.u8);
                hwaddr_aton(argv[2], target_mac.u8);

                while (curr_arg + args_required + 1 <= argc)
                {
                    char* fn = argv[args_required];

                    if (!strncmp(fn, "rssi=", 5)) { rssi = atoi(fn + 5); args_required++; }
                    else if (!strncmp(fn, "age=", 4)) { when -= atol(fn + 4); args_required++; }
                    else break;
                }

                beacon_request_test_seed(client_mac, target_mac, rssi, when);
            }
        }
        else if (strcmp(*argv, "hearing_map_event") == 0)
        {
            // hearing_map_event <serving bssid> <client> [age=<s>]:
            // a BEACON report fragment of the client's hearing map arrived
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac serving_mac;
                struct dawn_mac client_mac;
                time_t when = time(0);

                hwaddr_aton(argv[1], serving_mac.u8);
                hwaddr_aton(argv[2], client_mac.u8);

                if (curr_arg + args_required + 1 <= argc && !strncmp(argv[3], "age=", 4)) {
                    when -= atol(argv[3] + 4);
                    args_required++;
                }

                hearing_map_event_test_note(serving_mac, client_mac, when);
            }
        }
        else if (strcmp(*argv, "hearing_map_request") == 0)
        {
            // hearing_map_request <client> <host bssid>: run the
            // signal-approach hearing-map sweep for this client now
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac client_mac;
                struct dawn_mac host_mac;

                hwaddr_aton(argv[1], client_mac.u8);
                hwaddr_aton(argv[2], host_mac.u8);

                // The sweep holds the array locks: defer the stub's inline
                // completion like the kick path does.
                beacon_defer_done = 1;
                hearing_map_dynamic_request(client_mac, host_mac, 0);
                beacon_defer_done = 0;
            }
        }
        else if (strcmp(*argv, "hearing_map_last") == 0)
        {
            // hearing_map_last <client> [age=<s>]: time of the last signal-triggered sweep
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac client_mac;
                time_t when = time(0);

                hwaddr_aton(argv[1], client_mac.u8);

                if (curr_arg + args_required + 1 <= argc && !strncmp(argv[2], "age=", 4)) {
                    when -= atol(argv[2] + 4);
                    args_required++;
                }

                hearing_map_request_test_seed(client_mac, when);
            }
        }
        else if (strcmp(*argv, "kick_history") == 0)
        {
            // kick_history <client> <from> <to> [age=<n>]: last BSS transition request state
            args_required = 4;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac client_mac, from_mac, to_mac;
                time_t when = time(0);

                hwaddr_aton(argv[1], client_mac.u8);
                hwaddr_aton(argv[2], from_mac.u8);
                hwaddr_aton(argv[3], to_mac.u8);

                if (curr_arg + args_required + 1 <= argc && !strncmp(argv[4], "age=", 4))
                {
                    when -= atol(argv[4] + 4);
                    args_required++;
                }

                kick_history_test_seed(client_mac, from_mac, to_mac, when);
            }
        }
        else if (strcmp(*argv, "kick_cooldown") == 0)
        {
            // kick_cooldown <client> [age=<n>]: association cooldown state
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac client_mac;
                time_t when = time(0);

                hwaddr_aton(argv[1], client_mac.u8);

                dawn_mutex_lock(&client_array_mutex);

                if (curr_arg + args_required + 1 <= argc && !strncmp(argv[2], "age=", 4))
                {
                    when -= atol(argv[2] + 4);
                    args_required++;
                    kick_cooldown_test_seed(client_mac, when);
                }
                else
                {
                    // No age: the real handler, as on association
                    kick_cooldown_start(client_mac);
                }

                dawn_mutex_unlock(&client_array_mutex);
            }
        }
        else if (strcmp(*argv, "rssi_sample") == 0)
        {
            // rssi_sample <client> <rssi> [age=<n>]: feed the movement detector
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac client_mac;
                time_t when = time(0);

                hwaddr_aton(argv[1], client_mac.u8);

                if (curr_arg + args_required + 1 <= argc && !strncmp(argv[3], "age=", 4))
                {
                    when -= atol(argv[3] + 4);
                    args_required++;
                }

                rssi_sample_test_add(client_mac, atoi(argv[2]), when);
            }
        }
        else if (strcmp(*argv, "beacon_fail") == 0)
        {
            // beacon_fail <n>: the next n BEACON requests fail
            args_required = 2;
            if (curr_arg + args_required <= argc)
                beacon_failures = atoi(argv[1]);
        }
        else if (strcmp(*argv, "btm_fail") == 0)
        {
            // btm_fail <n>: the next n BSS transition / WNM requests fail
            args_required = 2;
            if (curr_arg + args_required <= argc)
                btm_failures = atoi(argv[1]);
        }
        else if (strcmp(*argv, "expect_btm") == 0 || strcmp(*argv, "expect_beacon_requests") == 0)
        {
            // expect_btm <n> / expect_beacon_requests <n>: calls since the last check
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                int* count = strcmp(*argv, "expect_btm") == 0 ? &btm_requests : &beacon_requests;
                int expected = atoi(argv[1]);

                printf("%s: %d (expected %d) %s\n", *argv, *count, expected, *count == expected ? "PASS" : "FAIL");
                if (*count != expected)
                    ret = -1;

                *count = 0;
            }
        }
        else if (strcmp(*argv, "expect_btm_first") == 0)
        {
            // expect_btm_first <bssid>: first AP proposed by the last BSS transition request
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac bssid_mac;
                char expected[13];

                hwaddr_aton(argv[1], bssid_mac.u8);
                snprintf(expected, sizeof(expected), "%02x%02x%02x%02x%02x%02x", bssid_mac.u8[0], bssid_mac.u8[1],
                    bssid_mac.u8[2], bssid_mac.u8[3], bssid_mac.u8[4], bssid_mac.u8[5]);

                int ok = strcasecmp(btm_first, expected) == 0;
                printf("expect_btm_first: %s (expected %s) %s\n", btm_first, expected, ok ? "PASS" : "FAIL");
                if (!ok)
                    ret = -1;
            }
        }
        else if (strcmp(*argv, "expect_nr_count") == 0)
        {
            // expect_nr_count <n>: entries in the last better_ap_available NR list
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                int expected = atoi(argv[1]);
                printf("expect_nr_count: %d (expected %d) %s\n", last_nr_count, expected,
                    last_nr_count == expected ? "PASS" : "FAIL");
                if (last_nr_count != expected)
                    ret = -1;
            }
        }
        else if (strcmp(*argv, "expect_nr") == 0)
        {
            // expect_nr <bssid> <score>: entry in the last better_ap_available NR list
            // (only the first MAX_LAST_NR entries are searchable)
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac bssid_mac;
                int score = atoi(argv[2]);
                bool found = false;

                hwaddr_aton(argv[1], bssid_mac.u8);
                for (int n = 0; n < last_nr_kept; n++)
                    if (mac_is_equal_bb(last_nr[n].bssid, bssid_mac) && last_nr[n].score == score)
                        found = true;

                printf("expect_nr: %s score %d %s\n", argv[1], score, found ? "PASS" : "FAIL");
                if (!found)
                    ret = -1;
            }
        }
        else if (strcmp(*argv, "expect_no_client") == 0)
        {
            // expect_no_client <client>: client is not associated to any AP
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac client_mac;

                hwaddr_aton(argv[1], client_mac.u8);

                client* c = client_array_get_client(client_mac);

                printf("expect_no_client: %s on " MACSTR " %s\n", argv[1],
                    MAC2STR(c ? c->bssid_addr.u8 : dawn_mac_null.u8), c ? "FAIL" : "PASS");
                if (c)
                    ret = -1;
            }
        }
        else if (strcmp(*argv, "expect_client") == 0)
        {
            // expect_client <client> <bssid>: client is associated to bssid
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac client_mac;
                struct dawn_mac bssid_mac;

                hwaddr_aton(argv[1], client_mac.u8);
                hwaddr_aton(argv[2], bssid_mac.u8);

                client* c = client_array_get_client(client_mac);
                bool ok = c && mac_is_equal_bb(c->bssid_addr, bssid_mac);

                printf("expect_client: %s on " MACSTR " (expected %s) %s\n", argv[1],
                    MAC2STR(c ? c->bssid_addr.u8 : dawn_mac_null.u8), argv[2], ok ? "PASS" : "FAIL");
                if (!ok)
                    ret = -1;
            }
        }
        else if (strcmp(*argv, "expect_probe") == 0)
        {
            // expect_probe <client> <bssid> [signal=<n>] [filtered=<n>]: probe entry exists, maybe with these values
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac client_mac;
                struct dawn_mac bssid_mac;

                hwaddr_aton(argv[1], client_mac.u8);
                hwaddr_aton(argv[2], bssid_mac.u8);

                bool check_signal = false;
                int expected_signal = 0;
                bool check_filtered = false;
                int expected_filtered = 0;

                while (curr_arg + args_required + 1 <= argc)
                {
                    char* fn = argv[args_required];

                    if (!strncmp(fn, "signal=", 7)) { check_signal = true; expected_signal = atoi(fn + 7); args_required++; }
                    else if (!strncmp(fn, "filtered=", 9)) { check_filtered = true; expected_filtered = atoi(fn + 9); args_required++; }
                    else break;
                }

                probe_entry* p = probe_array_get_entry(client_mac, bssid_mac);
                bool ok = p != NULL
                    && (!check_signal || (uint32_t)expected_signal == p->signal)
                    && (!check_filtered || expected_filtered == p->signal_filtered);

                if (p == NULL)
                    printf("expect_probe: no entry for %s / %s FAIL\n", argv[1], argv[2]);
                else
                    printf("expect_probe: %s signal %d filtered %d (expected %s) %s\n", argv[1],
                        (int)p->signal, p->signal_filtered,
                        check_signal || check_filtered ? "checked" : "any", ok ? "PASS" : "FAIL");
                if (!ok)
                    ret = -1;
            }
        }
        else if (strcmp(*argv, "chan2freq") == 0)
        {
            // chan2freq <op_class> <channel> <expected freq>
            args_required = 4;
            if (curr_arg + args_required <= argc)
            {
                int freq = freq_from_op_class(atoi(argv[1]), atoi(argv[2]));
                int expected = atoi(argv[3]);

                printf("chan2freq: op_class %s channel %s -> %d MHz (expected %d) %s\n",
                    argv[1], argv[2], freq, expected, freq == expected ? "PASS" : "FAIL");
                if (freq != expected)
                    ret = -1;
            }
        }
        else if (strcmp(*argv, "timer_ms") == 0)
        {
            // timer_ms <seconds> <expected ms>: the uloop period clamp used by
            // every timeout re-arm in ubus.c
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                long got = dawn_timer_period_ms(atoll(argv[1]));
                long expected = atol(argv[2]);

                printf("timer_ms: %s s -> %ld ms (expected %ld) %s\n",
                    argv[1], got, expected, got == expected ? "PASS" : "FAIL");
                if (got != expected)
                    ret = -1;
            }
        }
        else if (strcmp(*argv, "eval_probe_metric") == 0)
        {
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac client_mac;
                struct dawn_mac bssid_mac;

                hwaddr_aton(argv[2], client_mac.u8);
                hwaddr_aton(argv[1], bssid_mac.u8);

                probe_entry *pr0 = probe_array_get_entry(client_mac, bssid_mac);

                if (pr0 == NULL )
                {
                    printf("eval_probe_metric: Can't find probe entry!\n");
                }
                else
                {
                    ap* ap_entry = ap_array_get_ap(pr0->bssid_addr);

                    int this_metric = eval_probe_metric(pr0, ap_entry);
                    dawnlog_info("Score: %d of:\n", this_metric);
                    print_probe_entry(DAWNLOG_DEBUG, pr0);

                    printf("eval_probe_metric: Returned %d\n", this_metric);
                }

            }
        }
        else if (strcmp(*argv, "get_band") == 0)
        {
            args_required = 2;
            if (curr_arg + args_required <= argc)
            {
                int freq = atoi(argv[1]);
                int band = get_band(freq);
                printf("get_band(%d) = %d (%s)\n", freq, band,
                       band >= 0 && band < __DAWN_BAND_MAX ? band_config_name[band] : "?");
            }
        }
        else if (strcmp(*argv, "freq_from_op_class") == 0)
        {
            args_required = 3;
            if (curr_arg + args_required <= argc)
            {
                int op_class = atoi(argv[1]);
                int channel = atoi(argv[2]);
                printf("freq_from_op_class(%d, %d) = %d\n", op_class, channel,
                       freq_from_op_class(op_class, channel));
            }
        }
        else if (strcmp(*argv, "beacon_report_kind") == 0)
        {
            // beacon_report_kind <rep-mode> <bssid | none> <expected>: what a Beacon report says
            args_required = 4;
            if (curr_arg + args_required <= argc)
            {
                struct dawn_mac bssid;
                bool has_report = strcmp(argv[2], "none") != 0;

                if (has_report)
                    hwaddr_aton(argv[2], bssid.u8);

                static const char* const kinds[] = {
                    [BEACON_REPORT_MEASUREMENT] = "measurement",
                    [BEACON_REPORT_NOT_HEARD] = "not_heard",
                    [BEACON_REPORT_LATE] = "late",
                    [BEACON_REPORT_INCAPABLE] = "incapable",
                    [BEACON_REPORT_REFUSED] = "refused",
                };
                const char* kind = kinds[beacon_report_kind(atoi(argv[1]), has_report ? bssid.u8 : NULL)];

                printf("beacon_report_kind(%s, %s) = %s (expected %s) %s\n", argv[1], argv[2], kind, argv[3],
                       strcmp(kind, argv[3]) == 0 ? "PASS" : "FAIL");
                if (strcmp(kind, argv[3]) != 0)
                    ret = -1;
            }
        }
        else if (strcmp(*argv, "test_null_guards") == 0)
        {
            args_required = 1;

            struct dawn_mac test_mac = { .u8 = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 } };
            dawn_mutex_lock(&probe_array_mutex);
            probe_entry *p = probe_array_update_rssi(test_mac, NULL, -50, false);
            dawn_mutex_unlock(&probe_array_mutex);
            if (p != NULL) {
                printf("ERROR: probe_array_update_rssi with NULL connected_ap returned non-NULL\n");
                ret = -1;
            } else {
                printf("PASS: probe_array_update_rssi returned NULL when connected_ap is NULL\n");
            }

            struct dawn_mac non_existent_bssid = { .u8 = { 0xde, 0xad, 0xbe, 0xef, 0x00, 0x01 } };
            update_iw_info(non_existent_bssid, 0);
            printf("PASS: update_iw_info returned safely for non-existent BSSID\n");

            int kicked = kick_clients(non_existent_bssid, 0);
            if (kicked != 0) {
                printf("ERROR: kick_clients returned %d for a non-existent BSSID\n", kicked);
                ret = -1;
            } else {
                printf("PASS: kick_clients returned safely for non-existent BSSID\n");
            }
        }
        else
        {
            args_required = 1;

            printf("COMMAND \"%s\": Unknown - stopping!\n", *argv);
            ret = -1;
        }

        curr_arg += args_required;
        if (curr_arg <= argc)
        {
            // Still need to continue consuming args
            argv += args_required;

            if (faketime_auto)
            {
                time_moves_on();

                if (harness_verbosity > 0)
                {
                    if (!(faketime & 1))
                        printf("Faketime: tick %" PRId64 "...\n", (int64_t)faketime);
                    else
                        printf("Faketime: tock %" PRId64 "...\n", (int64_t)faketime);
                }
            }
        }
        else
        {
            // There aren't enough args left to give the parameters of the current action
            printf("Commands are mangled at: \"%s\"!\n", *argv);
            ret = -1;
        }
    }

    return ret;
}

#define MAX_LINE_ARGS 20
static int process_script_line(char* line, size_t len, int harness_verbosity);
static int process_script_line(char* line, size_t len, int harness_verbosity)
{
    int argc = 0;
    char* argv[MAX_LINE_ARGS];
    bool in_white = true;
    bool force_nul = false;

    int ret = 0;

    //printf("%lu: \"%s\"\n", len, line);
    while (len > 0 && !ret)
    {
        if (isblank(*line) || (*line == '\n') || (*line == '\r') || (*line == '#') || force_nul)
        {
            if (*line == '#')
            {
                //printf("Blanking 0x%02X...\n", *line);
                force_nul = true;

                // Untested - might bring parsing to faster end...
                // len = 1;
            }

            //printf("Zapping 0x%02X...\n", *line);
            *line = '\0';
            in_white = true;
        }
        else
        {
            if (in_white)
            {
                //printf("Marking 0x%02X...\n", *line);
                if (argc == MAX_LINE_ARGS)
                {
                    printf("ERROR: Script line exceeds permitted arg count!\n");
                    ret = -1;
                }
                else
                {
                    argv[argc] = line;
                    argc++;

                    in_white = false;
                }
            }
        }

        len--;
        line++;
    }

    if (!ret)
        ret = consume_actions(argc, argv, harness_verbosity);

    return ret;
}

int main(int argc, char* argv[])
{
    FILE* fp = NULL;
    char* line = NULL;
    size_t len = 0;
    ssize_t read;

    int ret = 0;
    int harness_verbosity = 1;

    dawnlog_dest(DAWNLOG_DEST_STDIO); // Send messages to stderr / stdout

    printf("DAWN datastorage.c test harness...\n\n");

    if ((argc == 1) || !strcmp(*(argv + 1), "help") || !strcmp(*(argv + 1), "--help") || !strcmp(*(argv + 1), "-h"))
    {
        printf("Usage: %s [commands]\n\n", *argv);
        printf("  [action [arg...]]... : Read test actions from command line\n");
        printf("    --script [file]... : Read test script from file(s) (NB: \"-\" is a valid name\n");
        printf("                         indicating STDIN) {-s}\n");
        printf("                     - : Read test script from STDIN (and remaining arguments\n");
        printf("                         as script file names)\n");
        printf("                --help : This help message {-h, help}\n");
        printf("NB: Contents of {braces} indicate equivalent command\n");
    }
    else
    {
        init_mutex();

        // Mirror the dawn default for the BEACON request optimisation
        timeout_config.beacon_report_refresh = 3600;
        timeout_config.hearing_map_interval = 10;

        // A small ratio exercises the skip list handling in the small test networks
        probe_set.skip_ratio = 4;

        // Step past command name on args, ie argv[0]
        argc--;
        argv++;

        if (argc > 0 && (!strcmp(*argv, "--quiet") || !strcmp(*argv, "-q")))
        {
            harness_verbosity = 0;

            argc--;
            argv++;
        }

        if (argc > 0 && (!strcmp(*argv, "--verbose") || !strcmp(*argv, "-v")))
        {
            harness_verbosity = 2;

            argc--;
            argv++;
        }

        if (argc > 0 && (!strcmp(*argv, "--script") || !strcmp(*argv, "-s") || !strcmp(*argv, "-")))
        {
            if (!strcmp(*argv, "--script") || !strcmp(*argv, "-s"))
            {
                argc--;
                argv++;
            }

            // Read script from file[s]
            while (argc > 0 && ret == 0)
            {
                if (!strcmp(*argv, "-"))
                {
                    fp = stdin;
                    if (harness_verbosity > 0)
                        printf("Consuming script from STDIN\n");
                }
                else
                {
                    fp = fopen(*argv, "r");
                    if (fp == NULL)
                    {
                        printf("Error opening script file: %s\n", *argv);
                        ret = -1;
                    }
                    else
                    {
                        if (harness_verbosity > 0)
                            printf("Consuming script file: %s\n", *argv);
                    }
                }

                if (ret == 0)
                {
                    read = getline(&line, &len, fp);
                    if (line)
                        dawn_regmem(line);
                    while (!ret && read != -1)
                    {
                        if (harness_verbosity > 0)
                            printf("Processing: %s\n", line);
                        ret = process_script_line(line, read, harness_verbosity);
                        if (!ret)
                        {
                            // getline() may realloc line: unregister its old
                            // address before the pointer goes stale.
                            char* old_line = line;
                            if (old_line)
                                dawn_unregmem(old_line);
                            read = getline(&line, &len, fp);
                            if (line)
                                dawn_regmem(line);
                        }
                    }

                    if (fp && fp != stdin)
                    {
                        fclose(fp);
                        fp = NULL;
                    }

                    if (line)
                    {
                        dawn_free(line);
                        line = NULL;
                    }
                }

                argc--;
                argv++;
            }
        }
        else
        {
            // Take direct input on command line
            ret = consume_actions(argc, argv, harness_verbosity);
        }

        destroy_mutex();
    }

    if (harness_verbosity > 0)
        printf("\nDAWN datastorage.c test harness - finshed.  \n");

    return ret;
}
