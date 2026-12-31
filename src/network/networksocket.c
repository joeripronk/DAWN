#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <errno.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/eventfd.h>
#include <libubox/blobmsg_json.h>
#include <libubox/uloop.h>

#include "utils.h"
#include "memory_utils.h"
#include "multicastsocket.h"
#include "broadcastsocket.h"
#include "msghandler.h"
#include "crypto.h"
#include "datastorage.h"
#include "networksocket.h"


/* Network Defines */
// The largest UDP payload.  A client table of a BSS with a few stations is
// already larger than the 2048 bytes this used to be.
#define MAX_RECV_STRING 65536

/* Network Attributes */
static int sock;
static struct sockaddr_in addr;
static const char *ip;
static unsigned short port;
static char *recv_string;
static int recv_string_len;
static int multicast_socket;

static pthread_mutex_t send_mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * Messages received on the UDP socket are handled in the uloop thread, not in
 * the receive thread: the handlers update shared state (UCI configuration,
 * client and probe arrays) which the rest of DAWN reads without locks.
 */
#define MAX_QUEUED_MSGS 1024

struct queued_msg {
    struct queued_msg* next;
    char* msg;
};

static struct queued_msg* queue_head;
static struct queued_msg* queue_tail;
static int queue_count;
static pthread_mutex_t queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static int wake_fd = -1;
static bool queue_attached;

// The receive thread is stopped and joined when the socket is closed
static pthread_t sniffer_thread;
static int sniffer_started;
static atomic_bool receive_stopping;

static void network_queue_cb(struct uloop_fd* fd, unsigned int events);

static struct uloop_fd queue_fd = {
    .cb = network_queue_cb
};

// Hand a received message to the uloop thread.  The receive thread only
// copies it, so it never touches the shared data structures.
static void network_queue_post(const char* msg) {
    if (wake_fd < 0)
        return;

    struct queued_msg* q = dawn_malloc(sizeof(*q));
    if (!q)
        return;

    size_t len = strlen(msg) + 1;
    q->msg = dawn_malloc(len);
    if (!q->msg) {
        dawn_free(q);
        return;
    }
    memcpy(q->msg, msg, len);
    q->next = NULL;

    pthread_mutex_lock(&queue_mutex);
    if (queue_count >= MAX_QUEUED_MSGS) {
        pthread_mutex_unlock(&queue_mutex);
        dawnlog_warning("Network message queue is full, dropping a message\n");
        dawn_free(q->msg);
        dawn_free(q);
        return;
    }
    if (queue_tail)
        queue_tail->next = q;
    else
        queue_head = q;
    queue_tail = q;
    queue_count++;
    pthread_mutex_unlock(&queue_mutex);

    uint64_t one = 1;
    if (write(wake_fd, &one, sizeof(one)) < 0 && errno != EAGAIN && errno != EINTR)
        dawnlog_warning("Could not wake the network message queue: %s\n", strerror(errno));
}

static void network_queue_cb(struct uloop_fd* fd, unsigned int events) {
    uint64_t count;

    if (read(fd->fd, &count, sizeof(count)) < 0 && errno != EAGAIN)
        dawnlog_warning("Could not read the network message queue fd: %s\n", strerror(errno));

    pthread_mutex_lock(&queue_mutex);
    struct queued_msg* q = queue_head;
    queue_head = NULL;
    queue_tail = NULL;
    queue_count = 0;
    pthread_mutex_unlock(&queue_mutex);

    // Handle outside the lock so that the receive thread is not held up
    while (q) {
        struct queued_msg* next = q->next;

        handle_network_msg(q->msg);
        dawn_free(q->msg);
        dawn_free(q);
        q = next;
    }
}

// Register the queue with uloop.  Must be called from the uloop thread.
void network_queue_attach(void) {
    if (wake_fd < 0 || queue_attached)
        return;

    queue_fd.fd = wake_fd;
    uloop_fd_add(&queue_fd, ULOOP_READ);
    queue_attached = true;
}

void network_queue_detach(void) {
    if (!queue_attached)
        return;

    uloop_fd_delete(&queue_fd);
    queue_attached = false;
}

void *receive_msg(void *args);

void *receive_msg_enc(void *args);

int init_socket_runopts(const char *_ip, int _port, int _multicast_socket) {

    port = _port;
    ip = _ip;
    multicast_socket = _multicast_socket;
    atomic_store(&receive_stopping, false);

    if (multicast_socket) {
        dawnlog_info("Settingup multicastsocket!\n");
        sock = setup_multicast_socket(ip, port, &addr);
    } else {
        sock = setup_broadcast_socket(ip, port, &addr);
    }

    if (sock < 0) {
        dawnlog_error("Could not set up the network socket!\n");
        return -1;
    }

    if (wake_fd < 0) {
        wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wake_fd < 0) {
            dawnlog_error("Could not create the network message queue fd: %s\n", strerror(errno));
            close(sock);
            sock = -1;
            return -1;
        }
    }

    // A receive timeout lets the thread notice that it should stop
    struct timeval recv_timeout = { .tv_sec = 1 };
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &recv_timeout, sizeof(recv_timeout)) < 0)
        dawnlog_warning("Could not set the receive timeout: %s\n", strerror(errno));

    void* (*receiver)(void*) = network_config.use_symm_enc ? receive_msg_enc : receive_msg;
    if (pthread_create(&sniffer_thread, NULL, receiver, NULL)) {
        dawnlog_error("Could not create receiving thread!\n");
        close(sock);
        sock = -1;
        close(wake_fd);
        wake_fd = -1;
        return -1;
    }
    sniffer_started = 1;

    dawnlog_info("Connected to %s:%d\n", ip, port);

    return 0;
}

// One recvfrom() returns one complete UDP datagram, so no partial-read
// looping (as in tcpsocket.c) is needed here.
static void* receive_msg_inner(void* args, bool is_enc) {

    recv_string = dawn_malloc(MAX_RECV_STRING + 1);
    if (!recv_string) {
        dawnlog_error("Could not allocate the receive buffer, no sync messages will be received!\n");
        return NULL;
    }

    while (1) {
        // MSG_TRUNC: return the real length of a datagram that does not fit
        recv_string_len = recvfrom(sock, recv_string, MAX_RECV_STRING, MSG_TRUNC, NULL, 0);

        if (recv_string_len < 0) {
            // The receive timeout just means that there is nothing to do now
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (atomic_load(&receive_stopping))
                    return 0;
                continue;
            }

            // A signal interrupted recvfrom(); the thread keeps running. The
            // handlers are installed without SA_RESTART, so this happens on
            // every delivered signal and must not end the receive loop.
            if (errno == EINTR)
                continue;

            // The socket was closed at shutdown
            if (errno == EBADF)
                return 0;

            dawnlog_error("Could not receive message: %s\n", strerror(errno));
            continue;
        }

        // An empty datagram is valid UDP, not a closed connection.  It and
        // every other bad datagram below is dropped: returning would end
        // this thread and with it all sync reception.
        if (recv_string_len == 0) {
            continue;
        }

        if (recv_string_len > MAX_RECV_STRING) {
            dawnlog_error("Received network error: datagram of %d bytes is too long, dropped\n", recv_string_len);
            continue;
        }

        // The buffer is reused, so terminate this datagram: an encrypted one
        // is sent without a terminator, and the tail of a longer earlier
        // datagram would otherwise be taken as part of it
        recv_string[recv_string_len] = '\0';

        char* final_msg = NULL;
        if (!is_enc)
        {
            final_msg = recv_string;
        }
        else
        {
            size_t gcrypt_max_len = B64_DECODE_LEN(recv_string_len);
            char* gcrypt_buf = dawn_malloc(gcrypt_max_len);
            if (!gcrypt_buf) {
                dawnlog_error("Received network error: not enough memory\n");
                continue;
            }

            int gcrypt_len = b64_decode(recv_string, gcrypt_buf, gcrypt_max_len);
            if (gcrypt_len < 0) {
                dawnlog_error("Received network error: invalid base64\n");
                dawn_free(gcrypt_buf);
                continue;
            }

            final_msg = gcrypt_decrypt_msg(gcrypt_buf, gcrypt_len);

            dawn_free(gcrypt_buf);
            gcrypt_buf = NULL;

            if (!final_msg) {
                dawnlog_error("Received network error: cannot decrypt message\n");
                continue;
            }
        }

        dawnlog_debug("Received network message: %s\n", final_msg);
        network_queue_post(final_msg);

        if (is_enc)
        {
            dawn_free(final_msg);
            final_msg = NULL;
        }
    }

    return NULL;
}

void* receive_msg(void* args) {
    return receive_msg_inner(args, false);
}

void *receive_msg_enc(void *args) {
    return receive_msg_inner(args, true);
}

int send_string(char *msg, bool is_enc) {
    dawn_mutex_lock(&send_mutex);

    char* final_msg = NULL;
    size_t msglen = 0;

    if (!is_enc)
    {
        // Include NUL terminator in message
        final_msg = msg;
        msglen = strlen(msg) + 1;

    }
    else
    {
        int gcrypt_len = 0;
        // Include NUL terminator in encrypted message
        char* gcrypt_buf = gcrypt_encrypt_msg(msg, strlen(msg) + 1, &gcrypt_len);
        if (!gcrypt_buf) {
            dawnlog_error("send_string(): encryption failed - not enough memory\n");
            dawn_mutex_unlock(&send_mutex);
            return -1;
        }

        size_t b64_max_len = B64_ENCODE_LEN(gcrypt_len);
        final_msg = dawn_malloc(b64_max_len);
        if (!final_msg) {
            dawnlog_error("send_string(): not enough memory\n");
            dawn_free(gcrypt_buf);
            gcrypt_buf = NULL;
            dawn_mutex_unlock(&send_mutex);
            return -1;
        }

        // very important to use actual length of string because of '\0' in encrypted msg
        int enc_len = b64_encode(gcrypt_buf, gcrypt_len, final_msg, b64_max_len);
        if (enc_len < 0) {
            // b64_encode returns -1 when the target is too small; msglen is
            // size_t, so that would become SIZE_MAX and hand sendto() a huge
            // length. The current padding leaves one byte of slack, but check.
            dawnlog_error("send_string(): b64_encode failed\n");
            dawn_free(final_msg);
            dawn_mutex_unlock(&send_mutex);
            return -1;
        }
        msglen = (size_t)enc_len;

        dawn_free(gcrypt_buf);
        gcrypt_buf = NULL;
    }

    if (sendto(sock,
        final_msg,
        msglen,
        0,
        (struct sockaddr*)&addr,
        sizeof(addr)) < 0) {
        // A network that is down for a moment, or a message too long for a
        // datagram, loses this message, not the daemon and all its state
        dawnlog_perror("sendto()");

        // Transient failures (ECONNREFUSED, EHOSTUNREACH, ENOBUFS) are
        // normal on broadcast/multicast: report them, do not kill the daemon
        if (is_enc)
            dawn_free(final_msg);
        dawn_mutex_unlock(&send_mutex);

        return -1;
    }

    if (is_enc)
    {
        dawn_free(final_msg);
        final_msg = NULL;
    }

    dawn_mutex_unlock(&send_mutex);
    return 0;
}

void close_socket() {
    // Stop the receive thread before the fds it uses go away.  It notices
    // within the receive timeout.
    atomic_store(&receive_stopping, true);

    if (sniffer_started) {
        pthread_join(sniffer_thread, NULL);
        sniffer_started = 0;
    }

    if (sock >= 0) {
        if (multicast_socket) {
            remove_multicast_socket(sock);
        }
        close(sock);
        sock = -1;
    }

    network_queue_detach();

    // Free any messages still queued: the receive thread is joined above, so
    // the queue will not be drained again and these would leak.
    pthread_mutex_lock(&queue_mutex);
    struct queued_msg* q = queue_head;
    while (q) {
        struct queued_msg* next = q->next;
        dawn_free(q->msg);
        dawn_free(q);
        q = next;
    }
    queue_head = NULL;
    queue_tail = NULL;
    queue_count = 0;
    pthread_mutex_unlock(&queue_mutex);

    if (wake_fd >= 0) {
        close(wake_fd);
        wake_fd = -1;
    }
}
