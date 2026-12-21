/*
 * echo-satellite: configuration, event loop and the voice state machine.
 *
 *   IDLE -> STARTING -> LISTENING -> THINKING -> SPEAKING -> IDLE
 *
 * STARTING   request sent to Home Assistant, waiting for it to accept
 * LISTENING  microphone audio is streamed
 * THINKING   Home Assistant found the end of speech
 * SPEAKING   response or announcement is playing
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <syslog.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>
#include "sat.h"
#include "ota.h"
#include "alarms.h"
#include "web.h"
#include "portal.h"
#include "ble_proxy.h"
#include "bt_presence.h"
#include "sendspin/net.h"

#define EARCON "/usr/local/share/earcon/doppler/base/"

struct config cfg = {
    .name_file = "/etc/echo-satellite.name",
    .friendly_name = "Echo",
    .iface = "wlan0",
    .port = 6053,
    .mdns_file = "/etc/avahi/services/echo-satellite.service",
    .mic_shm = "/BMicsOut.shm",
    .pulse_sink = "lab126-sink",
    .tts_rate = 48000,
    .locale = "en-US",
    .wake_word = "alexa",
    .state_file = "/etc/echo-satellite.state",
    .model_dir = "/usr/local/data/models/keyword/doppler",
    .asr_restart_cmd = "killall asrd",
    .asr_runtime_switch = 1,
    .mic_gain_db = 20,
    .volume_multiplier = 1.0,
    .even_volume = 1,
    .start_timeout_ms = 5000,
    .listen_timeout_ms = 30000,
    .think_timeout_ms = 60000,
    .conversation_timeout_s = 300,
    .ring_seconds = 300,
    .ring_gap_ms = 600,
    .led_idle = "off",
    .led_wake = "active_start",
    .led_listening = "alexa_user-talking",
    .led_thinking = "alexa_thinking",
    .led_speaking = "dialog-talk",
    .led_error = "error",
    .led_timer = "ready_timer",
    .led_muted = "mics-off_on",
    .led_brightness = 100,
    .led_night_mode = 0,
    .led_ring_on = 0,
    .led_ring_r = 0,
    .led_ring_g = 180,
    .led_ring_b = 255,
    .led_ring_effect = "None",
    .sound_timer = EARCON "system_alerts_melodic_01_short.wav",
    .sound_mute = EARCON "controls_buttons_mic_off.wav",
    .sound_unmute = EARCON "controls_buttons_mic_on.wav",
    .sendspin = 1,
    .sendspin_port = 8928,
    .sendspin_state_dir = "/etc/echo-satellite-sendspin",
    .sendspin_duck_gain_db = 16,
    .sendspin_output_latency_ms = 0,
    .sendspin_unpaired = -1,
    .sendspin_codecs = "flac,opus,pcm",
    .web_port = 8080,
    .wpa_conf = "/etc/wpa_supplicant.conf",
    .led_dir = "/usr/local/etc/ledd",
    .led_monitor = "active_start",
    .alarms_file = "/etc/echo-satellite.alarms",
    .room_stream = 0,
    .ota_manifest_url = "https://github.com/nor24o/echoroot-doppler/releases/latest/download/manifest.json",
    .ota_check_hours = 12,
    .ota_binary_path = "/usr/bin/echo-satellite",
    .ota_trial_file = "/etc/echo-satellite.trial",
    .ota_trial_commit_s = 120,
    .captive_portal = 1,
    .captive_portal_timeout_s = 90,
    .ble_proxy = 1,
    .bt_presence = 1,
    .bt_presence_interval_s = 20,
    .bt_presence_away_misses = 3,
    .bt_presence_file = "/etc/echo-satellite.bt",
};

/* Amazon's wake-word models on the image; see ASRD.md. */
const struct wake_word wake_words[] = {
    { "alexa", "Alexa", "ALEXA" },
    { "computer", "Computer", "COMPUTER" },
    { "echo", "Echo", "ECHO" },
    { "amazon", "Amazon", "AMAZON" },
};
const int n_wake_words = sizeof(wake_words) / sizeof(wake_words[0]);

/* VoiceAssistantEvent */
enum {
    EV_ERROR = 0, EV_RUN_START = 1, EV_RUN_END = 2, EV_STT_START = 3, EV_STT_END = 4,
    EV_INTENT_START = 5, EV_INTENT_END = 6, EV_TTS_START = 7, EV_TTS_END = 8,
    EV_STT_VAD_START = 11, EV_STT_VAD_END = 12, EV_INTENT_PROGRESS = 100,
};

/* ButtonState values broadcast by buttond, observed on the stock daemon. */
enum { BTN_DOWN = 1, BTN_UP = 2, BTN_MUTE_ON = 6, BTN_MUTE_OFF = 7 };

enum state { ST_IDLE, ST_STARTING, ST_LISTENING, ST_THINKING, ST_SPEAKING, ST_ERROR };
static const char *const state_names[] = { "idle", "starting", "listening", "thinking", "speaking", "error" };

enum play_kind { PK_NONE, PK_EARCON, PK_TTS, PK_ANNOUNCE, PK_MEDIA, PK_RING };

static enum state state;
static uint64_t deadline;            /* monotonic ms, 0 = none */

static unsigned play_job;
static enum play_kind play_kind;
static int media_announcing;
static int announce_then_listen;

static int expect_run_start;         /* request sent, its RUN_START not seen yet */
static int discard_events;           /* run aborted locally: ignore what is left of it */
static int tts_end_seen;
static int stream_started;           /* response already playing from the early URL */
static char stream_url[1024];
static char conversation_id[128];
static uint64_t conversation_expires;
static int continue_conversation;

static int mic_muted;                /* microphones off: mute button or Home Assistant's switch */
static int mute_want = -1;           /* state Home Assistant asked buttond for; -1: none pending */
static uint64_t mute_want_until;
static _Atomic int audio_muted = 0, volume = -1; /* speaker, from audioCtrl */
static _Atomic int vol_pending, vol_dirty;
static int vol_enforce_pending, vol_save_seen;
static uint64_t vol_enforce_at, vol_save_at;
static int ringing, ring_pending;
static uint64_t ring_until;
static int asr_ready;
static const struct wake_word *active_ww = &wake_words[0];
static char led_current[48];
static char led_preview[48];
static char alarm_led_override[48];
static uint64_t led_rgb_apply_at;    /* deferred solid RGB write after ledd settles */
static int led_rgb_reapply_left;     /* staggered re-apply count to outlast ledd fade-out */
static int led_solid_active;
static int ledd_paused;
static void publish_web_snapshot(void);
static char config_path_active[160] = "/etc/echo-satellite.conf";
static uint64_t start_mono_ms;
static int room_stream_on;
static int room_listeners;
static int want_reboot;
static uint64_t t_wake, t_request;   /* latency bookkeeping */
static volatile sig_atomic_t quit;
static int btn_pending, btn_count;
static uint64_t btn_deadline;
extern const char *core_name;

/* ---- util ---------------------------------------------------------------- */

int log_level = LOG_INFO_;
static int log_syslog;
#define LOG_RING_LINES 128
#define LOG_RING_WIDTH 192
static pthread_mutex_t log_ring_lock = PTHREAD_MUTEX_INITIALIZER;
static char log_ring[LOG_RING_LINES][LOG_RING_WIDTH];
static int log_ring_head, log_ring_count;

void sat_recent_logs(char *out, size_t cap)
{
    size_t pos = 0;
    if (!out || cap == 0)
        return;
    out[0] = 0;
    pthread_mutex_lock(&log_ring_lock);
    int start = (log_ring_head - log_ring_count + LOG_RING_LINES) % LOG_RING_LINES;
    for (int i = 0; i < log_ring_count; i++) {
        const char *l = log_ring[(start + i) % LOG_RING_LINES];
        size_t len = strlen(l);
        if (pos + len + 2 >= cap)
            break;
        memcpy(out + pos, l, len);
        pos += len;
        out[pos++] = '\n';
    }
    pthread_mutex_unlock(&log_ring_lock);
    out[pos] = 0;
}

void log_init(int use_syslog)
{
    log_syslog = use_syslog;
    if (use_syslog)
        openlog("echo-satellite", LOG_PID, LOG_DAEMON);
}

void logmsg(int level, const char *fmt, ...)
{
    static const int prio[] = { LOG_ERR, LOG_WARNING, LOG_INFO, LOG_DEBUG };
    static const char tag[] = "EWID";
    char line[1400];
    struct timespec ts;
    va_list ap;

    if (level > log_level)
        return;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int hdr_len = snprintf(line, sizeof(line), "%6ld.%03ld %c ", (long)ts.tv_sec, ts.tv_nsec / 1000000, tag[level]);
    int n = hdr_len;
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(line) - 2)
        n = sizeof(line) - 2;
    line[n] = 0;

    pthread_mutex_lock(&log_ring_lock);
    strcopy(log_ring[log_ring_head], LOG_RING_WIDTH, line);
    log_ring_head = (log_ring_head + 1) % LOG_RING_LINES;
    if (log_ring_count < LOG_RING_LINES)
        log_ring_count++;
    pthread_mutex_unlock(&log_ring_lock);

    if (log_syslog) {
        syslog(prio[level], "%s", n >= hdr_len ? line + hdr_len : line);
    } else {
        line[n++] = '\n';
        if (write(2, line, (size_t)n) < 0) {
        }
    }
}

uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

void strcopy(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* ---- configuration ------------------------------------------------------- */

enum { T_STR, T_INT, T_DBL };
#define S(k) { #k, T_STR, cfg.k, sizeof(cfg.k) }
#define I(k) { #k, T_INT, &cfg.k, 0 }
static const struct {
    const char *key;
    int type;
    void *ptr;
    size_t cap;
} options[] = {
    S(name), S(name_file), S(alias), S(friendly_name), S(iface), S(mac), I(port), S(allow), S(mdns_file),
    S(mic_shm), S(pulse_server), S(pulse_sink), I(tts_rate), I(tls_insecure),
    S(locale), S(wake_word), S(state_file), S(model_dir), S(asr_restart_cmd), I(asr_runtime_switch),
    I(mic_gain_db), I(noise_suppression), I(auto_gain), { "volume_multiplier", T_DBL, &cfg.volume_multiplier, 0 },
    I(even_volume),
    I(start_timeout_ms), I(listen_timeout_ms), I(think_timeout_ms), I(conversation_timeout_s),
    I(ring_seconds), I(ring_gap_ms),
    S(led_idle), S(led_wake), S(led_listening), S(led_thinking),
    S(led_speaking), S(led_error), S(led_timer), S(led_muted),
    I(led_brightness), I(led_night_mode), I(led_ring_on),
    I(led_ring_r), I(led_ring_g), I(led_ring_b), S(led_ring_effect),
    S(sound_wake), S(sound_done), S(sound_error), S(sound_timer), S(sound_mute), S(sound_unmute),
    I(sendspin), I(sendspin_port), S(sendspin_state_dir), I(sendspin_duck_gain_db),
    I(sendspin_output_latency_ms), I(sendspin_unpaired), S(sendspin_codecs),
    I(web_port), S(web_token), S(wpa_conf), S(led_dir), S(led_monitor), S(alarms_file), I(room_stream),
    S(ota_manifest_url), I(ota_check_hours), S(ota_binary_path), S(ota_trial_file), I(ota_trial_commit_s),
    I(captive_portal), I(captive_portal_timeout_s), I(ble_proxy),
    I(bt_presence), I(bt_presence_interval_s), I(bt_presence_away_misses), S(bt_presence_file),
};
#undef S
#undef I

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = 0;
    return s;
}

static int config_set(char *line, const char *where)
{
    char *eq = strchr(line, '=');
    if (!eq) {
        loge("%s: expected key = value: %s", where, line);
        return -1;
    }
    *eq = 0;
    char *key = trim(line), *val = trim(eq + 1);
    if (!strcmp(key, "friendly_name"))
        cfg.friendly_name_explicit = 1;
    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        if (strcmp(options[i].key, key))
            continue;
        if (options[i].type == T_STR)
            strcopy(options[i].ptr, options[i].cap, val);
        else if (options[i].type == T_INT)
            *(int *)options[i].ptr = atoi(val);
        else
            *(double *)options[i].ptr = atof(val);
        return 0;
    }
    loge("%s: unknown option \"%s\"", where, key);
    return -1;
}

static int config_load(const char *path, int must_exist)
{
    char line[512];
    FILE *f = fopen(path, "r");
    int rc = 0;

    if (!f) {
        if (must_exist)
            loge("%s: %s", path, strerror(errno));
        return must_exist ? -1 : 0;
    }
    while (fgets(line, sizeof(line), f)) {
        char *s = trim(line);
        if (*s && *s != '#' && config_set(s, path) < 0)
            rc = -1;
    }
    fclose(f);
    return rc;
}

static int read_mac(const char *iface, char *out)
{
    char path[96], buf[32] = "";
    FILE *f;

    snprintf(path, sizeof(path), "/sys/class/net/%s/address", iface);
    if (!(f = fopen(path, "r")))
        return -1;
    if (!fgets(buf, sizeof(buf), f))
        buf[0] = 0;
    fclose(f);
    char *s = trim(buf);
    if (strlen(s) != 17 || !strcmp(s, "00:00:00:00:00:00"))
        return -1;
    for (int i = 0; i < 17; i++)
        out[i] = (char)toupper((unsigned char)s[i]);
    out[17] = 0;
    return 0;
}

static void config_finish(void)
{
    /* cfg.name empty: auto_name_resolve() picks a network-unique name. */
    /* Home Assistant identifies the device by this address. */
    if (!cfg.mac[0] && read_mac(cfg.iface, cfg.mac) < 0) {
        logw("no MAC address on %s; set \"mac\" in the configuration", cfg.iface);
        strcopy(cfg.mac, sizeof(cfg.mac), "02:EC:40:00:00:01");
    }
    if (cfg.tts_rate < 8000 || cfg.tts_rate > 48000)
        cfg.tts_rate = 48000;
    if (cfg.sendspin_port < 1 || cfg.sendspin_port > 65535)
        cfg.sendspin_port = 8928;
    if (!cfg.sendspin_state_dir[0])
        strcopy(cfg.sendspin_state_dir, sizeof(cfg.sendspin_state_dir), "/etc/echo-satellite-sendspin");
    if (cfg.sendspin_duck_gain_db < 0)
        cfg.sendspin_duck_gain_db = 0;
    if (cfg.sendspin_duck_gain_db > 60)
        cfg.sendspin_duck_gain_db = 60;
    if (cfg.sendspin_output_latency_ms < 0)
        cfg.sendspin_output_latency_ms = 0;
    if (cfg.sendspin_output_latency_ms > 1000)
        cfg.sendspin_output_latency_ms = 1000;
    if (cfg.sendspin_unpaired < 0)
        cfg.sendspin_unpaired = -1;
    else if (cfg.sendspin_unpaired > 0)
        cfg.sendspin_unpaired = 1;
    if (!cfg.sendspin_codecs[0])
        strcopy(cfg.sendspin_codecs, sizeof(cfg.sendspin_codecs), "flac,opus,pcm");
    if (cfg.web_port < 0 || cfg.web_port > 65535)
        cfg.web_port = 8080;
    if (cfg.ota_check_hours < 0)
        cfg.ota_check_hours = 0;
    if (cfg.ota_trial_commit_s < 10)
        cfg.ota_trial_commit_s = 120;
    if (cfg.led_brightness < 0)
        cfg.led_brightness = 0;
    if (cfg.led_brightness > 100)
        cfg.led_brightness = 100;
    if (cfg.led_ring_r < 0) cfg.led_ring_r = 0;
    if (cfg.led_ring_r > 255) cfg.led_ring_r = 255;
    if (cfg.led_ring_g < 0) cfg.led_ring_g = 0;
    if (cfg.led_ring_g > 255) cfg.led_ring_g = 255;
    if (cfg.led_ring_b < 0) cfg.led_ring_b = 0;
    if (cfg.led_ring_b > 255) cfg.led_ring_b = 255;
    if (!cfg.led_ring_effect[0])
        strcopy(cfg.led_ring_effect, sizeof(cfg.led_ring_effect), "None");
    room_stream_on = cfg.room_stream != 0;
}

static void config_persist_key(const char *key, const char *val)
{
    if (!config_path_active[0] || !key || !*key)
        return;
    char tmp[192];
    snprintf(tmp, sizeof(tmp), "%s.tmp", config_path_active);
    FILE *in = fopen(config_path_active, "r");
    FILE *out = fopen(tmp, "w");
    if (!out) {
        if (in) fclose(in);
        logw("config: cannot write %s: %s", tmp, strerror(errno));
        return;
    }
    size_t klen = strlen(key);
    int replaced = 0;
    if (in) {
        char line[512];
        while (fgets(line, sizeof(line), in)) {
            char copy[512];
            strcopy(copy, sizeof(copy), line);
            char *s = trim(copy);
            char *eq = strchr(s, '=');
            if (*s && *s != '#' && eq) {
                *eq = 0;
                char *k = trim(s);
                if (strlen(k) == klen && strcmp(k, key) == 0) {
                    if (!replaced) {
                        fprintf(out, "%s = %s\n", key, val);
                        replaced = 1;
                    }
                    continue;
                }
            }
            fputs(line, out);
        }
        fclose(in);
    }
    if (!replaced)
        fprintf(out, "%s = %s\n", key, val);
    fflush(out);
    fsync(fileno(out));
    fclose(out);
    chmod(tmp, 0644);
    if (rename(tmp, config_path_active) < 0) {
        logw("config: rename failed: %s", strerror(errno));
        unlink(tmp);
    }
}

/* ---- automatically chosen name ------------------------------------------ */

static void mac_compact(const char *mac, char *out, size_t cap)
{
    size_t n = 0;
    for (const char *p = mac; *p && n + 1 < cap; p++)
        if (isxdigit((unsigned char)*p))
            out[n++] = (char)tolower((unsigned char)*p);
    out[n] = 0;
}

static int read_name_file(char *out, size_t cap)
{
    char line[64];
    FILE *f = cfg.name_file[0] ? fopen(cfg.name_file, "r") : NULL;
    if (!f)
        return 0;
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    char *p = trim(line);
    if (!*p || strlen(p) >= cap)
        return 0;
    strcopy(out, cap, p);
    return 1;
}

static void write_name_file(void)
{
    if (!cfg.name_file[0])
        return;
    FILE *f = fopen(cfg.name_file, "w");
    if (!f) {
        logw("name: %s: %s", cfg.name_file, strerror(errno));
        return;
    }
    fprintf(f, "%s\n", cfg.name);
    fchmod(fileno(f), 0644);
    fclose(f);
}

/* Unique-instance Avahi service advertising cfg.name for peer discovery.
 * Instance name includes the MAC so Avahi never renames it on collision. */
static void write_name_claim(void)
{
    char mac[16], dir[160], path[256], want[1024], have[1024] = "";
    size_t n;

    if (!cfg.mdns_file[0] || !cfg.name[0])
        return;
    mac_compact(cfg.mac, mac, sizeof(mac));
    if (!mac[0])
        return;
    const char *slash = strrchr(cfg.mdns_file, '/');
    if (slash) {
        size_t d = (size_t)(slash - cfg.mdns_file);
        if (!d)
            d = 1;
        if (d >= sizeof(dir))
            d = sizeof(dir) - 1;
        memcpy(dir, cfg.mdns_file, d);
        dir[d] = 0;
    } else {
        strcopy(dir, sizeof(dir), ".");
    }
    snprintf(path, sizeof(path), "%s/echoroot-%s.service", dir, mac);
    snprintf(want, sizeof(want),
             "<?xml version=\"1.0\" standalone='no'?>\n"
             "<!DOCTYPE service-group SYSTEM \"avahi-service.dtd\">\n"
             "<!-- written by echo-satellite -->\n"
             "<service-group>\n"
             "  <name>echoroot-%s</name>\n"
             "  <service>\n"
             "    <type>_echoroot._tcp</type>\n"
             "    <port>%d</port>\n"
             "    <txt-record>name=%s</txt-record>\n"
             "    <txt-record>mac=%s</txt-record>\n"
             "  </service>\n"
             "</service-group>\n", mac, cfg.port, cfg.name, mac);
    FILE *f = fopen(path, "r");
    if (f) {
        n = fread(have, 1, sizeof(have) - 1, f);
        have[n] = 0;
        fclose(f);
    }
    if (!strcmp(want, have)) {
        chmod(path, 0644);
        return;
    }
    if (!(f = fopen(path, "w"))) {
        logw("name: %s: %s", path, strerror(errno));
        return;
    }
    fputs(want, f);
    fchmod(fileno(f), 0644);
    fclose(f);
}

static void friendly_name_from_name(void)
{
    if (cfg.friendly_name_explicit)
        return;
    if (cfg.alias[0]) {
        strcopy(cfg.friendly_name, sizeof(cfg.friendly_name), cfg.alias);
        return;
    }
    if (!cfg.name[0])
        return;
    strcopy(cfg.friendly_name, sizeof(cfg.friendly_name), cfg.name);
    cfg.friendly_name[0] = (char)toupper((unsigned char)cfg.friendly_name[0]);
}

static void effective_hostname(char *out, size_t cap)
{
    if (cfg.alias[0] && web_sanitize_hostname(cfg.alias, out, cap))
        return;
    if (cfg.name[0] && web_sanitize_hostname(cfg.name, out, cap))
        return;
    strcopy(out, cap, "echo");
}

static void write_file_if_changed(const char *path, const char *content)
{
    char have[512] = "";
    FILE *f = fopen(path, "r");
    if (f) {
        size_t n = fread(have, 1, sizeof(have) - 1, f);
        have[n] = 0;
        fclose(f);
        if (!strcmp(have, content))
            return;
    }
    char tmp[192];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "w");
    if (!f)
        return;
    fputs(content, f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    chmod(tmp, 0644);
    if (rename(tmp, path) < 0)
        unlink(tmp);
}

static void sync_system_hostname(void)
{
    char host[32];
    effective_hostname(host, sizeof(host));
    if (!host[0])
        return;

    if (sethostname(host, strlen(host)) < 0)
        logd("hostname: sethostname(%s): %s", host, strerror(errno));

    if (access("/etc/hostname", W_OK) == 0) {
        char hbuf[40];
        snprintf(hbuf, sizeof(hbuf), "%s\n", host);
        write_file_if_changed("/etc/hostname", hbuf);
    }
    if (access("/etc/hosts", W_OK) == 0) {
        char hosts_buf[256];
        snprintf(hosts_buf, sizeof(hosts_buf),
                 "127.0.0.1\tlocalhost\n127.0.1.1\t%s\n", host);
        write_file_if_changed("/etc/hosts", hosts_buf);
    }

    if (access("/usr/bin/avahi-set-host-name", X_OK) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) {
                dup2(dn, 0);
                dup2(dn, 1);
                dup2(dn, 2);
                if (dn > 2)
                    close(dn);
            }
            execl("/usr/bin/avahi-set-host-name", "avahi-set-host-name", host, (char *)NULL);
            _exit(127);
        }
        if (pid > 0)
            waitpid(pid, NULL, 0);
    }
    logi("hostname: system & mDNS host set to %s.local (id=%s)", host, cfg.name);
}

static int self_mac(char *out, size_t cap)
{
    mac_compact(cfg.mac, out, cap);
    return out[0] != 0;
}

static int name_used_by_other(const char *name, const struct mdns_peer *peers, int n,
                              const char *me, char *other_mac, size_t other_cap)
{
    for (int i = 0; i < n; i++) {
        if (strcasecmp(peers[i].mac, me) && !strcasecmp(peers[i].name, name)) {
            if (other_mac && other_cap)
                strcopy(other_mac, other_cap, peers[i].mac);
            return 1;
        }
    }
    return 0;
}

static void fallback_name(char *out, size_t cap)
{
    char mac[16];
    mac_compact(cfg.mac, mac, sizeof(mac));
    size_t n = strlen(mac);
    const char *tail = n >= 4 ? mac + n - 4 : mac;
    snprintf(out, cap, "echo-%s", tail);
}

static uint64_t random_u64(void)
{
    uint64_t v = 0;
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(&v, 1, sizeof(v), f) != sizeof(v))
            v = 0;
        fclose(f);
    }
    if (!v) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        v = (uint64_t)ts.tv_nsec * 6364136223846793005ULL ^ (uint64_t)getpid() ^ (uint64_t)time(NULL);
    }
    return v;
}

static void pick_free_name(const struct mdns_peer *peers, int n, const char *preferred,
                           char *out, size_t cap)
{
    char me[16], base[32];
    self_mac(me, sizeof(me));
    if (preferred && *preferred && !name_used_by_other(preferred, peers, n, me, NULL, 0)) {
        strcopy(out, cap, preferred);
        return;
    }
    /* Prefer deterministic unique MAC-derived name (e.g. echo-39d2) so multiple
     * Echos never collide or shuffle names depending on boot order. */
    fallback_name(base, sizeof(base));
    if (!name_used_by_other(base, peers, n, me, NULL, 0)) {
        strcopy(out, cap, base);
        return;
    }
    char cand[32];
    for (int i = 2; i < 1000; i++) {
        snprintf(cand, sizeof(cand), "%.24s-%d", base, i);
        if (!name_used_by_other(cand, peers, n, me, NULL, 0)) {
            strcopy(out, cap, cand);
            return;
        }
    }
    strcopy(out, cap, base);
}

/* Explicit name wins; else persisted name; else lowest free echo/echo2/...
 * advertised on _echoroot._tcp.  If the network/mDNS is unavailable, fall
 * back to a deterministic echo-<last 4 of MAC>.  New allocations (and name
 * conflicts) announce a claim, then re-probe; if two chose the same name in
 * parallel, the higher MAC yields to the next free name (lower MAC wins). */
static void auto_name_resolve(void)
{
    char saved[32] = "", cand[32] = "", me[16] = "", other[16] = "", chosen[32];

    if (cfg.name[0]) {
        friendly_name_from_name();
        write_name_claim();
        return;
    }
    int have_saved = read_name_file(saved, sizeof(saved));
    self_mac(me, sizeof(me));

    if (!cfg.mdns_file[0]) {
        if (have_saved)
            strcopy(cfg.name, sizeof(cfg.name), saved);
        else {
            fallback_name(cfg.name, sizeof(cfg.name));
            write_name_file();
        }
        friendly_name_from_name();
        logi("name: %s (%s)", cfg.name, have_saved ? "saved" : "mDNS off, MAC fallback");
        return;
    }

    int online = 0;
    for (int i = 0; i < 5 && !online; i++) {
        if ((online = net_online()))
            break;
        usleep(200000);
    }
    if (!online) {
        if (have_saved)
            strcopy(cfg.name, sizeof(cfg.name), saved);
        else {
            fallback_name(cfg.name, sizeof(cfg.name));
            write_name_file();
        }
        friendly_name_from_name();
        write_name_claim();
        logi("name: %s (%s)", cfg.name, have_saved ? "saved" : "offline, MAC fallback");
        return;
    }

    /* Short random delay before the probe so devices booting together do not
     * all read the same empty table before anyone has claimed a name. */
    if (!have_saved)
        usleep((useconds_t)(random_u64() % 800) * 1000);

    struct mdns_peer peers[64];
    int np = mdns_browse_echoroot(peers, sizeof(peers) / sizeof(peers[0]));

    if (have_saved) {
        if (!name_used_by_other(saved, peers, np, me, other, sizeof(other))) {
            strcopy(cfg.name, sizeof(cfg.name), saved);
            friendly_name_from_name();
            write_name_claim();
            logi("name: %s (saved)", cfg.name);
            return;
        }
        if (strcmp(me, other) < 0) {
            strcopy(cfg.name, sizeof(cfg.name), saved);
            friendly_name_from_name();
            write_name_claim();
            logi("name: %s (saved, kept over higher MAC %s)", cfg.name, other);
            return;
        }
        logw("name: saved %s is used by %s, choosing another", saved, other);
    }

    pick_free_name(peers, np, NULL, cand, sizeof(cand));
    for (int attempt = 0; attempt < 5; attempt++) {
        strcopy(cfg.name, sizeof(cfg.name), cand);
        write_name_claim();
        /* Let avahi-daemon publish the claim, then look for a peer that made
         * the same choice during the race. */
        usleep((useconds_t)(700 + random_u64() % 300) * 1000);
        struct mdns_peer again[64];
        int na = mdns_browse_echoroot(again, sizeof(again) / sizeof(again[0]));
        if (!name_used_by_other(cfg.name, again, na, me, other, sizeof(other)))
            break;
        if (strcmp(me, other) < 0) {
            logi("name: %s kept (lower MAC than %s)", cfg.name, other);
            break;
        }
        logi("name: conflict on %s with %s, yielding", cfg.name, other);
        pick_free_name(again, na, NULL, cand, sizeof(cand));
    }
    strcopy(chosen, sizeof(chosen), cfg.name);
    write_name_file();
    friendly_name_from_name();
    write_name_claim();
    logi("name: %s (auto)", chosen);
}

/*
 * Announce the device the way ESPHome does, so Home Assistant discovers it.
 * avahi-daemon picks the file up by itself.
 */
static void mdns_publish(void)
{
    char want[2560], have[2560] = "", name[400] = "", mac[13] = "", sspin[600] = "", webxml[256] = "";
    size_t n = 0;
    FILE *f;

    write_name_claim();
    if (!cfg.mdns_file[0])
        return;
    for (const char *p = cfg.friendly_name; *p && n < sizeof(name) - 6; p++) {
        const char *esc = *p == '&' ? "&amp;" : *p == '<' ? "&lt;" : *p == '>' ? "&gt;" : NULL;
        if (esc)
            n += (size_t)sprintf(name + n, "%s", esc);
        else
            name[n++] = *p;
    }
    name[n] = 0;
    n = 0;
    for (const char *p = cfg.mac; *p && n < 12; p++)
        if (*p != ':')
            mac[n++] = (char)tolower((unsigned char)*p);
    if (cfg.sendspin)
        sendspin_mdns(cfg.sendspin_port, sspin, sizeof(sspin));
    if (cfg.web_port > 0)
        snprintf(webxml, sizeof(webxml),
                 "  <service>\n"
                 "    <type>_http._tcp</type>\n"
                 "    <port>%d</port>\n"
                 "    <txt-record>path=/</txt-record>\n"
                 "  </service>\n", cfg.web_port);
    snprintf(want, sizeof(want),
             "<?xml version=\"1.0\" standalone='no'?>\n"
             "<!DOCTYPE service-group SYSTEM \"avahi-service.dtd\">\n"
             "<!-- written by echo-satellite -->\n"
             "<service-group>\n"
             "  <name>%s</name>\n"
             "  <service>\n"
             "    <type>_esphomelib._tcp</type>\n"
             "    <port>%d</port>\n"
             "    <txt-record>mac=%s</txt-record>\n"
             "    <txt-record>version=" ESPHOME_VERSION "</txt-record>\n"
             "    <txt-record>friendly_name=%s</txt-record>\n"
             "    <txt-record>network=wifi</txt-record>\n"
             "  </service>\n"
             "%s%s"
             "</service-group>\n",
             cfg.name, cfg.port, mac, name, webxml, sspin);
    if ((f = fopen(cfg.mdns_file, "r"))) {
        n = fread(have, 1, sizeof(have) - 1, f);
        have[n] = 0;
        fclose(f);
    }
    if (!strcmp(want, have)) {
        chmod(cfg.mdns_file, 0644);
        return;
    }
    if (!(f = fopen(cfg.mdns_file, "w"))) {
        logw("%s: %s", cfg.mdns_file, strerror(errno));
        return;
    }
    fputs(want, f);
    fclose(f);
    chmod(cfg.mdns_file, 0644);   /* avahi-daemon runs unprivileged */
    logi("mDNS service written to %s", cfg.mdns_file);
}

static const struct wake_word *find_wake_word(const char *id)
{
    for (int i = 0; i < n_wake_words; i++)
        if (!strcasecmp(wake_words[i].id, id))
            return &wake_words[i];
    return NULL;
}

static void state_load(void)
{
    char line[64];
    const struct wake_word *w = find_wake_word(cfg.wake_word);
    FILE *f = fopen(cfg.state_file, "r");

    if (!w)
        logw("unknown wake word \"%s\", using \"%s\"", cfg.wake_word, active_ww->id);
    else
        active_ww = w;
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        char *p = trim(line);
        if (!strncmp(p, "wake_word=", 10) && (w = find_wake_word(p + 10)))
            active_ww = w;
        else if (cfg.even_volume && !strncmp(p, "volume=", 7)) {
            int v = atoi(p + 7);
            if (v >= 0 && v <= 100)
                atomic_store(&volume, v);
        }
    }
    fclose(f);
}

static void state_save(void)
{
    FILE *f = fopen(cfg.state_file, "w");
    if (!f) {
        logw("%s: %s", cfg.state_file, strerror(errno));
        return;
    }
    fprintf(f, "wake_word=%s\n", active_ww->id);
    int v = atomic_load(&volume);
    if (cfg.even_volume && v >= 0 && v <= 100)
        fprintf(f, "volume=%d\n", v);
    fclose(f);
}

/* ---- LED ring (ledd animations + direct LP5523 hardware RGB & brightness) - */

static void write_sysfs_str(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0)
        return;
    size_t len = strlen(val);
    if (write(fd, val, len) < 0) {
    }
    close(fd);
}

static void lp5523_apply_brightness(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int cur = pct == 0 ? 0 : (pct * 150 + 50) / 100;
    if (pct > 0 && cur < 1)
        cur = 1;
    char val[16];
    snprintf(val, sizeof(val), "%d\n", cur);
    for (int chip = 0; chip < 4; chip++) {
        for (int ch = 0; ch < 9; ch++) {
            char path[96];
            snprintf(path, sizeof(path), "/sys/class/leds/lp5523:%d:channel%d/led_current", chip, ch);
            write_sysfs_str(path, val);
        }
    }
}

/* LP5523 wiring on Echo 1st Gen: ch0..5 = G,B,G,B,G,B and ch6..8 = R,R,R. */
static void lp5523_apply_rgb(int r, int g, int b)
{
    char val[64];
    snprintf(val, sizeof(val), "%d %d %d %d %d %d %d %d %d\n", g, b, g, b, g, b, r, r, r);
    for (int addr = 2; addr <= 5; addr++) {
        char path[64];
        snprintf(path, sizeof(path), "/sys/bus/i2c/devices/2-003%d/all_leds", addr);
        write_sysfs_str(path, val);
    }
}

static pid_t find_ledd_pid(void)
{
    DIR *d = opendir("/proc");
    if (!d)
        return -1;
    struct dirent *de;
    pid_t found = -1;
    while ((de = readdir(d))) {
        if (!isdigit((unsigned char)de->d_name[0]))
            continue;
        char path[64], comm[32] = "";
        snprintf(path, sizeof(path), "/proc/%.16s/comm", de->d_name);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        if (fgets(comm, sizeof(comm), f)) {
            char *nl = strchr(comm, '\n');
            if (nl) *nl = 0;
            if (!strcmp(comm, "ledd"))
                found = (pid_t)atoi(de->d_name);
        }
        fclose(f);
        if (found > 1)
            break;
    }
    closedir(d);
    return found;
}

static void ledd_set_paused(int pause)
{
    int want = pause ? 1 : 0;
    if (want == ledd_paused)
        return;
    pid_t pid = find_ledd_pid();
    if (pid > 1) {
        if (kill(pid, want ? SIGSTOP : SIGCONT) == 0) {
            ledd_paused = want;
            if (want)
                usleep(10000); /* allow any in-flight I2C write to settle */
        }
    } else if (!want) {
        ledd_paused = 0;
    }
}

static void lp5523_stop_engines(void)
{
    for (int addr = 2; addr <= 5; addr++) {
        for (int eng = 1; eng <= 3; eng++) {
            char path[72];
            snprintf(path, sizeof(path), "/sys/bus/i2c/devices/2-003%d/engine%d_mode", addr, eng);
            write_sysfs_str(path, "disabled\n");
        }
    }
}

static void led_update(void)
{
    const char *p = NULL;
    int want_solid = 0;

    if (ringing) {
        p = alarm_led_override[0] ? alarm_led_override : cfg.led_timer;
    } else if (portal_active()) {
        p = "setup";
    } else if (cfg.led_night_mode) {
        p = "off";
    } else if (state != ST_IDLE) {
        switch (state) {
        case ST_STARTING:  p = cfg.led_wake; break;
        case ST_LISTENING: p = cfg.led_listening; break;
        case ST_THINKING:  p = cfg.led_thinking; break;
        case ST_SPEAKING:  p = cfg.led_speaking; break;
        case ST_ERROR:     p = cfg.led_error; break;
        default:           p = cfg.led_idle; break;
        }
    } else if (led_preview[0]) {
        p = led_preview;
    } else if (mic_muted && cfg.led_muted[0]) {
        p = cfg.led_muted;
    } else if (room_listeners > 0 && cfg.led_monitor[0] && strcmp(cfg.led_monitor, "off") != 0) {
        p = cfg.led_monitor;
    } else if (cfg.led_ring_on) {
        if (cfg.led_ring_effect[0] && strcmp(cfg.led_ring_effect, "None") != 0) {
            p = cfg.led_ring_effect;
        } else {
            want_solid = 1;
        }
    } else {
        p = cfg.led_idle;
    }

    if (want_solid) {
        char tag[48];
        snprintf(tag, sizeof(tag), "rgb:#%02x%02x%02x", cfg.led_ring_r, cfg.led_ring_g, cfg.led_ring_b);
        if (!led_solid_active) {
            ledd_set_paused(1);
            led_solid_active = 1;
        }
        lp5523_stop_engines();
        lp5523_apply_rgb(cfg.led_ring_r, cfg.led_ring_g, cfg.led_ring_b);
        led_rgb_reapply_left = 0;
        led_rgb_apply_at = 0;
        strcopy(led_current, sizeof(led_current), tag);
        return;
    }

    int was_solid = led_solid_active;
    led_solid_active = 0;
    led_rgb_apply_at = 0;
    led_rgb_reapply_left = 0;
    if (ledd_paused)
        ledd_set_paused(0);
    if (!p || !*p)
        return;
    if (!was_solid && !strcmp(p, led_current))
        return;
    if (was_solid && !strcmp(p, "off"))
        lp5523_apply_rgb(0, 0, 0);
    strcopy(led_current, sizeof(led_current), p);
    bus_set_str(SVC_LEDD, "Pattern", p);
}

/* ---- playback bookkeeping ------------------------------------------------ */

static void play_start(enum play_kind kind, const char *const *items, int n, int loop)
{
    play_job = player_play(items, n, loop, cfg.ring_gap_ms);
    play_kind = kind;
}

/* The current job is over (finished, failed or stopped by us): tell whoever waits for it. */
static void playback_ended(int ok)
{
    enum play_kind kind = play_kind;

    play_kind = PK_NONE;
    play_job = 0;
    switch (kind) {
    case PK_TTS:
    case PK_ANNOUNCE:
        api_va_announce_finished(ok);   /* Home Assistant waits for this after TTS too */
        break;
    case PK_MEDIA:
        api_media_state();
        break;
    default:
        break;
    }
}

static void set_ringing(int on)
{
    if (on == ringing)
        return;
    ringing = on;
    api_ring_state();
}

static void stop_playback(void)
{
    if (play_kind == PK_NONE)
        return;
    if (play_kind == PK_RING)
        set_ringing(0);
    player_stop();
    playback_ended(1);
}

/* Short local sound. Never interrupts speech, media or a ringing timer. */
static void play_earcon(const char *path)
{
    if (!path[0] || (play_kind != PK_NONE && play_kind != PK_EARCON))
        return;
    play_start(PK_EARCON, &path, 1, 0);
}

static void ring_start(void)
{
    const char *item = cfg.sound_timer;

    ring_pending = 0;
    stop_playback();
    set_ringing(1);
    ring_until = now_ms() + (uint64_t)cfg.ring_seconds * 1000;
    if (item[0])
        play_start(PK_RING, &item, 1, 1);
    logi("timer: ringing");
    led_update();
}

static void ring_stop(void)
{
    if (!ringing)
        return;
    alarm_led_override[0] = 0;
    if (play_kind == PK_RING)
        stop_playback();
    set_ringing(0);
    logi("timer: silenced");
    led_update();
}

void sat_local_alarm_fired(const struct local_alarm *alarm)
{
    const char *item = (alarm && alarm->sound[0]) ? alarm->sound : cfg.sound_timer;
    if (alarm && alarm->led[0])
        strcopy(alarm_led_override, sizeof(alarm_led_override), alarm->led);
    else
        alarm_led_override[0] = 0;

    logi("alarm: local alarm #%d (%02d:%02d \"%s\") firing",
         alarm ? alarm->id : 0, alarm ? alarm->hour : 0, alarm ? alarm->minute : 0,
         alarm ? alarm->label : "test");
    ring_pending = 0;
    sendspin_pause();
    stop_playback();
    set_ringing(1);
    ring_until = now_ms() + (uint64_t)cfg.ring_seconds * 1000;
    if (item[0])
        play_start(PK_RING, &item, 1, 1);
    led_update();
}

/* ---- voice state machine ------------------------------------------------- */

static void set_state(enum state s)
{
    if (s != state)
        logi("state: %s -> %s", state_names[state], state_names[s]);
    state = s;
    switch (s) {
    case ST_STARTING:  deadline = now_ms() + (uint64_t)cfg.start_timeout_ms; break;
    case ST_LISTENING: deadline = now_ms() + (uint64_t)cfg.listen_timeout_ms; break;
    case ST_THINKING:  deadline = now_ms() + (uint64_t)cfg.think_timeout_ms; break;
    case ST_ERROR:     deadline = now_ms() + 1500; break;
    default:           deadline = 0; break;
    }
    if (s == ST_IDLE && ring_pending)
        ring_start();
    led_update();
}

/* Tell Home Assistant to drop the run in progress. Nothing more will be
 * played for it, whatever events are still on their way. */
static void abort_run(void)
{
    api_va_request(0, "", "");
    discard_events = 1;
    expect_run_start = 0;
    continue_conversation = 0;
}

static void fail(const char *why)
{
    logw("request failed: %s", why);
    set_state(ST_ERROR);
    play_earcon(cfg.sound_error);
}

static int response_unfinished(void)
{
    /* A streamed response is playing while Home Assistant still generates it. */
    return state == ST_SPEAKING && play_kind == PK_TTS && !tts_end_seen;
}

static void start_pipeline(int woken, uint64_t seq)
{
    if (!api_voice_client()) {
        fail("Home Assistant is not connected");
        return;
    }
    if (mic_open() < 0) {
        fail("microphone buffer not available");
        return;
    }
    if (woken)
        mic_seek(seq);
    else
        mic_seek_now();
    if (conversation_id[0] && now_ms() > conversation_expires)
        conversation_id[0] = 0;

    expect_run_start = 1;
    discard_events = 0;
    tts_end_seen = 0;
    stream_started = 0;
    stream_url[0] = 0;
    continue_conversation = 0;
    t_request = now_ms();
    if (!woken)
        t_wake = t_request;
    api_va_request(1, conversation_id, woken ? active_ww->phrase : "");
    set_state(ST_STARTING);
    play_earcon(cfg.sound_wake);
}

static void speak(const char *url)
{
    if (state != ST_STARTING && state != ST_LISTENING && state != ST_THINKING)
        return;
    stop_playback();
    logi("timing: response URL %llu ms after the trigger", (unsigned long long)(now_ms() - t_wake));
    play_start(PK_TTS, &url, 1, 0);
    set_state(ST_SPEAKING);
}

/* Stop a response or announcement the user does not want to hear out. */
static void cancel_response(void)
{
    if (response_unfinished())
        abort_run();
    continue_conversation = 0;
    announce_then_listen = 0;
    stop_playback();
    set_state(ST_IDLE);
}

static void player_event(unsigned job, int what, int status)
{
    if (job != play_job || play_kind == PK_NONE)
        return;   /* a job we already replaced or stopped */
    if (what == PLAYER_STARTED) {
        if (play_kind == PK_TTS)
            logi("timing: first response audio %llu ms after the trigger",
                 (unsigned long long)(now_ms() - t_wake));
        return;
    }

    enum play_kind kind = play_kind;
    int ok = status != PLAY_FAILED;
    playback_ended(ok);
    switch (kind) {
    case PK_TTS:
        if (ok && continue_conversation && !mic_muted)
            start_pipeline(0, 0);
        else
            set_state(ok ? ST_IDLE : ST_ERROR);
        break;
    case PK_ANNOUNCE:
        if (ok && announce_then_listen && !mic_muted)
            start_pipeline(0, 0);
        else
            set_state(ok ? ST_IDLE : ST_ERROR);
        announce_then_listen = 0;
        break;
    default:
        break;   /* media, earcon, ring: nothing waits for them */
    }
}

static void pump_microphone(void)
{
    int16_t buf[1024];

    /* Several chunks per pass: after a wake word the ring already holds the
     * start of the command, and Home Assistant should get it at once. */
    for (int i = 0; i < 32 && state == ST_LISTENING && api_va_ready(); i++) {
        int n = mic_read(buf, 1024);
        if (n <= 0)
            break;
        api_va_audio(buf, n);
    }
}

static void on_deadline(void)
{
    switch (state) {
    case ST_STARTING:
        abort_run();
        fail("Home Assistant did not accept the request");
        break;
    case ST_LISTENING:
        abort_run();
        fail("no end of speech detected");
        break;
    case ST_THINKING:
        abort_run();
        fail("no response from Home Assistant");
        break;
    case ST_ERROR:
        set_state(ST_IDLE);
        break;
    default:
        deadline = 0;
        break;
    }
}

/* ---- callbacks from api.c ------------------------------------------------ */

void sat_voice_client_changed(int subscribed)
{
    logi("Home Assistant voice client %s", subscribed ? "subscribed" : "gone");
    if (subscribed)
        return;
    expect_run_start = 0;
    discard_events = 1;
    continue_conversation = 0;
    announce_then_listen = 0;
    if (play_kind == PK_TTS || play_kind == PK_ANNOUNCE)
        stop_playback();
    if (state != ST_IDLE)
        set_state(ST_IDLE);
}

void sat_va_response(int error)
{
    if (state != ST_STARTING)
        return;
    if (error) {
        expect_run_start = 0;
        fail("Home Assistant refused the request");
        return;
    }
    logi("timing: request accepted after %llu ms", (unsigned long long)(now_ms() - t_request));
    set_state(ST_LISTENING);
    pump_microphone();
}

static const char *kv_get(const struct va_kv *kv, int n, const char *name)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(kv[i].name, name))
            return kv[i].value;
    return "";
}

void sat_va_event(int type, const struct va_kv *kv, int n)
{
    const char *s;

    if (discard_events) {
        logd("event %d ignored: run was aborted", type);
        return;
    }
    if (expect_run_start) {
        /* Anything else still belongs to the run before this one. */
        if (type != EV_RUN_START && type != EV_ERROR) {
            logd("event %d ignored: waiting for run start", type);
            return;
        }
        expect_run_start = 0;
    }

    switch (type) {
    case EV_RUN_START:
        /* With streaming TTS the response URL is known before there is any text. */
        strcopy(stream_url, sizeof(stream_url), kv_get(kv, n, "url"));
        break;
    case EV_STT_VAD_END:
    case EV_STT_END:
        if (type == EV_STT_END)
            logi("heard: \"%s\"", kv_get(kv, n, "text"));
        if (state == ST_LISTENING || state == ST_STARTING) {
            logi("timing: end of speech %llu ms after the trigger", (unsigned long long)(now_ms() - t_wake));
            set_state(ST_THINKING);
            play_earcon(cfg.sound_done);
        }
        break;
    case EV_INTENT_PROGRESS:
        if (!strcmp(kv_get(kv, n, "tts_start_streaming"), "1") && stream_url[0] && !stream_started) {
            stream_started = 1;
            speak(stream_url);
        }
        break;
    case EV_INTENT_END:
        strcopy(conversation_id, sizeof(conversation_id), kv_get(kv, n, "conversation_id"));
        conversation_expires = now_ms() + (uint64_t)cfg.conversation_timeout_s * 1000;
        continue_conversation = !strcmp(kv_get(kv, n, "continue_conversation"), "1");
        break;
    case EV_TTS_START:
        logi("response: \"%s\"", kv_get(kv, n, "text"));
        break;
    case EV_TTS_END:
        tts_end_seen = 1;
        s = kv_get(kv, n, "url");
        if (!stream_started && s[0])
            speak(s);
        break;
    case EV_RUN_END:
        /* Without a response ("never mind") there is nothing to wait for. */
        if (state == ST_STARTING || state == ST_LISTENING || state == ST_THINKING)
            set_state(ST_IDLE);
        break;
    case EV_ERROR:
        s = kv_get(kv, n, "code");
        if (!strcmp(s, "wake-word-timeout") || !strcmp(s, "wake_word_detection_aborted") ||
            !strcmp(s, "no_wake_word"))
            break;
        logw("Home Assistant: %s: %s", s, kv_get(kv, n, "message"));
        if (state == ST_IDLE || state == ST_ERROR || state == ST_SPEAKING)
            break;   /* a response that is already playing ends on its own */
        if (!strcmp(s, "stt-no-text-recognized"))
            set_state(ST_IDLE);   /* silence after the wake word is not an error worth a red ring */
        else
            fail(s);
        break;
    default:
        break;
    }
}

void sat_va_timer(int event, const char *id, const char *name, unsigned total, unsigned left, int active)
{
    static const char *const names[] = { "started", "updated", "cancelled", "finished" };

    logi("timer %s \"%s\": %s, %u of %u s left%s", id, name,
         event >= 0 && event <= 3 ? names[event] : "?", left, total, active ? "" : " (paused)");
    if (event != 3)
        return;
    if (state == ST_IDLE)
        ring_start();
    else
        ring_pending = 1;   /* rings once the conversation is over */
}

void sat_va_announce(const char *media_id, const char *text, const char *preannounce, int start_conversation)
{
    const char *items[2];
    int n = 0;

    logi("announcement: \"%s\"%s", text, start_conversation ? " (then listen)" : "");
    /* Policy: an announcement wins over a request in progress. */
    if (state == ST_STARTING || state == ST_LISTENING || state == ST_THINKING || response_unfinished())
        abort_run();
    if (ringing)
        ring_pending = 1;
    stop_playback();

    if (preannounce[0])
        items[n++] = preannounce;
    if (media_id[0])
        items[n++] = media_id;
    announce_then_listen = start_conversation;
    if (!n) {
        api_va_announce_finished(1);
        if (start_conversation && !mic_muted)
            start_pipeline(0, 0);
        else
            set_state(ST_IDLE);
        return;
    }
    play_start(PK_ANNOUNCE, items, n, 0);
    set_state(ST_SPEAKING);
}

const char *sat_wake_word_id(void) { return active_ww->id; }

/*
 * Selecting asrd's wake-word model. asrd loads the model named by the
 * dynconfig value asrd.model when it starts. Its WWModel property switches
 * the model at run time under emulation, but on a real Echo the write was
 * refused (lipcErrInvalidArg). So: store the choice in dynconfig, try the
 * property, and if asrd still runs another model a few seconds later, have
 * it restarted (the init script starts it again).
 */
#define MODEL_CHECK_MS 6000
#define MODEL_MAX_RESTARTS 2
static uint64_t model_check_at;
static int model_restarts;

static void model_store(const char *model)
{
    char path[256];
    pid_t pid;
    int status;

    if (!cfg.model_dir[0])
        return;
    snprintf(path, sizeof(path), "%s/%s/pryon.manifest", cfg.model_dir, model);
    if (access(path, R_OK) != 0) {
        logw("asr: %s: %s", path, strerror(errno));
        return;
    }
    pid = fork();
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
        }
        execl("/usr/local/bin/set-dynconf-value", "set-dynconf-value", "asrd.model", path, (char *)NULL);
        _exit(127);
    }
    if (pid < 0 || waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        logw("asr: could not store the model with set-dynconf-value");
    else
        logd("asr: stored asrd.model = %s", path);
}

static void asr_restart(const char *cur, const char *want)
{
    if (!cfg.asr_restart_cmd[0] || model_restarts >= MODEL_MAX_RESTARTS) {
        logw("asr: asrd runs model %s, wanted %s", cur, want);
        return;
    }
    model_restarts++;
    logi("asr: restarting asrd to load %s", want);
    asr_ready = 0;
    if (system(cfg.asr_restart_cmd) != 0)
        logw("asr: \"%s\" failed", cfg.asr_restart_cmd);
}

static void asr_setup(void)
{
    char want[64], cur[64] = "";

    /* Broadcast is off after every start of asrd. */
    snprintf(want, sizeof(want), "%s/%s", cfg.locale, active_ww->model);
    model_check_at = 0;
    asr_ready = 1;
    if (bus_get_str(SVC_ASR, "WWModel", cur, sizeof(cur)) == 0) {
        if (!strcmp(cur, want)) {
            model_restarts = 0;
        } else {
            logi("asr: wake-word model %s -> %s", cur, want);
            model_store(want);
            if (cfg.asr_runtime_switch) {
                bus_set_str(SVC_ASR, "WWModel", want);
                model_check_at = now_ms() + MODEL_CHECK_MS;
            } else {
                asr_restart(cur, want);
            }
        }
    }
    if (asr_ready) {
        bus_set_str(SVC_ASR, "Broadcast", "Enabled");
        bus_set_str(SVC_ASR, "StopBroadcast", "Enabled");
    }
}

/* Did the run-time switch take effect? */
static void model_check(void)
{
    char want[64], cur[64] = "";

    model_check_at = 0;
    snprintf(want, sizeof(want), "%s/%s", cfg.locale, active_ww->model);
    if (bus_get_str(SVC_ASR, "WWModel", cur, sizeof(cur)) != 0)
        return;                 /* asrd is away; asr_setup() runs when it is back */
    if (!strcmp(cur, want))
        model_restarts = 0;
    else
        asr_restart(cur, want);
}

void sat_set_wake_word(const char *id)
{
    const struct wake_word *w = find_wake_word(id);

    if (!w) {
        logw("Home Assistant selected unknown wake word \"%s\"", id);
        return;
    }
    if (w == active_ww)
        return;
    logi("wake word: %s", w->phrase);
    active_ww = w;
    model_restarts = 0;
    state_save();
    if (asr_ready)
        asr_setup();
    api_config_states();
}

int sat_ringing(void) { return ringing; }

void sat_stop_ringing(void)
{
    logi("timer: stop requested by Home Assistant");
    ring_pending = 0;   /* also a timer that waits for the conversation to end */
    ring_stop();
}

static int bt_discoverable;

void sat_bluetooth_pairing(void)
{
    logi("bluetooth: phone pairing mode requested by Home Assistant");
    bus_set_str(SVC_BTMD, "enablePhonePairing", "1");
}

void sat_bluetooth_set_discoverable(int on)
{
    logi("bluetooth: discoverable %s requested by Home Assistant", on ? "on" : "off");
    if (on)
        bus_set_str(SVC_BTMD, "enablePhonePairing", "1");
    else
        bus_bluez_discoverable(0);
}

int sat_bluetooth_discoverable(void)
{
    return bt_discoverable;
}

void sat_bluetooth_pairing_changed(int pairing)
{
    if (bt_discoverable == pairing)
        return;
    bt_discoverable = pairing;
    logi("bluetooth: discoverable %s", pairing ? "on" : "off");
    api_bluetooth_state();
}

int sat_media_state(float *vol, int *muted)
{
    int cur = atomic_load(&volume);
    *vol = cur < 0 ? 0.0f : (float)cur / 100.0f;
    *muted = atomic_load(&audio_muted);
    if (play_kind != PK_MEDIA)
        return 1;                      /* MEDIA_PLAYER_STATE_IDLE */
    return media_announcing ? 4 : 2;   /* ANNOUNCING : PLAYING */
}

static void set_volume(int v)
{
    if (v < 0)
        v = 0;
    if (v > 100)
        v = 100;
    atomic_store(&volume, v);
    int target = cfg.even_volume ? sat_volume_mix_target(v) : v;
    bus_set_int(SVC_AUDIOD, "MainVolume", target);
    atomic_store(&vol_pending, 1);
    atomic_store(&vol_dirty, 1);
}

int sat_volume_get(void)
{
    int v = atomic_load(&volume);
    return v < 0 ? 0 : v;
}
void sat_volume_set(int v) { set_volume(v); }
float sat_digital_gain(void)
{
    if (!cfg.even_volume)
        return 1.0f;
    if (atomic_load(&audio_muted))
        return 0.0f;
    int v = atomic_load(&volume);
    return v < 0 ? 1.0f : sat_volume_gain(v);
}
void sat_sendspin_unpaired(int on)
{
    sendspin_unpaired(on);
    api_sendspin_state();
}
void sat_update_command(int cmd)
{
    if (cmd == 1)
        ota_install_async();
    else if (cmd == 2)
        ota_check_async();
}
int sat_room_stream_enabled(void) { return room_stream_on; }
void sat_room_stream_command(int on)
{
    int v = on ? 1 : 0;
    if (v == room_stream_on)
        return;
    room_stream_on = v;
    cfg.room_stream = v;
    logi("room monitor: %s", v ? "enabled" : "disabled");
    api_room_stream_state();
    led_update();
}

static void ntp_sync_async(void)
{
    if (access("/usr/bin/ntpdate", X_OK) != 0)
        return;
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
            if (fd > 2) close(fd);
        }
        execl("/usr/bin/ntpdate", "ntpdate", "-b", "-u", "pool.ntp.org", (char *)NULL);
        _exit(127);
    }
}

void sat_light_state(int *on, int *brightness, int *r, int *g, int *b, char *effect, size_t ecap)
{
    if (on) *on = cfg.led_ring_on && !cfg.led_night_mode;
    if (brightness) *brightness = cfg.led_brightness;
    if (r) *r = cfg.led_ring_r;
    if (g) *g = cfg.led_ring_g;
    if (b) *b = cfg.led_ring_b;
    if (effect && ecap)
        strcopy(effect, ecap, cfg.led_ring_effect[0] ? cfg.led_ring_effect : "None");
}

void sat_light_command(int has_state, int on, int has_brightness, int brightness,
                       int has_rgb, int r, int g, int b, int has_effect, const char *effect)
{
    char num[16];
    int cleared_night = 0;
    int cleared_effect = 0;

    if (has_state) {
        cfg.led_ring_on = on ? 1 : 0;
        if (!cfg.led_ring_on)
            led_preview[0] = 0;
    } else if (has_rgb) {
        cfg.led_ring_on = 1;
        has_state = 1;
    }
    if (cfg.led_ring_on && cfg.led_night_mode) {
        cfg.led_night_mode = 0;
        cleared_night = 1;
    }
    if (has_brightness) {
        if (brightness < 0) brightness = 0;
        if (brightness > 100) brightness = 100;
        cfg.led_brightness = brightness;
        lp5523_apply_brightness(cfg.led_brightness);
    }
    if (has_rgb) {
        if (r < 0) r = 0;
        if (r > 255) r = 255;
        if (g < 0) g = 0;
        if (g > 255) g = 255;
        if (b < 0) b = 0;
        if (b > 255) b = 255;
        cfg.led_ring_r = r;
        cfg.led_ring_g = g;
        cfg.led_ring_b = b;
        if (!has_effect) {
            strcopy(cfg.led_ring_effect, sizeof(cfg.led_ring_effect), "None");
            cleared_effect = 1;
        }
    }
    if (has_effect && effect) {
        const char *ef = (*effect) ? effect : "None";
        strcopy(cfg.led_ring_effect, sizeof(cfg.led_ring_effect), ef);
    }

    /* Apply hardware LEDs and publish HA + Web UI state immediately before
     * synchronous eMMC config writes so neither HA nor the Web UI ever sees
     * stale RGB/state values. */
    led_update();
    api_light_state();
    api_config_states();
    publish_web_snapshot();

    if (cleared_night)
        config_persist_key("led_night_mode", "0");
    if (has_state)
        config_persist_key("led_ring_on", cfg.led_ring_on ? "1" : "0");
    if (has_brightness) {
        snprintf(num, sizeof(num), "%d", cfg.led_brightness);
        config_persist_key("led_brightness", num);
    }
    if (has_rgb) {
        if (cleared_effect)
            config_persist_key("led_ring_effect", "None");
        snprintf(num, sizeof(num), "%d", cfg.led_ring_r); config_persist_key("led_ring_r", num);
        snprintf(num, sizeof(num), "%d", cfg.led_ring_g); config_persist_key("led_ring_g", num);
        snprintf(num, sizeof(num), "%d", cfg.led_ring_b); config_persist_key("led_ring_b", num);
    }
    if (has_effect && effect)
        config_persist_key("led_ring_effect", cfg.led_ring_effect);
}

int sat_night_mode(void) { return cfg.led_night_mode; }

void sat_set_night_mode(int on)
{
    cfg.led_night_mode = on ? 1 : 0;
    if (cfg.led_night_mode)
        led_preview[0] = 0;
    logi("led: night mode %s", cfg.led_night_mode ? "ON (ring dark)" : "OFF");
    led_update();
    api_light_state();
    api_config_states();
    publish_web_snapshot();
    config_persist_key("led_night_mode", cfg.led_night_mode ? "1" : "0");
}

int sat_led_brightness(void) { return cfg.led_brightness; }

void sat_set_led_brightness(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    cfg.led_brightness = pct;
    lp5523_apply_brightness(pct);
    api_light_state();
    api_config_states();
    publish_web_snapshot();
    char num[16];
    snprintf(num, sizeof(num), "%d", pct);
    config_persist_key("led_brightness", num);
}

void sat_set_mic_gain(int db)
{
    if (db < -20) db = -20;
    if (db > 48) db = 48;
    cfg.mic_gain_db = db;
    mic_set_gain_db(db);
    char num[16];
    snprintf(num, sizeof(num), "%d", db);
    config_persist_key("mic_gain_db", num);
    api_config_states();
}

void sat_set_duck_gain(int db)
{
    if (db < 0) db = 0;
    if (db > 60) db = 60;
    cfg.sendspin_duck_gain_db = db;
    char num[16];
    snprintf(num, sizeof(num), "%d", db);
    config_persist_key("sendspin_duck_gain_db", num);
    api_config_states();
}

void sat_set_even_volume(int on)
{
    cfg.even_volume = on ? 1 : 0;
    config_persist_key("even_volume", cfg.even_volume ? "1" : "0");
    api_config_states();
}

int sat_wake_sound_enabled(void) { return cfg.sound_wake[0] != 0; }

void sat_set_wake_sound(int on)
{
    if (on) {
        strcopy(cfg.sound_wake, sizeof(cfg.sound_wake), EARCON "system_state_active_start.wav");
        strcopy(cfg.sound_done, sizeof(cfg.sound_done), EARCON "system_state_user_speech_confirmed.wav");
    } else {
        cfg.sound_wake[0] = 0;
        cfg.sound_done[0] = 0;
    }
    config_persist_key("sound_wake", cfg.sound_wake);
    config_persist_key("sound_done", cfg.sound_done);
    api_config_states();
}

void sat_set_led_idle(const char *pat)
{
    if (!pat || !*pat)
        pat = "off";
    strcopy(cfg.led_idle, sizeof(cfg.led_idle), pat);
    config_persist_key("led_idle", cfg.led_idle);
    led_update();
    api_config_states();
}

void sat_test_chime(void)
{
    const char *p = cfg.sound_wake[0] ? cfg.sound_wake : EARCON "system_state_active_start.wav";
    play_earcon(p);
}

void sat_request_restart(void)
{
    logi("restart requested");
    quit = 1;
}

void sat_request_reboot(void)
{
    logi("system reboot requested");
    want_reboot = 1;
    quit = 1;
}

void sat_ble_subscribe(int subscribed)
{
    ble_proxy_set_subscribed(subscribed);
    publish_web_snapshot();
}

void sat_ble_set_mode(int mode)
{
    ble_proxy_set_mode(mode);
    publish_web_snapshot();
}

void sat_ble_set_enabled(int on)
{
    cfg.ble_proxy = on ? 1 : 0;
    ble_proxy_set_enabled(cfg.ble_proxy);
    api_config_states();
    publish_web_snapshot();
    config_persist_key("ble_proxy", cfg.ble_proxy ? "1" : "0");
}

int sat_ble_enabled(void) { return cfg.ble_proxy && ble_proxy_supported(); }
int sat_ble_state(void) { return ble_proxy_state(); }
int sat_ble_mode(void) { return ble_proxy_mode(); }
const char *sat_ble_mac(void) { return ble_proxy_mac(); }

void sat_set_bt_presence_enabled(int on)
{
    cfg.bt_presence = on ? 1 : 0;
    bt_presence_set_enabled(cfg.bt_presence);
    api_bt_presence_states();
    publish_web_snapshot();
    config_persist_key("bt_presence", cfg.bt_presence ? "1" : "0");
}

const char *sat_config_path(void) { return config_path_active; }
int sat_duck_active(void)
{
    return state != ST_IDLE || ringing || (play_kind != PK_NONE && play_kind != PK_MEDIA);
}

void sat_media_command(int has_command, int command, int has_volume, float vol,
                       int has_url, const char *url, int announcement)
{
    if (has_volume)
        set_volume((int)lroundf(vol * 100.0f));
    if (has_command) {
        switch (command) {
        case 1:   /* PAUSE: there is no resume, so it stops */
        case 2:   /* STOP */
            if (play_kind == PK_MEDIA)
                stop_playback();
            break;
        case 3: bus_set_int(SVC_AUDIOD, "Mute", 1); break;
        case 4: bus_set_int(SVC_AUDIOD, "Mute", 0); break;
        case 6: set_volume((atomic_load(&volume) < 0 ? 40 : atomic_load(&volume)) + 5); break;
        case 7: set_volume((atomic_load(&volume) < 0 ? 40 : atomic_load(&volume)) - 5); break;
        default: logd("media: command %d not supported", command); break;
        }
    }
    if (has_url && url[0]) {
        if (state != ST_IDLE || ringing) {
            logw("media: busy, not playing %s", url);
            return;
        }
        sendspin_pause();
        stop_playback();
        media_announcing = announcement;
        play_start(PK_MEDIA, &url, 1, 0);
        logi("media: %s", url);
        api_media_state();
    }
}

/* ---- callbacks from bus.c ------------------------------------------------ */

void sat_keyword(uint64_t stream_start, uint64_t ww_begin, uint64_t ww_end)
{
    logi("wake word \"%s\" at sample %llu (%llu ms long)", active_ww->phrase,
         (unsigned long long)(stream_start + ww_begin), (unsigned long long)((ww_end - ww_begin) / 16));
    if (mic_muted) {
        /* The mute line cuts the microphones, so this should not happen.
         * Whatever let it through, nothing leaves the device while muted. */
        logw("wake word ignored: microphones are muted");
        return;
    }
    if (state == ST_STARTING || state == ST_LISTENING)
        return;   /* already listening */
    t_wake = now_ms();
    ring_stop();
    if (state == ST_THINKING || response_unfinished())
        abort_run();
    announce_then_listen = 0;
    stop_playback();
    /* Stream from the end of the wake word, so the command needs no pause. */
    start_pipeline(1, stream_start + ww_end);
}

void sat_local_command(const char *cmd)
{
    logi("local command \"%s\"", cmd);
    if (strcmp(cmd, "STOP"))
        return;
    /* "Computer, stop": the wake word already silenced whatever was playing
     * and opened a request. Drop that request, nothing was asked. */
    sendspin_stop();
    ring_stop();
    if (state == ST_STARTING || state == ST_LISTENING || state == ST_THINKING) {
        abort_run();
        set_state(ST_IDLE);
    } else if (state == ST_SPEAKING) {
        cancel_response();
    } else if (play_kind == PK_MEDIA) {
        stop_playback();
    }
}

void sat_asr_ready(int ready)
{
    logi("asr: %s", ready ? "ready" : "not ready");
    asr_ready = 0;
    if (ready)
        asr_setup();
}

static void action_button(void)
{
    if (ringing) {
        ring_stop();
        return;
    }
    switch (state) {
    case ST_IDLE:
        if (play_kind == PK_MEDIA)
            stop_playback();
        else if (!mic_muted)
            start_pipeline(0, 0);
        break;
    case ST_STARTING:
    case ST_LISTENING:
    case ST_THINKING:
        abort_run();
        set_state(ST_IDLE);
        break;
    case ST_SPEAKING:
        cancel_response();
        break;
    case ST_ERROR:
        set_state(ST_IDLE);
        break;
    }
}

static void set_mic_muted(int muted, int announce)
{
    if (muted == mic_muted)
        return;
    mic_muted = muted;
    logi("microphones %s", muted ? "off" : "on");
    if (muted && (state == ST_STARTING || state == ST_LISTENING)) {
        abort_run();
        set_state(ST_IDLE);
    }
    if (announce)
        play_earcon(muted ? cfg.sound_mute : cfg.sound_unmute);
    led_update();
    api_mute_state();
}

int sat_mic_muted(void) { return mic_muted; }

/*
 * Home Assistant's "Mute" switch. The mute state belongs to buttond: it
 * drives the line that cuts the microphones and remembers the state. Its
 * fakeButton property takes "<button> <state>" and acts as if the button had
 * been pressed, so the change comes back as the same "button" signal.
 */
#define MUTE_WAIT_MS 2000

void sat_mute_command(int muted)
{
    logi("Home Assistant: microphones %s", muted ? "off" : "on");
    if (muted == mic_muted) {
        mute_want = -1;
        api_mute_state();
        return;
    }
    mute_want = muted;
    mute_want_until = now_ms() + MUTE_WAIT_MS;
    bus_set_str(SVC_BUTTOND, "fakeButton", muted ? "mute enabled" : "mute disabled");
}

void sat_button(const char *name, int st)
{
    logd("button %s %d", name, st);
    if (!strcmp(name, "uber")) {
        if (st == BTN_DOWN) {
            if (state == ST_IDLE && !ringing && play_kind != PK_MEDIA && sendspin_handles_button()) {
                if (btn_count < 3)
                    btn_count++;
                if (!btn_pending) {
                    btn_pending = 1;
                    btn_deadline = now_ms() + 350;
                }
                return;
            }
            action_button();
        }
    } else if (!strcmp(name, "mute")) {
        if (st == BTN_MUTE_ON || st == BTN_MUTE_OFF) {
            /* No sound when Home Assistant asked for it: the ring shows it. */
            int from_ha = mute_want == (st == BTN_MUTE_ON);
            mute_want = -1;
            set_mic_muted(st == BTN_MUTE_ON, !from_ha);
        }
    } else if (!strcmp(name, "volume")) {
        /* In even-volume mode step the logical volume here; audioCtrl still
         * lights its ring and may move MainVolume, which we pull back to the
         * curve point in the event loop. */
        if (cfg.even_volume && (st == 1 || st == 2)) {
            int v = atomic_load(&volume);
            if (v < 0)
                v = 40;
            set_volume(v + (st == 2 ? 3 : -3));
        }
    }
}

void sat_volume_changed(int v)
{
    if (cfg.even_volume) {
        int cur = atomic_load(&volume);
        int target = cur >= 0 ? sat_volume_mix_target(cur) : -1;
        if (v != target) {   /* stock audioCtrl moved MainVolume: pull it back */
            vol_enforce_pending = 1;
            vol_enforce_at = now_ms() + 60;
        }
        return;
    }
    if (v == atomic_load(&volume))
        return;
    atomic_store(&volume, v);
    atomic_store(&vol_pending, 1);
}

void sat_audio_mute_changed(int muted)
{
    atomic_store(&audio_muted, !!muted);
    api_media_state();
    sendspin_mute_changed(muted);
}

/* ---- main ---------------------------------------------------------------- */

static void on_signal(int sig)
{
    (void)sig;
    quit = 1;
}

/* Services that were not up yet when we started. */
static void probe_services(void)
{
    static int services_ready;
    char s[16];
    int v;

    if (!asr_ready && bus_get_str(SVC_ASR, "Ready", s, sizeof(s)) == 0 && !strcmp(s, "Yes"))
        asr_setup();
    if (!services_ready && bus_get_int(SVC_AUDIOD, "MainVolume", &v) == 0) {
        int cur = atomic_load(&volume);
        if (cur < 0) {
            if (v < 0)
                v = 0;
            if (v > 100)
                v = 100;
            atomic_store(&volume, v);
            cur = v;
        }
        if (cfg.even_volume) {
            int target = sat_volume_mix_target(cur);
            if (target != v)
                bus_set_int(SVC_AUDIOD, "MainVolume", target);
        }
        if (bus_get_int(SVC_AUDIOD, "Mute", &v) == 0)
            atomic_store(&audio_muted, !!v);
        services_ready = 1;
        api_media_state();
        sendspin_volume_changed(cur);
        sendspin_mute_changed(atomic_load(&audio_muted));
    }
}

static int pid_alive(const char *pidfile)
{
    FILE *f = fopen(pidfile, "r");
    if (!f)
        return 0;
    int pid = 0;
    if (fscanf(f, "%d", &pid) != 1)
        pid = 0;
    fclose(f);
    return pid > 1 && kill(pid, 0) == 0;
}

static void read_snapcast_host(char *out, size_t cap)
{
    out[0] = 0;
    FILE *f = fopen("/etc/snapclient.conf", "r");
    if (!f)
        return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *p = strstr(line, "SNAPCAST_HOST=");
        if (!p)
            continue;
        p += 14;
        if (*p == '"' || *p == '\'')
            p++;
        size_t n = 0;
        while (*p && *p != '"' && *p != '\'' && *p != '\r' && *p != '\n' && n + 1 < cap)
            out[n++] = *p++;
        out[n] = 0;
        break;
    }
    fclose(f);
}

static void publish_web_snapshot(void)
{
    struct web_snapshot s;
    memset(&s, 0, sizeof(s));
    strcopy(s.name, sizeof(s.name), cfg.name);
    strcopy(s.alias, sizeof(s.alias), cfg.alias);
    {
        char h[32];
        effective_hostname(h, sizeof(h));
        snprintf(s.mdns_host, sizeof(s.mdns_host), "%s.local", h);
    }
    strcopy(s.friendly_name, sizeof(s.friendly_name), cfg.friendly_name);
    strcopy(s.mac, sizeof(s.mac), cfg.mac);
    strcopy(s.version, sizeof(s.version), SAT_VERSION);
    strcopy(s.state, sizeof(s.state), state_names[state]);
    strcopy(s.wake_word, sizeof(s.wake_word), active_ww->id);
    strcopy(s.led_current, sizeof(s.led_current), led_current);
    strcopy(s.allow, sizeof(s.allow), cfg.allow);
    if (cfg.sendspin)
        sendspin_pairing_token(s.sendspin_token, sizeof(s.sendspin_token));
    s.volume = sat_volume_get();
    s.speaker_muted = atomic_load(&audio_muted);
    s.mic_muted = mic_muted;
    s.ringing = ringing;
    s.ha_connected = api_voice_client();
    s.bt_discoverable = bt_discoverable;
    s.sendspin_enabled = cfg.sendspin;
    s.sendspin_unpaired = cfg.sendspin && sendspin_unpaired(-1);
    s.sendspin_linked = cfg.sendspin && sendspin_linked();
    s.mic_gain_db = cfg.mic_gain_db;
    s.even_volume = cfg.even_volume;
    s.noise_suppression = cfg.noise_suppression;
    s.auto_gain = cfg.auto_gain;
    s.volume_multiplier = cfg.volume_multiplier;
    s.tts_rate = cfg.tts_rate;
    strcopy(s.locale, sizeof(s.locale), cfg.locale);
    s.sendspin_duck_gain_db = cfg.sendspin_duck_gain_db;
    s.sendspin_output_latency_ms = cfg.sendspin_output_latency_ms;
    s.start_timeout_ms = cfg.start_timeout_ms;
    s.listen_timeout_ms = cfg.listen_timeout_ms;
    s.think_timeout_ms = cfg.think_timeout_ms;
    s.conversation_timeout_s = cfg.conversation_timeout_s;
    s.ring_seconds = cfg.ring_seconds;
    s.ota_check_hours = cfg.ota_check_hours;
    s.tls_insecure = cfg.tls_insecure;
    s.led_brightness = cfg.led_brightness;
    s.led_night_mode = cfg.led_night_mode;
    s.led_ring_on = cfg.led_ring_on;
    s.led_ring_r = cfg.led_ring_r;
    s.led_ring_g = cfg.led_ring_g;
    s.led_ring_b = cfg.led_ring_b;
    strcopy(s.led_ring_effect, sizeof(s.led_ring_effect), cfg.led_ring_effect);
    strcopy(s.led_idle, sizeof(s.led_idle), cfg.led_idle);
    strcopy(s.led_wake, sizeof(s.led_wake), cfg.led_wake);
    strcopy(s.led_listening, sizeof(s.led_listening), cfg.led_listening);
    strcopy(s.led_thinking, sizeof(s.led_thinking), cfg.led_thinking);
    strcopy(s.led_speaking, sizeof(s.led_speaking), cfg.led_speaking);
    strcopy(s.led_error, sizeof(s.led_error), cfg.led_error);
    strcopy(s.led_timer, sizeof(s.led_timer), cfg.led_timer);
    strcopy(s.led_muted, sizeof(s.led_muted), cfg.led_muted);
    strcopy(s.led_monitor, sizeof(s.led_monitor), cfg.led_monitor);
    strcopy(s.sound_wake, sizeof(s.sound_wake), cfg.sound_wake);
    strcopy(s.sound_done, sizeof(s.sound_done), cfg.sound_done);
    strcopy(s.sound_error, sizeof(s.sound_error), cfg.sound_error);
    strcopy(s.sound_timer, sizeof(s.sound_timer), cfg.sound_timer);
    strcopy(s.sound_mute, sizeof(s.sound_mute), cfg.sound_mute);
    strcopy(s.sound_unmute, sizeof(s.sound_unmute), cfg.sound_unmute);
    s.room_stream_enabled = room_stream_on;
    s.room_listeners = room_listeners;
    s.airplay_running = pid_alive("/var/run/shairport-sync.pid");
    s.snapcast_running = pid_alive("/var/run/snapclient.pid");
    read_snapcast_host(s.snapcast_host, sizeof(s.snapcast_host));
    time_t now_t = time(NULL);
    struct tm tm_buf;
    if (gmtime_r(&now_t, &tm_buf))
        strftime(s.sys_time, sizeof(s.sys_time), "%Y-%m-%d %H:%M:%S UTC", &tm_buf);
    s.uptime_s = (long)((now_ms() - start_mono_ms) / 1000ULL);
    s.captive_portal = cfg.captive_portal;
    s.captive_portal_timeout_s = cfg.captive_portal_timeout_s;
    s.portal_active = portal_active();
    strcopy(s.portal_ssid, sizeof(s.portal_ssid), portal_ssid());
    s.ble_proxy_enabled = cfg.ble_proxy && ble_proxy_supported();
    s.ble_proxy_supported = ble_proxy_supported();
    s.ble_proxy_state = ble_proxy_state();
    s.ble_proxy_mode = ble_proxy_mode();
    s.ble_proxy_advs = ble_proxy_adv_count();
    strcopy(s.ble_proxy_mac, sizeof(s.ble_proxy_mac), ble_proxy_mac());
    s.bt_presence_enabled = bt_presence_enabled();
    s.bt_presence_interval_s = cfg.bt_presence_interval_s;
    s.bt_presence_away_misses = cfg.bt_presence_away_misses;
    s.bt_presence_any = bt_presence_any();
    bt_presence_summary(s.bt_presence_names, sizeof(s.bt_presence_names));
    web_update_snapshot(&s);
}

static void handle_web_cmd(const struct web_cmd *c)
{
    switch (c->type) {
    case WCMD_SET_VOLUME:
        set_volume(c->ival);
        break;
    case WCMD_SET_SPEAKER_MUTE:
        bus_set_int(SVC_AUDIOD, "Mute", c->ival ? 1 : 0);
        break;
    case WCMD_SET_MIC_MUTE:
        sat_mute_command(c->ival ? 1 : 0);
        break;
    case WCMD_SET_WAKE_WORD:
        sat_set_wake_word(c->sval);
        break;
    case WCMD_STOP_RINGING:
        sat_stop_ringing();
        break;
    case WCMD_TEST_ALARM: {
        struct local_alarm dummy;
        memset(&dummy, 0, sizeof(dummy));
        strcopy(dummy.label, sizeof(dummy.label), "Test");
        sat_local_alarm_fired(&dummy);
        break;
    }
    case WCMD_BT_PAIRING:
        sat_bluetooth_pairing();
        break;
    case WCMD_BT_DISCOVERABLE:
        sat_bluetooth_set_discoverable(c->ival);
        break;
    case WCMD_SENDSPIN_UNPAIRED:
        sat_sendspin_unpaired(c->ival);
        break;
    case WCMD_LED_PREVIEW:
        strcopy(led_preview, sizeof(led_preview), c->sval);
        led_update();
        break;
    case WCMD_LED_LIGHT:
        sat_light_command(c->has_state, c->ival, c->has_brightness, c->brightness,
                          c->has_rgb, c->r, c->g, c->b, c->has_effect, c->sval);
        break;
    case WCMD_SET_NIGHT_MODE:
        sat_set_night_mode(c->ival);
        break;
    case WCMD_SET_LED_BRIGHTNESS:
        sat_set_led_brightness(c->ival);
        break;
    case WCMD_PLAY_SOUND:
        if (c->sval[0])
            play_earcon(c->sval);
        else
            sat_test_chime();
        break;
    case WCMD_NTP_SYNC:
        logi("ntp: manual sync requested");
        ntp_sync_async();
        break;
    case WCMD_SET_ROOM_STREAM:
        sat_room_stream_command(c->ival);
        config_persist_key("room_stream", c->ival ? "1" : "0");
        break;
    case WCMD_ROOM_LISTENER:
        room_listeners = c->ival;
        led_update();
        break;
    case WCMD_OTA_CHECK:
        ota_check_async();
        break;
    case WCMD_OTA_INSTALL:
        ota_install_async();
        break;
    case WCMD_RESTART:
        sat_request_restart();
        break;
    case WCMD_REBOOT:
        sat_request_reboot();
        break;
    case WCMD_PORTAL_START:
        if (portal_start(1) == 0)
            led_update();
        break;
    case WCMD_PORTAL_STOP:
        portal_stop(1);
        led_update();
        break;
    case WCMD_WIFI_SAVED:
        portal_wifi_saved();
        break;
    case WCMD_SET_BLE_PROXY:
        sat_ble_set_enabled(c->ival);
        break;
    case WCMD_SET_BLE_MODE:
        sat_ble_set_mode(c->ival);
        break;
    case WCMD_BT_PRESENCE_EN:
        sat_set_bt_presence_enabled(c->ival);
        break;
    case WCMD_BT_PRESENCE_SCAN:
        bt_presence_scan_now();
        break;
    case WCMD_APPLY_CONFIG: {
        const char *k = c->sval, *val = c->sval2;
        if (!strcmp(k, "allow")) {
            strcopy(cfg.allow, sizeof(cfg.allow), val);
            config_persist_key("allow", cfg.allow);
        } else if (!strcmp(k, "alias")) {
            strcopy(cfg.alias, sizeof(cfg.alias), val);
            config_persist_key("alias", cfg.alias);
            cfg.friendly_name_explicit = 0;
            friendly_name_from_name();
            config_persist_key("friendly_name", cfg.friendly_name);
            sync_system_hostname();
            bus_bluez_set_name(cfg.friendly_name);
            mdns_publish();
        } else if (!strcmp(k, "friendly_name")) {
            strcopy(cfg.friendly_name, sizeof(cfg.friendly_name), val);
            cfg.friendly_name_explicit = 1;
            config_persist_key("friendly_name", cfg.friendly_name);
            bus_bluez_set_name(cfg.friendly_name);
            mdns_publish();
        } else if (!strcmp(k, "mic_gain_db")) {
            sat_set_mic_gain(atoi(val));
        } else if (!strcmp(k, "even_volume")) {
            sat_set_even_volume(atoi(val));
        } else if (!strcmp(k, "noise_suppression")) {
            int nv = atoi(val);
            if (nv < 0) nv = 0;
            if (nv > 4) nv = 4;
            cfg.noise_suppression = nv;
            char nb[16]; snprintf(nb, sizeof(nb), "%d", nv);
            config_persist_key(k, nb);
        } else if (!strcmp(k, "auto_gain")) {
            int nv = atoi(val);
            if (nv < 0) nv = 0;
            if (nv > 31) nv = 31;
            cfg.auto_gain = nv;
            char nb[16]; snprintf(nb, sizeof(nb), "%d", nv);
            config_persist_key(k, nb);
        } else if (!strcmp(k, "volume_multiplier")) {
            double dv = atof(val);
            if (dv < 0.1) dv = 0.1;
            if (dv > 4.0) dv = 4.0;
            cfg.volume_multiplier = dv;
            char nb[24]; snprintf(nb, sizeof(nb), "%.2f", dv);
            config_persist_key(k, nb);
        } else if (!strcmp(k, "tts_rate")) {
            int nv = atoi(val);
            if (nv < 8000) nv = 8000;
            if (nv > 48000) nv = 48000;
            cfg.tts_rate = nv;
            char nb[16]; snprintf(nb, sizeof(nb), "%d", nv);
            config_persist_key(k, nb);
        } else if (!strcmp(k, "locale")) {
            strcopy(cfg.locale, sizeof(cfg.locale), val);
            config_persist_key(k, cfg.locale);
        } else if (!strcmp(k, "sendspin_duck_gain_db")) {
            sat_set_duck_gain(atoi(val));
        } else if (!strcmp(k, "sendspin_output_latency_ms")) {
            int nv = atoi(val);
            if (nv < 0) nv = 0;
            if (nv > 1000) nv = 1000;
            cfg.sendspin_output_latency_ms = nv;
            char nb[16]; snprintf(nb, sizeof(nb), "%d", nv);
            config_persist_key(k, nb);
        } else if (!strcmp(k, "start_timeout_ms")) {
            int nv = atoi(val); if (nv < 1000) nv = 1000; if (nv > 30000) nv = 30000;
            cfg.start_timeout_ms = nv;
            char nb[16]; snprintf(nb, sizeof(nb), "%d", nv); config_persist_key(k, nb);
        } else if (!strcmp(k, "listen_timeout_ms")) {
            int nv = atoi(val); if (nv < 3000) nv = 3000; if (nv > 120000) nv = 120000;
            cfg.listen_timeout_ms = nv;
            char nb[16]; snprintf(nb, sizeof(nb), "%d", nv); config_persist_key(k, nb);
        } else if (!strcmp(k, "think_timeout_ms")) {
            int nv = atoi(val); if (nv < 5000) nv = 5000; if (nv > 180000) nv = 180000;
            cfg.think_timeout_ms = nv;
            char nb[16]; snprintf(nb, sizeof(nb), "%d", nv); config_persist_key(k, nb);
        } else if (!strcmp(k, "conversation_timeout_s")) {
            int nv = atoi(val); if (nv < 10) nv = 10; if (nv > 3600) nv = 3600;
            cfg.conversation_timeout_s = nv;
            char nb[16]; snprintf(nb, sizeof(nb), "%d", nv); config_persist_key(k, nb);
        } else if (!strcmp(k, "ring_seconds")) {
            int nv = atoi(val); if (nv < 5) nv = 5; if (nv > 3600) nv = 3600;
            cfg.ring_seconds = nv;
            char nb[16]; snprintf(nb, sizeof(nb), "%d", nv); config_persist_key(k, nb);
        } else if (!strcmp(k, "ota_check_hours")) {
            int nv = atoi(val); if (nv < 0) nv = 0; if (nv > 168) nv = 168;
            cfg.ota_check_hours = nv;
            char nb[16]; snprintf(nb, sizeof(nb), "%d", nv); config_persist_key(k, nb);
        } else if (!strcmp(k, "tls_insecure")) {
            cfg.tls_insecure = atoi(val) ? 1 : 0;
            config_persist_key(k, cfg.tls_insecure ? "1" : "0");
        } else if (!strcmp(k, "led_brightness")) {
            sat_set_led_brightness(atoi(val));
        } else if (!strcmp(k, "led_night_mode")) {
            sat_set_night_mode(atoi(val));
        } else if (!strcmp(k, "led_idle")) {
            sat_set_led_idle(val);
        } else if (!strcmp(k, "led_wake")) {
            strcopy(cfg.led_wake, sizeof(cfg.led_wake), val); config_persist_key(k, cfg.led_wake);
        } else if (!strcmp(k, "led_listening")) {
            strcopy(cfg.led_listening, sizeof(cfg.led_listening), val); config_persist_key(k, cfg.led_listening);
        } else if (!strcmp(k, "led_thinking")) {
            strcopy(cfg.led_thinking, sizeof(cfg.led_thinking), val); config_persist_key(k, cfg.led_thinking);
        } else if (!strcmp(k, "led_speaking")) {
            strcopy(cfg.led_speaking, sizeof(cfg.led_speaking), val); config_persist_key(k, cfg.led_speaking);
        } else if (!strcmp(k, "led_error")) {
            strcopy(cfg.led_error, sizeof(cfg.led_error), val); config_persist_key(k, cfg.led_error);
        } else if (!strcmp(k, "led_timer")) {
            strcopy(cfg.led_timer, sizeof(cfg.led_timer), val); config_persist_key(k, cfg.led_timer);
        } else if (!strcmp(k, "led_muted")) {
            strcopy(cfg.led_muted, sizeof(cfg.led_muted), val); config_persist_key(k, cfg.led_muted); led_update();
        } else if (!strcmp(k, "led_monitor")) {
            strcopy(cfg.led_monitor, sizeof(cfg.led_monitor), val); config_persist_key(k, cfg.led_monitor); led_update();
        } else if (!strcmp(k, "sound_wake")) {
            strcopy(cfg.sound_wake, sizeof(cfg.sound_wake), val); config_persist_key(k, cfg.sound_wake); api_config_states();
        } else if (!strcmp(k, "sound_done")) {
            strcopy(cfg.sound_done, sizeof(cfg.sound_done), val); config_persist_key(k, cfg.sound_done);
        } else if (!strcmp(k, "sound_error")) {
            strcopy(cfg.sound_error, sizeof(cfg.sound_error), val); config_persist_key(k, cfg.sound_error);
        } else if (!strcmp(k, "sound_timer")) {
            strcopy(cfg.sound_timer, sizeof(cfg.sound_timer), val); config_persist_key(k, cfg.sound_timer);
        } else if (!strcmp(k, "sound_mute")) {
            strcopy(cfg.sound_mute, sizeof(cfg.sound_mute), val); config_persist_key(k, cfg.sound_mute);
        } else if (!strcmp(k, "sound_unmute")) {
            strcopy(cfg.sound_unmute, sizeof(cfg.sound_unmute), val); config_persist_key(k, cfg.sound_unmute);
        } else if (!strcmp(k, "captive_portal")) {
            cfg.captive_portal = atoi(val) ? 1 : 0;
            config_persist_key(k, cfg.captive_portal ? "1" : "0");
        } else if (!strcmp(k, "captive_portal_timeout_s")) {
            int tv = atoi(val);
            if (tv < 15) tv = 15;
            if (tv > 600) tv = 600;
            cfg.captive_portal_timeout_s = tv;
            char nb[16]; snprintf(nb, sizeof(nb), "%d", tv);
            config_persist_key(k, nb);
        } else if (!strcmp(k, "ble_proxy")) {
            sat_ble_set_enabled(atoi(val));
        } else if (!strcmp(k, "bt_presence")) {
            sat_set_bt_presence_enabled(atoi(val));
        } else if (!strcmp(k, "bt_presence_interval_s")) {
            int iv = atoi(val);
            if (iv < 10) iv = 10;
            if (iv > 300) iv = 300;
            cfg.bt_presence_interval_s = iv;
            bt_presence_set_params(cfg.bt_presence_interval_s, cfg.bt_presence_away_misses);
            char nb[16]; snprintf(nb, sizeof(nb), "%d", iv);
            config_persist_key(k, nb);
        } else if (!strcmp(k, "bt_presence_away_misses")) {
            int mv = atoi(val);
            if (mv < 1) mv = 1;
            if (mv > 20) mv = 20;
            cfg.bt_presence_away_misses = mv;
            bt_presence_set_params(cfg.bt_presence_interval_s, cfg.bt_presence_away_misses);
            char nb[16]; snprintf(nb, sizeof(nb), "%d", mv);
            config_persist_key(k, nb);
        }
        break;
    }
    default:
        break;
    }
    publish_web_snapshot();
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-c config] [-o key=value]... [-v] [-s]\n"
            "  -c file   configuration file (default /etc/echo-satellite.conf, optional)\n"
            "  -o k=v    set one option, overrides the file\n"
            "  -v        debug logging\n"
            "  -s        log to syslog instead of stderr\n",
            argv0);
}

int main(int argc, char **argv)
{
    const char *conf = "/etc/echo-satellite.conf";
    char *overrides[32];
    int n_over = 0, use_syslog = 0, conf_given = 0, opt, v;
    struct pollfd fds[20];
    uint64_t next_house = 0, next_probe = 0;

    while ((opt = getopt(argc, argv, "c:o:vsh")) != -1) {
        switch (opt) {
        case 'c': conf = optarg; conf_given = 1; break;
        case 'o': if (n_over < 32) overrides[n_over++] = optarg; break;
        case 'v': log_level = LOG_DEBUG_; break;
        case 's': use_syslog = 1; break;
        default: usage(argv[0]); return opt == 'h' ? 0 : 2;
        }
    }
    strcopy(config_path_active, sizeof(config_path_active), conf);
    log_init(use_syslog);
    if (config_load(conf, conf_given) < 0)
        return 2;
    for (int i = 0; i < n_over; i++)
        if (config_set(overrides[i], "-o") < 0)
            return 2;
    config_finish();
    auto_name_resolve();
    state_load();
    ota_init();
    alarms_init(cfg.alarms_file);
    portal_init();
    ble_proxy_init();
    bt_presence_init(cfg.bt_presence_file);
    bt_presence_start();
    logi("echo-satellite " SAT_VERSION ", wake word \"%s\"", active_ww->phrase);

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (cfg.sendspin) {
        if (mkdir(cfg.sendspin_state_dir, 0700) < 0 && errno != EEXIST)
            logw("sendspin: cannot create state directory %s: %s", cfg.sendspin_state_dir, strerror(errno));
        setenv("HASSMIC_STATE", cfg.sendspin_state_dir, 1);
        char lat[32];
        snprintf(lat, sizeof(lat), "%d", cfg.sendspin_output_latency_ms);
        setenv("HASSMIC_OUTPUT_LATENCY_MS", lat, 1);
        setenv("HASSMIC_SENDSPIN_CODECS", cfg.sendspin_codecs, 1);
        core_name = cfg.friendly_name;
        sendspin_init();
        if (cfg.sendspin_unpaired >= 0)
            sendspin_unpaired(cfg.sendspin_unpaired);
        char token[160];
        sendspin_pairing_token(token, sizeof(token));
        logi("sendspin: client %s, pairing token %s", sendspin_client_id(), token);
    }
    if (bus_init() < 0 || api_init() < 0)
        return 1;
    sync_system_hostname();
    bus_bluez_set_name(cfg.friendly_name[0] ? cfg.friendly_name : cfg.name);
    mdns_publish();
    int player_fd = player_init();
    if (player_fd < 0) {
        loge("cannot start the playback thread");
        return 1;
    }
    int web_fd = web_init();
    if (cfg.sendspin && sendspin_start(cfg.sendspin_port) < 0)
        logw("sendspin: cannot start listener on %d", cfg.sendspin_port);
    mic_open();   /* retried on the first request if the buffer is not there yet */

    start_mono_ms = now_ms();
    if (time(NULL) < 1700000000L)
        ntp_sync_async();
    if (bus_get_int(SVC_BUTTOND, "muteState", &v) == 0)
        mic_muted = v == BTN_MUTE_ON;
    lp5523_apply_brightness(cfg.led_brightness);
    led_update();
    publish_web_snapshot();

    while (!quit) {
        int n_api = api_poll_prepare(fds, 14), n = n_api, timeout = 1000;
        int bus = n, player, web_idx = -1, ble_idx = -1;
        uint64_t now = now_ms();

        fds[n].fd = bus_fd();
        fds[n].events = POLLIN;
        fds[n++].revents = 0;
        player = n;
        fds[n].fd = player_fd;
        fds[n].events = POLLIN;
        fds[n++].revents = 0;
        if (web_fd >= 0) {
            web_idx = n;
            fds[n].fd = web_fd;
            fds[n].events = POLLIN;
            fds[n++].revents = 0;
        }
        int bfd = ble_proxy_fd();
        if (bfd >= 0) {
            ble_idx = n;
            fds[n].fd = bfd;
            fds[n].events = POLLIN;
            fds[n++].revents = 0;
            if (timeout > 100)
                timeout = 100; /* flush BLE advertisement batches promptly */
        }

        if (state == ST_LISTENING)
            timeout = 32;   /* 512 samples, the chunk size ESPHome devices use */
        if (deadline && deadline < now + (uint64_t)timeout)
            timeout = deadline > now ? (int)(deadline - now) : 0;
        if (ringing && ring_until < now + (uint64_t)timeout)
            timeout = ring_until > now ? (int)(ring_until - now) : 0;
        if (btn_pending && btn_deadline < now + (uint64_t)timeout)
            timeout = btn_deadline > now ? (int)(btn_deadline - now) : 0;
        if (atomic_load(&vol_pending) && timeout > 40)
            timeout = 40;
        if (vol_enforce_pending && vol_enforce_at < now + (uint64_t)timeout)
            timeout = vol_enforce_at > now ? (int)(vol_enforce_at - now) : 0;
        if (vol_save_seen && vol_save_at < now + (uint64_t)timeout)
            timeout = vol_save_at > now ? (int)(vol_save_at - now) : 0;
        if (led_rgb_apply_at && led_rgb_apply_at < now + (uint64_t)timeout)
            timeout = led_rgb_apply_at > now ? (int)(led_rgb_apply_at - now) : 0;

        if (poll(fds, (nfds_t)n, timeout) < 0 && errno != EINTR) {
            loge("poll: %s", strerror(errno));
            break;
        }
        api_poll_handle(fds, n_api);
        if ((fds[bus].revents & (POLLHUP | POLLERR)) || bus_dispatch() < 0) {
            loge("lost the D-Bus connection");
            break;
        }
        if (fds[player].revents) {
            unsigned job;
            int what, status;
            while (player_next_event(&job, &what, &status))
                player_event(job, what, status);
        }
        if (web_idx >= 0 && fds[web_idx].revents) {
            struct web_cmd wc;
            while (web_next_cmd(&wc))
                handle_web_cmd(&wc);
        }
        if (ble_idx >= 0 && fds[ble_idx].revents)
            ble_proxy_handle_readable();
        if (ble_proxy_fd() >= 0)
            ble_proxy_flush();
        if (state == ST_LISTENING)
            pump_microphone();

        now = now_ms();
        if (atomic_exchange(&vol_pending, 0)) {
            int cur = sat_volume_get();
            api_media_state();
            sendspin_volume_changed(cur);
            if (cfg.even_volume) {
                vol_enforce_pending = 1;
                vol_enforce_at = now + 60;
            }
        }
        if (cfg.even_volume && vol_enforce_pending && now >= vol_enforce_at) {
            vol_enforce_pending = 0;
            int cur = atomic_load(&volume);
            if (cur >= 0)
                bus_set_int(SVC_AUDIOD, "MainVolume", sat_volume_mix_target(cur));
        }
        if (atomic_exchange(&vol_dirty, 0)) {
            vol_save_seen = 1;
            vol_save_at = now + 3000;
        }
        if (vol_save_seen && now >= vol_save_at) {
            vol_save_seen = 0;
            state_save();
        }
        if (btn_pending && now >= btn_deadline) {
            int presses = btn_count;
            btn_pending = btn_count = 0;
            if (presses >= 5) {
                sat_test_chime();
                if (portal_active()) {
                    portal_stop(1);
                } else {
                    portal_start(1);
                }
                led_update();
                publish_web_snapshot();
            } else if (presses == 1) {
                if (!sendspin_button())
                    action_button();
            } else if (presses == 2) {
                sendspin_skip(1);
            } else if (presses >= 3) {
                sendspin_skip(-1);
            }
        }
        if (deadline && now >= deadline)
            on_deadline();
        if (led_rgb_apply_at && now >= led_rgb_apply_at) {
            led_rgb_apply_at = 0;
            if (led_solid_active && state == ST_IDLE && !cfg.led_night_mode && !ringing) {
                lp5523_stop_engines();
                lp5523_apply_rgb(cfg.led_ring_r, cfg.led_ring_g, cfg.led_ring_b);
                if (led_rgb_reapply_left > 1) {
                    led_rgb_reapply_left--;
                    led_rgb_apply_at = now + (led_rgb_reapply_left == 2 ? 300 : 450);
                } else {
                    led_rgb_reapply_left = 0;
                }
            } else {
                led_rgb_reapply_left = 0;
            }
        }
        if (ringing && now >= ring_until)
            ring_stop();
        if (mute_want >= 0 && now >= mute_want_until) {
            logw("buttond did not turn the microphones %s", mute_want ? "off" : "on");
            mute_want = -1;
            api_mute_state();   /* the switch in Home Assistant goes back */
        }
        if (ota_poll_dirty()) {
            api_update_state();
            publish_web_snapshot();
        }
        if (bt_presence_poll_dirty()) {
            api_bt_presence_states();
            publish_web_snapshot();
        }
        if (ota_restart_wanted()) {
            logi("ota: exiting for supervised restart into upgraded binary");
            break;
        }
        if (now >= next_house) {
            int was_portal = portal_active();
            next_house = now + 1000;
            api_housekeeping();
            ota_tick(now);
            alarms_tick();
            portal_tick(now);
            if (portal_active() != was_portal)
                led_update();
            publish_web_snapshot();
        }
        if (model_check_at && now >= model_check_at && state == ST_IDLE)
            model_check();
        if (now >= next_probe && state == ST_IDLE) {   /* the probes can block briefly */
            next_probe = now + 10000;
            probe_services();
        }
    }

    /* Leave the device quiet and dark. */
    bt_presence_stop();
    ble_proxy_stop();
    portal_stop(0);
    web_stop();
    if (vol_save_seen || atomic_load(&vol_dirty))
        state_save();
    player_stop();
    led_solid_active = 0;
    ledd_set_paused(0);
    strcopy(led_current, sizeof(led_current), "");
    lp5523_apply_rgb(0, 0, 0);
    if (cfg.led_idle[0])
        bus_set_str(SVC_LEDD, "Pattern", cfg.led_idle);
    if (want_reboot) {
        logi("rebooting system");
        sync();
        if (system("/sbin/reboot") != 0)
            logw("reboot command failed");
    }
    logi("exiting");
    if (ota_restart_wanted())
        return 42;
    return quit ? 0 : 1;
}
