#ifndef __DAWN_TESTSTORAGE_H
#define __DAWN_TESTSTORAGE_H

#include "datastorage.h"

/*
** Contains declerations, etc needed across datastorage and its test harness,
** but not more widely.
*/
void ap_array_insert(ap *entry);

int ap_array_delete(ap *entry);

// Pretend a BEACON request to this target was sent at this time (test only)
void beacon_request_test_seed(struct dawn_mac client_mac, struct dawn_mac bssid_mac, int rssi, time_t when);

// Pretend the last BSS transition request for this client went from/to at this time (test only)
void kick_history_test_seed(struct dawn_mac client_mac, struct dawn_mac from_mac, struct dawn_mac to_mac, time_t when);

// Pretend the client associated at this time (test only)
void kick_cooldown_test_seed(struct dawn_mac client_addr, time_t when);

// Add one serving AP RSSI sample for the movement detector (test only)
void rssi_sample_test_add(struct dawn_mac client_addr, int rssi, time_t when);


#endif
