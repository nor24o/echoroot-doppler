/*
 * portal.h: Wi-Fi fallback hotspot & captive portal for Amazon Echo 1st Gen.
 *
 * Uses binaries already present on the Echo rootfs (wpa_supplicant built with
 * AP_SUPPORT=y, dnsmasq, iptables, iwlist) to broadcast "Echo-Setup-XXXX" on
 * 192.168.4.1 whenever Wi-Fi fails to obtain an IPv4 address for
 * captive_portal_timeout_s seconds, or when manually triggered (5x Action
 * button press or Web UI).
 */
#ifndef PORTAL_H
#define PORTAL_H

#include <stdint.h>
#include <stddef.h>

void portal_init(void);
void portal_tick(uint64_t now);
int  portal_start(int manual);     /* 0 on success, -1 on failure */
void portal_stop(int reconnect_sta);
void portal_wifi_saved(void);      /* called after new Wi-Fi credentials are written */

int  portal_active(void);          /* 1 while AP/captive portal is running */
const char *portal_ssid(void);     /* e.g. "Echo-Setup-A274" */
const char *portal_cached_scan_path(void);

/* Pure helpers (exposed for unit tests) */
int  portal_is_captive_probe(const char *path);
void portal_build_ssid(const char *mac, char *out, size_t cap);

#endif
