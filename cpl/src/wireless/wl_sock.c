/* See wl_sock.h. No lwIP header here: its socket names clash with the system's. */
#include "wireless/wl_sock.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

static int readable(int fd, int timeout_ms)
{
    struct timeval t;
    fd_set f;
    int r;
    FD_ZERO(&f);
    FD_SET(fd, &f);
    t.tv_sec = timeout_ms / 1000;
    t.tv_usec = (timeout_ms % 1000) * 1000;
    r = select(fd + 1, &f, NULL, NULL, &t);
    return r < 0 && errno == EINTR ? 0 : r;
}

int wl_sock_write(int fd, const uint8_t *p, size_t len)
{
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) { /* gone, or hung: half a record may be out, so nothing can follow. wl_sock_fill says so. */
            shutdown(fd, SHUT_RDWR);
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int wl_sock_there(const char *dir, const char *name)
{
    struct sockaddr_un a;
    int ok, fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return 0;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s/%s", dir, name);
    ok = connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0 || errno == EAGAIN || errno == EINPROGRESS; /* busy: it lives */
    close(fd);
    return ok;
}

int wl_sock_open(const char *path, uint8_t mac[6], uint8_t ipv6[16], int wait_ms, int (*cancelled)(void))
{
    struct sockaddr_un a;
    struct timeval hung = {5, 0};
    char t[100] = "";
    unsigned m[6], g[4], n = 0;
    int i, big = 65536, fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    fcntl(fd, F_SETFD, FD_CLOEXEC); /* a child that kept it would keep IPv6 taken */
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof(big)); /* as far as it is allowed */
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &hung, sizeof(hung)); /* a driver that hangs does not hold up our stop */
    if (fd >= FD_SETSIZE || connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        wl_sock_write(fd, (const uint8_t *)"frames ipv6\n", 12) != 0)
        goto fail;
    while ((i = readable(fd, 250)) == 0 && (wait_ms -= 250) > 0 && !(cancelled && cancelled()))
        ;
    if (i <= 0)
        goto fail;
    /* One byte at a time: what follows the line is records already. */
    while (n + 1 < sizeof(t) && readable(fd, 2000) > 0 && read(fd, t + n, 1) == 1 && t[n] != '\n')
        n++;
    if (t[n] != '\n')
        goto fail;
    t[n] = '\0';
    if (sscanf(t, "ok %2x:%2x:%2x:%2x:%2x:%2x fe80::%4x:%4x:%4x:%4x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5], &g[0],
               &g[1], &g[2], &g[3]) != 10)
        goto fail;
    for (i = 0; i < 6; i++)
        mac[i] = (uint8_t)m[i];
    memset(ipv6, 0, 16);
    ipv6[0] = 0xfe;
    ipv6[1] = 0x80;
    for (i = 0; i < 4; i++) {
        ipv6[8 + 2 * i] = (uint8_t)(g[i] >> 8);
        ipv6[9 + 2 * i] = (uint8_t)g[i];
    }
    return fd;
fail:
    close(fd);
    return -1;
}

size_t wl_sock_record(uint8_t *out, char kind, const void *p, size_t len)
{
    out[0] = (uint8_t)((len + 1) >> 8);
    out[1] = (uint8_t)(len + 1);
    out[2] = (uint8_t)kind;
    memcpy(out + 3, p, len);
    return len + 3;
}

int wl_sock_fill(int fd, struct wl_sock_rx *r, int timeout_ms)
{
    ssize_t n;
    int k = readable(fd, timeout_ms);
    if (k <= 0)
        return k;
    r->n -= r->at;
    memmove(r->buf, r->buf + r->at, r->n);
    r->at = 0;
    n = read(fd, r->buf + r->n, sizeof(r->buf) - r->n);
    if (n < 0 && errno == EINTR)
        return 0;
    if (n <= 0)
        return -1;
    r->n += (size_t)n;
    return 1;
}

int wl_sock_next(struct wl_sock_rx *r, const uint8_t **rec, size_t *len)
{
    const uint8_t *p = r->buf + r->at;
    size_t have = r->n - r->at, want;
    if (have < 2)
        return 0;
    want = (size_t)p[0] << 8 | p[1];
    if (want == 0 || want > 1 + WL_SOCK_FRAME_MAX)
        return -1;
    if (have < 2 + want)
        return 0;
    *rec = p + 2;
    *len = want;
    r->at += 2 + want;
    return 1;
}

int wl_conf_read(const char *path, char name[33], char password[64], int *channel)
{
    char line[200];
    FILE *f = fopen(path, "r");
    name[0] = password[0] = '\0';
    *channel = 36;
    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "name=", 5) == 0 && strlen(line + 5) <= 32)
            strcpy(name, line + 5);
        else if (strncmp(line, "password=", 9) == 0 && strlen(line + 9) <= 63)
            strcpy(password, line + 9);
        else if (strncmp(line, "channel=", 8) == 0)
            *channel = atoi(line + 8);
    }
    fclose(f);
    memset(line, 0, sizeof(line));
    return name[0] && password[0] ? 0 : -1;
}
