#ifndef DAWN_RSSI_H
#define DAWN_RSSI_H

#include <stddef.h>
#include <stdint.h>

#include "mac_utils.h"

// ---------------- Global variables ----------------
#define HOSTAPD_DIR_LEN 200
extern char hostapd_dir_glob[];

/**
 * Batched access to the assoclist of the interface serving an AP.
 * assoclist_begin() finds that interface and reads its assoclist once,
 * assoclist_entry() looks a client up in it.  Call assoclist_end() after.
 * This saves one iwinfo scan per client when all clients of an AP are updated.
 */
void assoclist_begin(struct dawn_mac bssid_addr);
int assoclist_entry(struct dawn_mac client_addr, int *signal, int *thr);
// RX / TX rate in Mbit/s from the assoclist, 1 if the client is in it
int assoclist_rates(struct dawn_mac client_addr, float *rx_rate, float *tx_rate);
void assoclist_end(void);

int get_bssid(const char *ifname, uint8_t bssid_addr[]);

int get_ssid(const char *ifname, char *ssid, size_t ssidmax);

int get_channel_utilization(const char *ifname, uint64_t *last_channel_time, uint64_t *last_channel_time_busy);

int support_ht(const char *ifname);

int support_vht(const char *ifname);

#endif //DAWN_RSSI_H
