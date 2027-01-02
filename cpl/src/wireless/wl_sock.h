/*
 * Client of cicwlan, the Wi-Fi driver of isaacrivas10/bmw-cic-emulator: it owns the stick's Wi-Fi and hands IPv6
 * Ethernet frames to one program over a local socket (its README, "IPv6"). Only the protocol and the two files it
 * needs; cp_wireless.c has the threads.
 */
#ifndef WL_SOCK_H
#define WL_SOCK_H

#include <stddef.h>
#include <stdint.h>

#define WL_SOCK_PATH "/dev/shmem/wifi"
#define WL_CONF_PATH "/mnt/hbuser/cicapps/apps/wifi/wifi.conf"
#define WL_SOCK_PORTS 32 /* the driver opens no more; lwipopts.h allows 8 listeners and 20 UDP PCBs */
#define WL_SOCK_FRAME_MAX 1514u
#define WL_SOCK_OUT 24576u /* one write: up to 16 whole frames with their headers */

/* 1: a program answers at the socket dir/name. Its file alone says little: one that was killed leaves it. Never waits. */
int wl_sock_there(const char *dir, const char *name);
/* Asks for IPv6. The socket, and the only hardware and IPv6 address this side may use; -1: no driver, or it refuses, or
 * no answer for wait_ms: it answers nobody while it starts the radio. cancelled (may be NULL) ends the wait early. */
int wl_sock_open(const char *path, uint8_t mac[6], uint8_t ipv6[16], int wait_ms, int (*cancelled)(void));
/* Writes all of it; 0, or -1: the driver went, or read nothing for 5 s, and the socket is over. */
int wl_sock_write(int fd, const uint8_t *p, size_t len);
/* One record into out (len + 3 bytes): kind 'F' a frame, 'O' / 'C' a port (2 bytes, high byte first). Its size. */
size_t wl_sock_record(uint8_t *out, char kind, const void *p, size_t len);

struct wl_sock_rx {
    size_t at, n;
    uint8_t buf[32768];
};
/* Reads what is there, waiting at most timeout_ms. 1: something came, 0: nothing, -1: the driver closed it. What
 * wl_sock_next gave before is no longer valid. */
int wl_sock_fill(int fd, struct wl_sock_rx *r, int timeout_ms);
/* The next whole record: rec[0] its kind, len - 1 bytes after it. 1, 0: none whole yet, -1: not understood. */
int wl_sock_next(struct wl_sock_rx *r, const uint8_t **rec, size_t *len);

/* name=, password= and channel= of the driver's settings. 0, or -1 if the file or one of the first two is missing. */
int wl_conf_read(const char *path, char name[33], char password[64], int *channel);

#endif
