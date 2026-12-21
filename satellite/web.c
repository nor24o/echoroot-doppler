/*
 * web.c: Built-in HTTP server + responsive single-page Web UI for
 * echo-satellite (Amazon Echo 1st Gen / echoroot-doppler).
 *
 * Runs on its own thread; all state mutations are sent to main.c through a
 * non-blocking pipe so the main event loop remains single-threaded for D-Bus
 * and ESPHome API operations.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "sat.h"
#include "web.h"
#include "ota.h"
#include "alarms.h"
#include "portal.h"
#include "bt_presence.h"

#define WEB_CMD_QUEUE 64
#define WEB_REQ_MAX   16384

static int srv_fd = -1;
static int ev_pipe[2] = { -1, -1 };
static pthread_t srv_thread;
static int srv_started;
static _Atomic int web_quit = 0;
static _Atomic int active_audio_streams = 0;

static pthread_mutex_t cmd_lock = PTHREAD_MUTEX_INITIALIZER;
static struct web_cmd cmd_q[WEB_CMD_QUEUE];
static int cmd_head, cmd_count;

static pthread_mutex_t snap_lock = PTHREAD_MUTEX_INITIALIZER;
static struct web_snapshot cur_snap;

/* ---- pure encoding & validation helpers --------------------------------- */

int web_json_escape(const char *src, char *dst, size_t cap)
{
    size_t n = 0;
    if (!dst || cap == 0)
        return 0;
    if (!src) {
        dst[0] = 0;
        return 0;
    }
    while (*src && n + 7 < cap) {
        unsigned char c = (unsigned char)*src++;
        if (c == '"' || c == '\\') {
            dst[n++] = '\\';
            dst[n++] = (char)c;
        } else if (c == '\n') {
            dst[n++] = '\\'; dst[n++] = 'n';
        } else if (c == '\r') {
            dst[n++] = '\\'; dst[n++] = 'r';
        } else if (c == '\t') {
            dst[n++] = '\\'; dst[n++] = 't';
        } else if (c < 0x20) {
            n += (size_t)snprintf(dst + n, cap - n, "\\u%04x", c);
        } else {
            dst[n++] = (char)c;
        }
    }
    dst[n] = 0;
    return (int)n;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int web_url_decode(const char *src, char *dst, size_t cap)
{
    size_t n = 0;
    if (!dst || cap == 0)
        return -1;
    if (!src) {
        dst[0] = 0;
        return 0;
    }
    while (*src && n + 1 < cap) {
        if (*src == '+') {
            dst[n++] = ' ';
            src++;
        } else if (*src == '%' && src[1] && src[2]) {
            int hi = hexval(src[1]), lo = hexval(src[2]);
            if (hi >= 0 && lo >= 0) {
                dst[n++] = (char)((hi << 4) | lo);
                src += 3;
            } else {
                dst[n++] = *src++;
            }
        } else {
            dst[n++] = *src++;
        }
    }
    dst[n] = 0;
    return (int)n;
}

int web_form_get(const char *body, const char *key, char *dst, size_t cap)
{
    size_t klen = strlen(key);
    const char *p = body;
    if (!body || !key || !dst || cap == 0)
        return -1;
    dst[0] = 0;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', seg);
        if (eq && (size_t)(eq - p) == klen && memcmp(p, key, klen) == 0) {
            char raw[512];
            size_t vlen = seg - klen - 1;
            if (vlen >= sizeof(raw))
                vlen = sizeof(raw) - 1;
            memcpy(raw, eq + 1, vlen);
            raw[vlen] = 0;
            web_url_decode(raw, dst, cap);
            return 0;
        }
        if (!amp)
            break;
        p = amp + 1;
    }
    return -1;
}

int web_valid_host_token(const char *s)
{
    if (!s || !*s || strlen(s) > 250)
        return 0;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '.' || c == '-' || c == '_' || c == ':' || c == '/' || c == '*' || c == ',' || c == ' '))
            return 0;
    }
    return 1;
}

int web_sanitize_hostname(const char *in, char *out, size_t cap)
{
    if (!in || !out || cap < 2)
        return 0;
    size_t n = 0;
    int last_dash = 1;
    for (const char *p = in; *p && n + 1 < cap && n < 31; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c)) {
            out[n++] = (char)tolower(c);
            last_dash = 0;
        } else if (!last_dash) {
            out[n++] = '-';
            last_dash = 1;
        }
    }
    while (n > 0 && out[n - 1] == '-')
        n--;
    out[n] = 0;
    return n > 0 ? 1 : 0;
}

int web_valid_pattern_name(const char *s)
{
    if (!s || strlen(s) > 47)
        return 0;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.'))
            return 0;
    }
    return 1;
}

/* ---- command queue to main thread --------------------------------------- */

static void post_cmd(const struct web_cmd *c)
{
    pthread_mutex_lock(&cmd_lock);
    if (cmd_count < WEB_CMD_QUEUE) {
        cmd_q[(cmd_head + cmd_count++) % WEB_CMD_QUEUE] = *c;
    }
    pthread_mutex_unlock(&cmd_lock);
    if (ev_pipe[1] >= 0) {
        if (write(ev_pipe[1], "w", 1) < 0 && errno != EAGAIN) {
        }
    }
}

int web_next_cmd(struct web_cmd *out)
{
    char drain[32];
    if (ev_pipe[0] >= 0) {
        while (read(ev_pipe[0], drain, sizeof(drain)) > 0) {
        }
    }
    pthread_mutex_lock(&cmd_lock);
    if (cmd_count == 0) {
        pthread_mutex_unlock(&cmd_lock);
        return 0;
    }
    *out = cmd_q[cmd_head];
    cmd_head = (cmd_head + 1) % WEB_CMD_QUEUE;
    cmd_count--;
    pthread_mutex_unlock(&cmd_lock);
    return 1;
}

void web_update_snapshot(const struct web_snapshot *snap)
{
    pthread_mutex_lock(&snap_lock);
    cur_snap = *snap;
    pthread_mutex_unlock(&snap_lock);
}

int web_active_listeners(void)
{
    return atomic_load(&active_audio_streams);
}

/* ---- safe subprocess execution (no sh -c with user input) --------------- */

static int run_exec(const char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, 0);
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0)
        return -1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

/* ---- HTTP I/O helpers --------------------------------------------------- */

static int send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static void send_resp(int fd, int code, const char *status, const char *ctype,
                      const void *body, size_t len)
{
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n\r\n",
                     code, status, ctype, len);
    if (send_all(fd, hdr, (size_t)n) == 0 && len > 0)
        send_all(fd, body, len);
}

static void send_json(int fd, int code, const char *json)
{
    send_resp(fd, code, code == 200 ? "OK" : (code == 403 ? "Forbidden" : "Error"),
              "application/json; charset=utf-8", json, strlen(json));
}

/* ---- Wi-Fi configuration helpers ---------------------------------------- */

static int write_wifi_config(const char *ssid, const char *psk)
{
    size_t slen = strlen(ssid), plen = strlen(psk);
    if (slen == 0 || slen > 32)
        return -1;
    for (size_t i = 0; i < slen; i++)
        if ((unsigned char)ssid[i] < 0x20 || (unsigned char)ssid[i] == 0x7f)
            return -1;
    if (plen > 0 && (plen < 8 || plen > 63))
        return -1;
    for (size_t i = 0; i < plen; i++)
        if ((unsigned char)psk[i] < 0x20 || (unsigned char)psk[i] == 0x7f)
            return -1;

    const char *path = cfg.wpa_conf[0] ? cfg.wpa_conf : "/etc/wpa_supplicant.conf";
    char tmp[192];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return -1;
    fprintf(f, "ctrl_interface=/var/run/wpa_supplicant\nupdate_config=1\n\nnetwork={\n\tssid=\"");
    for (size_t i = 0; i < slen; i++) {
        if (ssid[i] == '"' || ssid[i] == '\\')
            fputc('\\', f);
        fputc(ssid[i], f);
    }
    fprintf(f, "\"\n");
    if (plen > 0) {
        fprintf(f, "\tpsk=\"");
        for (size_t i = 0; i < plen; i++) {
            if (psk[i] == '"' || psk[i] == '\\')
                fputc('\\', f);
            fputc(psk[i], f);
        }
        fprintf(f, "\"\n");
    } else {
        fprintf(f, "\tkey_mgmt=NONE\n");
    }
    fprintf(f, "}\n");
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    chmod(tmp, 0600);
    if (rename(tmp, path) < 0) {
        unlink(tmp);
        return -1;
    }

    /* Ensure /etc/network/interfaces brings up wlan0 on boot (fresh Buildroot
     * rootfs images only define loopback until Wi-Fi is configured). */
    if (access("/etc/network/interfaces", W_OK) == 0) {
        char ibuf[1024] = "";
        FILE *fi = fopen("/etc/network/interfaces", "r");
        if (fi) {
            size_t in = fread(ibuf, 1, sizeof(ibuf) - 1, fi);
            ibuf[in] = 0;
            fclose(fi);
        }
        if (!strstr(ibuf, cfg.iface)) {
            const char *itmp = "/etc/network/interfaces.tmp";
            FILE *fo = fopen(itmp, "w");
            if (fo) {
                fprintf(fo,
                        "auto lo\niface lo inet loopback\n\n"
                        "auto %s\niface %s inet dhcp\n"
                        "\tudhcpc_opts -t 16\n"
                        "\tpre-up wpa_supplicant -B -D nl80211 -c %s -i %s\n"
                        "\tpost-down killall -q wpa_supplicant\n",
                        cfg.iface, cfg.iface, path, cfg.iface);
                fflush(fo);
                fsync(fileno(fo));
                fclose(fo);
                chmod(itmp, 0644);
                if (rename(itmp, "/etc/network/interfaces") < 0)
                    unlink(itmp);
                else
                    logi("web: added %s DHCP stanza to /etc/network/interfaces", cfg.iface);
            }
        }
    }

    /* Best-effort reload via wpa_cli if present */
    const char *reconf[] = { "/usr/bin/wpa_cli", "-i", cfg.iface, "reconfigure", NULL };
    const char *reconf2[] = { "/usr/sbin/wpa_cli", "-i", cfg.iface, "reconfigure", NULL };
    if (access(reconf[0], X_OK) == 0)
        run_exec(reconf);
    else if (access(reconf2[0], X_OK) == 0)
        run_exec(reconf2);
    logi("web: updated Wi-Fi configuration in %s for SSID \"%s\"", path, ssid);
    return 0;
}

static void handle_wifi_scan(int fd)
{
    /* In captive portal AP mode, wlan0 may not scan; serve cached scan if present */
    if (portal_active()) {
        FILE *cf = fopen(portal_cached_scan_path(), "r");
        if (cf) {
            char cbuf[8192];
            size_t cn = fread(cbuf, 1, sizeof(cbuf) - 1, cf);
            fclose(cf);
            if (cn > 0) {
                cbuf[cn] = 0;
                send_json(fd, 200, cbuf);
                return;
            }
        }
    }

    char out[8192];
    size_t pos = 0;
    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "{\"networks\":[");

    /* Run iwlist <iface> scan without a shell */
    int pfd[2];
    int first = 1;
    if (pipe(pfd) == 0) {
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
            const char *cmd = access("/sbin/iwlist", X_OK) == 0 ? "/sbin/iwlist" : "/usr/sbin/iwlist";
            execl(cmd, "iwlist", cfg.iface, "scan", (char *)NULL);
            _exit(127);
        }
        close(pfd[1]);
        if (pid > 0) {
            FILE *fp = fdopen(pfd[0], "r");
            if (fp) {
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
                        pos += (size_t)snprintf(out + pos, sizeof(out) - pos,
                                                "%s\"%s\"", first ? "" : ",", esc);
                        first = 0;
                    }
                }
                fclose(fp);
            } else {
                close(pfd[0]);
            }
            waitpid(pid, NULL, 0);
        } else {
            close(pfd[0]);
        }
    }
    snprintf(out + pos, sizeof(out) - pos, "]}");
    send_json(fd, 200, out);
}

/* ---- Room Audio Monitor WAV streamer (opt-in, hardware mute gated) ------ */

struct audio_stream_arg {
    int fd;
};

static void *audio_stream_thread(void *arg)
{
    struct audio_stream_arg *a = arg;
    int fd = a->fd;
    free(a);

    struct web_cmd wc;
    memset(&wc, 0, sizeof(wc));
    wc.type = WCMD_ROOM_LISTENER;
    wc.ival = 1;
    post_cmd(&wc);

    if (mic_monitor_start() < 0) {
        send_json(fd, 503, "{\"error\":\"microphone buffer unavailable\"}");
        goto done;
    }

    /* Streaming WAV header: 16 kHz, 16-bit signed LE, mono */
    static const char http_hdr[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: audio/wav\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n";
    uint8_t wav_hdr[44] = {
        'R','I','F','F', 0xff,0xff,0xff,0xff, 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0, 1,0, 1,0,
        0x80,0x3e,0,0,   /* 16000 Hz */
        0x00,0x7d,0,0,   /* 32000 bytes/sec */
        2,0, 16,0,
        'd','a','t','a', 0xff,0xff,0xff,0xff
    };
    if (send_all(fd, http_hdr, sizeof(http_hdr) - 1) < 0 ||
        send_all(fd, wav_hdr, sizeof(wav_hdr)) < 0)
        goto done;

    int16_t pcm[512];
    while (!atomic_load(&web_quit)) {
        pthread_mutex_lock(&snap_lock);
        int ok = cur_snap.room_stream_enabled && !cur_snap.mic_muted;
        pthread_mutex_unlock(&snap_lock);
        if (!ok)
            break;

        int n = mic_monitor_read(pcm, 512);
        if (n > 0) {
            if (send_all(fd, pcm, (size_t)n * 2) < 0)
                break;
        } else {
            usleep(20000);
        }
    }

done:
    close(fd);
    atomic_fetch_sub(&active_audio_streams, 1);
    wc.type = WCMD_ROOM_LISTENER;
    wc.ival = 0;
    post_cmd(&wc);
    return NULL;
}

/* ---- Extras (AirPlay & Snapcast) control -------------------------------- */

static int service_control(const char *script, const char *action)
{
    if (access(script, X_OK) != 0)
        return -1;
    const char *argv[] = { script, action, NULL };
    return run_exec(argv);
}

static int save_snapcast_host(const char *host)
{
    if (!web_valid_host_token(host))
        return -1;
    FILE *f = fopen("/etc/snapclient.conf.tmp", "w");
    if (!f)
        return -1;
    fprintf(f, "# Managed by echo-satellite Web UI\nSNAPCAST_HOST=\"%s\"\n", host);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    chmod("/etc/snapclient.conf.tmp", 0644);
    if (rename("/etc/snapclient.conf.tmp", "/etc/snapclient.conf") < 0) {
        unlink("/etc/snapclient.conf.tmp");
        return -1;
    }
    return 0;
}

/* ---- LED pattern directory listing -------------------------------------- */

static void handle_led_patterns(int fd)
{
    char *buf = malloc(16384);
    if (!buf) {
        send_json(fd, 500, "{\"error\":\"oom\"}");
        return;
    }
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, 16384 - pos, "{\"patterns\":[");
    int first = 1;
    const char *dir = cfg.led_dir[0] ? cfg.led_dir : "/usr/local/etc/ledd";
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            const char *ext = strstr(de->d_name, ".animation");
            if (!ext || ext[10] != 0)
                continue;
            char name[64];
            size_t n = (size_t)(ext - de->d_name);
            if (n == 0 || n >= sizeof(name))
                continue;
            memcpy(name, de->d_name, n);
            name[n] = 0;
            char esc[128];
            web_json_escape(name, esc, sizeof(esc));
            if (pos + strlen(esc) + 16 < 16384) {
                pos += (size_t)snprintf(buf + pos, 16384 - pos, "%s\"%s\"", first ? "" : ",", esc);
                first = 0;
            }
        }
        closedir(d);
    }
    if (first) {
        /* Fallback defaults when running outside an Echo image */
        pos += (size_t)snprintf(buf + pos, 16384 - pos,
                                "\"off\",\"active_start\",\"alexa_user-talking\","
                                "\"alexa_thinking\",\"dialog-talk\",\"error\","
                                "\"ready_timer\",\"mics-off_on\"");
    }
    snprintf(buf + pos, 16384 - pos, "]}");
    send_json(fd, 200, buf);
    free(buf);
}

static void handle_sounds_list(int fd)
{
    char *buf = malloc(16384);
    if (!buf) {
        send_json(fd, 500, "{\"error\":\"oom\"}");
        return;
    }
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, 16384 - pos, "{\"sounds\":[");
    int first = 1;
    const char *dir = "/usr/local/share/earcon/doppler/base";
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            size_t n = strlen(de->d_name);
            if (n < 5)
                continue;
            const char *ext = de->d_name + n - 4;
            if (strcmp(ext, ".wav") != 0 && strcmp(ext, ".mp3") != 0)
                continue;
            char full[320], esc[640];
            snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
            web_json_escape(full, esc, sizeof(esc));
            if (pos + strlen(esc) + 16 < 16384) {
                pos += (size_t)snprintf(buf + pos, 16384 - pos, "%s\"%s\"", first ? "" : ",", esc);
                first = 0;
            }
        }
        closedir(d);
    }
    snprintf(buf + pos, 16384 - pos, "]}");
    send_json(fd, 200, buf);
    free(buf);
}

static void handle_config_raw_get(int fd)
{
    const char *path = sat_config_path();
    char *raw = calloc(1, 12288);
    char *esc = malloc(24576);
    if (!raw || !esc) {
        free(raw); free(esc);
        send_json(fd, 500, "{\"error\":\"oom\"}");
        return;
    }
    FILE *f = (path && *path) ? fopen(path, "r") : NULL;
    if (f) {
        size_t n = fread(raw, 1, 12287, f);
        raw[n] = 0;
        fclose(f);
    }
    web_json_escape(raw, esc, 24570);
    size_t total = strlen(esc) + 64;
    char *out = malloc(total);
    if (out) {
        snprintf(out, total, "{\"path\":\"%s\",\"content\":\"%s\"}", path ? path : "", esc);
        send_json(fd, 200, out);
        free(out);
    }
    free(raw);
    free(esc);
}

static int handle_config_raw_save(const char *raw_content)
{
    const char *path = sat_config_path();
    if (!path || !*path || !raw_content)
        return -1;
    size_t len = strlen(raw_content);
    if (len > 12000)
        return -1;
    char tmp[192];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return -1;
    if (len > 0 && fwrite(raw_content, 1, len, f) != len) {
        fclose(f);
        unlink(tmp);
        return -1;
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    chmod(tmp, 0644);
    if (rename(tmp, path) < 0) {
        unlink(tmp);
        return -1;
    }
    logi("web: saved raw config to %s (%zu bytes)", path, len);
    return 0;
}

static int valid_sound_path(const char *p)
{
    if (!p || !*p)
        return 1; /* empty = silent */
    if (p[0] != '/' || strstr(p, "..") != NULL || strlen(p) > 155)
        return 0;
    for (const char *q = p; *q; q++) {
        unsigned char c = (unsigned char)*q;
        if (!(isalnum(c) || c == '/' || c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

/* ---- Status, Alarms, OTA, Logs JSON endpoints --------------------------- */

static void handle_status(int fd)
{
    struct web_snapshot s;
    struct ota_status o;
    pthread_mutex_lock(&snap_lock);
    s = cur_snap;
    pthread_mutex_unlock(&snap_lock);
    ota_get_status(&o);

    char e_name[96], e_alias[140], e_mdns[140], e_fname[256], e_allow[512], e_tok[340], e_led[128], e_shost[256];
    char e_sum[1024], e_rurl[1024], e_oerr[400], e_eff[128], e_loc[48], e_time[96];
    char e_li[128], e_lw[128], e_ll[128], e_lt[128], e_ls[128], e_le[128], e_ltm[128], e_lm[128], e_lmon[128];
    char e_sw[340], e_sd[340], e_se[340], e_st[340], e_sm[340], e_su[340];
    char e_pssid[96], e_btp[400];
    web_json_escape(s.portal_ssid, e_pssid, sizeof(e_pssid));
    web_json_escape(s.bt_presence_names, e_btp, sizeof(e_btp));
    web_json_escape(s.name, e_name, sizeof(e_name));
    web_json_escape(s.alias, e_alias, sizeof(e_alias));
    web_json_escape(s.mdns_host, e_mdns, sizeof(e_mdns));
    web_json_escape(s.friendly_name, e_fname, sizeof(e_fname));
    web_json_escape(s.allow, e_allow, sizeof(e_allow));
    web_json_escape(s.sendspin_token, e_tok, sizeof(e_tok));
    web_json_escape(s.led_current, e_led, sizeof(e_led));
    web_json_escape(s.snapcast_host, e_shost, sizeof(e_shost));
    web_json_escape(o.summary, e_sum, sizeof(e_sum));
    web_json_escape(o.release_url, e_rurl, sizeof(e_rurl));
    web_json_escape(o.last_error, e_oerr, sizeof(e_oerr));
    web_json_escape(s.led_ring_effect, e_eff, sizeof(e_eff));
    web_json_escape(s.locale, e_loc, sizeof(e_loc));
    web_json_escape(s.sys_time, e_time, sizeof(e_time));
    web_json_escape(s.led_idle, e_li, sizeof(e_li));
    web_json_escape(s.led_wake, e_lw, sizeof(e_lw));
    web_json_escape(s.led_listening, e_ll, sizeof(e_ll));
    web_json_escape(s.led_thinking, e_lt, sizeof(e_lt));
    web_json_escape(s.led_speaking, e_ls, sizeof(e_ls));
    web_json_escape(s.led_error, e_le, sizeof(e_le));
    web_json_escape(s.led_timer, e_ltm, sizeof(e_ltm));
    web_json_escape(s.led_muted, e_lm, sizeof(e_lm));
    web_json_escape(s.led_monitor, e_lmon, sizeof(e_lmon));
    web_json_escape(s.sound_wake, e_sw, sizeof(e_sw));
    web_json_escape(s.sound_done, e_sd, sizeof(e_sd));
    web_json_escape(s.sound_error, e_se, sizeof(e_se));
    web_json_escape(s.sound_timer, e_st, sizeof(e_st));
    web_json_escape(s.sound_mute, e_sm, sizeof(e_sm));
    web_json_escape(s.sound_unmute, e_su, sizeof(e_su));

    char *buf = malloc(16384);
    if (!buf) {
        send_json(fd, 500, "{\"error\":\"oom\"}");
        return;
    }
    snprintf(buf, 16384,
             "{"
             "\"name\":\"%s\",\"alias\":\"%s\",\"mdns_host\":\"%s\",\"friendly_name\":\"%s\",\"mac\":\"%s\","
             "\"version\":\"%s\",\"state\":\"%s\",\"wake_word\":\"%s\","
             "\"led_current\":\"%s\",\"allow\":\"%s\",\"sendspin_token\":\"%s\","
             "\"volume\":%d,\"speaker_muted\":%s,\"mic_muted\":%s,"
             "\"ringing\":%s,\"ha_connected\":%s,\"bt_discoverable\":%s,"
             "\"sendspin_enabled\":%s,\"sendspin_unpaired\":%s,\"sendspin_linked\":%s,"
             "\"mic_gain_db\":%d,\"even_volume\":%s,"
             "\"noise_suppression\":%d,\"auto_gain\":%d,\"volume_multiplier\":%.2f,"
             "\"tts_rate\":%d,\"locale\":\"%s\","
             "\"sendspin_duck_gain_db\":%d,\"sendspin_output_latency_ms\":%d,"
             "\"start_timeout_ms\":%d,\"listen_timeout_ms\":%d,\"think_timeout_ms\":%d,"
             "\"conversation_timeout_s\":%d,\"ring_seconds\":%d,"
             "\"ota_check_hours\":%d,\"tls_insecure\":%s,"
             "\"led_brightness\":%d,\"led_night_mode\":%s,\"led_ring_on\":%s,"
             "\"led_ring_r\":%d,\"led_ring_g\":%d,\"led_ring_b\":%d,\"led_ring_effect\":\"%s\","
             "\"led_states\":{\"idle\":\"%s\",\"wake\":\"%s\",\"listening\":\"%s\","
             "\"thinking\":\"%s\",\"speaking\":\"%s\",\"error\":\"%s\","
             "\"timer\":\"%s\",\"muted\":\"%s\",\"monitor\":\"%s\"},"
             "\"sounds\":{\"wake\":\"%s\",\"done\":\"%s\",\"error\":\"%s\","
             "\"timer\":\"%s\",\"mute\":\"%s\",\"unmute\":\"%s\"},"
             "\"room_stream_enabled\":%s,\"room_listeners\":%d,"
             "\"airplay_running\":%s,\"snapcast_running\":%s,\"snapcast_host\":\"%s\","
             "\"sys_time\":\"%s\",\"uptime_s\":%ld,"
             "\"captive_portal\":%s,\"captive_portal_timeout_s\":%d,"
             "\"portal_active\":%s,\"portal_ssid\":\"%s\","
             "\"ble_proxy\":{\"enabled\":%s,\"supported\":%s,\"state\":%d,\"mode\":%d,\"advs\":%lu,\"mac\":\"%s\"},"
             "\"bt_presence\":{\"enabled\":%s,\"interval_s\":%d,\"away_misses\":%d,\"any\":%s,\"names\":\"%s\"},"
             "\"ota\":{\"checked\":%s,\"checking\":%s,\"in_progress\":%s,"
             "\"progress\":%.0f,\"update_available\":%s,\"trial_active\":%s,"
             "\"current_version\":\"%s\",\"latest_version\":\"%s\","
             "\"summary\":\"%s\",\"release_url\":\"%s\",\"last_error\":\"%s\"}"
             "}",
             e_name, e_alias, e_mdns, e_fname, s.mac, s.version, s.state, s.wake_word,
             e_led, e_allow, e_tok,
             s.volume, s.speaker_muted ? "true" : "false", s.mic_muted ? "true" : "false",
             s.ringing ? "true" : "false", s.ha_connected ? "true" : "false",
             s.bt_discoverable ? "true" : "false",
             s.sendspin_enabled ? "true" : "false", s.sendspin_unpaired ? "true" : "false",
             s.sendspin_linked ? "true" : "false",
             s.mic_gain_db, s.even_volume ? "true" : "false",
             s.noise_suppression, s.auto_gain, s.volume_multiplier,
             s.tts_rate, e_loc,
             s.sendspin_duck_gain_db, s.sendspin_output_latency_ms,
             s.start_timeout_ms, s.listen_timeout_ms, s.think_timeout_ms,
             s.conversation_timeout_s, s.ring_seconds,
             s.ota_check_hours, s.tls_insecure ? "true" : "false",
             s.led_brightness, s.led_night_mode ? "true" : "false", s.led_ring_on ? "true" : "false",
             s.led_ring_r, s.led_ring_g, s.led_ring_b, e_eff,
             e_li, e_lw, e_ll, e_lt, e_ls, e_le, e_ltm, e_lm, e_lmon,
             e_sw, e_sd, e_se, e_st, e_sm, e_su,
             s.room_stream_enabled ? "true" : "false", s.room_listeners,
             s.airplay_running ? "true" : "false", s.snapcast_running ? "true" : "false", e_shost,
             e_time, s.uptime_s,
             s.captive_portal ? "true" : "false", s.captive_portal_timeout_s,
             s.portal_active ? "true" : "false", e_pssid,
             s.ble_proxy_enabled ? "true" : "false", s.ble_proxy_supported ? "true" : "false",
             s.ble_proxy_state, s.ble_proxy_mode,
             s.ble_proxy_advs, s.ble_proxy_mac,
             s.bt_presence_enabled ? "true" : "false", s.bt_presence_interval_s,
             s.bt_presence_away_misses, s.bt_presence_any ? "true" : "false", e_btp,
             o.checked ? "true" : "false", o.checking ? "true" : "false",
             o.in_progress ? "true" : "false", (double)o.progress,
             o.update_available ? "true" : "false", o.trial_active ? "true" : "false",
             o.current_version, o.latest_version, e_sum, e_rurl, e_oerr);
    send_json(fd, 200, buf);
    free(buf);
}

static void handle_bt_presence_get(int fd)
{
    struct bt_device list[BT_PRESENCE_MAX];
    int n = bt_presence_list(list, BT_PRESENCE_MAX);
    char buf[4096];
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "{\"devices\":[");
    int first = 1;
    for (int i = 0; i < n; i++) {
        if (!list[i].used)
            continue;
        char el[128], em[48];
        web_json_escape(list[i].label, el, sizeof(el));
        web_json_escape(list[i].method, em, sizeof(em));
        pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos,
                                "%s{\"slot\":%d,\"mac\":\"%s\",\"label\":\"%s\","
                                "\"present\":%s,\"misses\":%d,\"last_seen\":%ld,\"method\":\"%s\"}",
                                first ? "" : ",", i + 1, list[i].mac, el,
                                list[i].present ? "true" : "false", list[i].misses,
                                list[i].last_seen_epoch, em);
        first = 0;
    }
    snprintf(buf + pos, sizeof(buf) - pos, "]}");
    send_json(fd, 200, buf);
}

static void handle_bt_discover(int fd)
{
    char *buf = malloc(8192);
    if (!buf) {
        send_json(fd, 500, "{\"error\":\"oom\"}");
        return;
    }
    bt_presence_discover_json(buf, 8192);
    send_json(fd, 200, buf);
    free(buf);
}

static void handle_alarms_get(int fd)
{
    struct local_alarm al[ALARMS_MAX];
    int n = alarms_list(al, ALARMS_MAX);
    char *buf = malloc(16384);
    if (!buf) {
        send_json(fd, 500, "{\"error\":\"oom\"}");
        return;
    }
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, 16384 - pos, "{\"alarms\":[");
    for (int i = 0; i < n; i++) {
        char el[160], es[340], ed[128];
        web_json_escape(al[i].label, el, sizeof(el));
        web_json_escape(al[i].sound, es, sizeof(es));
        web_json_escape(al[i].led, ed, sizeof(ed));
        if (pos + 640 >= 16384)
            break;
        pos += (size_t)snprintf(buf + pos, 16384 - pos,
                                "%s{\"id\":%d,\"enabled\":%s,\"hour\":%d,\"minute\":%d,"
                                "\"days\":%d,\"label\":\"%s\",\"sound\":\"%s\",\"led\":\"%s\"}",
                                i ? "," : "", al[i].id, al[i].enabled ? "true" : "false",
                                al[i].hour, al[i].minute, al[i].days, el, es, ed);
    }
    snprintf(buf + pos, 16384 - pos, "]}");
    send_json(fd, 200, buf);
    free(buf);
}

static void handle_logs(int fd)
{
    char *raw = malloc(16384);
    char *esc = malloc(32768);
    if (!raw || !esc) {
        free(raw); free(esc);
        send_json(fd, 500, "{\"error\":\"oom\"}");
        return;
    }
    sat_recent_logs(raw, 16384);
    web_json_escape(raw, esc, 32760);
    size_t total = strlen(esc) + 32;
    char *out = malloc(total);
    if (out) {
        snprintf(out, total, "{\"logs\":\"%s\"}", esc);
        send_json(fd, 200, out);
        free(out);
    }
    free(raw);
    free(esc);
}

/* ---- Embedded Single-Page Web UI ---------------------------------------- */

static const char INDEX_HTML[] =
"<!DOCTYPE html><html lang='en'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>Echo Doppler — Control Panel</title>"
"<style>"
":root{--bg:#0d1117;--card:#161b22;--bd:#30363d;--tx:#e6edf3;--mut:#8b949e;--ac:#38bdf8;--ok:#3fb950;--warn:#d29922;--err:#f85149;}"
"*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--tx);font:14px/1.45 system-ui,-apple-system,sans-serif}"
"header{padding:14px 20px;border-bottom:1px solid var(--bd);display:flex;flex-wrap:wrap;gap:10px;align-items:center;justify-content:space-between;background:#0b0f14}"
"h1{margin:0;font-size:18px;display:flex;align-items:center;gap:8px}"
".badge{display:inline-block;padding:2px 8px;border-radius:999px;font-size:12px;font-weight:600;background:#21262d;color:var(--mut)}"
".badge.ok{background:rgba(63,185,80,.18);color:var(--ok)}.badge.warn{background:rgba(210,153,34,.2);color:var(--warn)}.badge.err{background:rgba(248,81,73,.2);color:var(--err)}"
"main{max-width:1080px;margin:0 auto;padding:16px;display:grid;grid-template-columns:repeat(auto-fit,minmax(310px,1fr));gap:14px}"
".card{background:var(--card);border:1px solid var(--bd);border-radius:12px;padding:16px}"
".card h2{margin:0 0 12px;font-size:15px;color:var(--ac);display:flex;justify-content:space-between;align-items:center}"
"label{display:block;font-size:12px;color:var(--mut);margin:8px 0 4px}"
"input[type=text],input[type=password],input[type=number],input[type=time],select{width:100%;padding:8px 10px;border-radius:8px;border:1px solid var(--bd);background:#0d1117;color:var(--tx)}"
"button{background:#21262d;color:var(--tx);border:1px solid var(--bd);border-radius:8px;padding:7px 12px;cursor:pointer;font-weight:600}"
"button:hover{border-color:var(--ac)}button.pri{background:var(--ac);color:#06121c;border-color:var(--ac)}"
"button.danger{background:rgba(248,81,73,.15);color:var(--err);border-color:var(--err)}"
".row{display:flex;gap:8px;flex-wrap:wrap;align-items:center;margin-top:8px}"
".kv{display:flex;justify-content:space-between;padding:4px 0;border-bottom:1px solid rgba(48,54,61,.5);font-size:13px}"
".kv span:first-child{color:var(--mut)}"
".days{display:flex;gap:4px;flex-wrap:wrap;margin:6px 0}"
".days label{margin:0;display:inline-flex;align-items:center;gap:3px;padding:3px 6px;border:1px solid var(--bd);border-radius:6px;cursor:pointer;color:var(--tx)}"
"pre{background:#090c10;border:1px solid var(--bd);border-radius:8px;padding:10px;max-height:220px;overflow:auto;font:11.5px/1.4 ui-monospace,monospace;white-space:pre-wrap;margin:8px 0 0}"
".bar{height:8px;background:#21262d;border-radius:999px;overflow:hidden;margin:8px 0}.bar>div{height:100%;background:var(--ac);transition:width .3s}"
".wide{grid-column:1/-1}"
"textarea{width:100%;padding:8px 10px;border-radius:8px;border:1px solid var(--bd);background:#090c10;color:var(--tx);font:12px/1.4 ui-monospace,monospace}"
".sw{width:26px;height:26px;border-radius:50%;border:2px solid var(--bd);cursor:pointer;padding:0}"
".sw:hover{transform:scale(1.12);border-color:#fff}"
"details{margin-top:10px;border-top:1px solid var(--bd);padding-top:8px}summary{cursor:pointer;color:var(--ac);font-weight:600;font-size:13px}"
".grid2{display:grid;grid-template-columns:1fr 1fr;gap:8px}"
".toast{position:fixed;bottom:16px;right:16px;background:#1f2937;border:1px solid var(--ac);padding:10px 14px;border-radius:10px;display:none;z-index:99}"
"</style></head><body>"
"<header><h1><span id='hdrName'>Echo</span> <span id='hdrVer' class='badge'>v0</span> <span id='hdrState' class='badge'>...</span></h1>"
"<div class='row' style='margin:0'><span id='hdrHA' class='badge'>HA</span><span id='hdrPortal' class='badge warn' style='display:none'>SETUP AP</span><span id='hdrNight' class='badge warn' style='display:none'>NIGHT MODE</span><span id='hdrTrial' class='badge warn' style='display:none'>OTA TRIAL</span>"
"<button onclick='api(\"/api/stop-ringing\")'>Stop Ringing</button><button onclick='api(\"/api/restart\")'>Restart</button><button class='danger' onclick='if(confirm(\"Reboot Echo?\"))api(\"/api/reboot\")'>Reboot</button></div></header>"
"<div id='portalBanner' style='display:none;background:rgba(210,153,34,.22);border-bottom:1px solid var(--warn);padding:10px 20px;text-align:center;font-weight:600;color:#ffd28a'>Wi-Fi Setup Hotspot Active (<span id='portalBannerSsid'>Echo-Setup</span>) — enter your Wi-Fi network below and click Save Wi-Fi.</div>"
"<main>"
"<section class='card'><h2>Voice &amp; Audio</h2>"
"<label>Volume: <b id='volVal'>0%</b></label>"
"<input id='volSlider' type='range' min='0' max='100' value='40' style='width:100%' oninput='volVal.textContent=this.value+\"%\"' onchange='api(\"/api/volume\",\"value=\"+this.value)'>"
"<div class='row'><button id='btnSpkMute' onclick='toggleSpkMute()'>Speaker Mute</button><button id='btnMicMute' onclick='toggleMicMute()'>Mic Mute</button><button onclick='api(\"/api/sound/preview\")'>Test Chime</button></div>"
"<label>Wake Word (offline DSP)</label>"
"<select id='wwSel' onchange='api(\"/api/wake-word\",\"id=\"+encodeURIComponent(this.value))'>"
"<option value='alexa'>Alexa</option><option value='computer'>Computer</option><option value='echo'>Echo</option><option value='amazon'>Amazon</option></select>"
"<div class='kv'><span>Unique ID</span><code id='kvUid'>-</code></div>"
"<div class='kv'><span>mDNS Hostname</span><code id='kvMdns'>-</code></div>"
"<div class='kv'><span>MAC</span><span id='kvMac'>-</span></div>"
"<div class='kv'><span>Current LED</span><span id='kvLed'>-</span></div>"
"<div class='kv'><span>Bluetooth A2DP</span><span id='kvBt'>-</span></div>"
"<div class='kv'><span>BLE Proxy (HA)</span><span id='kvBle'>-</span></div>"
"<div id='bleBtns' class='row'><button id='btnBle' onclick='toggleBle()'>BLE Proxy</button><button id='btnBleMode' onclick='toggleBleMode()'>Mode: Passive</button></div>"
"<div class='row'><button class='pri' onclick='api(\"/api/bt\",\"action=pair\")'>Pair Bluetooth</button><button onclick='api(\"/api/bt\",\"action=stop\")'>Stop Discovery</button></div>"
"</section>"

"<section class='card'><h2>LED Ring Control (RGB &amp; Animations)</h2>"
"<div class='row'><button id='btnRingOn' class='pri' onclick='toggleRing()'>Ring: OFF</button>"
"<button id='btnNight' onclick='toggleNight()'>Night Mode: OFF</button>"
"<button onclick='api(\"/api/led/light\",\"on=0\")'>All Off</button></div>"
"<label>Hardware Brightness (LP5523): <b id='briVal'>100%</b></label>"
"<input id='briSlider' type='range' min='0' max='100' value='100' style='width:100%' oninput='briVal.textContent=this.value+\"%\"' onchange='api(\"/api/led/light\",\"brightness=\"+this.value)'>"
"<label>Solid RGB Color (Direct 12-LED Ring)</label>"
"<div class='row'>"
"<input id='ledColor' type='color' value='#00b4ff' style='width:46px;height:34px;border:none;background:none;cursor:pointer' onchange='setHexColor(this.value)'>"
"<button class='sw' style='background:#00b4ff' title='Echo Cyan' onclick='setHexColor(\"#00b4ff\")'></button>"
"<button class='sw' style='background:#ffd28a' title='Warm White' onclick='setHexColor(\"#ffd28a\")'></button>"
"<button class='sw' style='background:#ffffff' title='Cool White' onclick='setHexColor(\"#ffffff\")'></button>"
"<button class='sw' style='background:#ff2a2a' title='Red' onclick='setHexColor(\"#ff2a2a\")'></button>"
"<button class='sw' style='background:#22e560' title='Green' onclick='setHexColor(\"#22e560\")'></button>"
"<button class='sw' style='background:#a855f7' title='Purple' onclick='setHexColor(\"#a855f7\")'></button>"
"<button class='sw' style='background:#ff7a00' title='Amber' onclick='setHexColor(\"#ff7a00\")'></button></div>"
"<label>Ring Effect / Stock Animation (/usr/local/etc/ledd)</label>"
"<div class='row'><select id='ledSel' style='flex:1'></select>"
"<button class='pri' onclick='api(\"/api/led/light\",\"on=1&effect=\"+encodeURIComponent(ledSel.value))'>Set Ring</button>"
"<button onclick='api(\"/api/led/preview\",\"pattern=\"+encodeURIComponent(ledSel.value))'>Preview</button>"
"<button onclick='api(\"/api/led/preview\",\"pattern=\")'>Clear</button></div>"
"<details><summary>Per-State LED Animations (Persistent)</summary>"
"<div class='grid2'>"
"<label>Idle<select id='ls_idle'></select></label><label>Wake<select id='ls_wake'></select></label>"
"<label>Listening<select id='ls_listening'></select></label><label>Thinking<select id='ls_thinking'></select></label>"
"<label>Speaking<select id='ls_speaking'></select></label><label>Error<select id='ls_error'></select></label>"
"<label>Timer<select id='ls_timer'></select></label><label>Muted<select id='ls_muted'></select></label>"
"<label>Room Monitor<select id='ls_monitor'></select></label></div>"
"<div class='row'><button class='pri' onclick='saveLedStates()'>Save LED States</button></div>"
"</details></section>"

"<section class='card'><h2>Sounds &amp; Earcons</h2>"
"<div id='soundRows'></div>"
"<div class='row'><button class='pri' onclick='saveSounds()'>Save Sounds</button></div>"
"</section>"

"<section class='card'><h2>Audio, Voice &amp; Sendspin Tuning</h2>"
"<label>Microphone Gain: <b id='gainVal'>20 dB</b></label>"
"<input id='cfgGain' type='range' min='-20' max='48' value='20' style='width:100%' oninput='gainVal.textContent=this.value+\" dB\"'>"
"<div class='grid2'>"
"<label>Even Volume<select id='cfgEven'><option value='1'>On</option><option value='0'>Off</option></select></label>"
"<label>TTS Sample Rate<select id='cfgTts'><option value='48000'>48000 Hz</option><option value='24000'>24000 Hz</option><option value='16000'>16000 Hz</option></select></label>"
"<label>Noise Suppression (0-4)<input id='cfgNs' type='number' min='0' max='4'></label>"
"<label>Auto Gain (0-31)<input id='cfgAgc' type='number' min='0' max='31'></label>"
"<label>Volume Multiplier<input id='cfgVmul' type='number' step='0.1' min='0.1' max='4'></label>"
"<label>Locale<input id='cfgLoc' type='text' placeholder='en-US'></label>"
"<label>Voice Ducking (dB)<input id='cfgDuck' type='number' min='0' max='60'></label>"
"<label>Sendspin Latency (ms)<input id='cfgLat' type='number' min='0' max='1000'></label></div>"
"<details><summary>Timeouts &amp; Ring Duration</summary><div class='grid2'>"
"<label>Start Timeout (ms)<input id='cfgTStart' type='number' min='1000' max='30000'></label>"
"<label>Listen Timeout (ms)<input id='cfgTListen' type='number' min='3000' max='120000'></label>"
"<label>Think Timeout (ms)<input id='cfgTThink' type='number' min='5000' max='180000'></label>"
"<label>Conversation (s)<input id='cfgTConv' type='number' min='10' max='3600'></label>"
"<label>Timer Ring (s)<input id='cfgTRing' type='number' min='5' max='3600'></label></div></details>"
"<div class='row'><button class='pri' onclick='saveTuning()'>Save Tuning</button></div>"
"</section>"

"<section class='card'><h2>Multi-Room Audio</h2>"
"<div class='kv'><span>Sendspin (Music Assistant)</span><span id='kvSs'>-</span></div>"
"<div class='kv'><span>Pairing Token</span><code id='kvTok' style='font-size:11px;word-break:break-all'>-</code></div>"
"<div class='row'><button id='btnSsUnpaired' onclick='toggleSsUnpaired()'>Toggle Unpaired</button></div>"
"<hr style='border:0;border-top:1px solid var(--bd);margin:12px 0'>"
"<div class='kv'><span>AirPlay (shairport-sync)</span><span id='kvAir'>-</span></div>"
"<div class='row'><button onclick='api(\"/api/extras\",\"service=airplay&action=start\")'>Start AirPlay</button><button onclick='api(\"/api/extras\",\"service=airplay&action=stop\")'>Stop AirPlay</button></div>"
"<div class='kv' style='margin-top:8px'><span>Snapcast (snapclient)</span><span id='kvSnap'>-</span></div>"
"<label>Snapcast Server Host</label><div class='row'><input id='snapHost' type='text' placeholder='192.168.1.10' style='flex:1'>"
"<button onclick='api(\"/api/extras\",\"service=snapcast&action=start&host=\"+encodeURIComponent(snapHost.value))'>Save &amp; Start</button>"
"<button onclick='api(\"/api/extras\",\"service=snapcast&action=stop\")'>Stop</button></div>"
"</section>"

"<section class='card'><h2>OTA Self-Updates &amp; Clock</h2>"
"<div class='kv'><span>System Clock</span><span id='kvTime'>-</span></div>"
"<div class='kv'><span>Uptime</span><span id='kvUp'>-</span></div>"
"<div class='kv'><span>Installed</span><b id='otaCur'>-</b></div>"
"<div class='kv'><span>Latest Release</span><b id='otaLat'>-</b></div>"
"<div id='otaSum' style='font-size:12px;color:var(--mut);margin:8px 0'></div>"
"<div class='bar'><div id='otaBar' style='width:0%'></div></div>"
"<div id='otaErr' style='font-size:12px;color:var(--err)'></div>"
"<div class='row'><button onclick='api(\"/api/ntp/sync\")'>Sync NTP Clock</button><button onclick='api(\"/api/ota/check\")'>Check Now</button>"
"<button id='btnOtaInst' class='pri' onclick='if(confirm(\"Download, verify SHA-256, and install update?\"))api(\"/api/ota/install\")'>Install Update</button></div>"
"</section>"

"<section class='card'><h2>Local Alarms (Offline)</h2>"
"<div id='alarmList'></div>"
"<div class='row'><input id='alTime' type='time' value='07:00' style='width:120px'><input id='alLbl' type='text' placeholder='Label (e.g. Wake up)' style='flex:1'></div>"
"<div class='days' id='alDays'>"
"<label><input type='checkbox' value='1'>Sun</label><label><input type='checkbox' value='2'>Mon</label>"
"<label><input type='checkbox' value='4'>Tue</label><label><input type='checkbox' value='8'>Wed</label>"
"<label><input type='checkbox' value='16'>Thu</label><label><input type='checkbox' value='32'>Fri</label>"
"<label><input type='checkbox' value='64'>Sat</label></div>"
"<div class='row'><button class='pri' onclick='addAlarm()'>Add Alarm</button><button onclick='api(\"/api/alarms/test\")'>Test Ring</button></div>"
"</section>"

"<section class='card'><h2>Bluetooth Room Presence (Classic BT)</h2>"
"<div class='kv'><span>Anyone Home</span><b id='kvBtpAny'>-</b></div>"
"<div class='kv'><span>Detected</span><span id='kvBtpNames'>None</span></div>"
"<div class='row'><button id='btnBtpEn' onclick='toggleBtp()'>Scanning: ON</button>"
"<button onclick='api(\"/api/bt/presence/scan\")'>Probe Now</button>"
"<button onclick='scanBtNearby()'>Discover Nearby BT</button></div>"
"<div id='btDiscList' class='row'></div>"
"<div id='btDevList' style='margin-top:8px'></div>"
"<div class='row'><input id='btMac' type='text' placeholder='AA:BB:CC:DD:EE:FF' style='flex:1'>"
"<input id='btLbl' type='text' placeholder='Name (e.g. Phone)' style='flex:1'></div>"
"<div class='row'><button class='pri' onclick='addBtDev()'>Add Tracked Device</button></div>"
"<div class='grid2'>"
"<label>Probe Interval (s)<input id='cfgBtpInt' type='number' min='10' max='300'></label>"
"<label>Misses Before Away<input id='cfgBtpMiss' type='number' min='1' max='20'></label></div>"
"<div class='row'><button onclick='saveBtpCfg()'>Save Presence Timing</button></div>"
"<div style='font-size:11px;color:var(--mut);margin-top:6px'>Works on Echo 1st Gen Classic BT 3.0 even when phones are not discoverable (after adding their BT MAC). Reload ESPHome in HA after renaming devices.</div>"
"</section>"

"<section class='card'><h2>Room Audio Monitor (Opt-In)</h2>"
"<div class='kv'><span>Status</span><span id='kvRoom'>Off</span></div>"
"<div class='row'><button id='btnRoom' onclick='toggleRoom()'>Enable Monitor</button></div>"
"<div id='roomPlayerWrap' style='margin-top:10px;display:none'>"
"<audio id='roomAudio' controls style='width:100%'></audio>"
"<div style='font-size:11px;color:var(--mut);margin-top:4px'>Hardware mute immediately cuts the stream.</div></div>"
"</section>"

"<section class='card'><h2>Wi-Fi, Identity &amp; Security</h2>"
"<label>Wi-Fi Network (SSID)</label><div class='row'><input id='wifiSsid' type='text' placeholder='Your Wi-Fi' style='flex:1'><button onclick='scanWifi()'>Scan</button></div>"
"<div id='wifiList' class='row'></div>"
"<label>Wi-Fi Password</label><input id='wifiPsk' type='password' placeholder='8-63 chars (blank for open)'>"
"<div class='row'><button class='pri' onclick='saveWifi()'>Save Wi-Fi</button><button id='btnPortal' onclick='togglePortal()'>Start Setup AP</button></div>"
"<div class='grid2'>"
"<label>Captive Portal Fallback<select id='cfgPortal'><option value='1'>Auto AP if offline</option><option value='0'>Disabled</option></select></label>"
"<label>Offline Timeout (s)<input id='cfgPortalSec' type='number' min='15' max='600'></label></div>"
"<hr style='border:0;border-top:1px solid var(--bd);margin:12px 0'>"
"<label>Home Assistant Allowed (IP, CIDR, or hostname — e.g. homeassistant.local, 192.168.1.0/24)</label><input id='cfgAllow' type='text' placeholder='homeassistant.local, 192.168.1.0/24'>"
"<label>Alias (optional — sets display name &amp; .local hostname)</label><input id='cfgAlias' type='text' placeholder='e.g. Kitchen (blank = unique ID)'>"
"<label>Friendly Name</label><input id='cfgFname' type='text'>"
"<div class='grid2'>"
"<label>OTA Auto-Check (hours)<input id='cfgOtaH' type='number' min='0' max='168'></label>"
"<label>TLS Insecure<select id='cfgTls'><option value='0'>Verify TLS</option><option value='1'>Allow Self-Signed</option></select></label></div>"
"<div class='row'><button class='pri' onclick='saveCfg()'>Save Settings</button></div>"
"<details><summary>Raw echo-satellite.conf Editor</summary>"
"<textarea id='rawConf' rows='10' placeholder='Click Load to inspect /etc/echo-satellite.conf'></textarea>"
"<div class='row'><button onclick='loadRawConf()'>Load File</button><button class='pri' onclick='saveRawConf()'>Save Raw File</button></div>"
"</details></section>"

"<section class='card wide'><h2>Live Logs <button onclick='loadLogs()' style='font-size:12px'>Refresh</button></h2>"
"<pre id='logBox'>Loading...</pre></section>"
"</main><div id='toast' class='toast'></div>"
"<script>"
"let S={},PATS=[],SNDS=[];const tok=new URLSearchParams(location.search).get('token')||'';"
"const LS_KEYS=['idle','wake','listening','thinking','speaking','error','timer','muted','monitor'];"
"const SND_KEYS=[['wake','Wake Chime'],['done','Done Chime'],['error','Error Chime'],['timer','Timer Ring'],['mute','Mic Mute'],['unmute','Mic Unmute']];"
"function hdrs(){const h={'Content-Type':'application/x-www-form-urlencoded'};if(tok)h['Authorization']='Bearer '+tok;return h;}"
"function toast(m){const t=document.getElementById('toast');t.textContent=m;t.style.display='block';setTimeout(()=>t.style.display='none',2600);}"
"function rgbHex(r,g,b){return '#'+[r,g,b].map(x=>Math.max(0,Math.min(255,x|0)).toString(16).padStart(2,'0')).join('');}"
"async function api(p,body){const r=await fetch(p,{method:'POST',headers:hdrs(),body:body||''});const d=await r.json().catch(()=>({}));if(!r.ok)toast(d.error||'Error '+r.status);else if(d.message)toast(d.message);setTimeout(refresh,150);return d;}"
"function setIfIdle(el,v){if(el&&document.activeElement!==el)el.value=v;}"
"async function refresh(){try{const r=await fetch('/api/status',{headers:hdrs()});if(!r.ok)return;S=await r.json();"
"hdrName.textContent=S.friendly_name||S.name;hdrVer.textContent='v'+S.version;hdrState.textContent=S.state;"
"hdrHA.textContent=S.ha_connected?'HA Connected':'HA Disconnected';hdrHA.className='badge '+(S.ha_connected?'ok':'warn');"
"hdrNight.style.display=S.led_night_mode?'inline-block':'none';"
"hdrPortal.style.display=S.portal_active?'inline-block':'none';"
"portalBanner.style.display=S.portal_active?'block':'none';portalBannerSsid.textContent=S.portal_ssid||'Echo-Setup';"
"btnPortal.textContent=S.portal_active?'Stop Setup AP':'Start Setup AP';"
"setIfIdle(cfgPortal,S.captive_portal?'1':'0');setIfIdle(cfgPortalSec,S.captive_portal_timeout_s||90);"
"const bp=S.ble_proxy||{};const stN=['Idle','Starting','Running','Failed','Stopping','Stopped'];"
"kvBle.textContent=bp.supported===false?'Unavailable (BT 3.0 Classic only)':(!bp.enabled?'Disabled':((stN[bp.state]||'Unknown')+' · '+(bp.advs||0)+' pkts ('+(bp.mac||'-')+')'));"
"bleBtns.style.display=bp.supported===false?'none':'flex';"
"btnBle.textContent='BLE Proxy: '+(bp.enabled?'ON':'OFF');btnBle.className=bp.enabled?'pri':'';"
"btnBleMode.textContent='BLE Scan: '+(bp.mode?'Active':'Passive');"
"const btp=S.bt_presence||{};kvBtpAny.textContent=btp.any?'HOME':'Away';kvBtpAny.style.color=btp.any?'var(--ok)':'var(--mut)';"
"kvBtpNames.textContent=btp.names||'None';"
"btnBtpEn.textContent='Scanning: '+(btp.enabled?'ON':'OFF');btnBtpEn.className=btp.enabled?'pri':'';"
"setIfIdle(cfgBtpInt,btp.interval_s||20);setIfIdle(cfgBtpMiss,btp.away_misses||3);"
"hdrTrial.style.display=S.ota.trial_active?'inline-block':'none';"
"volSlider.value=S.volume;volVal.textContent=S.volume+'%';"
"btnSpkMute.textContent=S.speaker_muted?'Unmute Speaker':'Mute Speaker';"
"btnMicMute.textContent=S.mic_muted?'Unmute Mics (HW)':'Mute Mics (HW)';"
"btnMicMute.className=S.mic_muted?'danger':'';"
"wwSel.value=S.wake_word;kvUid.textContent=S.name||'-';kvMdns.textContent=S.mdns_host||'-';kvMac.textContent=S.mac;kvLed.textContent=S.led_current||'-';"
"kvBt.textContent=S.bt_discoverable?'Discoverable':'Idle';"
"btnRingOn.textContent='Ring: '+(S.led_ring_on?'ON':'OFF');btnRingOn.className=S.led_ring_on?'pri':'';"
"btnNight.textContent='Night Mode: '+(S.led_night_mode?'ON':'OFF');btnNight.className=S.led_night_mode?'danger':'';"
"if(document.activeElement!==briSlider){briSlider.value=S.led_brightness;briVal.textContent=S.led_brightness+'%';}"
"if(document.activeElement!==ledColor)ledColor.value=rgbHex(S.led_ring_r,S.led_ring_g,S.led_ring_b);"
"if(S.led_states)LS_KEYS.forEach(k=>setIfIdle(document.getElementById('ls_'+k),S.led_states[k]||'off'));"
"if(S.sounds)SND_KEYS.forEach(([k])=>setIfIdle(document.getElementById('snd_'+k),S.sounds[k]||''));"
"kvSs.textContent=!S.sendspin_enabled?'Disabled':(S.sendspin_linked?'Linked':'Waiting');"
"kvTok.textContent=S.sendspin_token||'-';"
"btnSsUnpaired.textContent='Unpaired Servers: '+(S.sendspin_unpaired?'ON':'OFF');"
"kvAir.textContent=S.airplay_running?'Running':'Stopped';"
"kvSnap.textContent=S.snapcast_running?'Running':'Stopped';"
"setIfIdle(snapHost,S.snapcast_host||'');"
"kvTime.textContent=S.sys_time||'-';const u=S.uptime_s||0;kvUp.textContent=Math.floor(u/3600)+'h '+Math.floor((u%3600)/60)+'m '+(u%60)+'s';"
"otaCur.textContent='v'+S.ota.current_version;otaLat.textContent=S.ota.checked?'v'+S.ota.latest_version:'Not checked';"
"otaSum.textContent=S.ota.summary||'';otaErr.textContent=S.ota.last_error||'';"
"otaBar.style.width=(S.ota.in_progress?S.ota.progress:0)+'%';"
"btnOtaInst.disabled=S.ota.in_progress||S.ota.checking;"
"kvRoom.textContent=S.mic_muted?'Blocked (Mic Muted)':(S.room_stream_enabled?(S.room_listeners?'Streaming':'Enabled (Idle)'):'Off');"
"btnRoom.textContent=S.room_stream_enabled?'Disable Monitor':'Enable Monitor';"
"const showAudio=S.room_stream_enabled&&!S.mic_muted;roomPlayerWrap.style.display=showAudio?'block':'none';"
"if(showAudio&&!roomAudio.src){roomAudio.src='/api/audio/stream.wav'+(tok?'?token='+encodeURIComponent(tok):'');}"
"if(!showAudio&&roomAudio.src){roomAudio.pause();roomAudio.removeAttribute('src');roomAudio.load();}"
"setIfIdle(cfgAllow,S.allow||'');setIfIdle(cfgAlias,S.alias||'');setIfIdle(cfgFname,S.friendly_name||'');"
"if(document.activeElement!==cfgGain){cfgGain.value=S.mic_gain_db;gainVal.textContent=S.mic_gain_db+' dB';}"
"setIfIdle(cfgEven,S.even_volume?'1':'0');setIfIdle(cfgTts,String(S.tts_rate||48000));"
"setIfIdle(cfgNs,S.noise_suppression);setIfIdle(cfgAgc,S.auto_gain);"
"setIfIdle(cfgVmul,S.volume_multiplier);setIfIdle(cfgLoc,S.locale||'en-US');"
"setIfIdle(cfgDuck,S.sendspin_duck_gain_db);setIfIdle(cfgLat,S.sendspin_output_latency_ms);"
"setIfIdle(cfgTStart,S.start_timeout_ms);setIfIdle(cfgTListen,S.listen_timeout_ms);"
"setIfIdle(cfgTThink,S.think_timeout_ms);setIfIdle(cfgTConv,S.conversation_timeout_s);"
"setIfIdle(cfgTRing,S.ring_seconds);setIfIdle(cfgOtaH,S.ota_check_hours);"
"setIfIdle(cfgTls,S.tls_insecure?'1':'0');"
"}catch(e){}}"
"function toggleSpkMute(){api('/api/speaker-mute','value='+(S.speaker_muted?0:1));}"
"function toggleMicMute(){api('/api/mic-mute','value='+(S.mic_muted?0:1));}"
"function toggleSsUnpaired(){api('/api/sendspin','unpaired='+(S.sendspin_unpaired?0:1));}"
"function toggleRoom(){api('/api/room-stream','enabled='+(S.room_stream_enabled?0:1));}"
"function toggleRing(){api('/api/led/light','on='+(S.led_ring_on?0:1));}"
"function toggleNight(){api('/api/led/light','night_mode='+(S.led_night_mode?0:1));}"
"function togglePortal(){api('/api/portal','action='+(S.portal_active?'stop':'start'));}"
"function toggleBle(){const on=!(S.ble_proxy&&S.ble_proxy.enabled);api('/api/ble-proxy','enabled='+(on?1:0));}"
"function toggleBleMode(){const m=(S.ble_proxy&&S.ble_proxy.mode)?0:1;api('/api/ble-proxy','mode='+m);}"
"function toggleBtp(){const on=!(S.bt_presence&&S.bt_presence.enabled);api('/api/config','bt_presence='+(on?1:0));}"
"async function saveBtpCfg(){await api('/api/config',`bt_presence_interval_s=${encodeURIComponent(cfgBtpInt.value)}&bt_presence_away_misses=${encodeURIComponent(cfgBtpMiss.value)}`);}"
"async function loadBtPresence(){const r=await fetch('/api/bt/presence',{headers:hdrs()});if(!r.ok)return;const d=await r.json();"
"btDevList.innerHTML=(d.devices||[]).map(x=>`<div class='kv'><span><b>${x.label}</b> <code style='font-size:11px'>${x.mac}</code></span><span><span class='badge ${x.present?'ok':''}'>${x.present?'HOME ('+x.method+')':'Away'}</span> <button class='danger' style='padding:2px 8px' onclick='delBtDev(${JSON.stringify(x.mac)})'>X</button></span></div>`).join('')||'<div style=\"color:var(--mut);font-size:12px\">No tracked BT devices yet</div>';}"
"async function addBtDev(){await api('/api/bt/presence/add',`mac=${encodeURIComponent(btMac.value)}&label=${encodeURIComponent(btLbl.value)}`);btMac.value='';btLbl.value='';setTimeout(loadBtPresence,200);}"
"async function delBtDev(m){await api('/api/bt/presence/delete','mac='+encodeURIComponent(m));setTimeout(loadBtPresence,200);}"
"async function scanBtNearby(){btDiscList.innerHTML='<span style=\"color:var(--mut)\">Scanning Classic BT (~10s)... open Bluetooth settings on your phone to make it discoverable!</span>';const r=await fetch('/api/bt/scan',{headers:hdrs()});const d=await r.json();"
"btDiscList.innerHTML=(d.devices||[]).map(x=>`<button onclick='btMac.value=${JSON.stringify(x.mac)};btLbl.value=${JSON.stringify(x.name)}'>${x.name} (${x.mac})</button>`).join('')||'<span style=\"color:var(--mut)\">No discoverable devices found</span>';}"
"function setHexColor(hex){ledColor.value=hex;const r=parseInt(hex.slice(1,3),16),g=parseInt(hex.slice(3,5),16),b=parseInt(hex.slice(5,7),16);S.led_ring_on=true;S.led_ring_r=r;S.led_ring_g=g;S.led_ring_b=b;api('/api/led/light',`on=1&r=${r}&g=${g}&b=${b}&effect=None`);}"
"async function saveLedStates(){const q=LS_KEYS.map(k=>`led_${k}=${encodeURIComponent(document.getElementById('ls_'+k).value)}`).join('&');await api('/api/config',q);}"
"async function saveSounds(){const q=SND_KEYS.map(([k])=>`sound_${k}=${encodeURIComponent(document.getElementById('snd_'+k).value)}`).join('&');await api('/api/config',q);}"
"async function saveTuning(){const q=`mic_gain_db=${cfgGain.value}&even_volume=${cfgEven.value}&tts_rate=${cfgTts.value}&noise_suppression=${cfgNs.value}&auto_gain=${cfgAgc.value}&volume_multiplier=${cfgVmul.value}&locale=${encodeURIComponent(cfgLoc.value)}&sendspin_duck_gain_db=${cfgDuck.value}&sendspin_output_latency_ms=${cfgLat.value}&start_timeout_ms=${cfgTStart.value}&listen_timeout_ms=${cfgTListen.value}&think_timeout_ms=${cfgTThink.value}&conversation_timeout_s=${cfgTConv.value}&ring_seconds=${cfgTRing.value}`;await api('/api/config',q);}"
"async function saveCfg(){await api('/api/config',`allow=${encodeURIComponent(cfgAllow.value)}&alias=${encodeURIComponent(cfgAlias.value)}&friendly_name=${encodeURIComponent(cfgFname.value)}&ota_check_hours=${encodeURIComponent(cfgOtaH.value)}&tls_insecure=${encodeURIComponent(cfgTls.value)}&captive_portal=${encodeURIComponent(cfgPortal.value)}&captive_portal_timeout_s=${encodeURIComponent(cfgPortalSec.value)}`);}"
"async function loadRawConf(){const r=await fetch('/api/config/raw',{headers:hdrs()});if(!r.ok)return;const d=await r.json();rawConf.value=d.content||'';toast('Loaded '+(d.path||'config'));}"
"async function saveRawConf(){if(!confirm('Overwrite config file? Restart satellite afterwards to reload all keys.'))return;await api('/api/config/raw','content='+encodeURIComponent(rawConf.value));}"
"async function loadAlarms(){const r=await fetch('/api/alarms',{headers:hdrs()});if(!r.ok)return;const d=await r.json();const ds=['Su','Mo','Tu','We','Th','Fr','Sa'];"
"alarmList.innerHTML=(d.alarms||[]).map(a=>{const dd=a.days?ds.filter((_,i)=>a.days&(1<<i)).join(','):'Once';"
"const hh=String(a.hour).padStart(2,'0'),mm=String(a.minute).padStart(2,'0');"
"return `<div class='kv'><span><b>${hh}:${mm}</b> ${a.label||'Alarm'} (${dd})</span><span>"
"<button onclick='api(\"/api/alarms/toggle\",\"id=${a.id}&enabled=${a.enabled?0:1}\").then(loadAlarms)'>${a.enabled?'On':'Off'}</button> "
"<button class='danger' onclick='api(\"/api/alarms/delete\",\"id=${a.id}\").then(loadAlarms)'>X</button></span></div>`;}).join('')||'<div style=\"color:var(--mut);font-size:12px\">No local alarms</div>';}"
"async function addAlarm(){const [h,m]=(alTime.value||'07:00').split(':');let days=0;alDays.querySelectorAll('input:checked').forEach(c=>days|=+c.value);"
"await api('/api/alarms/add',`hour=${+h}&minute=${+m}&days=${days}&label=${encodeURIComponent(alLbl.value)}`);alLbl.value='';loadAlarms();}"
"async function loadLeds(){const r=await fetch('/api/led/patterns',{headers:hdrs()});if(!r.ok)return;const d=await r.json();PATS=(d.patterns||[]).sort();"
"const opts=PATS.map(p=>`<option value='${p}'>${p}</option>`).join('');"
"ledSel.innerHTML=\"<option value='None'>None (Solid RGB)</option>\"+opts;"
"LS_KEYS.forEach(k=>{const el=document.getElementById('ls_'+k);if(el)el.innerHTML=\"<option value='off'>off</option>\"+opts;});}"
"async function loadSounds(){const r=await fetch('/api/sounds',{headers:hdrs()});if(!r.ok)return;const d=await r.json();SNDS=(d.sounds||[]).sort();"
"const opts=\"<option value=''>(Silent)</option>\"+SNDS.map(p=>`<option value='${p}'>${p.split('/').pop()}</option>`).join('');"
"soundRows.innerHTML=SND_KEYS.map(([k,lbl])=>`<label>${lbl}</label><div class='row' style='margin-top:2px'><select id='snd_${k}' style='flex:1'>${opts}</select><button onclick='api(\"/api/sound/preview\",\"path=\"+encodeURIComponent(document.getElementById(\"snd_${k}\").value))'>&#9654;</button></div>`).join('');}"
"async function scanWifi(){wifiList.innerHTML='<span style=\"color:var(--mut)\">Scanning...</span>';const r=await fetch('/api/wifi/scan',{headers:hdrs()});const d=await r.json();"
"wifiList.innerHTML=(d.networks||[]).map(n=>`<button onclick='wifiSsid.value=${JSON.stringify(n)}'>${n}</button>`).join('')||'<span style=\"color:var(--mut)\">None found</span>';}"
"async function saveWifi(){await api('/api/wifi/save',`ssid=${encodeURIComponent(wifiSsid.value)}&psk=${encodeURIComponent(wifiPsk.value)}`);wifiPsk.value='';}"
"async function loadLogs(){const r=await fetch('/api/logs',{headers:hdrs()});if(!r.ok)return;const d=await r.json();logBox.textContent=d.logs||'(no logs)';logBox.scrollTop=logBox.scrollHeight;}"
"Promise.all([loadLeds(),loadSounds()]).then(()=>{loadAlarms();loadBtPresence();loadLogs();refresh();setInterval(()=>{refresh();loadBtPresence();},3000);});"
"</script></body></html>";

/* ---- HTTP request dispatch ---------------------------------------------- */

static int check_auth(const char *req, const char *query)
{
    if (!cfg.web_token[0] || portal_active())
        return 1;
    char want[192];
    snprintf(want, sizeof(want), "Authorization: Bearer %s", cfg.web_token);
    if (strstr(req, want))
        return 1;
    if (query && *query) {
        char got[128];
        if (web_form_get(query, "token", got, sizeof(got)) == 0 && strcmp(got, cfg.web_token) == 0)
            return 1;
    }
    return 0;
}

static void handle_client(int fd)
{
    char buf[WEB_REQ_MAX];
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    ssize_t got = 0;
    while (got < (ssize_t)sizeof(buf) - 1) {
        ssize_t n = recv(fd, buf + got, sizeof(buf) - 1 - (size_t)got, 0);
        if (n <= 0)
            break;
        got += n;
        buf[got] = 0;
        char *hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) {
            size_t clen = 0;
            char *cl = strcasestr(buf, "Content-Length:");
            if (cl && cl < hdr_end)
                clen = (size_t)strtoul(cl + 15, NULL, 10);
            size_t body_have = (size_t)(buf + got - (hdr_end + 4));
            if (body_have >= clen || clen > 12288)
                break;
        }
    }
    if (got <= 0) {
        close(fd);
        return;
    }

    char method[16] = "", target[256] = "";
    if (sscanf(buf, "%15s %255s", method, target) != 2) {
        close(fd);
        return;
    }

    char *qmark = strchr(target, '?');
    const char *query = "";
    if (qmark) {
        *qmark = 0;
        query = qmark + 1;
    }
    const char *body = strstr(buf, "\r\n\r\n");
    body = body ? body + 4 : "";

    /* Captive portal OS probes (Android/iOS/Windows/Firefox) redirect to setup UI */
    if (!strcmp(method, "GET") && portal_active() && portal_is_captive_probe(target)) {
        static const char redir[] =
            "HTTP/1.1 302 Found\r\n"
            "Location: http://192.168.4.1/\r\n"
            "Cache-Control: no-store\r\n"
            "Content-Length: 0\r\n"
            "Connection: close\r\n\r\n";
        send_all(fd, redir, sizeof(redir) - 1);
        close(fd);
        return;
    }

    /* Serve dashboard HTML without bearer header so the page can load */
    if (!strcmp(method, "GET") && (!strcmp(target, "/") || !strcmp(target, "/index.html"))) {
        send_resp(fd, 200, "OK", "text/html; charset=utf-8", INDEX_HTML, sizeof(INDEX_HTML) - 1);
        close(fd);
        return;
    }

    if (!check_auth(buf, query)) {
        send_json(fd, 403, "{\"error\":\"unauthorized (supply ?token=... or Bearer token)\"}");
        close(fd);
        return;
    }

    /* Streaming audio endpoint hands off fd to dedicated thread */
    if (!strcmp(method, "GET") && !strcmp(target, "/api/audio/stream.wav")) {
        pthread_mutex_lock(&snap_lock);
        int enabled = cur_snap.room_stream_enabled;
        int muted = cur_snap.mic_muted;
        pthread_mutex_unlock(&snap_lock);
        if (!enabled) {
            send_json(fd, 403, "{\"error\":\"room audio monitor is disabled\"}");
            close(fd);
            return;
        }
        if (muted) {
            send_json(fd, 403, "{\"error\":\"microphones are muted\"}");
            close(fd);
            return;
        }
        if (atomic_fetch_add(&active_audio_streams, 1) >= 1) {
            atomic_fetch_sub(&active_audio_streams, 1);
            send_json(fd, 429, "{\"error\":\"another listener is already streaming\"}");
            close(fd);
            return;
        }
        struct audio_stream_arg *arg = malloc(sizeof(*arg));
        if (!arg) {
            atomic_fetch_sub(&active_audio_streams, 1);
            close(fd);
            return;
        }
        arg->fd = fd;
        pthread_t th;
        if (pthread_create(&th, NULL, audio_stream_thread, arg) == 0) {
            pthread_detach(th);
            return; /* fd owned by stream thread */
        }
        free(arg);
        atomic_fetch_sub(&active_audio_streams, 1);
        send_json(fd, 500, "{\"error\":\"cannot start stream thread\"}");
        close(fd);
        return;
    }

    struct web_cmd wc;
    memset(&wc, 0, sizeof(wc));
    char v1[256] = "", v2[256] = "", v3[256] = "", v4[256] = "";

    if (!strcmp(method, "GET") && !strcmp(target, "/api/status")) {
        handle_status(fd);
    } else if (!strcmp(method, "GET") && !strcmp(target, "/api/alarms")) {
        handle_alarms_get(fd);
    } else if (!strcmp(method, "GET") && !strcmp(target, "/api/led/patterns")) {
        handle_led_patterns(fd);
    } else if (!strcmp(method, "GET") && !strcmp(target, "/api/sounds")) {
        handle_sounds_list(fd);
    } else if (!strcmp(method, "GET") && !strcmp(target, "/api/config/raw")) {
        handle_config_raw_get(fd);
    } else if (!strcmp(method, "GET") && !strcmp(target, "/api/logs")) {
        handle_logs(fd);
    } else if (!strcmp(method, "GET") && !strcmp(target, "/api/wifi/scan")) {
        handle_wifi_scan(fd);
    } else if (!strcmp(method, "GET") && !strcmp(target, "/api/bt/presence")) {
        handle_bt_presence_get(fd);
    } else if (!strcmp(method, "GET") && !strcmp(target, "/api/bt/scan")) {
        handle_bt_discover(fd);
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/volume")) {
        if (web_form_get(body, "value", v1, sizeof(v1)) == 0) {
            wc.type = WCMD_SET_VOLUME;
            wc.ival = atoi(v1);
            post_cmd(&wc);
            send_json(fd, 200, "{\"ok\":true}");
        } else {
            send_json(fd, 400, "{\"error\":\"missing value\"}");
        }
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/speaker-mute")) {
        wc.type = WCMD_SET_SPEAKER_MUTE;
        wc.ival = (web_form_get(body, "value", v1, sizeof(v1)) == 0) ? atoi(v1) : 0;
        post_cmd(&wc);
        send_json(fd, 200, "{\"ok\":true}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/mic-mute")) {
        wc.type = WCMD_SET_MIC_MUTE;
        wc.ival = (web_form_get(body, "value", v1, sizeof(v1)) == 0) ? atoi(v1) : 0;
        post_cmd(&wc);
        send_json(fd, 200, "{\"ok\":true}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/wake-word")) {
        if (web_form_get(body, "id", v1, sizeof(v1)) == 0) {
            wc.type = WCMD_SET_WAKE_WORD;
            strcopy(wc.sval, sizeof(wc.sval), v1);
            post_cmd(&wc);
            send_json(fd, 200, "{\"ok\":true,\"message\":\"Wake word updated\"}");
        } else {
            send_json(fd, 400, "{\"error\":\"missing id\"}");
        }
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/stop-ringing")) {
        wc.type = WCMD_STOP_RINGING;
        post_cmd(&wc);
        send_json(fd, 200, "{\"ok\":true,\"message\":\"Silenced\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/bt")) {
        web_form_get(body, "action", v1, sizeof(v1));
        if (!strcmp(v1, "pair")) {
            wc.type = WCMD_BT_PAIRING;
            post_cmd(&wc);
            send_json(fd, 200, "{\"ok\":true,\"message\":\"Bluetooth pairing enabled\"}");
        } else {
            wc.type = WCMD_BT_DISCOVERABLE;
            wc.ival = 0;
            post_cmd(&wc);
            send_json(fd, 200, "{\"ok\":true,\"message\":\"Bluetooth discovery stopped\"}");
        }
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/sendspin")) {
        wc.type = WCMD_SENDSPIN_UNPAIRED;
        wc.ival = (web_form_get(body, "unpaired", v1, sizeof(v1)) == 0) ? atoi(v1) : 0;
        post_cmd(&wc);
        send_json(fd, 200, "{\"ok\":true}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/led/preview")) {
        web_form_get(body, "pattern", v1, sizeof(v1));
        if (!web_valid_pattern_name(v1)) {
            send_json(fd, 400, "{\"error\":\"invalid pattern name\"}");
        } else {
            wc.type = WCMD_LED_PREVIEW;
            strcopy(wc.sval, sizeof(wc.sval), v1);
            post_cmd(&wc);
            send_json(fd, 200, "{\"ok\":true,\"message\":\"LED pattern updated\"}");
        }
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/led/light")) {
        int handled = 0;
        if (web_form_get(body, "night_mode", v1, sizeof(v1)) == 0 && v1[0]) {
            memset(&wc, 0, sizeof(wc));
            wc.type = WCMD_SET_NIGHT_MODE;
            wc.ival = atoi(v1) ? 1 : 0;
            post_cmd(&wc);
            handled = 1;
        }
        memset(&wc, 0, sizeof(wc));
        wc.type = WCMD_LED_LIGHT;
        if (web_form_get(body, "on", v1, sizeof(v1)) == 0 && v1[0]) {
            wc.has_state = 1;
            wc.ival = atoi(v1) ? 1 : 0;
            handled = 1;
        }
        if (web_form_get(body, "brightness", v1, sizeof(v1)) == 0 && v1[0]) {
            wc.has_brightness = 1;
            wc.brightness = atoi(v1);
            handled = 1;
        }
        if (web_form_get(body, "r", v1, sizeof(v1)) == 0 &&
            web_form_get(body, "g", v2, sizeof(v2)) == 0 &&
            web_form_get(body, "b", v3, sizeof(v3)) == 0 &&
            v1[0] && v2[0] && v3[0]) {
            wc.has_rgb = 1;
            wc.r = atoi(v1);
            wc.g = atoi(v2);
            wc.b = atoi(v3);
            handled = 1;
        }
        if (web_form_get(body, "effect", v4, sizeof(v4)) == 0 && v4[0]) {
            if (!web_valid_pattern_name(v4)) {
                send_json(fd, 400, "{\"error\":\"invalid effect name\"}");
                close(fd);
                return;
            }
            wc.has_effect = 1;
            strcopy(wc.sval, sizeof(wc.sval), v4);
            handled = 1;
        }
        if (wc.has_state || wc.has_brightness || wc.has_rgb || wc.has_effect)
            post_cmd(&wc);
        if (handled)
            send_json(fd, 200, "{\"ok\":true,\"message\":\"LED updated\"}");
        else
            send_json(fd, 400, "{\"error\":\"no LED parameters supplied\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/sound/preview")) {
        web_form_get(body, "path", v1, sizeof(v1));
        if (!valid_sound_path(v1)) {
            send_json(fd, 400, "{\"error\":\"invalid sound path\"}");
        } else {
            wc.type = WCMD_PLAY_SOUND;
            strcopy(wc.sval, sizeof(wc.sval), v1);
            post_cmd(&wc);
            send_json(fd, 200, "{\"ok\":true,\"message\":\"Playing sound\"}");
        }
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/ntp/sync")) {
        wc.type = WCMD_NTP_SYNC;
        post_cmd(&wc);
        send_json(fd, 200, "{\"ok\":true,\"message\":\"Syncing clock via NTP...\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/config/raw")) {
        char *raw = calloc(1, 12288);
        if (!raw) {
            send_json(fd, 500, "{\"error\":\"oom\"}");
        } else {
            const char *eq = strstr(body, "content=");
            if (eq && web_url_decode(eq + 8, raw, 12288) >= 0 && handle_config_raw_save(raw) == 0)
                send_json(fd, 200, "{\"ok\":true,\"message\":\"Config file saved (restart to apply all)\"}");
            else
                send_json(fd, 400, "{\"error\":\"cannot save raw config\"}");
            free(raw);
        }
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/room-stream")) {
        wc.type = WCMD_SET_ROOM_STREAM;
        wc.ival = (web_form_get(body, "enabled", v1, sizeof(v1)) == 0) ? atoi(v1) : 0;
        post_cmd(&wc);
        send_json(fd, 200, "{\"ok\":true}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/alarms/add")) {
        int hr = web_form_get(body, "hour", v1, sizeof(v1)) == 0 ? atoi(v1) : -1;
        int mn = web_form_get(body, "minute", v2, sizeof(v2)) == 0 ? atoi(v2) : -1;
        int days = web_form_get(body, "days", v3, sizeof(v3)) == 0 ? atoi(v3) : 0;
        web_form_get(body, "label", v4, sizeof(v4));
        int id = alarms_add(hr, mn, days, 1, v4, "", "");
        if (id > 0)
            send_json(fd, 200, "{\"ok\":true,\"message\":\"Alarm added\"}");
        else
            send_json(fd, 400, "{\"error\":\"invalid alarm time or list full\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/alarms/toggle")) {
        int id = web_form_get(body, "id", v1, sizeof(v1)) == 0 ? atoi(v1) : 0;
        int en = web_form_get(body, "enabled", v2, sizeof(v2)) == 0 ? atoi(v2) : 0;
        if (alarms_set_enabled(id, en) == 0)
            send_json(fd, 200, "{\"ok\":true}");
        else
            send_json(fd, 404, "{\"error\":\"alarm not found\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/alarms/delete")) {
        int id = web_form_get(body, "id", v1, sizeof(v1)) == 0 ? atoi(v1) : 0;
        if (alarms_delete(id) == 0)
            send_json(fd, 200, "{\"ok\":true,\"message\":\"Alarm deleted\"}");
        else
            send_json(fd, 404, "{\"error\":\"alarm not found\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/alarms/test")) {
        wc.type = WCMD_TEST_ALARM;
        post_cmd(&wc);
        send_json(fd, 200, "{\"ok\":true,\"message\":\"Alarm test ringing\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/wifi/save")) {
        web_form_get(body, "ssid", v1, sizeof(v1));
        web_form_get(body, "psk", v2, sizeof(v2));
        if (write_wifi_config(v1, v2) == 0) {
            wc.type = WCMD_WIFI_SAVED;
            post_cmd(&wc);
            send_json(fd, 200, "{\"ok\":true,\"message\":\"Wi-Fi saved & reconnecting...\"}");
        } else {
            send_json(fd, 400, "{\"error\":\"invalid SSID or password (8-63 chars)\"}");
        }
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/portal")) {
        web_form_get(body, "action", v1, sizeof(v1));
        if (!strcmp(v1, "start")) {
            wc.type = WCMD_PORTAL_START;
            post_cmd(&wc);
            send_json(fd, 200, "{\"ok\":true,\"message\":\"Starting Wi-Fi setup hotspot...\"}");
        } else if (!strcmp(v1, "stop")) {
            wc.type = WCMD_PORTAL_STOP;
            post_cmd(&wc);
            send_json(fd, 200, "{\"ok\":true,\"message\":\"Stopping hotspot & reconnecting Wi-Fi...\"}");
        } else {
            send_json(fd, 400, "{\"error\":\"invalid action\"}");
        }
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/ble-proxy")) {
        int any = 0;
        if (web_form_get(body, "enabled", v1, sizeof(v1)) == 0 && v1[0]) {
            wc.type = WCMD_SET_BLE_PROXY;
            wc.ival = atoi(v1) ? 1 : 0;
            post_cmd(&wc);
            any = 1;
        }
        if (web_form_get(body, "mode", v2, sizeof(v2)) == 0 && v2[0]) {
            memset(&wc, 0, sizeof(wc));
            wc.type = WCMD_SET_BLE_MODE;
            wc.ival = atoi(v2) ? 1 : 0;
            post_cmd(&wc);
            any = 1;
        }
        if (any)
            send_json(fd, 200, "{\"ok\":true,\"message\":\"BLE Proxy updated\"}");
        else
            send_json(fd, 400, "{\"error\":\"missing enabled or mode\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/bt/presence/add")) {
        web_form_get(body, "mac", v1, sizeof(v1));
        web_form_get(body, "label", v2, sizeof(v2));
        if (bt_presence_add(v1, v2) >= 0)
            send_json(fd, 200, "{\"ok\":true,\"message\":\"Tracked BT device added\"}");
        else
            send_json(fd, 400, "{\"error\":\"invalid BT MAC (use AA:BB:CC:DD:EE:FF) or 4 slots full\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/bt/presence/delete")) {
        web_form_get(body, "mac", v1, sizeof(v1));
        if (bt_presence_delete(v1) == 0)
            send_json(fd, 200, "{\"ok\":true,\"message\":\"Tracked BT device removed\"}");
        else
            send_json(fd, 404, "{\"error\":\"device not found\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/bt/presence/scan")) {
        wc.type = WCMD_BT_PRESENCE_SCAN;
        post_cmd(&wc);
        send_json(fd, 200, "{\"ok\":true,\"message\":\"Probing tracked BT devices...\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/config")) {
        int any = 0;
        if (web_form_get(body, "allow", v1, sizeof(v1)) == 0 && (!v1[0] || web_valid_host_token(v1))) {
            memset(&wc, 0, sizeof(wc));
            wc.type = WCMD_APPLY_CONFIG; strcopy(wc.sval, sizeof(wc.sval), "allow"); strcopy(wc.sval2, sizeof(wc.sval2), v1);
            post_cmd(&wc); any = 1;
        }
        int alias_changed = 0;
        if (web_form_get(body, "alias", v1, sizeof(v1)) == 0 && strlen(v1) < 63) {
            int ok_alias = 1;
            for (const char *p = v1; *p; p++)
                if ((unsigned char)*p < 0x20 || (unsigned char)*p == 0x7f)
                    ok_alias = 0;
            if (ok_alias && strcmp(v1, cfg.alias) != 0) {
                memset(&wc, 0, sizeof(wc));
                wc.type = WCMD_APPLY_CONFIG; strcopy(wc.sval, sizeof(wc.sval), "alias"); strcopy(wc.sval2, sizeof(wc.sval2), v1);
                post_cmd(&wc); any = 1; alias_changed = 1;
            }
        }
        static const char *const simple_keys[] = {
            "friendly_name", "mic_gain_db", "even_volume", "noise_suppression", "auto_gain",
            "volume_multiplier", "tts_rate", "locale", "sendspin_duck_gain_db",
            "sendspin_output_latency_ms", "start_timeout_ms", "listen_timeout_ms",
            "think_timeout_ms", "conversation_timeout_s", "ring_seconds",
            "ota_check_hours", "tls_insecure", "led_brightness", "led_night_mode",
            "captive_portal", "captive_portal_timeout_s", "ble_proxy",
            "bt_presence", "bt_presence_interval_s", "bt_presence_away_misses",
        };
        for (size_t i = 0; i < sizeof(simple_keys) / sizeof(simple_keys[0]); i++) {
            if (alias_changed && !strcmp(simple_keys[i], "friendly_name"))
                continue; /* let alias update friendly_name cleanly */
            if (web_form_get(body, simple_keys[i], v1, sizeof(v1)) == 0 && v1[0]) {
                memset(&wc, 0, sizeof(wc));
                wc.type = WCMD_APPLY_CONFIG;
                strcopy(wc.sval, sizeof(wc.sval), simple_keys[i]);
                strcopy(wc.sval2, sizeof(wc.sval2), v1);
                post_cmd(&wc); any = 1;
            }
        }
        static const char *const led_keys[] = {
            "led_idle", "led_wake", "led_listening", "led_thinking",
            "led_speaking", "led_error", "led_timer", "led_muted", "led_monitor",
        };
        for (size_t i = 0; i < sizeof(led_keys) / sizeof(led_keys[0]); i++) {
            if (web_form_get(body, led_keys[i], v1, sizeof(v1)) == 0 && web_valid_pattern_name(v1)) {
                memset(&wc, 0, sizeof(wc));
                wc.type = WCMD_APPLY_CONFIG;
                strcopy(wc.sval, sizeof(wc.sval), led_keys[i]);
                strcopy(wc.sval2, sizeof(wc.sval2), v1);
                post_cmd(&wc); any = 1;
            }
        }
        static const char *const sound_keys[] = {
            "sound_wake", "sound_done", "sound_error", "sound_timer", "sound_mute", "sound_unmute",
        };
        for (size_t i = 0; i < sizeof(sound_keys) / sizeof(sound_keys[0]); i++) {
            if (web_form_get(body, sound_keys[i], v1, sizeof(v1)) == 0 && valid_sound_path(v1)) {
                memset(&wc, 0, sizeof(wc));
                wc.type = WCMD_APPLY_CONFIG;
                strcopy(wc.sval, sizeof(wc.sval), sound_keys[i]);
                strcopy(wc.sval2, sizeof(wc.sval2), v1);
                post_cmd(&wc); any = 1;
            }
        }
        if (any)
            send_json(fd, 200, "{\"ok\":true,\"message\":\"Config saved\"}");
        else
            send_json(fd, 400, "{\"error\":\"no valid settings provided\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/extras")) {
        web_form_get(body, "service", v1, sizeof(v1));
        web_form_get(body, "action", v2, sizeof(v2));
        web_form_get(body, "host", v3, sizeof(v3));
        const char *act = !strcmp(v2, "start") ? "enable" : (!strcmp(v2, "stop") ? "disable" : NULL);
        if (!act) {
            send_json(fd, 400, "{\"error\":\"invalid action\"}");
        } else if (!strcmp(v1, "airplay")) {
            if (service_control("/etc/init.d/S70airplay", act) == 0)
                send_json(fd, 200, "{\"ok\":true,\"message\":\"AirPlay updated\"}");
            else
                send_json(fd, 503, "{\"error\":\"AirPlay (shairport-sync) not installed on this image\"}");
        } else if (!strcmp(v1, "snapcast")) {
            if (v3[0] && save_snapcast_host(v3) < 0) {
                send_json(fd, 400, "{\"error\":\"invalid Snapcast host\"}");
            } else if (service_control("/etc/init.d/S75snapclient", act) == 0) {
                send_json(fd, 200, "{\"ok\":true,\"message\":\"Snapcast updated\"}");
            } else {
                send_json(fd, 503, "{\"error\":\"Snapcast (snapclient) not installed on this image\"}");
            }
        } else {
            send_json(fd, 400, "{\"error\":\"unknown service\"}");
        }
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/ota/check")) {
        wc.type = WCMD_OTA_CHECK;
        post_cmd(&wc);
        send_json(fd, 200, "{\"ok\":true,\"message\":\"Checking for updates...\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/ota/install")) {
        wc.type = WCMD_OTA_INSTALL;
        post_cmd(&wc);
        send_json(fd, 200, "{\"ok\":true,\"message\":\"Downloading & verifying update...\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/restart")) {
        wc.type = WCMD_RESTART;
        post_cmd(&wc);
        send_json(fd, 200, "{\"ok\":true,\"message\":\"Restarting echo-satellite...\"}");
    } else if (!strcmp(method, "POST") && !strcmp(target, "/api/reboot")) {
        wc.type = WCMD_REBOOT;
        post_cmd(&wc);
        send_json(fd, 200, "{\"ok\":true,\"message\":\"Rebooting Echo...\"}");
    } else {
        send_json(fd, 404, "{\"error\":\"not found\"}");
    }
    close(fd);
}

static void *server_loop(void *arg)
{
    (void)arg;
    while (!atomic_load(&web_quit)) {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof(ss);
        int fd = accept(srv_fd, (struct sockaddr *)&ss, &sl);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            if (atomic_load(&web_quit))
                break;
            usleep(50000);
            continue;
        }
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        handle_client(fd);
    }
    return NULL;
}

int web_init(void)
{
    if (cfg.web_port <= 0)
        return -1;

    if (pipe(ev_pipe) < 0)
        return -1;
    fcntl(ev_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(ev_pipe[1], F_SETFL, O_NONBLOCK);
    fcntl(ev_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(ev_pipe[1], F_SETFD, FD_CLOEXEC);

    int one = 1, zero = 0, fd;
    fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd >= 0) {
        struct sockaddr_in6 a6;
        memset(&a6, 0, sizeof(a6));
        a6.sin6_family = AF_INET6;
        a6.sin6_port = htons((uint16_t)cfg.web_port);
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
        if (bind(fd, (struct sockaddr *)&a6, sizeof(a6)) < 0) {
            close(fd);
            fd = -1;
        }
    }
    if (fd < 0) {
        struct sockaddr_in a4;
        memset(&a4, 0, sizeof(a4));
        a4.sin_family = AF_INET;
        a4.sin_port = htons((uint16_t)cfg.web_port);
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            close(ev_pipe[0]); close(ev_pipe[1]);
            ev_pipe[0] = ev_pipe[1] = -1;
            return -1;
        }
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, (struct sockaddr *)&a4, sizeof(a4)) < 0) {
            loge("web: cannot bind port %d: %s", cfg.web_port, strerror(errno));
            close(fd);
            close(ev_pipe[0]); close(ev_pipe[1]);
            ev_pipe[0] = ev_pipe[1] = -1;
            return -1;
        }
    }
    if (listen(fd, 8) < 0) {
        close(fd);
        close(ev_pipe[0]); close(ev_pipe[1]);
        ev_pipe[0] = ev_pipe[1] = -1;
        return -1;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    srv_fd = fd;
    atomic_store(&web_quit, 0);

    if (pthread_create(&srv_thread, NULL, server_loop, NULL) != 0) {
        close(srv_fd);
        srv_fd = -1;
        close(ev_pipe[0]); close(ev_pipe[1]);
        ev_pipe[0] = ev_pipe[1] = -1;
        return -1;
    }
    srv_started = 1;
    logi("web: listening on http://0.0.0.0:%d/", cfg.web_port);
    return ev_pipe[0];
}

void web_stop(void)
{
    atomic_store(&web_quit, 1);
    if (srv_fd >= 0) {
        shutdown(srv_fd, SHUT_RDWR);
        close(srv_fd);
        srv_fd = -1;
    }
    if (srv_started) {
        pthread_join(srv_thread, NULL);
        srv_started = 0;
    }
    if (ev_pipe[0] >= 0) { close(ev_pipe[0]); ev_pipe[0] = -1; }
    if (ev_pipe[1] >= 0) { close(ev_pipe[1]); ev_pipe[1] = -1; }
}
