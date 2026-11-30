/* net.c - TCP sockets (select() based: poll() is unreliable on OS X 10.4) */
#include "net.h"
#include "compat.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>

/* Slice used to poll the interrupt flag while waiting. */
#define SLICE_MS 200

int net_wait(int fd, int for_write, int timeout_ms)
{
    long long deadline = tc_now_ms() + timeout_ms;
    for (;;) {
        fd_set fds;
        struct timeval tv;
        long long left = deadline - tc_now_ms();
        int r;
        if (tc_interrupted) return NET_EINTR;
        if (timeout_ms >= 0 && left <= 0) return NET_ETIME;
        if (timeout_ms < 0 || left > SLICE_MS) left = SLICE_MS;
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        tv.tv_sec = (long)(left / 1000);
        tv.tv_usec = (int)((left % 1000) * 1000);
        r = select(fd + 1, for_write ? NULL : &fds, for_write ? &fds : NULL,
                   NULL, &tv);
        if (r > 0) return 1;
        if (r < 0 && errno != EINTR) return -1;
    }
}

int net_connect(const char *host, int port, int timeout_ms, char *err, size_t errlen)
{
    struct addrinfo hints, *res = NULL, *ai;
    char portstr[16];
    int fd = -1, rc;
    const char *why = "no address";

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof portstr, "%d", port);
    rc = getaddrinfo(host, portstr, &hints, &res);
    if (rc != 0) {
        snprintf(err, errlen, "cannot resolve %s: %s", host, gai_strerror(rc));
        return -1;
    }
    for (ai = res; ai; ai = ai->ai_next) {
        int flags, one = 1;
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            why = strerror(errno);
            continue;
        }
#ifdef SO_NOSIGPIPE
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc != 0 && errno == EINPROGRESS) {
            rc = net_wait(fd, 1, timeout_ms);
            if (rc == 1) {
                int soerr = 0;
                socklen_t sl = sizeof soerr;
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
                if (soerr == 0) rc = 0;
                else {
                    why = strerror(soerr);
                    rc = -1;
                }
            } else if (rc == NET_EINTR) {
                why = "interrupted";
                close(fd);
                fd = -1;
                break;
            } else {
                why = "connection timed out";
                rc = -1;
            }
        } else if (rc != 0) {
            why = strerror(errno);
        }
        if (rc == 0) {
            fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) snprintf(err, errlen, "cannot connect to %s:%d: %s", host, port, why);
    return fd;
}

long net_read(int fd, void *buf, size_t n, int timeout_ms)
{
    for (;;) {
        ssize_t r;
        int w = net_wait(fd, 0, timeout_ms);
        if (w != 1) return w;
        r = read(fd, buf, n);
        if (r < 0 && errno == EINTR) continue;
        return (long)r;
    }
}

long net_write_all(int fd, const void *buf, size_t n, int timeout_ms)
{
    size_t done = 0;
    while (done < n) {
        ssize_t r;
        int w = net_wait(fd, 1, timeout_ms);
        if (w != 1) return w;
        r = send(fd, (const char *)buf + done, n - done, 0);
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return -1;
        }
        done += (size_t)r;
    }
    return (long)done;
}

void net_close(int fd)
{
    if (fd >= 0) close(fd);
}
