#ifndef LAB_EXECUTOR_IPC_H
#define LAB_EXECUTOR_IPC_H

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <signal.h>
#include <sys/socket.h>

enum { COMMAND_PLAN = 1, COMMAND_HISTORY = 2, COMMAND_RUN = 3, COMMAND_CLOSE = 4, COMMAND_FINAL = 6, COMMAND_FINAL_SOURCE = 7 };
enum { RESPONSE_OK = 100, RESPONSE_ERROR = 101, RESPONSE_REUSED = 102, MAX_PAYLOAD = 262144, MAX_SOURCE_JSON = 8 * 1024 * 1024, FINAL_SOURCE_DEPTH = 256 };

typedef struct {
    char magic[4];
    uint32_t command, size;
} Frame;

_Static_assert(sizeof(Frame) == 12, "Invalid IPC frame ABI");

static inline bool receive_interruptible(int fd, void *data, size_t size, const volatile sig_atomic_t *stopping)
{
    unsigned char *target = data;
    while(size != 0) {
        if(stopping && *stopping) {
            errno = ECANCELED;
            return false;
        }
        ssize_t received = recv(fd, target, size, 0);
        if(received < 0 && (errno == EINTR || (stopping && (errno == EAGAIN || errno == EWOULDBLOCK)))) continue;
        if(received <= 0) {
            if(!received) errno = ECONNRESET;
            return false;
        }
        target += received;
        size -= received;
    }
    return true;
}

static inline bool send_interruptible(int fd, const void *data, size_t size, const volatile sig_atomic_t *stopping)
{
    const unsigned char *source = data;
    while(size != 0) {
        if(stopping && *stopping) {
            errno = ECANCELED;
            return false;
        }
        ssize_t sent = send(fd, source, size, MSG_NOSIGNAL);
        if(sent < 0 && (errno == EINTR || (stopping && (errno == EAGAIN || errno == EWOULDBLOCK)))) continue;
        if(sent <= 0) return false;
        source += sent;
        size -= sent;
    }
    return true;
}

static inline bool send_all(int fd, const void *data, size_t size)
{
    return send_interruptible(fd, data, size, NULL);
}

static inline bool receive_all(int fd, void *data, size_t size)
{
    return receive_interruptible(fd, data, size, NULL);
}

static inline bool send_frame(int fd, uint32_t command, uint32_t size)
{
    Frame frame = { .magic = {'L', 'A', 'B', '1'}, .command = command, .size = size };
    return send_all(fd, &frame, sizeof(frame));
}

#endif
