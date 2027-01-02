/* Host test of wireless/wl_sock.c against a pretend cicwlan. In a Linux with gcc, from cpl/:
 *   gcc -Wall -Wextra -Isrc -D_GNU_SOURCE tools/wl_sock_test.c src/wireless/wl_sock.c -lpthread -o t && ./t */
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "wireless/wl_sock.h"

#define PATH "/tmp/wl_sock_test.sock"
static int listener;
static volatile int hung;

static void *driver(void *unused)
{
    static const char ok[] = "ok f4:f2:6d:01:02:03 fe80::f6f2:6dff:fe01:203\n";
    uint8_t out[4096], in[64];
    size_t n;
    int fd = accept(listener, NULL, NULL);
    (void)unused;
    assert(read(fd, in, sizeof(in)) == 12 && !memcmp(in, "frames ipv6\n", 12));
    /* the answer and the first record in one write; then a frame cut in two */
    memcpy(out, ok, sizeof(ok) - 1);
    n = sizeof(ok) - 1;
    n += wl_sock_record(out + n, 'J', "\x02\x00\x00\x00\x00\x07", 6);
    assert(write(fd, out, n) == (ssize_t)n);
    memset(in, 0x5a, 60);
    n = wl_sock_record(out, 'F', in, 60);
    assert(write(fd, out, 20) == 20);
    usleep(50000);
    assert(write(fd, out + 20, n - 20) == (ssize_t)(n - 20));
    assert(read(fd, in, sizeof(in)) == 5 && !memcmp(in, "\x00\x03O\x1b\x58", 5)); /* port 7000 */
    usleep(50000);
    assert(write(fd, "\xff\xff\x00", 3) == 3);
    close(fd);
    fd = accept(listener, NULL, NULL);
    assert(read(fd, in, sizeof(in)) == 12);
    assert(write(fd, "failed another program has IPv6\n", 32) == 32);
    close(fd);
    fd = accept(listener, NULL, NULL); /* one that hangs: it reads no more, and does not close */
    assert(read(fd, in, sizeof(in)) == 12);
    assert(write(fd, ok, sizeof(ok) - 1) == sizeof(ok) - 1);
    while (!hung)
        usleep(10000);
    close(fd);
    return NULL;
}

int main(void)
{
    static struct wl_sock_rx rx;
    static uint8_t big[WL_SOCK_OUT];
    struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = PATH};
    const uint8_t *rec;
    uint8_t mac[6], ip[16], o[8];
    char name[33], password[64];
    size_t len;
    int fd, channel;
    FILE *f;
    pthread_t th;
    signal(SIGPIPE, SIG_IGN);
    unlink(PATH);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(bind(listener, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(listener, 2) == 0);
    assert(pthread_create(&th, NULL, driver, NULL) == 0);

    assert(wl_sock_open("/tmp/nobody-there", mac, ip, 2000, NULL) < 0);
    fd = wl_sock_open(PATH, mac, ip, 2000, NULL);
    assert(fd >= 0 && !memcmp(mac, "\xf4\xf2\x6d\x01\x02\x03", 6));
    assert(!memcmp(ip, "\xfe\x80\0\0\0\0\0\0\xf6\xf2\x6d\xff\xfe\x01\x02\x03", 16));
    assert(wl_sock_fill(fd, &rx, 1000) == 1 && wl_sock_next(&rx, &rec, &len) == 1 && rec[0] == 'J' && len == 7);
    while (wl_sock_next(&rx, &rec, &len) == 0)
        assert(wl_sock_fill(fd, &rx, 1000) >= 0);
    assert(rec[0] == 'F' && len == 61 && rec[1] == 0x5a && rec[60] == 0x5a);
    assert(wl_sock_record(o, 'O', "\x1b\x58", 2) == 5 && wl_sock_write(fd, o, 5) == 0);
    assert(wl_sock_fill(fd, &rx, 1000) == 1 && wl_sock_next(&rx, &rec, &len) == -1);
    close(fd);
    assert(wl_sock_open(PATH, mac, ip, 2000, NULL) < 0);
    /* Its socket is full: the write gives up instead of waiting for ever, and the reader sees the end. */
    fd = wl_sock_open(PATH, mac, ip, 2000, NULL);
    assert(fd >= 0);
    while (wl_sock_write(fd, big, sizeof(big)) == 0)
        ;
    memset(&rx, 0, sizeof(rx));
    assert(wl_sock_fill(fd, &rx, 1000) == -1);
    hung = 1;
    close(fd);
    pthread_join(th, NULL);
    assert(wl_sock_open(PATH, mac, ip, 500, NULL) < 0); /* it takes the connection and never answers */
    unlink(PATH);

    assert((f = fopen(PATH, "w")) != NULL);
    fputs("# made up\r\nname=My Car\r\npassword=abc=def 1234567\r\nchannel=149\nwidth=20\n", f);
    fclose(f);
    assert(wl_conf_read(PATH, name, password, &channel) == 0);
    assert(!strcmp(name, "My Car") && !strcmp(password, "abc=def 1234567") && channel == 149);
    unlink(PATH);
    assert(wl_conf_read(PATH, name, password, &channel) < 0);
    puts("wl_sock: ok");
    return 0;
}
