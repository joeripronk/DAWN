#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "utils.h"
#include "multicastsocket.h"

// based on: http://openbook.rheinwerk-verlag.de/linux_unix_programmierung/Kap11-018.htm

static struct ip_mreq command;

int setup_multicast_socket(const char *_multicast_ip, unsigned short _multicast_port, struct sockaddr_in *addr) {
    int loop = 1;
    int sock;

    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons (_multicast_port);

    // inet_addr() cannot tell an error from a valid address; inet_pton()
    // distinguishes them and lets us fail before bind() instead of after.
    if (inet_pton(AF_INET, _multicast_ip, &addr->sin_addr) != 1) {
        dawnlog_error("Wrong multicast address: %s\n", _multicast_ip);
        return -1;
    }

    // inet_pton() accepts any IPv4 address; only 224.0.0.0/4 is multicast.
    // Without this a unicast/broadcast address is only rejected later, at
    // IP_ADD_MEMBERSHIP, after the socket and bind have already succeeded.
    if ((addr->sin_addr.s_addr & htonl(0xf0000000)) != htonl(0xe0000000)) {
        dawnlog_error("Address %s is not in the multicast range 224.0.0.0/4\n", _multicast_ip);
        return -1;
    }

    if ((sock = socket(PF_INET, SOCK_DGRAM, 0)) == -1) {
        dawnlog_perror("socket()");
        return -1;
    }

    // allow multiple processes to use the same port
    loop = 1;
    if (setsockopt(sock,
                   SOL_SOCKET,
                   SO_REUSEADDR,
                   &loop, sizeof(loop)) < 0) {
        dawnlog_perror("setsockopt:SO_REUSEADDR");
        close(sock);
        return -1;
    }
    if (bind(sock,
             (struct sockaddr *) addr,
             sizeof(*addr)) < 0) {
        dawnlog_perror("bind");
        close(sock);
        return -1;
    }

    loop = 0;
    if (setsockopt(sock,
                   IPPROTO_IP,
                   IP_MULTICAST_LOOP,
                   &loop, sizeof(loop)) < 0) {
        dawnlog_perror("setsockopt:IP_MULTICAST_LOOP");
        close(sock);
        return -1;
    }

    // join multicast group
    command.imr_multiaddr.s_addr = addr->sin_addr.s_addr;
    command.imr_interface.s_addr = htonl (INADDR_ANY);
    if (setsockopt(sock,
                   IPPROTO_IP,
                   IP_ADD_MEMBERSHIP,
                   &command, sizeof(command)) < 0) {
        dawnlog_perror("setsockopt:IP_ADD_MEMBERSHIP");
        close(sock);
        return -1;
    }
    return sock;
}

int remove_multicast_socket(int socket) {
    if (setsockopt(socket,
                   IPPROTO_IP,
                   IP_DROP_MEMBERSHIP,
                   &command, sizeof(command)) < 0) {
        dawnlog_perror("setsockopt:IP_DROP_MEMBERSHIP");
        return -1;
    }
    return 0;
}
