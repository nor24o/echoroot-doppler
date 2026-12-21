/*
 * portal.c: Wi-Fi fallback AP & captive portal manager.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "sat.h"
#include "portal.h"
#include "web.h"

#define PORTAL_IP          "192.168.4.1"
#define PORTAL_NETMASK     "255.255.255.0"
#define PORTAL_DHCP_RANGE  "192.168.4.10,192.168.4.50,255.255.255.0,12h"
#define PORTAL_WPA_CONF    "/tmp/echo-ap-wpa.conf"
#define PORTAL_WPA_PID     "/tmp/echo-ap-wpa.pid"
#define PORTAL_DNSMASQ_PID "/tmp/echo-ap-dnsmasq.pid"
#define PORTAL_LEASES      "/tmp/echo-ap-leases"
#define PORTAL_SCAN_CACHE  "/tmp/echo-ap-scan.json"
#define PORTAL_AUTO_RETRY_MS (10ULL * 60ULL * 1000ULL)  /* retry station Wi-Fi after 10 min */

static int ap_active;
static int ap_manual;
static char ap_ssid[36] = "Echo-Setup";
static uint64_t offline_since;
static uint64_t ap_started_at;
static uint64_t sta_reconnect_at;
static int iptables_installed;

void portal_build_ssid(const char *mac, char *out, size_t cap)
{
    char hex[16];
    size_t n = 0;
    if (mac) {
        for (const char *p = mac; *p && n + 1 < sizeof(hex); p++) {
            if (isxdigit((unsigned char)*p))
                hex[n++] = (char)toupper((unsigned char)*p);
        }
    }
    hex[n] = 0;
    if (n >= 4)
        snprintf(out, cap, "Echo-Setup-%s", hex + (n - 4));
    else
        snprintf(out, cap, "Echo-Setup");
}

int portal_is_captive_probe(const char *path)
{
    if (!path)
        return 0;
    return !strcmp(path, "/generate_204") ||
           !strcmp(path, "/gen_204") ||
           !strcmp(path, "/hotspot-detect.html") ||
           !strcmp(path, "/library/test/success.html") ||
           !strcmp(path, "/connecttest.txt") ||
           !strcmp(path, "/ncsi.txt") ||
           !strcmp(path, "/redirect") ||
           !strcmp(path, "/canonical.html") ||
           !strcmp(path, "/success.txt") ||
           !strcmp(path, "/fwlink");
}

static int run_cmd(const char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0);
            dup2(devnull, 1);
            dup2(devnull, 2);
            if (devnull > 2)
                close(devnull);
        }
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0)
        return -1;
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static const char *find_bin(const char *a, const char *b, const char *c)
{
    if (a && access(a, X_OK) == 0) return a;
    if (b && access(b, X_OK) == 0) return b;
    if (c && access(c, X_OK) == 0) return c;
    return NULL;
}

static void kill_pidfile(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    long pid = 0;
    if (fscanf(f, "%ld", &pid) == 1 && pid > 1)
        kill((pid_t)pid, SIGTERM);
    fclose(f);
    unlink(path);
}

/* Returns 1 if cfg.iface has a non-zero IPv4 address (excluding our own AP IP). */
static int iface_has_sta_ipv4(const char *iface)
{
    if (!iface || !*iface)
        return 0;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return 0;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strcopy(ifr.ifr_name, sizeof(ifr.ifr_name), iface);
    int ok = 0;
    if (ioctl(s, SIOCGIFADDR, &ifr) == 0) {
        struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
        uint32_t ip = ntohl(sin->sin_addr.s_addr);
        /* Ignore 0.0.0.0, 127.x.x.x, 169.254.x.x (link-local), and 192.168.4.1 (AP) */
        if (ip != 0 && (ip >> 24) != 127 && (ip >> 16) != 0xA9FE && ip != 0xC0A80401u)
            ok = 1;
    }
    close(s);
    return ok;
}

static int wpa_conf_has_network(void)
{
    const char *path = cfg.wpa_conf[0] ? cfg.wpa_conf : "/etc/wpa_supplicant.conf";
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    char line[256];
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "ssid=")) {
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

/* Snapshot nearby Wi-Fi networks before switching wlan0 into AP mode, since
 * ath6kl cannot always run station scans while broadcasting an AP. */
static void cache_wifi_scan(void)
{
    const char *iwlist = find_bin("/sbin/iwlist", "/usr/sbin/iwlist", "/usr/bin/iwlist");
    if (!iwlist)
        return;
    int pfd[2];
    if (pipe(pfd) < 0)
        return;
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], 1);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, 2);
            close(devnull);
        }
        close(pfd[1]);
        execl(iwlist, "iwlist", cfg.iface, "scan", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    if (pid < 0) {
        close(pfd[0]);
        return;
    }
    FILE *fp = fdopen(pfd[0], "r");
    if (!fp) {
        close(pfd[0]);
        waitpid(pid, NULL, 0);
        return;
    }
    char out[8192];
    size_t pos = 0;
    int first = 1;
    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "{\"networks\":[");
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *q = strstr(line, "ESSID:\"");
        if (!q)
            continue;
        q += 7;
        char *end = strrchr(q, '"');
        if (!end || end == q)
            continue;
        *end = 0;
        char esc[128];
        web_json_escape(q, esc, sizeof(esc));
        if (pos + strlen(esc) + 16 < sizeof(out)) {
            pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "%s\"%s\"", first ? "" : ",", esc);
            first = 0;
        }
    }
    fclose(fp);
    waitpid(pid, NULL, 0);
    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "]}");

    if (!first) {
        FILE *cf = fopen(PORTAL_SCAN_CACHE, "w");
        if (cf) {
            fwrite(out, 1, pos, cf);
            fclose(cf);
        }
    }
}

static void portal_iptables_set(int add)
{
    const char *ipt = find_bin("/usr/sbin/iptables", "/sbin/iptables", "/usr/bin/iptables");
    if (!ipt)
        return;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", cfg.web_port > 0 ? cfg.web_port : 8080);
    const char *argv[] = {
        ipt, "-t", "nat", add ? "-A" : "-D", "PREROUTING",
        "-i", cfg.iface, "-p", "tcp", "--dport", "80",
        "-j", "REDIRECT", "--to-port", port_str, NULL
    };
    if (run_cmd(argv) == 0)
        iptables_installed = add ? 1 : 0;
    else if (!add)
        iptables_installed = 0;
}

void portal_init(void)
{
    portal_build_ssid(cfg.mac, ap_ssid, sizeof(ap_ssid));
    ap_active = 0;
    ap_manual = 0;
    offline_since = 0;
    ap_started_at = 0;
    sta_reconnect_at = 0;
}

int portal_start(int manual)
{
    if (ap_active)
        return 0;

    portal_build_ssid(cfg.mac, ap_ssid, sizeof(ap_ssid));
    const char *wpa = find_bin("/usr/bin/wpa_supplicant", "/usr/sbin/wpa_supplicant", "/sbin/wpa_supplicant");
    const char *dnsmasq = find_bin("/usr/sbin/dnsmasq", "/usr/bin/dnsmasq", "/sbin/dnsmasq");
    const char *ifconfig = find_bin("/sbin/ifconfig", "/usr/sbin/ifconfig", "/bin/ifconfig");
    const char *killall = find_bin("/usr/bin/killall", "/bin/killall", "/sbin/killall");
    if (!wpa || !ifconfig) {
        logw("portal: wpa_supplicant or ifconfig not available; cannot start setup AP");
        return -1;
    }

    logi("portal: starting Wi-Fi setup hotspot \"%s\" on %s (%s)", ap_ssid, cfg.iface, PORTAL_IP);
    cache_wifi_scan();

    /* Stop existing station wpa_supplicant & DHCP client */
    if (killall) {
        const char *k1[] = { killall, "wpa_supplicant", NULL };
        const char *k2[] = { killall, "udhcpc", NULL };
        run_cmd(k1);
        run_cmd(k2);
    }
    kill_pidfile(PORTAL_DNSMASQ_PID);
    usleep(200000);

    mkdir("/tmp/run", 0755);
    FILE *f = fopen(PORTAL_WPA_CONF, "w");
    if (!f) {
        loge("portal: cannot write %s: %s", PORTAL_WPA_CONF, strerror(errno));
        return -1;
    }
    fprintf(f,
            "ctrl_interface=/tmp/run/wpa_ap\n"
            "ap_scan=2\n"
            "network={\n"
            "    ssid=\"%s\"\n"
            "    mode=2\n"
            "    frequency=2437\n"
            "    key_mgmt=NONE\n"
            "}\n", ap_ssid);
    fclose(f);

    /* Bring interface up with static AP IP */
    const char *up[] = { ifconfig, cfg.iface, PORTAL_IP, "netmask", PORTAL_NETMASK, "up", NULL };
    run_cmd(up);

    /* Start AP via Buildroot wpa_supplicant (nl80211, fallback wext) */
    const char *start_nl[] = {
        wpa, "-B", "-P", PORTAL_WPA_PID, "-D", "nl80211",
        "-i", cfg.iface, "-c", PORTAL_WPA_CONF, NULL
    };
    if (run_cmd(start_nl) != 0) {
        const char *start_wext[] = {
            wpa, "-B", "-P", PORTAL_WPA_PID, "-D", "wext",
            "-i", cfg.iface, "-c", PORTAL_WPA_CONF, NULL
        };
        if (run_cmd(start_wext) != 0) {
            loge("portal: failed to start wpa_supplicant AP on %s", cfg.iface);
            return -1;
        }
    }

    /* Re-assert AP IP after wpa_supplicant binds the interface */
    run_cmd(up);

    /* Start dnsmasq DHCP + wildcard captive portal DNS */
    if (dnsmasq) {
        char iface_arg[48], addr_arg[64], dhcp_arg[96], pid_arg[96], lease_arg[96];
        snprintf(iface_arg, sizeof(iface_arg), "--interface=%s", cfg.iface);
        snprintf(addr_arg, sizeof(addr_arg), "--address=/#/%s", PORTAL_IP);
        snprintf(dhcp_arg, sizeof(dhcp_arg), "--dhcp-range=%s", PORTAL_DHCP_RANGE);
        snprintf(pid_arg, sizeof(pid_arg), "--pid-file=%s", PORTAL_DNSMASQ_PID);
        snprintf(lease_arg, sizeof(lease_arg), "--dhcp-leasefile=%s", PORTAL_LEASES);
        const char *dm[] = {
            dnsmasq, "--bind-interfaces", "--no-resolv", "--no-hosts",
            iface_arg, addr_arg, dhcp_arg, pid_arg, lease_arg, NULL
        };
        if (run_cmd(dm) != 0)
            logw("portal: dnsmasq failed to start (manual IP http://%s:%d still works)",
                 PORTAL_IP, cfg.web_port > 0 ? cfg.web_port : 8080);
    }

    /* Redirect HTTP port 80 -> built-in Web UI port for automatic phone pop-up */
    portal_iptables_set(1);

    ap_active = 1;
    ap_manual = manual ? 1 : 0;
    ap_started_at = now_ms();
    offline_since = 0;
    return 0;
}

void portal_stop(int reconnect_sta)
{
    if (!ap_active)
        return;

    logi("portal: stopping Wi-Fi setup hotspot \"%s\"%s",
         ap_ssid, reconnect_sta ? " and reconnecting to station Wi-Fi" : "");

    if (iptables_installed)
        portal_iptables_set(0);
    kill_pidfile(PORTAL_DNSMASQ_PID);
    kill_pidfile(PORTAL_WPA_PID);
    unlink(PORTAL_WPA_CONF);

    const char *killall = find_bin("/usr/bin/killall", "/bin/killall", "/sbin/killall");
    if (killall) {
        const char *k1[] = { killall, "wpa_supplicant", NULL };
        run_cmd(k1);
    }

    ap_active = 0;
    ap_manual = 0;
    ap_started_at = 0;
    offline_since = 0;
    sta_reconnect_at = 0;

    if (reconnect_sta) {
        const char *ifconfig = find_bin("/sbin/ifconfig", "/usr/sbin/ifconfig", "/bin/ifconfig");
        const char *wpa = find_bin("/usr/bin/wpa_supplicant", "/usr/sbin/wpa_supplicant", "/sbin/wpa_supplicant");
        const char *udhcpc = find_bin("/sbin/udhcpc", "/usr/sbin/udhcpc", "/usr/bin/udhcpc");
        const char *ifup = find_bin("/sbin/ifup", "/usr/sbin/ifup", NULL);
        const char *ifdown = find_bin("/sbin/ifdown", "/usr/sbin/ifdown", NULL);

        usleep(200000);
        if (ifdown && ifup) {
            const char *d[] = { ifdown, cfg.iface, NULL };
            const char *u[] = { ifup, cfg.iface, NULL };
            run_cmd(d);
            if (run_cmd(u) == 0)
                return;
        }
        if (ifconfig) {
            const char *clr[] = { ifconfig, cfg.iface, "0.0.0.0", "up", NULL };
            run_cmd(clr);
        }
        if (wpa) {
            const char *conf = cfg.wpa_conf[0] ? cfg.wpa_conf : "/etc/wpa_supplicant.conf";
            const char *s[] = { wpa, "-B", "-D", "nl80211", "-i", cfg.iface, "-c", conf, NULL };
            run_cmd(s);
        }
        if (udhcpc) {
            const char *dh[] = { udhcpc, "-b", "-i", cfg.iface, NULL };
            run_cmd(dh);
        }
    }
}

void portal_wifi_saved(void)
{
    if (ap_active) {
        /* Give HTTP 200 response 1.5s to reach the phone before dropping the AP */
        sta_reconnect_at = now_ms() + 1500;
    }
}

void portal_tick(uint64_t now)
{
    if (sta_reconnect_at && now >= sta_reconnect_at) {
        sta_reconnect_at = 0;
        portal_stop(1);
        return;
    }

    if (ap_active) {
        /* Anti-lockout: if we auto-entered AP mode (e.g. during a router reboot)
         * and saved Wi-Fi credentials exist, retry station Wi-Fi after 10 min. */
        if (!ap_manual && wpa_conf_has_network() &&
            now - ap_started_at >= PORTAL_AUTO_RETRY_MS) {
            logi("portal: retrying saved station Wi-Fi after 10 min in fallback AP");
            portal_stop(1);
        }
        return;
    }

    if (!cfg.captive_portal || cfg.captive_portal_timeout_s <= 0)
        return;

    if (iface_has_sta_ipv4(cfg.iface)) {
        offline_since = 0;
        return;
    }

    if (!offline_since) {
        offline_since = now;
        return;
    }

    uint64_t limit_ms = (uint64_t)cfg.captive_portal_timeout_s * 1000ULL;
    if (now - offline_since >= limit_ms) {
        logw("portal: %s has no IPv4 after %d s — starting captive portal fallback",
             cfg.iface, cfg.captive_portal_timeout_s);
        if (portal_start(0) < 0)
            offline_since = now; /* back off before retrying */
    }
}

int portal_active(void) { return ap_active; }
const char *portal_ssid(void) { return ap_ssid; }
const char *portal_cached_scan_path(void) { return PORTAL_SCAN_CACHE; }
