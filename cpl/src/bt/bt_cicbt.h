/*
 * The iAP2 channel over cicbt, the Bluetooth driver of isaacrivas10/bmw-cic-emulator (car/bluetooth): it owns the
 * stick's Bluetooth, the pairing and the phones, and gives programs one local socket. This side offers the iAP2
 * service there, calls the phone when CarPlay wants it, and hands each connection on as a cp_stream.
 */
#ifndef BT_CICBT_H
#define BT_CICBT_H

#include "cp_stream.h"

#define BT_CICBT_PATH "/dev/shmem/bluetooth"

struct bt_cicbt;

struct bt_cicbt_cfg {
    const char *path;
    /* A phone's iAP2 channel, opened by either side; peer: "device N". The stream stays valid until bt_cicbt_stop, also
     * after its close. On this client's thread. */
    void (*on_ready)(void *user, struct cp_stream *stream, const char *peer);
    int (*cancelled)(void); /* may be NULL */
    /* 1: iAP2 runs over AirPlay, a phone that opens it over Bluetooth again is turned away. May be NULL. */
    int (*iap2_up)(void *user);
    void *user;
};

/* NULL: no driver, or its Bluetooth is not ready within 10 s (30 s if the driver says that it is off). */
struct bt_cicbt *bt_cicbt_start(const struct bt_cicbt_cfg *cfg);
void bt_cicbt_stop(struct bt_cicbt *c);
const char *bt_cicbt_mac(const struct bt_cicbt *c); /* the car's own address, "AA:BB:CC:DD:EE:FF" */
/* Call the phone. force 0 leaves one alone that was disconnected by hand; 1 forgets that. */
void bt_cicbt_recall(struct bt_cicbt *c, int force);
void bt_cicbt_manual(struct bt_cicbt *c);          /* disconnected by hand: no call until a forced one */
void bt_cicbt_hold(struct bt_cicbt *c, int off);   /* 1: no calls (the car is being switched off) */
void bt_cicbt_session(struct bt_cicbt *c, int on); /* CarPlay runs: no calls */

#endif
