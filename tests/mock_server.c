/* mock_server.c - scripted HTTP server for end-to-end tests.
 *
 * usage: mock_server PORTFILE SCRIPTDIR LOGDIR
 *
 * Listens on 127.0.0.1 (random port, written to PORTFILE). For the N-th
 * request it saves the body to LOGDIR/req_N.json (and the connection number to
 * LOGDIR/req_N.conn) and replies with SCRIPTDIR/resp_N. A response file is:
 *
 *     <status code>
 *     Header: value
 *     X-Mock-Chunked: 1        (send body with chunked encoding, in pieces)
 *     X-Mock-Close: 1          (close the connection after the response)
 *     X-Mock-Delay: <ms>       (wait before answering, e.g. a slow prefill)
 *     <empty line>
 *     <body>
 *
 * Exits after 20 s without activity.
 */
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <arpa/inet.h>
#include <unistd.h>

static const char *scriptdir, *logdir;
static int reqno = 0, connno = 0;

static char *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    char *b;
    long n;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (char *)malloc((size_t)n + 1);
    if (fread(b, 1, (size_t)n, f) != (size_t)n) n = 0;
    b[n] = 0;
    fclose(f);
    *len = (size_t)n;
    return b;
}

static int write_all(int fd, const char *d, size_t n)
{
    while (n) {
        ssize_t w = write(fd, d, n);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return -1;
        }
        d += w;
        n -= (size_t)w;
    }
    return 0;
}

static int wait_readable(int fd, int sec)
{
    fd_set fds;
    struct timeval tv;
    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    tv.tv_sec = sec;
    tv.tv_usec = 0;
    return select(fd + 1, &fds, NULL, NULL, &tv);
}

/* Returns 1 to keep the connection, 0 to close. */
static int handle_request(int fd, char *buf, size_t *have, size_t cap)
{
    char *hend, path[1024], *resp, *body, *p;
    size_t hlen, clen = 0, rlen, blen;
    int status, chunked = 0, closeit = 0;
    char out[8192];
    FILE *f;

    for (;;) {
        ssize_t r;
        buf[*have] = 0;
        hend = strstr(buf, "\r\n\r\n");
        if (hend) break;
        if (*have >= cap - 1 || wait_readable(fd, 20) <= 0) return 0;
        r = read(fd, buf + *have, cap - 1 - *have);
        if (r <= 0) return 0;
        *have += (size_t)r;
    }
    hlen = (size_t)(hend - buf) + 4;
    p = strstr(buf, "Content-Length:");
    if (!p) p = strstr(buf, "content-length:");
    if (p && p < hend) clen = (size_t)atol(p + 15);
    while (*have < hlen + clen) {
        ssize_t r;
        if (*have >= cap - 1 || wait_readable(fd, 20) <= 0) return 0;
        r = read(fd, buf + *have, cap - 1 - *have);
        if (r <= 0) return 0;
        *have += (size_t)r;
    }
    reqno++;
    snprintf(path, sizeof path, "%s/req_%d.json", logdir, reqno);
    f = fopen(path, "wb");
    if (f) {
        fwrite(buf + hlen, 1, clen, f);
        fclose(f);
    }
    snprintf(path, sizeof path, "%s/req_%d.head", logdir, reqno);
    f = fopen(path, "wb");
    if (f) {
        fwrite(buf, 1, hlen, f);
        fclose(f);
    }
    snprintf(path, sizeof path, "%s/req_%d.conn", logdir, reqno);
    f = fopen(path, "w");
    if (f) {
        fprintf(f, "%d\n", connno);
        fclose(f);
    }
    /* drop consumed request */
    memmove(buf, buf + hlen + clen, *have - hlen - clen);
    *have -= hlen + clen;

    snprintf(path, sizeof path, "%s/resp_%d", scriptdir, reqno);
    resp = slurp(path, &rlen);
    if (!resp) {
        const char *m = "HTTP/1.1 500 X\r\nContent-Length: 30\r\nConnection: close\r\n\r\n"
                        "{\"error\":\"no scripted reply\"}\n";
        write_all(fd, m, strlen(m));
        return 0;
    }
    status = atoi(resp);
    body = strstr(resp, "\n\n");
    body = body ? body + 2 : resp + rlen;
    blen = rlen - (size_t)(body - resp);
    snprintf(out, sizeof out, "HTTP/1.1 %d Mock\r\n", status);
    /* headers */
    p = strchr(resp, '\n');
    while (p && p + 1 < body - 1) {
        char *nl = strchr(p + 1, '\n');
        size_t l = (size_t)(nl - (p + 1));
        if (l && strncmp(p + 1, "X-Mock-Chunked:", 15) == 0) chunked = 1;
        else if (l && strncmp(p + 1, "X-Mock-Close:", 13) == 0) closeit = 1;
        else if (l && strncmp(p + 1, "X-Mock-Delay:", 13) == 0) usleep((useconds_t)atoi(p + 14) * 1000);
        else if (l) {
            strncat(out, p + 1, l);
            strcat(out, "\r\n");
        }
        p = nl;
    }
    if (chunked) strcat(out, "Transfer-Encoding: chunked\r\n");
    else snprintf(out + strlen(out), sizeof out - strlen(out), "Content-Length: %lu\r\n",
                  (unsigned long)blen);
    if (closeit) strcat(out, "Connection: close\r\n");
    strcat(out, "\r\n");
    write_all(fd, out, strlen(out));
    if (chunked) {
        size_t off = 0;
        while (off < blen) {
            size_t n = blen - off < 37 ? blen - off : 37;
            char hdr[32];
            snprintf(hdr, sizeof hdr, "%lx\r\n", (unsigned long)n);
            write_all(fd, hdr, strlen(hdr));
            write_all(fd, body + off, n);
            write_all(fd, "\r\n", 2);
            off += n;
            usleep(1000);
        }
        write_all(fd, "0\r\n\r\n", 5);
    } else {
        write_all(fd, body, blen);
    }
    free(resp);
    return !closeit;
}

int main(int argc, char **argv)
{
    int ls, one = 1;
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    FILE *pf;
    static char buf[4 * 1024 * 1024];

    if (argc != 4) {
        fprintf(stderr, "usage: mock_server PORTFILE SCRIPTDIR LOGDIR\n");
        return 2;
    }
    scriptdir = argv[2];
    logdir = argv[3];
    signal(SIGPIPE, SIG_IGN);
    ls = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    if (bind(ls, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(ls, 8) != 0) {
        perror("bind/listen");
        return 1;
    }
    getsockname(ls, (struct sockaddr *)&sa, &sl);
    pf = fopen(argv[1], "w");
    if (!pf) return 1;
    fprintf(pf, "%d\n", ntohs(sa.sin_port));
    fclose(pf);

    for (;;) {
        int c;
        size_t have = 0;
        if (wait_readable(ls, 20) <= 0) break;
        c = accept(ls, NULL, NULL);
        if (c < 0) continue;
        connno++;
        while (handle_request(c, buf, &have, sizeof buf)) {
        }
        close(c);
    }
    return 0;
}
