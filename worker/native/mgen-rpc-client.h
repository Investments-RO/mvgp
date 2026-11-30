#ifndef MGEN_RPC_CLIENT_H
#define MGEN_RPC_CLIENT_H

#include "mgen-archive-wire.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    struct sockaddr_in address;
    int fd;
} MgenRpcPeer;

static inline bool mgen_rpc_peer_init(MgenRpcPeer *peer, const char *ipv4, uint16_t port)
{
    *peer = (MgenRpcPeer){.address = {.sin_family = AF_INET, .sin_port = htons(port)}, .fd = -1};
    return ipv4 && port && inet_pton(AF_INET, ipv4, &peer->address.sin_addr) == 1;
}

static inline void mgen_rpc_peer_close(MgenRpcPeer *peer)
{
    if(peer->fd >= 0) close(peer->fd);
    peer->fd = -1;
}

static inline int64_t mgen_rpc_monotonic_ms(void)
{
    struct timespec now;
    if(clock_gettime(CLOCK_MONOTONIC, &now)) return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static inline int mgen_rpc_remaining(int64_t deadline, const volatile sig_atomic_t *stopping)
{
    if(stopping && *stopping) return 0;
    int64_t now = mgen_rpc_monotonic_ms();
    if(now < 0 || now >= deadline) return 0;
    int64_t remaining = deadline - now;
    if(stopping && remaining > 250) return 250;
    return remaining > INT_MAX ? INT_MAX : (int)remaining;
}

static inline bool mgen_rpc_wait(int fd, short event, int64_t deadline, const volatile sig_atomic_t *stopping)
{
    struct pollfd descriptor = {.fd = fd, .events = event};
    int remaining;
    while((remaining = mgen_rpc_remaining(deadline, stopping)) > 0) {
        int ready = poll(&descriptor, 1, remaining);
        if(ready > 0) return (descriptor.revents & event) != 0;
        if(ready < 0 && errno != EINTR) return false;
    }
    return false;
}

static inline bool mgen_rpc_connect(MgenRpcPeer *peer, int64_t deadline, const volatile sig_atomic_t *stopping)
{
    if(peer->fd >= 0) {
        struct pollfd descriptor = {.fd = peer->fd, .events = POLLIN};
        if(poll(&descriptor, 1, 0) == 0) return true;
        mgen_rpc_peer_close(peer);
    }
    const int enabled = 1;
    peer->fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if(peer->fd < 0) return false;
    if(setsockopt(peer->fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof enabled)) return false;
    if(!connect(peer->fd, (const struct sockaddr *)&peer->address, sizeof peer->address)) return true;
    if((errno != EINPROGRESS && errno != EINTR) || !mgen_rpc_wait(peer->fd, POLLOUT, deadline, stopping)) return false;
    int error;
    socklen_t length = sizeof error;
    return !getsockopt(peer->fd, SOL_SOCKET, SO_ERROR, &error, &length) && !error;
}

static inline bool mgen_rpc_transfer(int fd, const void *transmit, void *receive, size_t size,
                                      int64_t deadline, const volatile sig_atomic_t *stopping)
{
    size_t offset = 0;
    while(offset < size && mgen_rpc_remaining(deadline, stopping) > 0) {
        ssize_t count = transmit ? send(fd, (const unsigned char *)transmit + offset, size - offset, MSG_NOSIGNAL)
                                 : recv(fd, (unsigned char *)receive + offset, size - offset, 0);
        if(count > 0) offset += (size_t)count;
        else if(!count) return false;
        else if(errno != EINTR) {
            if((errno != EAGAIN && errno != EWOULDBLOCK) ||
               !mgen_rpc_wait(fd, transmit ? POLLOUT : POLLIN, deadline, stopping)) return false;
        }
    }
    return offset == size;
}

static inline char *mgen_rpc_call(MgenRpcPeer *peer, uint8_t operation, uint8_t engine, uint8_t flags,
                                  const char *key, const void *body, size_t size, size_t max_reply, int timeout_ms,
                                  const volatile sig_atomic_t *stopping, size_t *reply_size, unsigned *status)
{
    if(status) *status = 0;
    if(reply_size) *reply_size = 0;
    if(timeout_ms <= 0 || (stopping && *stopping)) return NULL;
    time_t now = time(NULL);
    int64_t started = mgen_rpc_monotonic_ms();
    unsigned char request[MGEN_ARCHIVE_REQUEST_HEADER], frame[MGEN_ARCHIVE_REPLY_HEADER];
    unsigned char nonce[MGEN_ARCHIVE_NONCE_BYTES];
    if(now <= 0 || started < 0 || !mgen_archive_wire_nonce(nonce) ||
       !mgen_archive_wire_request(key, operation, engine, flags, (uint64_t)now, nonce, body, size, request)) return NULL;
    int64_t deadline = started + timeout_ms;
    if(!mgen_rpc_connect(peer, deadline, stopping) ||
       !mgen_rpc_transfer(peer->fd, request, NULL, sizeof request, deadline, stopping) ||
       !mgen_rpc_transfer(peer->fd, body, NULL, size, deadline, stopping) ||
       !mgen_rpc_transfer(peer->fd, NULL, frame, sizeof frame, deadline, stopping) ||
       !mgen_archive_wire_reply_valid(frame, nonce)) goto failed;
    size_t received = mgen_archive_wire_u32(frame + MGEN_ARCHIVE_REPLY_SIZE);
    if(received > max_reply || received == SIZE_MAX) goto failed;
    char *reply = malloc(received + 1);
    if(!reply) goto failed;
    if(!mgen_rpc_transfer(peer->fd, NULL, reply, received, deadline, stopping) ||
       !mgen_archive_wire_reply_verify(key, frame, nonce, reply, received)) {
        free(reply);
        goto failed;
    }
    reply[received] = '\0';
    if(status) *status = mgen_archive_wire_u16(frame + MGEN_ARCHIVE_REPLY_STATUS);
    if(reply_size) *reply_size = received;
    return reply;

failed:
    mgen_rpc_peer_close(peer);
    return NULL;
}

static inline char *mgen_rpc_request(const char *ipv4, uint16_t port, uint8_t operation, uint8_t engine, uint8_t flags,
                                     const char *key, const void *body, size_t size, size_t max_reply, int timeout_ms,
                                     const volatile sig_atomic_t *stopping, size_t *reply_size, unsigned *status)
{
    MgenRpcPeer peer;
    if(!mgen_rpc_peer_init(&peer, ipv4, port)) {
        if(status) *status = 0;
        if(reply_size) *reply_size = 0;
        return NULL;
    }
    char *reply = mgen_rpc_call(&peer, operation, engine, flags, key, body, size, max_reply, timeout_ms,
                                stopping, reply_size, status);
    mgen_rpc_peer_close(&peer);
    return reply;
}

#endif
