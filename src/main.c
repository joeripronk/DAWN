#include <libubus.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>
#include <syslog.h>

#include "memory_utils.h"
#include "datastorage.h"
#include "networksocket.h"
#include "ubus.h"
#include "dawn_uci.h"
#include "dawn_iwinfo.h"
#include "tcpsocket.h"
#include "crypto.h"

void daemon_shutdown();

void signal_handler(int sig);

struct sigaction signal_action;

// Set by the signal handler, which may only touch sig_atomic_t values.
// dawn_take_audit_request() is called from the uloop thread.
static volatile sig_atomic_t audit_requested = 0;

int dawn_take_audit_request(void) {
    int ret = audit_requested;

    audit_requested = 0;
    return ret;
}

void daemon_shutdown() {
    gcrypt_done();
    uci_clear();
    destroy_mutex();
}

void signal_handler(int sig) {
    switch (sig) {
        case SIGHUP:
            // The audit runs from the uloop thread, not in the handler
            audit_requested = 1;
            break;
        default:
            // Let uloop_run() return; the cleanup happens after it
            uloop_cancelled = true;
            break;
    }
}

int main(int argc, char **argv) {
    const char *ubus_socket = NULL;

    /* Load local config now so command line can override it */
    if (uci_init() < 0) {
        fprintf(stderr, "DAWN: failed to load the UCI configuration\n");
        return EXIT_FAILURE;
    }
    local_config = uci_get_local_config();

    int logdest = DAWNLOG_DEST_SYSLOG;

    int opt = getopt(argc, argv, "l:o:");

    while (opt != -1) {
        switch (opt) {
        case 'l':
            if (!strcmp(optarg, "info"))
                dawnlog_minlevel(DAWNLOG_INFO);
            else if (!strcmp(optarg, "trace"))
                dawnlog_minlevel(DAWNLOG_TRACE);
            else if (!strcmp(optarg, "debug"))
                dawnlog_minlevel(DAWNLOG_DEBUG);
            else
                dawnlog_warning("Unrecognised option for -l: %s\n", optarg);
        break;
        case 'o':
            if (!strcmp(optarg, "stdio"))
                logdest = DAWNLOG_DEST_STDIO;
            else if (!strcmp(optarg, "syslog"))
                logdest = DAWNLOG_DEST_SYSLOG;
            else
                dawnlog_warning("Unrecognised option for -o: %s\n", optarg);
            break;
        default: /* '?' */
            dawnlog_warning("Unrecognised option, aborting read of them\n");
            opt = -1;
            continue;
        }

        opt = getopt(argc, argv, "l:o:");
    }

    if (logdest == DAWNLOG_DEST_SYSLOG)
        openlog("dawn", LOG_CONS | LOG_PID, LOG_DAEMON);

    dawnlog_dest(logdest);

    dawnlog_info("DAWN instance built around %s on %s starting (pid %ld)...",
                 __TIME__, __DATE__, (long)getpid());

    // connect signals
    memset(&signal_action, 0, sizeof(signal_action));
    signal_action.sa_handler = signal_handler;
    sigemptyset(&signal_action.sa_mask);
    signal_action.sa_flags = 0;
    sigaction(SIGHUP, &signal_action, NULL);
    sigaction(SIGTERM, &signal_action, NULL);
    sigaction(SIGINT, &signal_action, NULL);

    network_config = uci_get_dawn_network();
    dawn_score_version_bump();

    // init crypto
    if (gcrypt_init() != 0) {
        dawnlog_error("DAWN: failed to initialise gcrypt\n");
        uci_clear();
        return EXIT_FAILURE;
    }
    gcrypt_set_enc_mode(network_config.enc_mode);
    // The cipher and its key are only needed when encryption is enabled.  Skip
    // both otherwise, so a malformed shared_key does not block startup with
    // use_symm_enc off (the key is unused in that case).
    if (network_config.use_symm_enc &&
            gcrypt_set_key_and_iv(network_config.shared_key, network_config.iv) != 0) {
        dawnlog_error("DAWN: failed to initialise encryption\n");
        // The mutexes are not initialised yet, so only release the UCI context.
        uci_clear();
        return EXIT_FAILURE;
    }

    timeout_config = uci_get_time_config();

    uci_get_dawn_hostapd_dir();
    uci_get_dawn_steering_ssids();

    if (init_mutex() != 0) {
        dawnlog_error("DAWN: failed to initialise the mutexes\n");
        // The mutexes are not initialised, so destroy_mutex() must not run;
        // release the cipher and UCI context that are already open.
        gcrypt_done();
        uci_clear();
        return EXIT_FAILURE;
    }

    switch (network_config.network_option) {
        case 0:
            if (init_socket_runopts(network_config.broadcast_ip, network_config.broadcast_port, 0) != 0) {
                dawnlog_error("DAWN: failed to initialise the network socket\n");
                goto fail;
            }
            break;
        case 1:
            if (init_socket_runopts(network_config.broadcast_ip, network_config.broadcast_port, 1) != 0) {
                dawnlog_error("DAWN: failed to initialise the network socket\n");
                goto fail;
            }
            break;
        default:
            break;
    }

    insert_macs_from_file();
    if (dawn_init_ubus(ubus_socket, hostapd_dir_glob) != 0) {
        dawnlog_error("DAWN: failed to initialise ubus\n");
        goto fail;
    }

    daemon_shutdown();

    return 0;

fail:
    close_socket();
    daemon_shutdown();
    return EXIT_FAILURE;
}
