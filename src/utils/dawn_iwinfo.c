#include <iwinfo.h>
#include <limits.h>

#include "mac_utils.h"
#include "datastorage.h"
#include "dawn_iwinfo.h"

char hostapd_dir_glob[HOSTAPD_DIR_LEN];



#define IWINFO_ESSID_MAX_SIZE    32

// One assoclist for all clients of an AP, see assoclist_begin()
static int assoc_batch_valid;
static int assoc_batch_len;
static char assoc_batch_buf[IWINFO_BUFSIZE] __attribute__((aligned(8)));

void assoclist_begin(struct dawn_mac bssid_addr) {
    char bssid_str[18];
    char ifname[NAME_MAX + 1] = {0};
    DIR *dirp;
    struct dirent *entry;

    assoc_batch_valid = 0;
    assoc_batch_len = 0;

    snprintf(bssid_str, sizeof(bssid_str), MACSTR, MAC2STR(bssid_addr.u8));

    dirp = opendir(hostapd_dir_glob);
    if (!dirp) {
        dawnlog_error("[RSSI INFO] Failed to open %s\n", hostapd_dir_glob);
        return;
    }

    // Find the interface which serves this BSSID
    while ((entry = readdir(dirp)) != NULL) {
        // Some filesystems report DT_UNKNOWN for Unix sockets
        if ((entry->d_type != DT_SOCK && entry->d_type != DT_UNKNOWN) ||
            strcmp(entry->d_name, "global") == 0)
            continue;

        const struct iwinfo_ops *iw = iwinfo_backend(entry->d_name);
        if (iw == NULL) {
            iwinfo_finish();
            continue;
        }

        char if_bssid[18] = {0};
        if (!iw->bssid(entry->d_name, if_bssid) && strcmp(if_bssid, bssid_str) == 0)
            snprintf(ifname, sizeof(ifname), "%s", entry->d_name);

        iwinfo_finish();

        if (ifname[0])
            break;
    }
    closedir(dirp);

    if (!ifname[0])
        return;

    const struct iwinfo_ops *iw = iwinfo_backend(ifname);
    if (iw != NULL && iw->assoclist(ifname, assoc_batch_buf, &assoc_batch_len) == 0 && assoc_batch_len > 0)
        assoc_batch_valid = 1;
    iwinfo_finish();
}

int assoclist_entry(struct dawn_mac client_addr, int *signal, int *thr) {
    if (!assoc_batch_valid)
        return 0;

    for (int i = 0; i + sizeof(struct iwinfo_assoclist_entry) <= assoc_batch_len; i += sizeof(struct iwinfo_assoclist_entry)) {
        struct iwinfo_assoclist_entry *e = (struct iwinfo_assoclist_entry *)&assoc_batch_buf[i];

        if (mac_is_equal(client_addr.u8, e->mac)) {
            if (signal)
                *signal = e->signal;
            if (thr)
                *thr = e->thr;
            return 1;
        }
    }

    return 0;
}

int assoclist_rates(struct dawn_mac client_addr, float *rx_rate, float *tx_rate) {
    if (!assoc_batch_valid)
        return 0;

    for (int i = 0; i + sizeof(struct iwinfo_assoclist_entry) <= assoc_batch_len; i += sizeof(struct iwinfo_assoclist_entry)) {
        struct iwinfo_assoclist_entry *e = (struct iwinfo_assoclist_entry *)&assoc_batch_buf[i];

        if (mac_is_equal(client_addr.u8, e->mac)) {
            if (rx_rate)
                *rx_rate = e->rx_rate.rate / 1000.0;
            if (tx_rate)
                *tx_rate = e->tx_rate.rate / 1000.0;
            return 1;
        }
    }

    return 0;
}

void assoclist_end(void) {
    assoc_batch_valid = 0;
    assoc_batch_len = 0;
}

int get_bssid(const char *ifname, uint8_t bssid_addr[]) {
    const struct iwinfo_ops *iw;
    if (strcmp(ifname, "global") == 0)
        return 0;
    iw = iwinfo_backend(ifname);

    char buf[18] = { 0 };

    if (iw == NULL || iw->bssid(ifname, buf))
        snprintf(buf, sizeof(buf), "00:00:00:00:00:00");

    hwaddr_aton(buf,bssid_addr);
    iwinfo_finish();

    return 0;
}

int get_ssid(const char *ifname, char* ssid, size_t ssidmax) {
    const struct iwinfo_ops *iw;
    char buf[IWINFO_ESSID_MAX_SIZE+1] = { 0 };

    // The callers pass a buffer of ssidmax + 1 bytes
    if (ssidmax)
        ssid[0] = '\0';

    if (strcmp(ifname, "global") == 0)
        return 0;
    iw = iwinfo_backend(ifname);
    if (iw == NULL || iw->ssid(ifname, buf))
        memset(buf, 0, sizeof(buf));

    if (ssidmax) {
        strncpy(ssid, buf, ssidmax);
        ssid[ssidmax] = '\0';
    }
    iwinfo_finish();
    return 0;
}

int get_channel_utilization(const char *ifname, uint64_t *last_channel_time, uint64_t *last_channel_time_busy) {

    int len;
    const struct iwinfo_ops *iw;
    char buf[IWINFO_BUFSIZE] __attribute__((aligned(8)));
    struct iwinfo_survey_entry *e;
    int ret = 0;
    if (strcmp(ifname, "global") == 0)
        return 0;
    iw = iwinfo_backend(ifname);

    int freq;
    if (iw == NULL || iw->frequency(ifname, &freq))
    {
        iwinfo_finish();
        return 0;
    }

    if (iw->survey(ifname, buf, &len))
    {
        dawnlog_warning("Survey not possible!\n");
        iwinfo_finish();
        return 0;
    }
    else if (len <= 0)
    {
        dawnlog_warning("No survey results\n");
        iwinfo_finish();
        return 0;
    }

    for (int i = 0, x = 1; i + sizeof(struct iwinfo_survey_entry) <= len; i += sizeof(struct iwinfo_survey_entry), x++)
    {
        e = (struct iwinfo_survey_entry *) &buf[i];

        if(e->mhz == freq)
        {
            uint64_t dividend;
            uint64_t divisor;

            if (e->active_time >= *last_channel_time && e->busy_time >= *last_channel_time_busy)
            {
                dividend = e->busy_time - *last_channel_time_busy;
                divisor = e->active_time - *last_channel_time;
            }
            else
            {
                // Counters went backwards (eg the interface was reset): start over
                dawnlog_debug("Survey counters went backwards for %s, starting over\n", ifname);
                dividend = e->busy_time;
                divisor = e->active_time;
            }

            *last_channel_time = e->active_time;
            *last_channel_time_busy = e->busy_time;

            if(divisor)
                ret = (int)((double)dividend * 255.0 / (double)divisor);

            break;
        }
    }

    iwinfo_finish();
    return ret;
}

#define DAWN_HTMODES_HT (IWINFO_HTMODE_HT20 | IWINFO_HTMODE_HT40)
#define DAWN_HTMODES_VHT (IWINFO_HTMODE_VHT20 | IWINFO_HTMODE_VHT40 | IWINFO_HTMODE_VHT80 | \
                          IWINFO_HTMODE_VHT80_80 | IWINFO_HTMODE_VHT160)

int support_ht(const char *ifname) {
    const struct iwinfo_ops *iw;
    if (strcmp(ifname, "global") == 0)
        return 0;
    iw = iwinfo_backend(ifname);
    int htmodes = 0;

    if (iw == NULL || iw->htmodelist(ifname, &htmodes))
    {
        dawnlog_debug("No HT mode information available\n");
        iwinfo_finish();
        return 0;
    }

    int ret = htmodes & DAWN_HTMODES_HT ? 1 : 0;
    iwinfo_finish();
    return ret;
}

int support_vht(const char *ifname) {
    const struct iwinfo_ops *iw;
    if (strcmp(ifname, "global") == 0)
        return 0;
    iw = iwinfo_backend(ifname);
    int htmodes = 0;

    if (iw == NULL || iw->htmodelist(ifname, &htmodes))
    {
        dawnlog_error("No VHT mode information available\n");
        iwinfo_finish();
        return 0;
    }

    int ret = htmodes & DAWN_HTMODES_VHT ? 1 : 0;
    iwinfo_finish();
    return ret;
}
