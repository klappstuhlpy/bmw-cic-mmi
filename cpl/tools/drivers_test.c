/* Host test of cp_wireless_start_drivers and cp_drivers_wait: the plugin's own lwIP, mDNS and port list against a
 * pretend cicwlan. In a Linux with gcc, from cpl/ (submodules lwip and mbedtls checked out):
 *   L=$(awk '$1=="lwip"{print "third_party/lwip/"$2}' third_party/sources.txt); M=../aa/third_party/mbedtls
 *   gcc -w -g -fsanitize=address -std=gnu99 -D_GNU_SOURCE -Isrc -Isrc/common -Isrc/cic -Isrc/lwip_port \
 *     -Ithird_party/lwip/src/include -I$M/include tools/drivers_test.c src/common/cp_log.c src/common/cp_atomic.c \
 *     src/common/cp_mem.c src/net/*.c src/bt/*.c src/wireless/*.c src/airplay/ap_net_lwip.c src/lwip_port/sys_arch.c $L \
 *     $(ls $M/library/*.c | grep -v -e net_sockets -e timing) -lpthread -lm -o t && ./t
 * ./t SOCKET CONF: only the client, against another program at SOCKET. */
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "airplay/ap_net.h"
#include "wireless/ap_mlme.h"
#include "wireless/cp_wireless.h"

#define DIR "/tmp/cp_drivers_test"

static const uint8_t MAC[6] = {0xf4, 0xf2, 0x6d, 1, 2, 3}, PHONE[6] = {2, 0, 0, 0, 0, 7};
static const uint8_t IP[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0xf6, 0xf2, 0x6d, 0xff, 0xfe, 1, 2, 3};
static volatile int joined, left, left_why = -1, mdns, go, on_airplay;
static volatile char open_now[65536];
static volatile int sock, answered;
static volatile unsigned their_seq;

static void joined_cb(void *u, const uint8_t m[6]) { (void)u; assert(!memcmp(m, PHONE, 6)); joined++; }
static void left_cb(void *u, const uint8_t m[6], int why) { (void)u; assert(!memcmp(m, PHONE, 6)); left_why = why; left++; }
static int came_cb(void *u) { (void)u; return on_airplay; }

static int all(int fd, uint8_t *p, size_t n)
{
    while (n) {
        ssize_t k = read(fd, p, n);
        if (k <= 0)
            return -1;
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static void *reader(void *arg)
{
    int fd = *(int *)arg;
    uint8_t b[1600], h[2];
    while (all(fd, h, 2) == 0) {
        size_t n = (size_t)h[0] << 8 | h[1];
        assert(n >= 1 && n <= 1515 && all(fd, b, n) == 0);
        if (b[0] == 'O' || b[0] == 'C') {
            assert(n == 3);
            open_now[b[1] << 8 | b[2]] = b[0] == 'O';
            if (b[0] == 'O') {
                uint8_t a[6] = {0, 4, 'O', b[1], b[2], 1};
                assert(write(fd, a, 6) == 6);
            }
            continue;
        }
        /* Every frame: IPv6, from the hardware and the fe80:: address the driver gave. Only lwIP's multicast reports
         * (next header 0) come from "::" first; cicwlan drops those and nobody needs them. */
        assert(b[0] == 'F' && n >= 1 + 54 && b[13] == 0x86 && b[14] == 0xdd);
        assert(!memcmp(b + 7, MAC, 6) && (b[21] == 0 || !memcmp(b + 1 + 22, IP, 16)));
        if (b[21] == 58 && b[55] == 135) { /* "who has the phone's address?": the driver answers, as gate6.c */
            uint8_t a[3 + 86] = {0, 87, 'F'}, *e = a + 3;
            unsigned sum = 32 + 58;
            memcpy(e, MAC, 6);
            memcpy(e + 6, PHONE, 6);
            memcpy(e + 12, "\x86\xdd\x60\0\0\0\0\x20\x3a\xff", 10);
            memcpy(e + 22, b + 1 + 62, 16);
            memcpy(e + 38, IP, 16);
            memcpy(e + 54, "\x88\0\0\0\x60\0\0\0", 8);
            memcpy(e + 62, b + 1 + 62, 16);
            memcpy(e + 78, "\2\1", 2);
            memcpy(e + 80, PHONE, 6);
            for (int i = 22; i < 86; i += 2)
                sum += (unsigned)e[i] << 8 | e[i + 1];
            while (sum >> 16)
                sum = (sum & 0xffff) + (sum >> 16);
            e[56] = (uint8_t)(~sum >> 8);
            e[57] = (uint8_t)~sum;
            assert(write(fd, a, sizeof(a)) == sizeof(a));
        }
        if (b[21] == 6 && (b[1 + 54 + 13] & 0x12) == 0x12) {
            const uint8_t *q = b + 1 + 54 + 4;
            their_seq = (unsigned)q[0] << 24 | q[1] << 16 | q[2] << 8 | q[3];
            answered = 1;
        }
        if (joined && b[21] == 17 && !memcmp(b + 1, "\x33\x33\x00\x00\x00\xfb", 6)) {
            assert(open_now[5353]);
            mdns++;
        }
    }
    return NULL;
}

/* One TCP segment from the phone, port 50000, with a right checksum. */
static void segment(int port, unsigned seq, unsigned ack, int flags)
{
    static const uint8_t from[16] = {0xfe, 0x80, [8] = 0, 0, 0, 0xff, 0xfe, 0, 0, 7};
    uint8_t r[3 + 74] = {0, 75, 'F'}, *e = r + 3, *t = e + 54;
    unsigned sum = 20 + 6;
    memcpy(e, MAC, 6);
    memcpy(e + 6, PHONE, 6);
    memcpy(e + 12, "\x86\xdd\x60\0\0\0\0\x14\x06\x40", 10);
    memcpy(e + 22, from, 16);
    memcpy(e + 38, IP, 16);
    memcpy(t, (uint8_t[]){0xc3, 0x50, port >> 8, port, seq >> 24, seq >> 16, seq >> 8, seq, ack >> 24, ack >> 16, ack >> 8,
                          ack, 0x50, flags, 0xff, 0xff, 0, 0, 0, 0}, 20);
    for (int i = 22; i < 74; i += 2)
        sum += (unsigned)e[i] << 8 | e[i + 1];
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    t[16] = (uint8_t)(~sum >> 8);
    t[17] = (uint8_t)~sum;
    assert(write(sock, r, sizeof(r)) == sizeof(r));
}

static void *driver(void *arg)
{
    int l = *(int *)arg, fd;
    uint8_t b[16];
    pthread_t th;
    static const char ok[] = "ok f4:f2:6d:01:02:03 fe80::f6f2:6dff:fe01:203\n";
    sleep(13); /* it starts the radio: 31-35 s in the emulator, and nobody is answered meanwhile */
    fd = accept(l, NULL, NULL);
    assert(all(fd, b, 12) == 0 && !memcmp(b, "frames ipv6\n", 12));
    assert(write(fd, ok, sizeof(ok) - 1) == sizeof(ok) - 1);
    assert(write(fd, "\0\7J\2\0\0\0\0\7", 9) == 9);
    sock = fd;
    pthread_create(&th, NULL, reader, &fd);
    while (go < 1)
        usleep(10000);
    assert(write(fd, "\0\7L\2\0\0\0\0\7", 9) == 9);
    while (go < 2)
        usleep(10000);
    shutdown(fd, SHUT_RDWR); /* the driver ends */
    pthread_join(th, NULL);
    close(fd);
    return NULL;
}

static void until(volatile int *what, int n)
{
    for (int i = 0; i < 500 && *what < n; i++)
        usleep(10000);
    assert(*what >= n);
}

static void touch(const char *name)
{
    char p[100];
    FILE *f;
    snprintf(p, sizeof(p), DIR "/%s", name);
    assert((f = fopen(p, "w")) != NULL);
    fclose(f);
}

/* A driver's socket; closed again, it is one whose driver was killed: the file stays. */
static int door(const char *name)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    snprintf(a.sun_path, sizeof(a.sun_path), DIR "/%s", name);
    unlink(a.sun_path);
    assert(fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(fd, 8) == 0);
    return fd;
}

static void *later(void *unused)
{
    (void)unused;
    usleep(600000);
    door("wifi");
    door("bluetooth");
    return NULL;
}

static void selection(void)
{
    pthread_t th;
    uint64_t since = 0;
    int wifi, bt;
    assert(system("rm -rf " DIR " && mkdir -p " DIR "/apps/wifi " DIR "/apps/bt") == 0);
    assert(!cp_drivers_present(DIR) && !cp_drivers_wait(DIR, DIR, 5000, NULL)); /* not at boot: no wait */
    wifi = door("wifi");
    assert(!cp_drivers_present(DIR)); /* one is not enough */
    bt = door("bluetooth");
    for (int i = 0; i < 20; i++)
        assert(cp_drivers_present(DIR)); /* also one too busy to answer */
    close(wifi);
    assert(!cp_drivers_present(DIR)); /* its file is still there, nobody behind it */
    close(bt);
    assert(!cp_drivers_wait(DIR, DIR, 5000, NULL));
    touch("apps/wifi/BOOT");
    touch("apps/bt/BOOT");
    assert(!cp_drivers_wait(DIR, DIR, 300, NULL));
    pthread_create(&th, NULL, later, NULL);
    assert(cp_drivers_wait(DIR, DIR, 5000, NULL));
    pthread_join(th, NULL);
    unlink(DIR "/wifi");
    touch("apps/bt/DISABLE");
    assert(!cp_drivers_wait(DIR, DIR, 5000, NULL));

    /* The stick is pulled: cicwlan runs on and says nothing. A short drop is the stick coming back by itself. */
    assert(!cp_drivers_dongle_away(&since, 1, 1000) && !cp_drivers_dongle_away(&since, 0, 2000));
    assert(!cp_drivers_dongle_away(&since, 0, 11000) && !cp_drivers_dongle_away(&since, 1, 11500));
    assert(!cp_drivers_dongle_away(&since, 0, 12000) && !cp_drivers_dongle_away(&since, 0, 21000));
    assert(cp_drivers_dongle_away(&since, 0, 22000));
}

static volatile int stop_now;
static int stopped(void) { return stop_now; }
static void *stopper(void *unused) { (void)unused; sleep(1); stop_now = 1; return NULL; }

/* A stop while the driver starts its radio does not wait for it. */
static void stop_while_waiting(void)
{
    struct cp_wireless_cfg cfg;
    struct timespec a, b;
    pthread_t th;
    int l = door("wifi");
    memset(&cfg, 0, sizeof(cfg));
    cfg.cancelled = stopped;
    clock_gettime(CLOCK_MONOTONIC, &a);
    pthread_create(&th, NULL, stopper, NULL);
    assert(!cp_wireless_start_drivers(&cfg, DIR "/wifi", NULL, DIR "/none"));
    clock_gettime(CLOCK_MONOTONIC, &b);
    assert((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 < 1600);
    pthread_join(th, NULL);
    close(l);
}

int main(int argc, char **argv)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = DIR "/sock"};
    struct cp_wireless_cfg cfg;
    struct cp_wireless *w;
    pthread_t th;
    int l = -1, tcp, udp, port, dynamic;
    FILE *f;
    signal(SIGPIPE, SIG_IGN);
    if (argc < 3) {
        selection();
        assert((f = fopen(DIR "/wifi.conf", "w")) != NULL);
        fputs("name=My Car\npassword=made up for a test\nchannel=149\n", f);
        fclose(f);
        l = socket(AF_UNIX, SOCK_STREAM, 0);
        assert(bind(l, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(l, 2) == 0);
        pthread_create(&th, NULL, driver, &l);
    }
    memset(&cfg, 0, sizeof(cfg));
    tcp = ap_net_tcp_listen(NULL, 7000, &port); /* AirPlay listens before the Wi-Fi is there */
    assert(tcp >= 0 && port == 7000);
    cfg.airplay_port = port;
    cfg.device_id = "AA:BB:CC:DD:EE:FF";
    cfg.source_version = "950.7.1";
    cfg.on_sta_authorized = joined_cb;
    cfg.on_sta_disconnected = left_cb;
    cfg.airplay_came = came_cb;
    w = cp_wireless_start_drivers(&cfg, argc < 3 ? a.sun_path : argv[1], NULL, argc < 3 ? DIR "/wifi.conf" : argv[2]);
    assert(w && !cp_wireless_ipv4(w)[0] && cp_wireless_ipv6(w)[0]);
    until(&joined, 1);
    if (argc >= 3) {
        sleep(4);
    } else {
        assert(!strcmp(cp_wireless_ssid(w), "My Car") && !strcmp(cp_wireless_passphrase(w), "made up for a test"));
        assert(cp_wireless_channel(w) == 149 && !memcmp(cp_wireless_bssid(w), MAC, 6));
        until(&mdns, 1);
        assert(open_now[7000] && open_now[5353]);
        udp = ap_net_udp_open(NULL, &dynamic); /* a session's port opens and closes by itself */
        usleep(200000);
        assert(udp >= 0 && open_now[dynamic]);
        ap_net_close(udp);
        usleep(200000);
        assert(!open_now[dynamic] && open_now[7000]);

        /* A connection keeps its port open after its listener has gone; the last close takes it back. */
        int conn, lis = ap_net_tcp_listen(NULL, 0, &dynamic);
        struct ap_addr peer;
        usleep(200000);
        assert(lis >= 0 && open_now[dynamic]);
        segment(dynamic, 1000, 0, 0x02);
        until(&answered, 1);
        segment(dynamic, 1001, their_seq + 1, 0x10);
        conn = ap_net_accept(lis, 2000, &peer);
        assert(conn >= 0);
        ap_net_close(lis);
        usleep(200000);
        assert(open_now[dynamic]);
        segment(dynamic, 1001, their_seq + 1, 0x14); /* the phone resets it */
        usleep(200000);
        ap_net_close(conn);
        usleep(200000);
        assert(!open_now[dynamic]);
        assert(!left && !cp_wireless_dongle_gone(w));
        /* It just goes away: the driver says nothing. Its silence counts once it was on AirPlay. */
        sleep(16);
        assert(!left);
        on_airplay = 1;
        segment(dynamic, 1, 0, 0x04);
        sleep(12);
        assert(!left);
        until(&left, 1);
        assert(left_why == AP_STA_GONE_IDLE && !cp_wireless_dongle_gone(w));
        go = 1;
        until(&left, 2);
        assert(left_why == AP_STA_GONE_BY_STA);
        go = 2;
        pthread_join(th, NULL);
        usleep(500000);
        assert(cp_wireless_dongle_gone(w)); /* the session ends */
    }
    cp_wireless_stop(w);
    ap_net_close(tcp);
    if (argc < 3)
        stop_while_waiting();
    if (argc < 3)
        assert(system("rm -rf " DIR) == 0);
    puts("drivers: ok");
    return 0;
}
