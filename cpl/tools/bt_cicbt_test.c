/* Host test of bt/bt_cicbt.c against a pretend cicbt. In a Linux with gcc, from cpl/:
 *   gcc -Wall -Wextra -Isrc -Isrc/common -D_GNU_SOURCE tools/bt_cicbt_test.c src/bt/bt_cicbt.c src/common/cp_log.c \
 *     -lpthread -o t && ./t */
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "bt/bt_cicbt.h"

#define PATH "/tmp/bt_cicbt_test.sock"

static int listener;
static volatile int served_fd = -1, called_fd = -1, events_fd = -1, n_calls, n_serves, last_set, refuse_2, off_ms, iap2_up;
static struct cp_stream *volatile got;
static char got_peer[16];

static void say(int fd, const char *t) { assert(write(fd, t, strlen(t)) == (ssize_t)strlen(t)); }

static void *driver(void *unused)
{
    (void)unused;
    for (;;) {
        char t[300] = {0};
        int fd = accept(listener, NULL, NULL);
        if (fd < 0 || read(fd, t, sizeof(t) - 1) <= 0)
            return NULL;
        if (!strcmp(t, "address\n")) {
            say(fd, off_ms > 0 ? "failed off\n" : "address AA:BB:CC:DD:EE:FF\n");
            off_ms -= 250;
            close(fd);
        } else if (!strcmp(t, "last carplay\n")) {
            say(fd, "last 0\n");
            close(fd);
        } else if (!strcmp(t, "last carplay 2\n")) {
            last_set = 2;
            say(fd, "last 2 Anna\n");
            close(fd);
        } else if (!strcmp(t, "events\n")) {
            say(fd, "known 1 Pixel\nknown 2 Anna\nready\nhere 1 Pixel\nhere 2 Anna\n");
            events_fd = fd;
        } else if (!strcmp(t, "call 1 serial 00000000decafadedecadeafdecacafe\n")) {
            n_calls++;
            say(fd, "failed no such service\n");
            close(fd);
        } else if (!strcmp(t, "call 2 serial 00000000decafadedecadeafdecacafe\n")) {
            n_calls++;
            if (refuse_2) {
                say(fd, "failed no such service\n");
                close(fd);
                continue;
            }
            called_fd = fd;
            say(fd, "connected 2 Anna\n\xff\x55"); /* the phone's bytes right behind the line */
        } else {
            assert(!strncmp(t, "serve carplay uuid=00000000decafadedecadeafdecacaff search=", 58));
            n_serves++;
            served_fd = fd;
            say(fd, "ok\n");
        }
    }
}

static void on_ready(void *user, struct cp_stream *s, const char *peer)
{
    (void)user;
    strcpy(got_peer, peer);
    got = s;
}

static int up(void *user) { (void)user; return iap2_up; }

static void wait_for(int what)
{
    for (int i = 0; i < 100; i++) {
        if (what ? got != NULL : served_fd >= 0)
            return;
        usleep(100000);
    }
    assert(!"timeout");
}

int main(void)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = PATH};
    struct bt_cicbt_cfg cfg = {.path = "/tmp/nobody-there", .on_ready = on_ready, .iap2_up = up};
    struct cp_stream *s;
    struct bt_cicbt *c;
    uint8_t b[8];
    pthread_t th;
    signal(SIGPIPE, SIG_IGN);
    unlink(PATH);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(bind(listener, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(listener, 8) == 0);
    assert(pthread_create(&th, NULL, driver, NULL) == 0);
    cfg.path = PATH;
    off_ms = 13000; /* a cold boot: the socket is there before the stick's Bluetooth */
    c = bt_cicbt_start(&cfg);
    assert(c && !strcmp(bt_cicbt_mac(c), "AA:BB:CC:DD:EE:FF"));

    /* Both are here: the one without iAP2 is asked once, then the iPhone. */
    wait_for(1);
    s = got;
    got = NULL;
    assert(!strcmp(got_peer, "device 2") && n_calls == 2);
    assert(s->read(s, b, sizeof(b), 1000) == 2 && !memcmp(b, "\xff\x55", 2));
    assert(s->write(s, b, 2) == 0 && read(called_fd, b, 2) == 2);
    usleep(500000);
    assert(last_set == 2);

    bt_cicbt_session(c, 1); /* CarPlay runs, its Bluetooth is dropped */
    s->close(s);
    assert(read(called_fd, b, 1) == 0);             /* cicbt sees the end */
    assert(s->read(s, b, 1, 100) == -1 && s->write(s, b, 1) == -1); /* and a late user gets an error */

    /* The phone comes by itself. */
    wait_for(0);
    say(served_fd, "connected 2 Anna\nAT");
    wait_for(1);
    assert(!strcmp(got_peer, "device 2") && got->read(got, b, 8, 1000) == 2);
    got->close(got);
    got = NULL;
    while (n_serves < 2) /* offered again */
        usleep(10000);
    usleep(100000);
    iap2_up = 1;
    say(served_fd, "connected 2 Anna\n"); /* the same one again: it must not restart the iAP2 that runs over AirPlay */
    assert(read(served_fd, b, 1) == 0 && !got);
    iap2_up = 0;
    while (n_serves < 3)
        usleep(10000);
    usleep(100000);
    say(served_fd, "connected 1 Pixel\n"); /* another phone: its iAP2 would end the first one's CarPlay */
    assert(read(served_fd, b, 1) == 0 && !got);
    sleep(4);
    assert(n_calls == 2); /* none while CarPlay runs */
    say(events_fd, "here 1 Pixel\n"); /* nor later, for a phone that came meanwhile */
    usleep(500000);
    bt_cicbt_session(c, 0);
    sleep(5);
    assert(n_calls == 2);
    say(events_fd, "here 1 Pixel\n"); /* or that comes now, during screen mirroring */
    sleep(17);
    assert(n_calls == 2); /* it left CarPlay, maybe for screen mirroring: the session says when to call it back */
    bt_cicbt_manual(c);
    bt_cicbt_recall(c, 0);
    sleep(1);
    assert(n_calls == 2); /* nor after a disconnect by hand */
    got = NULL;
    bt_cicbt_recall(c, 1); /* Connect pressed: now, not after the pause between two rounds */
    for (int i = 0; i < 40 && !got; i++)
        usleep(100000);
    assert(got && n_calls == 3 && !strcmp(got_peer, "device 2")); /* the last one first */

    /* "No such service" counts until the phone comes again or Connect is pressed: 1 may be another phone by now. */
    for (int i = 0; i < 2; i++) {
        refuse_2 = 1;
        got->close(got);
        got = NULL;
        if (i)
            say(events_fd, "here 1 Pixel\nhere 2 Anna\n");
        else
            bt_cicbt_recall(c, 1);
        for (int k = 0; k < 120 && n_calls < 5 + 3 * i; k++)
            usleep(100000);
        assert(n_calls == 5 + 3 * i);
        usleep(500000);
        refuse_2 = 0;
        if (i)
            say(events_fd, "here 2 Anna\n");
        else
            bt_cicbt_recall(c, 1);
        for (int k = 0; k < 120 && !got; k++)
            usleep(100000);
        assert(got && n_calls == 6 + 3 * i);
    }
    bt_cicbt_stop(c);
    unlink(PATH);
    puts("bt_cicbt: ok");
    return 0;
}
