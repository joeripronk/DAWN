#include <libubox/usock.h>
#include <arpa/inet.h>
#include <inttypes.h>
#include <netdb.h>
#include <ifaddrs.h>

#include "memory_utils.h"
#include "msghandler.h"
#include "crypto.h"
#include "datastorage.h"
#include "tcpsocket.h"

#define STR_EVAL(x) #x
#define STR_QUOTE(x) STR_EVAL(x)

#define HEADER_SIZE sizeof(uint32_t)
#define MAX_MSG_LEN (1024 * 1024)
#define PING_STR "ping"
#define PONG_STR "pong"
#define PING_SIZE (strlen(PING_STR)+1)
#define PONG_SIZE (strlen(PONG_STR)+1)

LIST_HEAD(tcp_sock_list);
LIST_HEAD(cli_list);

struct network_con_s *tcp_list_contains_address(const struct sockaddr_storage *entry);
static int con_dial(struct network_con_s *con);

/* Render an address (either family) and extract the port, for logging */
static const char *addr_to_str(const struct sockaddr_storage *ss, char *buf,
                               size_t len, uint16_t *port) {
    if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)ss;
        inet_ntop(AF_INET6, &s6->sin6_addr, buf, len);
        if (port)
            *port = ntohs(s6->sin6_port);
    } else {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)ss;
        inet_ntop(AF_INET, &s4->sin_addr, buf, len);
        if (port)
            *port = ntohs(s4->sin_port);
    }
    return buf;
}

/* Render peer IP:port for logs; buf should be at least PEER_BUF_LEN */
static const char *peer_to_str(const struct sockaddr_storage *ss, char *buf, size_t len) {
    char ip[INET6_ADDRSTRLEN] = "?";
    uint16_t port = 0;

    addr_to_str(ss, ip, sizeof(ip), &port);
    snprintf(buf, len, "%s:%u", ip, port);
    return buf;
}

static const char *con_peer_str(const struct network_con_s *con, char *buf, size_t len) {
    if (con->connected)
        return peer_to_str(&con->sock_addr, buf, len);

    const char *addr = con->cur_addr < con->naddrs ? con->addrs[con->cur_addr] : con->addrs[0];
    snprintf(buf, len, "%s:%d", addr, con->port);
    return buf;
}

/* Enough for a scoped IPv6 address (DAWN_CON_ADDR_LEN) plus ":port" and NUL */
#define PEER_BUF_LEN (DAWN_CON_ADDR_LEN + 8)

static struct uloop_fd server;
/* Preallocated slot for the next accepted connection (server_cb is single-threaded). */
static struct client *next_client = NULL;

enum socket_read_status {
    READ_STATUS_READY,
    READ_STATUS_COMMENCED,
    READ_STATUS_COMPLETE
};

struct client {
    struct list_head list;
    struct sockaddr_storage sin;

    struct ustream_fd s;
    int ctr;
    int counter;
    char *str; // message buffer
    enum socket_read_status state; // messge read state
    uint32_t final_len; // full message length
    uint32_t curr_len; // bytes read so far
    time_t time_alive;
    struct uloop_timeout close_timer; // deferred close from notify_read
};

static void client_close(struct ustream *s, const char *reason) {
    dawnlog_debug_func("Entering...");

    struct client *cl = container_of(s, struct client, s.stream);
    char pbuf[PEER_BUF_LEN];

    dawnlog_info("Client connection %s closed (%s, pending: %d)\n",
                 peer_to_str(&cl->sin, pbuf, sizeof(pbuf)), reason, s->w.data_bytes);
    uloop_timeout_cancel(&cl->close_timer);
    if (cl->str)
        dawn_free(cl->str);
    ustream_free(s);
    dawn_unregmem(s);
    close(cl->s.fd.fd);
    list_del(&cl->list);
    dawn_free(cl);
    cl = NULL;
}

// libubox forbids freeing a ustream from its notify_read callback: the core
// continues using it after the callback returns.  Close on the next uloop tick.
static void client_close_timer_cb(struct uloop_timeout *t) {
    struct client *cl = container_of(t, struct client, close_timer);
    client_close(&cl->s.stream, "protocol error");
}

static void client_close_deferred(struct client *cl) {
    if (cl->close_timer.pending)
        return;
    uloop_timeout_set(&cl->close_timer, 0);
}

static void client_notify_write(struct ustream *s, int bytes) {
    return;
}


static void client_notify_state(struct ustream *s) {
    dawnlog_debug_func("Entering...");

    if (!s->write_error && !s->eof)
        return;

    client_close(s, s->write_error ? "write error" : "EOF");
}

static void client_to_server_close_entry(struct network_con_s *con) {
    if (con->connected) {
        ustream_free(&con->stream.stream);
        dawn_unregmem(&con->stream.stream);
    } else {
        // A connection attempt in flight still has con->fd registered with uloop.
        uloop_fd_delete(&con->fd);
    }

    close(con->fd.fd);
    list_del(&con->list);
    dawn_free(con);
}

static void client_to_server_close(struct ustream *s, const char *reason) {
    struct network_con_s *con = container_of(s, struct network_con_s, stream.stream);
    char pbuf[PEER_BUF_LEN];

    dawnlog_debug_func("Entering...");

    dawnlog_info("Connection to server %s closed (%s, pending: %d)\n",
                 con_peer_str(con, pbuf, sizeof(pbuf)), reason, s->w.data_bytes);
    client_to_server_close_entry(con);
}

static void client_to_server_state(struct ustream *s) {
    dawnlog_debug_func("Entering...");

    if (!s->write_error && !s->eof)
        return;

    client_to_server_close(s, s->write_error ? "write error" : "EOF");
}

static void client_read_cb(struct ustream *s, int bytes) {
    struct client *cl = container_of(s, struct client, s.stream);

    dawnlog_debug_func("Entering...");

    if (cl->close_timer.pending)
        return;

    while(1) {
        if (cl->state == READ_STATUS_READY)
        {
            dawnlog_debug("tcp_socket: commencing message...\n");
            cl->str = dawn_malloc(HEADER_SIZE);
            if (!cl->str) {
                dawnlog_error("not enough memory (" STR_QUOTE(__LINE__) ")\n");
                break;
            }

            uint32_t avail_len = ustream_pending_data(s, false);

            if (avail_len < HEADER_SIZE){//ensure recv sizeof(uint32_t)
                dawnlog_debug("not complete msg, len:%d\n", avail_len);
                dawn_free(cl->str);
                cl->str = NULL;
                break;
            }

            if (ustream_read(s, cl->str, HEADER_SIZE) != HEADER_SIZE) // read msg length bytes
            {
                dawnlog_error("msg length read failed\n");
                dawn_free(cl->str);
                cl->str = NULL;
                break;
            }

            cl->curr_len += HEADER_SIZE;
            cl->final_len = ntohl(*(uint32_t *)cl->str);

            if (cl->final_len <= HEADER_SIZE || cl->final_len > MAX_MSG_LEN) {
                dawnlog_error("implausible message length %" PRIu32 ", closing connection\n", cl->final_len);
                client_close_deferred(cl);
                return;
            }

            // On failure, dawn_realloc returns a null pointer. The original pointer str
            // remains valid and may need to be deallocated.
            // One spare byte keeps the message NUL terminated for the handlers.
            char *str_tmp = dawn_realloc(cl->str, cl->final_len + 1);
            if (!str_tmp) {
                // The length header was already consumed, so the stream cannot
                // be resynchronised by reading again: dropping the connection
                // is the only safe outcome, otherwise the next message would
                // be framed from the middle of this one.
                dawnlog_error("not enough memory (%" PRIu32 " @ " STR_QUOTE(__LINE__) ")\n", cl->final_len);
                dawn_free(cl->str);
                cl->str = NULL;
                client_close_deferred(cl);
                return;
            }

            cl->str = str_tmp;
            str_tmp = NULL; // Aboutt o go out of scope, but just in case it gets moved around...
            cl->state = READ_STATUS_COMMENCED;
        }

        if (cl->state == READ_STATUS_COMMENCED)
        {
            dawnlog_debug("tcp_socket: reading message...\n");
            uint32_t read_len = ustream_pending_data(s, false);

            if (read_len == 0)
                break;

            if (read_len > (cl->final_len - cl->curr_len))
                    read_len = cl->final_len - cl->curr_len;

            dawnlog_debug("tcp_socket: reading %" PRIu32 " bytes to add to %" PRIu32 " of %" PRIu32 "...\n",
                    read_len, cl->curr_len, cl->final_len);

            uint32_t this_read = ustream_read(s, cl->str + cl->curr_len, read_len);
            cl->curr_len += this_read;
            dawnlog_debug("tcp_socket: ...and we're back, now have %" PRIu32 " bytes\n", cl->curr_len);
            if (cl->curr_len == cl->final_len){//ensure recv final_len bytes.
                // Full message now received
                cl->str[cl->final_len] = '\0';
                cl->state = READ_STATUS_COMPLETE;
                dawnlog_debug("tcp_socket: message completed\n");
            }
        }

        if (cl->state == READ_STATUS_COMPLETE)
        {
            dawnlog_debug("tcp_socket: processing message...\n");

            /* received pong */
            if (cl->final_len == HEADER_SIZE + PONG_SIZE && memcmp(cl->str + HEADER_SIZE, PONG_STR, PONG_SIZE) == 0) {
                char abuf[INET6_ADDRSTRLEN];
                uint16_t aport;

                addr_to_str(&cl->sin, abuf, sizeof(abuf), &aport);
                dawnlog_info("Server: received pong from %s:%u, now=%d\n", abuf, aport, (int)time(0));
                goto process_done;
            }

            if (network_config.use_symm_enc) {
                char *dec = gcrypt_decrypt_msg(cl->str + HEADER_SIZE, cl->final_len - HEADER_SIZE);//len of str is final_len
                if (!dec) {
                    dawnlog_error("could not decrypt message, closing connection\n");
                    client_close_deferred(cl);
                    return;
                }
                handle_network_msg(dec);
                dawn_free(dec);
                dec = NULL;
            } else {
                handle_network_msg(cl->str + HEADER_SIZE);//len of str is final_len
            }

process_done:
            cl->state = READ_STATUS_READY;
            cl->curr_len = 0;
            cl->final_len = 0;
            dawn_free(cl->str);
            cl->str = NULL;
            cl->time_alive = time(0);
        }
    }

    dawnlog_debug("tcp_socket: leaving\n");
    return;
}

/* Is the peer link-local, or a unicast address within a prefix which is
 * directly attached to a local interface? An off-link attacker can spoof
 * such a source address but can never complete a TCP handshake with it,
 * because the return path leads back to the local link. */
static int peer_is_local(const struct sockaddr_storage *peer) {
    struct in_addr a4 = { 0 };
    const struct in6_addr *a6 = NULL;
    struct ifaddrs *ifa0, *ifa;
    int ok = 0;

    if (peer->ss_family == AF_INET6) {
        const struct sockaddr_in6 *p6 = (const struct sockaddr_in6 *)peer;

        if (IN6_IS_ADDR_LINKLOCAL(&p6->sin6_addr))
            return 1;
        if (IN6_IS_ADDR_V4MAPPED(&p6->sin6_addr))
            memcpy(&a4, &p6->sin6_addr.s6_addr[12], 4);
        else
            a6 = &p6->sin6_addr;
    } else if (peer->ss_family == AF_INET) {
        a4 = ((const struct sockaddr_in *)peer)->sin_addr;
    } else {
        return 0;
    }

    if (getifaddrs(&ifa0) < 0)
        return 0;

    for (ifa = ifa0; ifa && !ok; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || !ifa->ifa_netmask)
            continue;

        if (!a6 && ifa->ifa_addr->sa_family == AF_INET) {
            struct sockaddr_in *ia = (struct sockaddr_in *)ifa->ifa_addr;
            struct sockaddr_in *im = (struct sockaddr_in *)ifa->ifa_netmask;

            if ((a4.s_addr & im->sin_addr.s_addr) ==
                (ia->sin_addr.s_addr & im->sin_addr.s_addr))
                ok = 1;
        } else if (a6 && ifa->ifa_addr->sa_family == AF_INET6) {
            struct sockaddr_in6 *ia = (struct sockaddr_in6 *)ifa->ifa_addr;
            struct sockaddr_in6 *im = (struct sockaddr_in6 *)ifa->ifa_netmask;
            int i;

            for (i = 0; i < 16; i++) {
                if ((a6->s6_addr[i] & im->sin6_addr.s6_addr[i]) !=
                    (ia->sin6_addr.s6_addr[i] & im->sin6_addr.s6_addr[i]))
                    break;
            }
            if (i == 16)
                ok = 1;
        }
    }
    freeifaddrs(ifa0);
    return ok;
}

static void server_cb(struct uloop_fd *fd, unsigned int events) {
    struct client *cl; //MUSTDO: check free() of this
    unsigned int sl = sizeof(struct sockaddr_storage);
    int sfd;

    dawnlog_debug_func("Entering...");

    if (!next_client) {
        next_client = dawn_calloc(1, sizeof(*next_client));
        if (next_client)
            next_client->close_timer.cb = client_close_timer_cb;
    }
    if (!next_client) {
        dawnlog_error("Not enough memory for incoming connection\n");
        return;
    }

    cl = next_client;

    sfd = accept(server.fd, (struct sockaddr *) &cl->sin, &sl);
    if (sfd < 0) {
        dawnlog_error("Accept failed\n");
        return;
    }

    if (network_config.tcp_local && !peer_is_local(&cl->sin)) {
        char pbuf[PEER_BUF_LEN];

        dawnlog_warning("Rejecting non-local connection from %s\n",
                        peer_to_str(&cl->sin, pbuf, sizeof(pbuf)));
        close(sfd);
        return;
    }

    cl->s.stream.string_data = 1;
    cl->s.stream.notify_read = client_read_cb;
    cl->s.stream.notify_state = client_notify_state;
    cl->s.stream.notify_write = client_notify_write;
    cl->time_alive = time(0);
    list_add(&cl->list, &cli_list);
    ustream_fd_init(&cl->s, sfd);
    // Bound the write queue: a peer that stops reading would otherwise grow it
    // without limit until check_timeout() closes the link.
    cl->s.stream.w.max_buffers = 16;
    dawn_regmem(&cl->s);
    next_client = NULL;
    char pbuf[PEER_BUF_LEN];
    dawnlog_info("New connection from %s\n", peer_to_str(&cl->sin, pbuf, sizeof(pbuf)));
}

int run_server(char *ipv4, int port) {
    dawnlog_debug("Adding socket!\n");
    char port_str[12];
    snprintf(port_str, sizeof(port_str), "%d", port);

    /* To accept IPv6 peers, listen on the v6 wildcard (dual-stack)
     * instead of the Legacy IP default, unless the user configured
     * something explicit. */
    if (network_config.tcp_local && !strcmp(ipv4, "0.0.0.0"))
        ipv4 = "::";

    server.cb = server_cb;
    server.fd = usock(USOCK_TCP | USOCK_SERVER | USOCK_NUMERIC, ipv4, port_str);
    if (server.fd < 0) {
        dawnlog_perror("usock(%s:%s)", ipv4, port_str);
        return 1;
    }

    uloop_fd_add(&server, ULOOP_READ);

    return 0;
}

static void client_ping_read_cb(struct ustream *s, int bytes) {
    int len;
    char buf[2048];
    uint32_t ping_len = HEADER_SIZE + PING_SIZE;
    uint32_t msg_len;

    dawnlog_debug_func("Entering...");

    // Wait for a complete ping: consuming a partial one would desynchronise the stream
    if (ustream_pending_data(s, false) < ping_len)
        return;

    len = ustream_read(s, buf, ping_len);
    memcpy(&msg_len, buf, HEADER_SIZE);

    struct network_con_s *con = container_of(s, struct network_con_s, stream.stream);
    char pbuf[PEER_BUF_LEN];
    const char *peer = con_peer_str(con, pbuf, sizeof(pbuf));

    /* client received ping, send pong back */
    if (len == ping_len && ntohl(msg_len) == ping_len && memcmp(buf + HEADER_SIZE, PING_STR, PING_SIZE) == 0) {
        int len_ustream;
        const char *msg = PONG_STR;
        size_t msglen = PONG_SIZE;
        uint32_t final_len = msglen + HEADER_SIZE;
        char final_str[HEADER_SIZE + PONG_SIZE];
        uint32_t msg_header = htonl(final_len);

        dawnlog_info("Client: received ping from %s, now=%d\n", peer, (int)time(0));
        con->time_alive = time(0);

        memcpy(final_str, &msg_header, HEADER_SIZE);
        memcpy(final_str + HEADER_SIZE, msg, msglen);
        len_ustream = ustream_write(&con->stream.stream, final_str, final_len, 0);
        if (len_ustream <= 0) {
            dawnlog_error("Ustream error(" STR_QUOTE(__LINE__) ")!\n");
            //ERROR HANDLING!
            if (con->stream.stream.write_error) {
                dawnlog_warning("Failed to send pong to %s\n", peer);
                client_to_server_close_entry(con);
            }
        }

    } else {
        // Ping frames are binary (a length header plus payload): log a bounded
        // hex preview rather than interpreting peer bytes as a C string.
        char hex[3 * 16 + 1];
        size_t n = len < 16 ? (size_t)len : 16;
        for (size_t i = 0; i < n; i++)
            snprintf(hex + i * 3, sizeof(hex) - i * 3, "%02x ", (unsigned char)buf[i]);
        dawnlog_error("Unexpected ping frame of %d bytes from %s, first bytes: %s\n",
                      len, peer, hex);
    }

}

static void connect_cb(struct uloop_fd *f, unsigned int events) {

    struct network_con_s *entry = container_of(f, struct network_con_s, fd);
    char pbuf[PEER_BUF_LEN];
    const char *peer = con_peer_str(entry, pbuf, sizeof(pbuf));

    dawnlog_debug_func("Entering...");

    if (f->eof || f->error) {
        uloop_fd_delete(&entry->fd);
        close(entry->fd.fd);
        while (++entry->cur_addr < entry->naddrs) {
            dawnlog_info("Connection to %s failed (%s), trying %s:%d\n",
                         peer, f->eof ? "EOF" : "ERROR",
                         entry->addrs[entry->cur_addr], entry->port);
            peer = con_peer_str(entry, pbuf, sizeof(pbuf));
            if (con_dial(entry) == 0)
                return;
        }
        dawnlog_warning("Connection to %s failed (%s)\n", peer, f->eof ? "EOF" : "ERROR");
        list_del(&entry->list);
        dawn_free(entry);
        entry = NULL;
        return;
    }

    dawnlog_info("Connection to %s established\n", con_peer_str(entry, pbuf, sizeof(pbuf)));
    uloop_fd_delete(&entry->fd);

    entry->stream.stream.notify_read = client_ping_read_cb;
    entry->stream.stream.notify_state = client_to_server_state;

    ustream_fd_init(&entry->stream, entry->fd.fd);
    entry->stream.stream.w.max_buffers = 16;
    dawn_regmem(&entry->stream);

    entry->connected = 1;
}

/* Dial the current candidate address of a connection entry. Returns 0
 * if a connection attempt is in flight, -1 if the address was unusable. */
static int con_dial(struct network_con_s *con) {
    struct addrinfo hints = {
        .ai_family = AF_UNSPEC,
        .ai_socktype = SOCK_STREAM,
        .ai_flags = AI_NUMERICHOST | AI_NUMERICSERV,
    };
    struct addrinfo *res = NULL;
    char *addr = con->addrs[con->cur_addr];
    char port_str[12];

    snprintf(port_str, sizeof(port_str), "%d", con->port);

    if (getaddrinfo(addr, port_str, &hints, &res) || !res) {
        dawnlog_warning("Failed to parse peer address '%s' for port %d\n", addr, con->port);
        return -1;
    }

    memset(&con->sock_addr, 0, sizeof(con->sock_addr));
    memcpy(&con->sock_addr, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);

    con->fd.fd = usock(USOCK_TCP | USOCK_NONBLOCK, addr, port_str);
    if (con->fd.fd < 0)
        return -1;

    con->fd.cb = connect_cb;
    uloop_fd_add(&con->fd, ULOOP_WRITE | ULOOP_EDGE_TRIGGER);

    dawnlog_info("New TCP connection to %s:%d\n", addr, con->port);
    con->time_alive = time(0);
    return 0;
}

int add_tcp_connection_list(char (*addrs)[DAWN_CON_ADDR_LEN], int naddrs, int port) {
    struct network_con_s *con, *tmp = NULL;
    int i, j;

    dawnlog_debug_func("Entering...");

    if (naddrs < 1)
        return -1;
    if (naddrs > DAWN_CON_MAX_ADDRS)
        naddrs = DAWN_CON_MAX_ADDRS;

    /* An entry for this peer may exist under any of its addresses */
    list_for_each_entry(con, &tcp_sock_list, list) {
        for (i = 0; i < naddrs && !tmp; i++)
            for (j = 0; j < con->naddrs && !tmp; j++)
                if (con->port == port && !strcmp(con->addrs[j], addrs[i]))
                    tmp = con;
        if (tmp)
            break;
    }

    if (tmp != NULL) {
        if (tmp->connected == true)
        {
            return 0;
        } else {
            // Delete already existing entry.  Its fd may still be registered
            // with uloop while the connection attempt is in progress.
            uloop_fd_delete(&tmp->fd);
            close(tmp->fd.fd);
            list_del(&tmp->list);
            dawn_free(tmp);
            tmp = NULL;
        }
    }

    struct network_con_s *tcp_entry = dawn_calloc(1, sizeof(struct network_con_s));
    if (!tcp_entry)
        return -1;

    tcp_entry->port = port;
    tcp_entry->naddrs = naddrs;
    for (i = 0; i < naddrs; i++) {
        strncpy(tcp_entry->addrs[i], addrs[i], DAWN_CON_ADDR_LEN - 1);
        tcp_entry->addrs[i][DAWN_CON_ADDR_LEN - 1] = 0;
    }

    while (tcp_entry->cur_addr < tcp_entry->naddrs) {
        if (con_dial(tcp_entry) == 0) {
            list_add(&tcp_entry->list, &tcp_sock_list);
            return 0;
        }
        tcp_entry->cur_addr++;
    }

    dawn_free(tcp_entry);
    return -1;
}

int add_tcp_connection(char *ipv4, int port) {
    char addrs[1][DAWN_CON_ADDR_LEN];

    strncpy(addrs[0], ipv4, DAWN_CON_ADDR_LEN - 1);
    addrs[0][DAWN_CON_ADDR_LEN - 1] = 0;

    return add_tcp_connection_list(addrs, 1, port);
}

void send_tcp(char *msg) {
    dawnlog_debug_func("Entering...");

    if (dawnlog_showing(DAWNLOG_DEBUG))
        print_tcp_array();

    struct network_con_s *con, *tmp;

    // The payload is the message, or its encrypted form
    size_t msglen = strlen(msg) + 1;
    const char *payload = msg;
    int payload_len = msglen;
    char *encrypted = NULL;

    if (network_config.use_symm_enc) {
        encrypted = gcrypt_encrypt_msg(msg, msglen, &payload_len);
        if (!encrypted) {
            dawnlog_error("Ustream error: not enough memory (" STR_QUOTE(__LINE__) ")\n");
            return;
        }
        payload = encrypted;
    }

    uint32_t final_len = payload_len + sizeof(final_len);
    if (final_len > MAX_MSG_LEN) {
        // The receiver drops anything above MAX_MSG_LEN and closes the link;
        // do not send it and lose the peer silently.
        if (encrypted)
            dawn_free(encrypted);
        dawnlog_warning("Message too large (%" PRIu32 " bytes), skipping\n", final_len);
        return;
    }
    char *final_str = dawn_malloc(final_len);
    if (!final_str) {
        if (encrypted)
            dawn_free(encrypted);
        dawnlog_error("Ustream error: not enough memory (" STR_QUOTE(__LINE__) ")\n");
        return;
    }

    uint32_t msg_header = htonl(final_len);
    memcpy(final_str, &msg_header, sizeof(final_len));
    memcpy(final_str + sizeof(final_len), payload, payload_len);

    if (encrypted) {
        dawn_free(encrypted);
        encrypted = NULL;
    }

    list_for_each_entry_safe(con, tmp, &tcp_sock_list, list)
    {
        if (con->connected) {
            int len_ustream = ustream_write(&con->stream.stream, final_str, final_len, 0);
            dawnlog_debug("Ustream send: %d\n", len_ustream);
            // A short write leaves the peer's length-prefixed stream out of sync.
            if (len_ustream != (int)final_len) {
                char pbuf[PEER_BUF_LEN];
                dawnlog_warning("Failed to send to %s: wrote %d of %u bytes\n",
                                con_peer_str(con, pbuf, sizeof(pbuf)), len_ustream, final_len);
                client_to_server_close_entry(con);
            }
        }
    }

    dawn_free(final_str);
    final_str = NULL;
}

void server_to_clients_ping(void)
{
    struct client *cl, *tmp;
    const char *msg = PING_STR;
    size_t msglen = PING_SIZE;
    uint32_t final_len = msglen + HEADER_SIZE;
    char final_str[HEADER_SIZE + PING_SIZE];
    uint32_t msg_header = htonl(final_len);
    memcpy(final_str, &msg_header, HEADER_SIZE);
    memcpy(final_str + HEADER_SIZE, msg, msglen);

    list_for_each_entry_safe(cl, tmp, &cli_list, list)
    {
        int len_ustream = ustream_write(&cl->s.stream, final_str, final_len, 0);
        if (len_ustream != (int)final_len) {
            char pbuf[PEER_BUF_LEN];
            dawnlog_warning("Failed to send ping to %s: wrote %d of %u bytes\n",
                            peer_to_str(&cl->sin, pbuf, sizeof(pbuf)), len_ustream, final_len);
            client_close(&cl->s.stream, "ping write failed");
        }
    }
}

void check_timeout(int timeout) {
    struct client *cl, *tmp;
    time_t now = time(0);
    list_for_each_entry_safe(cl, tmp, &cli_list, list)
    {
        if (now - cl->time_alive > timeout || now - cl->time_alive < -timeout) {
            char pbuf[PEER_BUF_LEN];
            dawnlog_info("Closing idle client connection %s (%d s)\n",
                         peer_to_str(&cl->sin, pbuf, sizeof(pbuf)), (int)(now - cl->time_alive));
            client_close(&cl->s.stream, "timeout");
        }
    }

    struct network_con_s *con, *tmp_con;
    now = time(0);
    list_for_each_entry_safe(con, tmp_con, &tcp_sock_list, list)
    {
        if (now - con->time_alive > timeout || now - con->time_alive < -timeout) {
            char pbuf[PEER_BUF_LEN];
            dawnlog_info("Closing idle server connection %s (%d s)\n",
                         con_peer_str(con, pbuf, sizeof(pbuf)), (int)(now - con->time_alive));
            client_to_server_close_entry(con);
        }
    }
}

static int sockaddr_equal(const struct sockaddr_storage *a,
                          const struct sockaddr_storage *b) {
    if (a->ss_family != b->ss_family)
        return 0;

    if (a->ss_family == AF_INET6) {
        const struct sockaddr_in6 *a6 = (const struct sockaddr_in6 *)a;
        const struct sockaddr_in6 *b6 = (const struct sockaddr_in6 *)b;

        return !memcmp(&a6->sin6_addr, &b6->sin6_addr, sizeof(a6->sin6_addr)) &&
               a6->sin6_scope_id == b6->sin6_scope_id;
    }

    return ((const struct sockaddr_in *)a)->sin_addr.s_addr ==
           ((const struct sockaddr_in *)b)->sin_addr.s_addr;
}

struct network_con_s* tcp_list_contains_address(const struct sockaddr_storage *entry) {
    struct network_con_s *con;

    dawnlog_debug_func("Entering...");

    list_for_each_entry(con, &tcp_sock_list, list)
    {
        if (sockaddr_equal(entry, &con->sock_addr))
        {
            return con;
        }
    }
    return NULL;
}

void print_tcp_array() {
    struct network_con_s *con;
    dawnlog_debug("--------Connections------\n");
    list_for_each_entry(con, &tcp_sock_list, list)
    {
        char abuf[INET6_ADDRSTRLEN];
        uint16_t aport;

        addr_to_str(&con->sock_addr, abuf, sizeof(abuf), &aport);
        dawnlog_debug("Connecting to %s:%u, Connected: %s\n", abuf, aport, con->connected ? "True" : "False");
    }
    dawnlog_debug("------------------\n");
}
