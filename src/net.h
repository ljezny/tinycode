/* net.h - TCP sockets with timeouts and Ctrl-C awareness */
#ifndef TC_NET_H
#define TC_NET_H

#include <stddef.h>

#define NET_EINTR   (-2)   /* interrupted by user (tc_interrupted) */
#define NET_ETIME   (-3)   /* timed out */

/* Connect to host:port. Returns fd or -1 (message in err). */
int net_connect(const char *host, int port, int timeout_ms, char *err, size_t errlen);
/* Wait until fd is readable (1), timeout (NET_ETIME), interrupt (NET_EINTR). */
int net_wait(int fd, int for_write, int timeout_ms);
/* Raw read/write honoring timeouts/interrupts. Return bytes, 0 = EOF, <0 error. */
long net_read(int fd, void *buf, size_t n, int timeout_ms);
long net_write_all(int fd, const void *buf, size_t n, int timeout_ms);
void net_close(int fd);

#endif
