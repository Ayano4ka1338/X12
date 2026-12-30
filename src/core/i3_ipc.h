#ifndef X12_I3_IPC_H
#define X12_I3_IPC_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* i3 and Sway share the RUN_COMMAND wire format. A socket path from a
 * root property or runtime directory alone does not identify our WM. */
static inline int x12_i3_command(const struct sockaddr_un *addr, pid_t pid,
                                  const char *command)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct ucred peer;
    socklen_t len = sizeof(peer);
    bool sent = false;
    if (connect(fd, (const struct sockaddr *)addr, sizeof(*addr)) == 0 &&
        getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 &&
        peer.pid == pid && peer.uid == geteuid()) {
        char header[14] = "i3-ipc";
        uint32_t bytes = strlen(command);
        memcpy(header + 6, &bytes, sizeof(bytes));
        struct iovec parts[] = {{header, sizeof(header)}, {(void *)command, bytes}};
        struct msghdr msg = {.msg_iov = parts, .msg_iovlen = 2};
        sent = sendmsg(fd, &msg, MSG_NOSIGNAL) == (ssize_t)(sizeof(header) + bytes);
    }
    if (sent) return fd; /* The caller owns the reply socket. */
    close(fd);
    return -1;
}

#endif
