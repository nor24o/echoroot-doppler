/*
 * bt_presence.c: Classic Bluetooth 3.0 room presence tracker.
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "sat.h"
#include "bt_presence.h"
#include "web.h"

static pthread_mutex_t bt_lock = PTHREAD_MUTEX_INITIALIZER;
static struct bt_device slots[BT_PRESENCE_MAX];
static char store_file[160] = "/etc/echo-satellite.bt";
static int bt_enabled = 1;
static int bt_interval_s = 20;
static int bt_away_misses = 3;

static pthread_t worker_th;
static int worker_started;
static _Atomic int worker_quit = 0;
static _Atomic int wake_now = 0;
static _Atomic int dirty_flag = 0;

int bt_presence_valid_mac(const char *mac, char *norm_out, size_t cap)
{
    if (!mac)
        return 0;
    char hex[13];
    size_t n = 0;
    for (const char *p = mac; *p; p++) {
        if (*p == ':' || *p == '-' || *p == ' ')
            continue;
        if (!isxdigit((unsigned char)*p) || n >= 12)
            return 0;
        hex[n++] = (char)toupper((unsigned char)*p);
    }
    if (n != 12)
        return 0;
    hex[12] = 0;
    if (!strcmp(hex, "000000000000") || !strcmp(hex, "FFFFFFFFFFFF"))
        return 0;
    if (norm_out && cap >= 18) {
        snprintf(norm_out, cap, "%.2s:%.2s:%.2s:%.2s:%.2s:%.2s",
                 hex, hex + 2, hex + 4, hex + 6, hex + 8, hex + 10);
    }
    return 1;
}

static void clean_label(const char *src, char *dst, size_t cap)
{
    size_t j = 0;
    if (src) {
        for (const char *p = src; *p && j + 1 < cap; p++) {
            unsigned char c = (unsigned char)*p;
            if (c < 0x20 || c == 0x7f || c == '\t')
                continue;
            dst[j++] = (char)c;
        }
    }
    dst[j] = 0;
    while (j > 0 && dst[j - 1] == ' ')
        dst[--j] = 0;
}

static void save_locked(void)
{
    if (!store_file[0])
        return;
    char tmp[192];
    snprintf(tmp, sizeof(tmp), "%s.tmp", store_file);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f, "# echo-satellite tracked Classic BT presence devices (mac\\tlabel)\n");
    for (int i = 0; i < BT_PRESENCE_MAX; i++) {
        if (slots[i].used && slots[i].mac[0])
            fprintf(f, "%s\t%s\n", slots[i].mac, slots[i].label);
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    chmod(tmp, 0644);
    if (rename(tmp, store_file) < 0)
        unlink(tmp);
}

static void load_locked(void)
{
    memset(slots, 0, sizeof(slots));
    FILE *f = fopen(store_file, "r");
    if (!f)
        return;
    char line[256];
    int idx = 0;
    while (idx < BT_PRESENCE_MAX && fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
            continue;
        char *tab = strchr(line, '\t');
        char *mac_s = line;
        char *lbl_s = "";
        if (tab) {
            *tab = 0;
            lbl_s = tab + 1;
        }
        char norm[18];
        if (!bt_presence_valid_mac(mac_s, norm, sizeof(norm)))
            continue;
        slots[idx].used = 1;
        strcopy(slots[idx].mac, sizeof(slots[idx].mac), norm);
        clean_label(lbl_s, slots[idx].label, sizeof(slots[idx].label));
        if (!slots[idx].label[0])
            snprintf(slots[idx].label, sizeof(slots[idx].label), "Device %d", idx + 1);
        strcopy(slots[idx].method, sizeof(slots[idx].method), "none");
        idx++;
    }
    fclose(f);
}

/* Run an external tool with a hard timeout (no shell), capturing stdout. */
static int run_tool_capture(const char *const argv[], int timeout_ms,
                            char *out, size_t cap, int *exit_code)
{
    if (out && cap)
        out[0] = 0;
    if (exit_code)
        *exit_code = -1;
    if (!argv[0] || access(argv[0], X_OK) != 0)
        return -1;

    int pfd[2];
    if (pipe(pfd) < 0)
        return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], 1);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0);
            dup2(devnull, 2);
            if (devnull > 2)
                close(devnull);
        }
        close(pfd[1]);
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);

    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    size_t pos = 0;
    int st = 0;
    int done = 0;

    while (!done) {
        if (out && cap > 1 && pos < cap - 1) {
            ssize_t r = read(pfd[0], out + pos, cap - 1 - pos);
            if (r > 0) {
                pos += (size_t)r;
                out[pos] = 0;
            }
        } else {
            char sink[128];
            if (read(pfd[0], sink, sizeof(sink)) <= 0) {
            }
        }
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            done = 1;
            break;
        }
        if (now_ms() >= deadline || atomic_load(&worker_quit)) {
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            done = 1;
            close(pfd[0]);
            return -1;
        }
        usleep(40000);
    }
    /* Drain any remaining bytes */
    if (out && cap > 1) {
        while (pos < cap - 1) {
            ssize_t r = read(pfd[0], out + pos, cap - 1 - pos);
            if (r <= 0)
                break;
            pos += (size_t)r;
            out[pos] = 0;
        }
    }
    close(pfd[0]);
    if (exit_code)
        *exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    return 0;
}

static int probe_one_mac(const char *mac, const char *con_buf, char *method_out, size_t mcap)
{
    /* 1. Instant zero-traffic check: already connected via A2DP/ACL */
    if (con_buf && strcasestr(con_buf, mac)) {
        strcopy(method_out, mcap, "connected");
        return 1;
    }

    /* 2. Classic BT HCI Remote Name Request (works even when NOT discoverable) */
    const char *hcitool = access("/usr/bin/hcitool", X_OK) == 0 ? "/usr/bin/hcitool" : "/bin/hcitool";
    char buf[256];
    int rc = -1;
    const char *name_argv[] = { hcitool, "name", mac, NULL };
    if (run_tool_capture(name_argv, 4500, buf, sizeof(buf), &rc) == 0 && rc == 0) {
        for (char *p = buf; *p; p++) {
            if (!isspace((unsigned char)*p)) {
                strcopy(method_out, mcap, "name");
                return 1;
            }
        }
    }

    if (atomic_load(&worker_quit))
        return 0;

    /* 3. Fallback: L2CAP ping (works on devices that suppress remote name) */
    const char *l2ping = access("/usr/bin/l2ping", X_OK) == 0 ? "/usr/bin/l2ping" : "/sbin/l2ping";
    const char *ping_argv[] = { l2ping, "-c", "1", "-t", "2", mac, NULL };
    if (run_tool_capture(ping_argv, 3500, buf, sizeof(buf), &rc) == 0 && rc == 0) {
        strcopy(method_out, mcap, "l2ping");
        return 1;
    }

    strcopy(method_out, mcap, "none");
    return 0;
}

int bt_presence_apply_probe(int slot, int found, const char *method, long now_epoch)
{
    int changed = 0;
    pthread_mutex_lock(&bt_lock);
    if (slot >= 0 && slot < BT_PRESENCE_MAX && slots[slot].used) {
        struct bt_device *d = &slots[slot];
        if (found) {
            if (!d->present)
                changed = 1;
            d->present = 1;
            d->misses = 0;
            d->last_seen_epoch = now_epoch;
            strcopy(d->method, sizeof(d->method), method && *method ? method : "name");
        } else {
            d->misses++;
            if (d->present && d->misses >= bt_away_misses) {
                d->present = 0;
                strcopy(d->method, sizeof(d->method), "none");
                changed = 1;
            }
        }
    }
    pthread_mutex_unlock(&bt_lock);
    if (changed)
        atomic_store(&dirty_flag, 1);
    return changed;
}

static void *presence_thread(void *arg)
{
    (void)arg;
    while (!atomic_load(&worker_quit)) {
        struct bt_device snap[BT_PRESENCE_MAX];
        int enabled = 0, interval = 20, any_used = 0;
        pthread_mutex_lock(&bt_lock);
        enabled = bt_enabled;
        interval = bt_interval_s;
        memcpy(snap, slots, sizeof(snap));
        for (int i = 0; i < BT_PRESENCE_MAX; i++)
            if (snap[i].used)
                any_used = 1;
        pthread_mutex_unlock(&bt_lock);

        if (enabled && any_used) {
            char con_buf[1024] = "";
            int rc = -1;
            const char *hcitool = access("/usr/bin/hcitool", X_OK) == 0 ? "/usr/bin/hcitool" : "/bin/hcitool";
            const char *con_argv[] = { hcitool, "con", NULL };
            run_tool_capture(con_argv, 1500, con_buf, sizeof(con_buf), &rc);

            for (int i = 0; i < BT_PRESENCE_MAX && !atomic_load(&worker_quit); i++) {
                if (!snap[i].used || !snap[i].mac[0])
                    continue;
                char method[16] = "none";
                int hit = probe_one_mac(snap[i].mac, con_buf, method, sizeof(method));
                if (bt_presence_apply_probe(i, hit, method, (long)time(NULL))) {
                    logi("bt_presence: %s (%s) is now %s (%s)",
                         snap[i].label, snap[i].mac, hit ? "HOME" : "AWAY", method);
                }
            }
        }

        if (interval < 10) interval = 10;
        if (interval > 300) interval = 300;
        for (int step = 0; step < interval * 5; step++) {
            if (atomic_load(&worker_quit) || atomic_exchange(&wake_now, 0))
                break;
            usleep(200000);
        }
    }
    return NULL;
}

void bt_presence_init(const char *store_path)
{
    pthread_mutex_lock(&bt_lock);
    if (store_path && *store_path)
        strcopy(store_file, sizeof(store_file), store_path);
    bt_enabled = cfg.bt_presence ? 1 : 0;
    bt_interval_s = cfg.bt_presence_interval_s > 0 ? cfg.bt_presence_interval_s : 20;
    bt_away_misses = cfg.bt_presence_away_misses > 0 ? cfg.bt_presence_away_misses : 3;
    load_locked();
    pthread_mutex_unlock(&bt_lock);
    atomic_store(&dirty_flag, 0);
}

void bt_presence_start(void)
{
    if (worker_started)
        return;
    atomic_store(&worker_quit, 0);
    if (pthread_create(&worker_th, NULL, presence_thread, NULL) == 0)
        worker_started = 1;
}

void bt_presence_stop(void)
{
    if (!worker_started)
        return;
    atomic_store(&worker_quit, 1);
    pthread_join(worker_th, NULL);
    worker_started = 0;
}

int bt_presence_add(const char *mac, const char *label)
{
    char norm[18];
    if (!bt_presence_valid_mac(mac, norm, sizeof(norm)))
        return -1;
    char lbl[48];
    clean_label(label, lbl, sizeof(lbl));

    pthread_mutex_lock(&bt_lock);
    int slot = -1;
    for (int i = 0; i < BT_PRESENCE_MAX; i++) {
        if (slots[i].used && strcmp(slots[i].mac, norm) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < BT_PRESENCE_MAX; i++) {
            if (!slots[i].used) {
                slot = i;
                break;
            }
        }
    }
    if (slot >= 0) {
        int was_used = slots[slot].used;
        slots[slot].used = 1;
        strcopy(slots[slot].mac, sizeof(slots[slot].mac), norm);
        if (lbl[0])
            strcopy(slots[slot].label, sizeof(slots[slot].label), lbl);
        else if (!was_used)
            snprintf(slots[slot].label, sizeof(slots[slot].label), "Device %d", slot + 1);
        if (!was_used) {
            slots[slot].present = 0;
            slots[slot].misses = 0;
            slots[slot].last_seen_epoch = 0;
            strcopy(slots[slot].method, sizeof(slots[slot].method), "none");
        }
        save_locked();
    }
    pthread_mutex_unlock(&bt_lock);
    if (slot >= 0) {
        atomic_store(&dirty_flag, 1);
        atomic_store(&wake_now, 1);
    }
    return slot;
}

int bt_presence_delete(const char *mac)
{
    char norm[18];
    if (!bt_presence_valid_mac(mac, norm, sizeof(norm)))
        return -1;
    int found = -1;
    pthread_mutex_lock(&bt_lock);
    for (int i = 0; i < BT_PRESENCE_MAX; i++) {
        if (slots[i].used && strcmp(slots[i].mac, norm) == 0) {
            memset(&slots[i], 0, sizeof(slots[i]));
            save_locked();
            found = 0;
            break;
        }
    }
    pthread_mutex_unlock(&bt_lock);
    if (found == 0)
        atomic_store(&dirty_flag, 1);
    return found;
}

int bt_presence_list(struct bt_device *out, int max_out)
{
    int n = max_out < BT_PRESENCE_MAX ? max_out : BT_PRESENCE_MAX;
    pthread_mutex_lock(&bt_lock);
    for (int i = 0; i < n; i++)
        out[i] = slots[i];
    pthread_mutex_unlock(&bt_lock);
    return n;
}

int bt_presence_any(void)
{
    int any = 0;
    pthread_mutex_lock(&bt_lock);
    for (int i = 0; i < BT_PRESENCE_MAX; i++)
        if (slots[i].used && slots[i].present)
            any = 1;
    pthread_mutex_unlock(&bt_lock);
    return any;
}

int bt_presence_slot_present(int slot)
{
    if (slot < 0 || slot >= BT_PRESENCE_MAX)
        return 0;
    pthread_mutex_lock(&bt_lock);
    int v = (slots[slot].used && slots[slot].present) ? 1 : 0;
    pthread_mutex_unlock(&bt_lock);
    return v;
}

void bt_presence_slot_name(int slot, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    pthread_mutex_lock(&bt_lock);
    if (slot >= 0 && slot < BT_PRESENCE_MAX && slots[slot].used && slots[slot].label[0])
        snprintf(out, cap, "BT Presence: %s", slots[slot].label);
    else
        snprintf(out, cap, "BT Presence %d", slot + 1);
    pthread_mutex_unlock(&bt_lock);
}

void bt_presence_summary(char *out, size_t cap)
{
    if (!out || !cap)
        return;
    size_t pos = 0;
    int first = 1;
    out[0] = 0;
    pthread_mutex_lock(&bt_lock);
    for (int i = 0; i < BT_PRESENCE_MAX; i++) {
        if (!slots[i].used || !slots[i].present)
            continue;
        const char *lbl = slots[i].label[0] ? slots[i].label : slots[i].mac;
        pos += (size_t)snprintf(out + pos, cap - pos, "%s%s", first ? "" : ", ", lbl);
        first = 0;
        if (pos + 1 >= cap)
            break;
    }
    pthread_mutex_unlock(&bt_lock);
    if (first)
        strcopy(out, cap, "None");
}

void bt_presence_set_enabled(int on)
{
    pthread_mutex_lock(&bt_lock);
    bt_enabled = on ? 1 : 0;
    if (!bt_enabled) {
        for (int i = 0; i < BT_PRESENCE_MAX; i++) {
            slots[i].present = 0;
            slots[i].misses = 0;
            strcopy(slots[i].method, sizeof(slots[i].method), "none");
        }
    }
    pthread_mutex_unlock(&bt_lock);
    atomic_store(&dirty_flag, 1);
    if (on)
        atomic_store(&wake_now, 1);
}

int bt_presence_enabled(void)
{
    pthread_mutex_lock(&bt_lock);
    int v = bt_enabled;
    pthread_mutex_unlock(&bt_lock);
    return v;
}

void bt_presence_set_params(int interval_s, int away_misses)
{
    if (interval_s < 10) interval_s = 10;
    if (interval_s > 300) interval_s = 300;
    if (away_misses < 1) away_misses = 1;
    if (away_misses > 20) away_misses = 20;
    pthread_mutex_lock(&bt_lock);
    bt_interval_s = interval_s;
    bt_away_misses = away_misses;
    pthread_mutex_unlock(&bt_lock);
}

int bt_presence_poll_dirty(void)
{
    return atomic_exchange(&dirty_flag, 0);
}

void bt_presence_scan_now(void)
{
    atomic_store(&wake_now, 1);
}

int bt_presence_discover_json(char *out, size_t cap)
{
    if (!out || cap < 32)
        return -1;
    const char *hcitool = access("/usr/bin/hcitool", X_OK) == 0 ? "/usr/bin/hcitool" : "/bin/hcitool";
    char raw[4096] = "";
    int rc = -1;
    const char *argv[] = { hcitool, "scan", "--flush", NULL };
    run_tool_capture(argv, 14000, raw, sizeof(raw), &rc);

    size_t pos = 0;
    pos += (size_t)snprintf(out + pos, cap - pos, "{\"devices\":[");
    int first = 1;
    char *save = NULL;
    for (char *line = strtok_r(raw, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        while (*line == ' ' || *line == '\t')
            line++;
        char norm[18];
        if (strlen(line) < 17)
            continue;
        char mac_part[18];
        memcpy(mac_part, line, 17);
        mac_part[17] = 0;
        if (!bt_presence_valid_mac(mac_part, norm, sizeof(norm)))
            continue;
        char *nm = line + 17;
        while (*nm == ' ' || *nm == '\t')
            nm++;
        char lbl[48], esc[128];
        clean_label(nm, lbl, sizeof(lbl));
        if (!lbl[0])
            strcopy(lbl, sizeof(lbl), norm);
        web_json_escape(lbl, esc, sizeof(esc));
        if (pos + strlen(esc) + 48 < cap) {
            pos += (size_t)snprintf(out + pos, cap - pos,
                                    "%s{\"mac\":\"%s\",\"name\":\"%s\"}",
                                    first ? "" : ",", norm, esc);
            first = 0;
        }
    }
    snprintf(out + pos, cap - pos, "]}");
    return 0;
}
