/* See bt_cicbt.h. The protocol: car/bluetooth/README.md of bmw-cic-emulator, "For apps". */
#include "bt/bt_cicbt.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "cp_log.h"

#define TAG "bt-cicbt"
#define PHONES 8
#define OPEN_AFTER_MS 3000 /* the phone opens iAP2 itself after it came, or we do: as bt_stack.c IAP2_OPEN_AFTER_MS */
#define AGAIN_MS 15000     /* after a round of calls that reached nobody */
#define SERVICE "carplay"
/* The same record as bt_sdp.c's; search= is the CarPlay UUID of the inquiry response (bt_stack.c CARPLAY_EIR_UUID_LE). */
static const char SERVE[] = "serve " SERVICE " uuid=00000000decafadedecadeafdecacaff search=ec884348cd4140a29727575d50bf1fd3 "
                            "type=serial profile=1101-0102 attr=0008-08ff title=Wireless iAP\n";
#define IPHONE_UUID "00000000decafadedecadeafdecacafe"

struct stream {
    struct cp_stream s; /* first: the caller holds this */
    int fd;
    volatile int closed;
    struct stream *next;
};

struct bt_cicbt {
    struct bt_cicbt_cfg cfg;
    char mac[18];
    pthread_t thread;
    volatile int stop, want, manual, off, session;
    volatile int ran;  /* CarPlay ran since the last connection: who calls the phone back then is cicplay.c's recall_tick */
    volatile int soon; /* Connect was pressed: no waiting for the next round */
    int events, serve, call; /* sockets, -1: none */
    int calling;             /* the device of `call` */
    char line[128];
    unsigned len;
    unsigned here, tried, no_iap; /* bit device - 1 */
    int last;                     /* the device that used the service last, 0: none */
    int64_t next;                 /* no call before this */
    /* Every stream handed out: iAP2's thread may still be in one after its close, so they are freed at the stop.
     * ponytail: one descriptor per reconnect of a session; reap them if sessions ever see hundreds. */
    struct stream *streams;
};

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int readable(int fd, int timeout_ms)
{
    struct timeval t;
    fd_set f;
    int r;
    FD_ZERO(&f);
    FD_SET(fd, &f);
    t.tv_sec = timeout_ms / 1000;
    t.tv_usec = (timeout_ms % 1000) * 1000;
    r = select(fd + 1, &f, NULL, NULL, timeout_ms < 0 ? NULL : &t);
    return r < 0 && errno == EINTR ? 0 : r;
}

static int write_all(int fd, const uint8_t *p, size_t len)
{
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int open_line(const char *path, const char *command)
{
    struct sockaddr_un a;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    if (fd >= FD_SETSIZE || connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        write_all(fd, (const uint8_t *)command, strlen(command)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* One line, one byte at a time: what follows it is the phone's. Its length, or -1: none within timeout_ms. */
static int read_line(int fd, char *t, unsigned cap, int timeout_ms)
{
    unsigned n = 0;
    while (readable(fd, timeout_ms) > 0 && read(fd, t + n, 1) == 1) {
        if (t[n] == '\n' || n + 1 == cap) {
            t[n] = '\0';
            return (int)n;
        }
        n++;
    }
    return -1;
}

/* A command that is answered with one line and the end. */
static int ask(const char *path, const char *command, char *t, unsigned cap)
{
    int n, fd = open_line(path, command);
    if (fd < 0)
        return -1;
    n = read_line(fd, t, cap, 2000);
    close(fd);
    return n;
}

static void shut(int *fd)
{
    if (*fd >= 0)
        close(*fd);
    *fd = -1;
}

/* ---- a connection ---- */

static int stream_read(struct cp_stream *s, uint8_t *buf, size_t len, int timeout_ms)
{
    struct stream *st = (struct stream *)s;
    ssize_t n;
    int r = st->closed ? -1 : readable(st->fd, timeout_ms);
    if (r <= 0)
        return r;
    n = read(st->fd, buf, len);
    return n > 0 ? (int)n : -1;
}

static int stream_write(struct cp_stream *s, const uint8_t *buf, size_t len)
{
    struct stream *st = (struct stream *)s;
    return st->closed ? -1 : write_all(st->fd, buf, len);
}

static void stream_close(struct cp_stream *s)
{
    struct stream *st = (struct stream *)s;
    st->closed = 1;
    shutdown(st->fd, SHUT_RDWR); /* cicbt sees the end and closes the channel; a reader here wakes */
}

static void hand_over(struct bt_cicbt *c, int *fd, int device)
{
    char peer[16];
    struct stream *st = calloc(1, sizeof(*st));
    if (!st) {
        shut(fd);
        return;
    }
    st->s.read = stream_read;
    st->s.write = stream_write;
    st->s.close = stream_close;
    st->fd = *fd;
    *fd = -1;
    st->next = c->streams;
    c->streams = st;
    c->want = 0;
    c->ran = c->session;
    c->tried = 0;
    c->last = device;
    snprintf(peer, sizeof(peer), "device %d", device);
    LOGI(TAG, "iAP2 channel with %s", peer);
    c->cfg.on_ready(c->cfg.user, &st->s, peer);
}

/* The answer on a served or called socket: the device that is connected, 0: nothing yet, -1: it came to nothing. */
static int answered(int fd, int *no_service)
{
    char t[64];
    unsigned d = 0;
    int r = readable(fd, 0);
    if (r <= 0)
        return r;
    if (read_line(fd, t, sizeof(t), 1000) < 0)
        return -1;
    if (sscanf(t, "connected %u", &d) == 1 && d >= 1 && d <= PHONES)
        return (int)d;
    if (strcmp(t, "ok") == 0)
        return 0;
    LOGI(TAG, "cicbt: %s", strncmp(t, "failed ", 7) == 0 ? t : "an answer not understood");
    *no_service = strcmp(t, "failed no such service") == 0;
    return -1;
}

/* ---- who is here ---- */

static void event(struct bt_cicbt *c, const char *l)
{
    unsigned d;
    if (sscanf(l, "here %u", &d) == 1 && d >= 1 && d <= PHONES) {
        c->here |= 1u << (d - 1);
        c->tried &= ~(1u << (d - 1));
        c->no_iap &= ~(1u << (d - 1));
        if (!c->ran && (!c->streams || c->streams->closed))
            c->want = 1;
        c->next = now_ms() + OPEN_AFTER_MS;
    } else if (sscanf(l, "known %u", &d) == 1 && d >= 1 && d <= PHONES) {
        c->no_iap &= ~(1u << (d - 1)); /* maybe another phone than the one that had this number */
    } else if (sscanf(l, "gone %u", &d) == 1 && d >= 1 && d <= PHONES) {
        c->here &= ~(1u << (d - 1));
    } else if (strcmp(l, "off") == 0) {
        c->here = 0;
    }
}

/* 0, or -1: cicbt went. */
static int events_poll(struct bt_cicbt *c, int timeout_ms)
{
    char buf[256];
    ssize_t n, i;
    int r = readable(c->events, timeout_ms);
    if (r <= 0)
        return r;
    n = read(c->events, buf, sizeof(buf));
    if (n <= 0)
        return -1;
    for (i = 0; i < n; i++) {
        if (buf[i] != '\n') {
            if (c->len < sizeof(c->line) - 1)
                c->line[c->len++] = buf[i];
            continue;
        }
        c->line[c->len] = '\0';
        c->len = 0;
        event(c, c->line);
    }
    return 0;
}

/* Whom to call now: the last one, here or not, then whoever is here. cicbt itself brings the other phones back. */
static int choose(const struct bt_cicbt *c)
{
    unsigned skip = c->tried | c->no_iap;
    int d;
    if (c->last && !(skip >> (c->last - 1) & 1u))
        return c->last;
    for (d = 1; d <= PHONES; d++)
        if ((c->here & ~skip) >> (d - 1) & 1u)
            return d;
    return 0;
}

static void call_tick(struct bt_cicbt *c)
{
    char t[80];
    int d, no_service = 0;
    if (c->manual || c->off || c->session) { /* also a call that is out */
        shut(&c->call);
        return;
    }
    if (c->soon) {
        c->soon = 0;
        c->tried = c->no_iap = 0;
        if (c->next > now_ms() + OPEN_AFTER_MS)
            c->next = now_ms() + OPEN_AFTER_MS;
    }
    if (c->call >= 0) {
        d = answered(c->call, &no_service);
        if (d > 0) {
            hand_over(c, &c->call, d);
            snprintf(t, sizeof(t), "last " SERVICE " %d\n", d);
            (void)ask(c->cfg.path, t, t, sizeof(t));
        } else if (d < 0) {
            shut(&c->call);
            if (no_service)
                c->no_iap |= 1u << (c->calling - 1);
        }
        return;
    }
    if (!c->want || now_ms() < c->next)
        return;
    d = choose(c);
    if (!d) {
        c->tried = 0;
        c->next = now_ms() + AGAIN_MS;
        return;
    }
    c->tried |= 1u << (d - 1);
    c->calling = d;
    snprintf(t, sizeof(t), "call %d serial " IPHONE_UUID "\n", d);
    c->call = open_line(c->cfg.path, t);
}

static void *client_main(void *arg)
{
    struct bt_cicbt *c = arg;
    char t[64];
    struct timespec second = {1, 0};
    while (!c->stop) {
        int d, unused = 0;
        if (c->events < 0) {
            c->here = c->len = 0;
            c->events = open_line(c->cfg.path, "events\n");
            if (c->events < 0) {
                nanosleep(&second, NULL);
                continue;
            }
            if (ask(c->cfg.path, "last " SERVICE "\n", t, sizeof(t)) < 0 || sscanf(t, "last %d", &c->last) != 1 ||
                c->last < 0 || c->last > PHONES)
                c->last = 0;
        }
        if (c->serve < 0)
            c->serve = open_line(c->cfg.path, SERVE);
        if (events_poll(c, 200) < 0) {
            LOGW(TAG, "cicbt went: its socket is opened again");
            shut(&c->events);
            shut(&c->serve);
            shut(&c->call);
            continue;
        }
        d = c->serve >= 0 ? answered(c->serve, &unused) : 0;
        if (d > 0 && c->streams && d != c->last && (c->session || !c->streams->closed)) {
            LOGI(TAG, "device %d wants iAP2 while another phone has it: not now", d);
            shut(&c->serve); /* as bt_stack.c may_come_locked: its iAP2 would end the first one's CarPlay */
        } else if (d > 0 && c->cfg.iap2_up && c->cfg.iap2_up(c->cfg.user)) {
            /* cicbt keeps the Bluetooth link that bt_stack.c drops, so the phone can open iAP2 a second time. Handed on,
             * it would end the one that carries position, titles and calls. */
            LOGI(TAG, "device %d opens iAP2 again, which runs over AirPlay already: not needed", d);
            shut(&c->serve);
        } else if (d > 0) {
            shut(&c->call);
            hand_over(c, &c->serve, d);
        } else if (d < 0) {
            shut(&c->serve);
            nanosleep(&second, NULL);
        }
        if (!c->want && !c->session && !c->ran && c->streams && c->streams->closed) { /* it ended without CarPlay */
            c->want = 1;
            c->next = now_ms() + AGAIN_MS;
        }
        call_tick(c);
    }
    return NULL;
}

/* ---- outside ---- */

struct bt_cicbt *bt_cicbt_start(const struct bt_cicbt_cfg *cfg)
{
    struct bt_cicbt *c = calloc(1, sizeof(*c));
    struct timespec ts = {0, 250000000L};
    int64_t start = now_ms();
    int n, wait_ms = 10000;
    char t[64];
    if (!c)
        return NULL;
    c->cfg = *cfg;
    c->events = c->serve = c->call = -1;
    while (!c->mac[0] && now_ms() - start < wait_ms && !(cfg->cancelled && cfg->cancelled())) {
        n = ask(cfg->path, "address\n", t, sizeof(t));
        if (n >= 0 && sscanf(t, "address %17s", c->mac) == 1)
            break;
        if (n >= 0 && strcmp(t, "failed off") == 0)
            wait_ms = 30000; /* it runs, and the stick's Bluetooth is still starting: at a cold boot */
        nanosleep(&ts, NULL);
    }
    if (strlen(c->mac) != 17 || pthread_create(&c->thread, NULL, client_main, c) != 0) {
        LOGE(TAG, "cicbt's Bluetooth is not ready");
        free(c);
        return NULL;
    }
    return c;
}

void bt_cicbt_stop(struct bt_cicbt *c)
{
    struct stream *st;
    if (!c)
        return;
    c->stop = 1;
    pthread_join(c->thread, NULL);
    shut(&c->events);
    shut(&c->serve);
    shut(&c->call);
    while ((st = c->streams) != NULL) {
        c->streams = st->next;
        close(st->fd);
        free(st);
    }
    free(c);
}

const char *bt_cicbt_mac(const struct bt_cicbt *c) { return c ? c->mac : ""; }

void bt_cicbt_recall(struct bt_cicbt *c, int force)
{
    if (force) {
        c->manual = c->off = 0; /* as bt_stack_recall */
        c->soon = 1;
    }
    c->want = 1;
}

void bt_cicbt_manual(struct bt_cicbt *c) { c->manual = 1; }
void bt_cicbt_hold(struct bt_cicbt *c, int off) { c->off = off; }
void bt_cicbt_session(struct bt_cicbt *c, int on)
{
    int began = on && !c->session;
    if (on)
        c->ran = 1;
    c->session = on;
    if (began)
        c->want = 0; /* what was wanted before is reached */
}
