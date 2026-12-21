/*
 * bt_presence.h: Classic Bluetooth 3.0 room presence tracker for Home Assistant.
 *
 * Uses hcitool (con / name) + l2ping fallback on a dedicated background thread
 * to detect known phones, smartwatches, and laptops by Bluetooth MAC address —
 * even when devices are NOT discoverable. Exposes binary_sensor (device_class
 * "presence") and text_sensor entities to Home Assistant via ESPHome API.
 */
#ifndef BT_PRESENCE_H
#define BT_PRESENCE_H

#include <stddef.h>
#include <stdint.h>

#define BT_PRESENCE_MAX 4

struct bt_device {
    int  used;
    char mac[18];          /* "AA:BB:CC:DD:EE:FF" */
    char label[48];        /* friendly name, e.g. "Phone" */
    int  present;          /* 1 = Home / detected, 0 = Away */
    int  misses;           /* consecutive failed probes */
    long last_seen_epoch;  /* time(NULL) when last seen, 0 if never */
    char method[16];       /* "connected", "name", "l2ping", "none" */
};

void bt_presence_init(const char *store_path);
void bt_presence_start(void);
void bt_presence_stop(void);

int  bt_presence_add(const char *mac, const char *label);  /* returns slot 0..3 or -1 */
int  bt_presence_delete(const char *mac);                  /* 0 on success, -1 not found */
int  bt_presence_list(struct bt_device *out, int max_out); /* copies all BT_PRESENCE_MAX slots */

int  bt_presence_any(void);                                /* 1 if any tracked device is present */
int  bt_presence_slot_present(int slot);                   /* 1 if slot 0..3 is used & present */
void bt_presence_slot_name(int slot, char *out, size_t cap);
void bt_presence_summary(char *out, size_t cap);           /* comma-separated present labels or "None" */

void bt_presence_set_enabled(int on);
int  bt_presence_enabled(void);
void bt_presence_set_params(int interval_s, int away_misses);
int  bt_presence_poll_dirty(void);                         /* returns 1 once when state changed */
void bt_presence_scan_now(void);                           /* wake worker for immediate probe */

/* Runs `hcitool scan` to discover currently discoverable Classic BT devices */
int  bt_presence_discover_json(char *out, size_t cap);

/* Pure helpers exposed for unit testing */
int  bt_presence_valid_mac(const char *mac, char *norm_out, size_t cap);
int  bt_presence_apply_probe(int slot, int found, const char *method, long now_epoch);

#endif
