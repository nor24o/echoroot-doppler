/*
 * ble_proxy.h: Passive/Active Bluetooth Low Energy (BLE) advertisement proxy
 * for Home Assistant via ESPHome Native API.
 *
 * Uses a raw Linux HCI socket (AF_BLUETOOTH / BTPROTO_HCI) on hci0 with zero
 * external library dependencies so it compiles and runs even on Linux 2.6.37.
 */
#ifndef BLE_PROXY_H
#define BLE_PROXY_H

#include <stddef.h>
#include <stdint.h>

/* Matches api.proto BluetoothScannerState */
enum ble_scanner_state {
    BLE_SCANNER_IDLE     = 0,
    BLE_SCANNER_STARTING = 1,
    BLE_SCANNER_RUNNING  = 2,
    BLE_SCANNER_FAILED   = 3,
    BLE_SCANNER_STOPPING = 4,
    BLE_SCANNER_STOPPED  = 5,
};

/* Matches api.proto BluetoothScannerMode */
enum ble_scanner_mode {
    BLE_SCANNER_PASSIVE = 0,
    BLE_SCANNER_ACTIVE  = 1,
};

struct ble_adv {
    uint64_t address;      /* 48-bit MAC in big-endian integer form (MSB=byte 5) */
    int32_t  rssi;         /* signed dBm */
    uint32_t address_type; /* 0=public, 1=random */
    uint8_t  data[62];
    uint8_t  data_len;
};

void ble_proxy_init(void);
void ble_proxy_stop(void);
int  ble_proxy_fd(void);                /* pollable HCI fd, or -1 if inactive */
void ble_proxy_handle_readable(void);   /* read HCI events & batch adverts */
void ble_proxy_flush(void);             /* flush queued adverts to api.c */

void ble_proxy_set_enabled(int on);
void ble_proxy_set_subscribed(int subscribed);
void ble_proxy_set_mode(int mode);      /* BLE_SCANNER_PASSIVE or ACTIVE */

int  ble_proxy_supported(void);         /* 1 if hci0 supports BT 4.0+ LE, 0 if Classic-only */
int  ble_proxy_state(void);
int  ble_proxy_mode(void);
unsigned long ble_proxy_adv_count(void);
const char *ble_proxy_mac(void);        /* "AA:BB:CC:DD:EE:FF" */

/* Pure parser exposed for unit tests */
int  ble_proxy_parse_hci_event(const uint8_t *pkt, size_t len,
                               struct ble_adv *out, int max_out);

#endif
