/*
 * ble_proxy.c: Raw Linux HCI BLE scanner for Home Assistant Bluetooth Proxy.
 *
 * Coexists with Classic Bluetooth A2DP (btmd-ng) by using a 50% LE scan duty
 * cycle (100 ms interval / 50 ms window) and gracefully reporting FAILED state
 * if the host/controller does not support HCI LE scanning.
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "sat.h"
#include "ble_proxy.h"

/* Standard Linux kernel Bluetooth HCI socket ABI (no libbluetooth headers needed) */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI 1
#define SOL_HCI     0
#define HCI_FILTER  2

#define HCI_COMMAND_PKT 0x01
#define HCI_EVENT_PKT   0x04

#define EVT_CMD_COMPLETE    0x0E
#define EVT_CMD_STATUS      0x0F
#define EVT_LE_META_EVENT   0x3E
#define SUBEVT_LE_ADV_REPORT 0x02

#define OGF_HOST_CTL    0x03
#define OCF_SET_EVENT_MASK 0x0001
#define OGF_INFO_PARAM  0x04
#define OCF_READ_BD_ADDR 0x0009
#define OGF_LE_CTL      0x08
#define OCF_LE_SET_EVENT_MASK  0x0001
#define OCF_LE_SET_SCAN_PARAMS 0x000B
#define OCF_LE_SET_SCAN_ENABLE 0x000C

#define HCI_OPCODE(ogf, ocf) ((uint16_t)(((ogf) << 10) | (ocf)))

struct sockaddr_hci_raw {
    sa_family_t hci_family;
    uint16_t    hci_dev;
    uint16_t    hci_channel;
};

struct hci_filter_raw {
    uint32_t type_mask;
    uint32_t event_mask[2];
    uint16_t opcode;
};

#define BLE_BATCH_MAX 16

static int hci_fd = -1;
static int ble_hw_supported = 1;
static int ble_enabled = 1;
static int ble_subscribed = 0;
static int ble_mode = BLE_SCANNER_PASSIVE;
static int ble_state = BLE_SCANNER_IDLE;
static unsigned long adv_total;
static char bt_mac[18];

static struct ble_adv batch[BLE_BATCH_MAX];
static int batch_len;

static void filter_set_bit(int nr, void *addr)
{
    uint32_t *p = addr;
    p[nr >> 5] |= (1u << (nr & 31));
}

static int hci_send_cmd(int fd, uint16_t opcode, const uint8_t *params, uint8_t plen)
{
    uint8_t buf[260];
    if (fd < 0)
        return -1;
    buf[0] = HCI_COMMAND_PKT;
    buf[1] = (uint8_t)(opcode & 0xff);
    buf[2] = (uint8_t)(opcode >> 8);
    buf[3] = plen;
    if (plen && params)
        memcpy(buf + 4, params, plen);
    ssize_t n = write(fd, buf, (size_t)plen + 4);
    return n == (ssize_t)plen + 4 ? 0 : -1;
}

static void detect_bt_hw(void)
{
    FILE *vf = fopen("/sys/class/bluetooth/hci0/hci_version", "r");
    if (vf) {
        int ver = -1;
        if (fscanf(vf, "%d", &ver) == 1 && ver >= 0 && ver < 6) {
            ble_hw_supported = 0;
            logi("ble_proxy: hci0 reports Bluetooth HCI version %d (< 6 / BT 4.0); "
                 "Classic BT only (no BLE hardware), proxy disabled", ver);
        }
        fclose(vf);
    }

    FILE *f = fopen("/sys/class/bluetooth/hci0/address", "r");
    if (f) {
        char line[32] = "";
        if (fgets(line, sizeof(line), f)) {
            size_t j = 0;
            for (size_t i = 0; line[i] && j < 17; i++) {
                if (isxdigit((unsigned char)line[i]) || line[i] == ':')
                    bt_mac[j++] = (char)toupper((unsigned char)line[i]);
            }
            bt_mac[j] = 0;
        }
        fclose(f);
    }
    if (strlen(bt_mac) != 17 || !strcmp(bt_mac, "00:00:00:00:00:00") ||
        !strcmp(bt_mac, "DE:AD:BE:EF:CA:FE")) {
        /* Derive deterministic unique fallback from Wi-Fi MAC (last byte + 1) */
        unsigned int b[6] = {0};
        if (sscanf(cfg.mac, "%x:%x:%x:%x:%x:%x",
                   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
            snprintf(bt_mac, sizeof(bt_mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                     b[0] & 0xffu, b[1] & 0xffu, b[2] & 0xffu,
                     b[3] & 0xffu, b[4] & 0xffu, (b[5] + 1u) & 0xffu);
        } else {
            strcopy(bt_mac, sizeof(bt_mac), "02:EC:40:00:00:02");
        }
    }
}

static void close_hci(void)
{
    if (hci_fd >= 0) {
        uint8_t dis[2] = { 0x00, 0x00 };
        hci_send_cmd(hci_fd, HCI_OPCODE(OGF_LE_CTL, OCF_LE_SET_SCAN_ENABLE), dis, 2);
        close(hci_fd);
        hci_fd = -1;
    }
    batch_len = 0;
}

static int start_scan(void)
{
    close_hci();
    if (!ble_hw_supported) {
        ble_state = BLE_SCANNER_FAILED;
        return -1;
    }
    if (!ble_enabled || !ble_subscribed) {
        ble_state = BLE_SCANNER_STOPPED;
        return 0;
    }

    int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, BTPROTO_HCI);
    if (fd < 0) {
        logw("ble_proxy: AF_BLUETOOTH HCI socket unavailable: %s", strerror(errno));
        ble_state = BLE_SCANNER_FAILED;
        return -1;
    }

    struct sockaddr_hci_raw addr;
    memset(&addr, 0, sizeof(addr));
    addr.hci_family = AF_BLUETOOTH;
    addr.hci_dev = 0; /* hci0 */
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        logw("ble_proxy: cannot bind hci0: %s", strerror(errno));
        close(fd);
        ble_state = BLE_SCANNER_FAILED;
        return -1;
    }

    struct hci_filter_raw flt;
    memset(&flt, 0, sizeof(flt));
    filter_set_bit(HCI_EVENT_PKT, &flt.type_mask);
    filter_set_bit(EVT_CMD_COMPLETE, flt.event_mask);
    filter_set_bit(EVT_CMD_STATUS, flt.event_mask);
    filter_set_bit(EVT_LE_META_EVENT, flt.event_mask);
    if (setsockopt(fd, SOL_HCI, HCI_FILTER, &flt, sizeof(flt)) < 0) {
        logw("ble_proxy: setsockopt(HCI_FILTER) failed: %s", strerror(errno));
        close(fd);
        ble_state = BLE_SCANNER_FAILED;
        return -1;
    }

    /* Ask controller for real BD_ADDR (response handled asynchronously) */
    hci_send_cmd(fd, HCI_OPCODE(OGF_INFO_PARAM, OCF_READ_BD_ADDR), NULL, 0);

    /* Enable LE Meta Event (bit 61) + LE Advertising Report mask on BT 4.0+ controllers */
    uint8_t evmask[8] = { 0xFF, 0xFF, 0xFB, 0xFF, 0x07, 0xF8, 0xBF, 0x3D };
    hci_send_cmd(fd, HCI_OPCODE(OGF_HOST_CTL, OCF_SET_EVENT_MASK), evmask, 8);
    uint8_t lemask[8] = { 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    hci_send_cmd(fd, HCI_OPCODE(OGF_LE_CTL, OCF_LE_SET_EVENT_MASK), lemask, 8);

    /* Ensure scan is disabled before updating scan parameters */
    uint8_t dis[2] = { 0x00, 0x00 };
    hci_send_cmd(fd, HCI_OPCODE(OGF_LE_CTL, OCF_LE_SET_SCAN_ENABLE), dis, 2);

    /* LE Set Scan Parameters:
     * type: 0=passive, 1=active
     * interval: 0x00A0 (160 * 0.625 ms = 100 ms)
     * window:   0x0050 (80 * 0.625 ms = 50 ms; 50% duty for A2DP coexistence)
     * own_addr_type: 0 (public), filter_policy: 0 (accept all) */
    uint8_t params[7] = {
        (uint8_t)(ble_mode == BLE_SCANNER_ACTIVE ? 1 : 0),
        0xA0, 0x00,
        0x50, 0x00,
        0x00,
        0x00
    };
    if (hci_send_cmd(fd, HCI_OPCODE(OGF_LE_CTL, OCF_LE_SET_SCAN_PARAMS), params, 7) < 0) {
        logw("ble_proxy: LE_Set_Scan_Parameters write failed: %s", strerror(errno));
        close(fd);
        ble_state = BLE_SCANNER_FAILED;
        return -1;
    }

    /* LE Set Scan Enable: enable=1, filter_duplicates=0 (for live RSSI tracking) */
    uint8_t en[2] = { 0x01, 0x00 };
    if (hci_send_cmd(fd, HCI_OPCODE(OGF_LE_CTL, OCF_LE_SET_SCAN_ENABLE), en, 2) < 0) {
        logw("ble_proxy: LE_Set_Scan_Enable write failed: %s", strerror(errno));
        close(fd);
        ble_state = BLE_SCANNER_FAILED;
        return -1;
    }

    hci_fd = fd;
    ble_state = BLE_SCANNER_RUNNING;
    logi("ble_proxy: started %s BLE scan on hci0 (MAC %s)",
         ble_mode == BLE_SCANNER_ACTIVE ? "active" : "passive", bt_mac);
    return 0;
}

int ble_proxy_parse_hci_event(const uint8_t *pkt, size_t len,
                              struct ble_adv *out, int max_out)
{
    /* Format: [0]=HCI_EVENT_PKT (0x04), [1]=event_code, [2]=plen, [3..]=payload */
    if (!pkt || !out || max_out <= 0 || len < 5)
        return 0;
    if (pkt[0] != HCI_EVENT_PKT || pkt[1] != EVT_LE_META_EVENT)
        return 0;
    size_t plen = pkt[2];
    if (3 + plen > len || plen < 2)
        return 0;
    if (pkt[3] != SUBEVT_LE_ADV_REPORT)
        return 0;

    int num_reports = pkt[4];
    size_t off = 5;
    int count = 0;

    for (int i = 0; i < num_reports && count < max_out; i++) {
        /* Each report: event_type(1) + addr_type(1) + bdaddr(6) + data_len(1) + data(N) + rssi(1) */
        if (off + 9 > 3 + plen)
            break;
        /* uint8_t event_type = pkt[off]; */
        uint8_t addr_type = pkt[off + 1];
        const uint8_t *b = pkt + off + 2;
        uint8_t dlen = pkt[off + 8];
        off += 9;
        if (off + dlen + 1 > 3 + plen)
            break;

        struct ble_adv *a = &out[count];
        memset(a, 0, sizeof(*a));
        /* Convert 6-byte LE HCI bdaddr to ESPHome 48-bit big-endian uint64 MAC */
        a->address = ((uint64_t)b[5] << 40) | ((uint64_t)b[4] << 32) |
                     ((uint64_t)b[3] << 24) | ((uint64_t)b[2] << 16) |
                     ((uint64_t)b[1] << 8)  |  (uint64_t)b[0];
        a->address_type = addr_type <= 4 ? addr_type : 0;
        a->data_len = dlen > sizeof(a->data) ? (uint8_t)sizeof(a->data) : dlen;
        if (a->data_len)
            memcpy(a->data, pkt + off, a->data_len);
        a->rssi = (int8_t)pkt[off + dlen];
        off += (size_t)dlen + 1;
        count++;
    }
    return count;
}

void ble_proxy_init(void)
{
    ble_hw_supported = 1;
    ble_enabled = cfg.ble_proxy ? 1 : 0;
    ble_subscribed = 0;
    ble_mode = BLE_SCANNER_PASSIVE;
    ble_state = BLE_SCANNER_IDLE;
    adv_total = 0;
    batch_len = 0;
    bt_mac[0] = 0;
    detect_bt_hw();
    if (!ble_hw_supported)
        ble_state = BLE_SCANNER_FAILED;
}

void ble_proxy_stop(void)
{
    close_hci();
    ble_subscribed = 0;
    ble_state = BLE_SCANNER_STOPPED;
}

int ble_proxy_fd(void) { return hci_fd; }

void ble_proxy_flush(void)
{
    if (batch_len > 0) {
        api_ble_advertisements(batch, batch_len);
        batch_len = 0;
    }
}

void ble_proxy_handle_readable(void)
{
    uint8_t pkt[512];
    for (int iter = 0; iter < 32 && hci_fd >= 0; iter++) {
        ssize_t n = read(hci_fd, pkt, sizeof(pkt));
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                break;
            logw("ble_proxy: hci0 read error: %s", n < 0 ? strerror(errno) : "eof");
            close_hci();
            ble_state = BLE_SCANNER_FAILED;
            api_ble_scanner_state();
            break;
        }
        if (n >= 7 && pkt[0] == HCI_EVENT_PKT && pkt[1] == EVT_CMD_STATUS) {
            uint8_t status = pkt[3];
            uint16_t op = (uint16_t)(pkt[5] | ((uint16_t)pkt[6] << 8));
            if ((op >> 10) == OGF_LE_CTL && status != 0) {
                logw("ble_proxy: controller does not support LE opcode 0x%04x (status 0x%02x)", op, status);
                ble_hw_supported = 0;
                close_hci();
                ble_state = BLE_SCANNER_FAILED;
                api_ble_scanner_state();
                break;
            }
            continue;
        }
        if (n >= 7 && pkt[0] == HCI_EVENT_PKT && pkt[1] == EVT_CMD_COMPLETE) {
            uint16_t op = (uint16_t)(pkt[4] | ((uint16_t)pkt[5] << 8));
            uint8_t status = pkt[6];
            if (op == HCI_OPCODE(OGF_INFO_PARAM, OCF_READ_BD_ADDR) && status == 0 && n >= 13) {
                snprintf(bt_mac, sizeof(bt_mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                         pkt[12], pkt[11], pkt[10], pkt[9], pkt[8], pkt[7]);
            } else if ((op == HCI_OPCODE(OGF_LE_CTL, OCF_LE_SET_SCAN_PARAMS) ||
                        op == HCI_OPCODE(OGF_LE_CTL, OCF_LE_SET_SCAN_ENABLE)) &&
                       status != 0 && status != 0x0C /* Command Disallowed (already enabled) */) {
                logw("ble_proxy: controller rejected LE opcode 0x%04x (status 0x%02x)", op, status);
                close_hci();
                ble_state = BLE_SCANNER_FAILED;
                api_ble_scanner_state();
                break;
            }
            continue;
        }
        struct ble_adv parsed[8];
        int got = ble_proxy_parse_hci_event(pkt, (size_t)n, parsed, 8);
        for (int i = 0; i < got; i++) {
            batch[batch_len++] = parsed[i];
            adv_total++;
            if (batch_len >= BLE_BATCH_MAX)
                ble_proxy_flush();
        }
    }
}

void ble_proxy_set_enabled(int on)
{
    ble_enabled = on ? 1 : 0;
    if (!ble_enabled) {
        close_hci();
        ble_state = BLE_SCANNER_STOPPED;
    } else if (ble_subscribed) {
        start_scan();
    } else {
        ble_state = BLE_SCANNER_IDLE;
    }
    api_ble_scanner_state();
}

void ble_proxy_set_subscribed(int subscribed)
{
    int want = subscribed ? 1 : 0;
    if (want == ble_subscribed && ((want && hci_fd >= 0) || !want))
        return;
    ble_subscribed = want;
    if (ble_subscribed && ble_enabled) {
        start_scan();
    } else {
        close_hci();
        ble_state = ble_enabled ? BLE_SCANNER_IDLE : BLE_SCANNER_STOPPED;
    }
    api_ble_scanner_state();
}

void ble_proxy_set_mode(int mode)
{
    int m = (mode == BLE_SCANNER_ACTIVE) ? BLE_SCANNER_ACTIVE : BLE_SCANNER_PASSIVE;
    if (m == ble_mode) {
        api_ble_scanner_state();
        return;
    }
    ble_mode = m;
    if (ble_subscribed && ble_enabled)
        start_scan();
    api_ble_scanner_state();
}

int ble_proxy_supported(void) { return ble_hw_supported; }
int ble_proxy_state(void) { return ble_state; }
int ble_proxy_mode(void) { return ble_mode; }
unsigned long ble_proxy_adv_count(void) { return adv_total; }
const char *ble_proxy_mac(void) { return bt_mac[0] ? bt_mac : cfg.mac; }
