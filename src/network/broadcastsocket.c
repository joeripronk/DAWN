#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>

#include "utils.h"
#include "broadcastsocket.h"

int setup_broadcast_socket(const char *_broadcast_ip, unsigned short _broadcast_port, struct sockaddr_in *addr) {
    int sock;
    int broadcast_permission;

    // Create socket
    if ((sock = socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP)) < 0) {
        dawnlog_error("Failed to create socket.\n");
        return -1;
    }

    // Allow multiple instances / a restart to share the port, as the multicast
    // socket does.
    int reuse = 1;
    if (setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
        dawnlog_perror("setsockopt:SO_REUSEADDR");
        close(sock);
        return -1;
    }

    // Allow broadcast
    broadcast_permission = 1;
    if (setsockopt(sock, SOL_SOCKET, SO_BROADCAST, (void *) &broadcast_permission,
                   sizeof(broadcast_permission)) < 0) {
        dawnlog_error("Failed to create socket.\n");
        close(sock);
        return -1;
    }

    // Constract addess
    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons(_broadcast_port);

    // inet_addr() returns INADDR_NONE for both errors and the valid limited
    // broadcast address 255.255.255.255; inet_pton() distinguishes them.
    if (inet_pton(AF_INET, _broadcast_ip, &addr->sin_addr) != 1) {
        dawnlog_error("Invalid broadcast address %s\n", _broadcast_ip);
        close(sock);
        return -1;
    }

    // Bind once: looping forever here would ignore SIGTERM on a bad address
    // or an unavailable port instead of letting startup fail cleanly.
    if (bind(sock, (struct sockaddr *) addr, sizeof(*addr)) < 0) {
        dawnlog_perror("bind()");
        close(sock);
        return -1;
    }
    return sock;
}