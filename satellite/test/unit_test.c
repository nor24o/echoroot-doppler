/*
 * Comprehensive host unit & integration tests for echoroot-doppler extensions:
 *   - OTA manifest parsing, semver comparison, ELF header validation, SHA-256,
 *     and end-to-end HTTP download + atomic backup/swap + trial marker creation.
 *   - Standalone local alarms: persistence, one-shot auto-disable, weekday
 *     bitmask matching, and same-minute deduplication.
 *   - Built-in Web UI: JSON escaping, URL/form decoding, validation, live HTTP
 *     API endpoints, auth token enforcement, and room audio privacy gates.
 *   - ESPHome Update entity (116/117/118) & Room monitor switch framing.
 *
 * Build & run on Linux:
 *   gcc -std=gnu11 -D_GNU_SOURCE -DOTA_ALLOW_NATIVE_ELF -g -O1 \
 *       -Wall -Wextra -Wshadow -Wformat=2 -Werror \
 *       -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -I.. -o unit_test unit_test.c ../ota.c ../alarms.c ../web.c \
 *       ../api.c ../pb.c ../sendspin/hash.c -lcurl -lpthread
 */
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "sat.h"
#include "ota.h"
#include "alarms.h"
#include "web.h"
#include "portal.h"
#include "ble_proxy.h"
#include "bt_presence.h"
#include "sendspin/hash.h"

/* ---- test stubs for main.c / mic.c / sendspin --------------------------- */

struct config cfg = {
    .name = "echo-test",
    .friendly_name = "Echo Test",
    .iface = "lo",
    .mac = "02:EC:40:00:00:99",
    .port = 16054,
    .tts_rate = 48000,
    .web_port = 18084,
    .ota_check_hours = 0,
    .ota_trial_commit_s = 120,
    .captive_portal = 1,
    .captive_portal_timeout_s = 90,
    .ble_proxy = 1,
};

int log_level = LOG_WARN_;
const struct wake_word wake_words[] = { { "alexa", "Alexa", "ALEXA" } };
const int n_wake_words = 1;

static int got_update_cmd;
static int got_room_cmd = -1;
static int got_alarm_fired;
static int got_light_on = -1, got_light_bri = -1, got_light_r = -1, got_light_g = -1, got_light_b = -1;
static char got_light_eff[48];
static int got_night_mode = -1, got_mic_gain = -99, got_duck_gain = -1, got_even_vol = -1, got_wake_sound = -1;
static int got_test_chime, got_restart, got_reboot;
static int got_ble_sub = -1, got_ble_mode = 0, got_ble_enabled = 1;
static char got_ww[32] = "alexa", got_led_idle[48] = "off";

void logmsg(int level, const char *fmt, ...)
{
    if (level > log_level)
        return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

void strcopy(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

int  mic_monitor_start(void) { return 0; }
int  mic_monitor_read(int16_t *buf, int max_samples) { (void)buf; (void)max_samples; return 0; }
void sat_voice_client_changed(int s) { (void)s; }
void sat_va_response(int e) { (void)e; }
void sat_va_event(int t, const struct va_kv *kv, int n) { (void)t; (void)kv; (void)n; }
void sat_va_timer(int e, const char *id, const char *nm, unsigned t, unsigned l, int a) { (void)e; (void)id; (void)nm; (void)t; (void)l; (void)a; }
void sat_va_announce(const char *m, const char *t, const char *p, int s) { (void)m; (void)t; (void)p; (void)s; }
void sat_set_wake_word(const char *id) { strcopy(got_ww, sizeof(got_ww), id); }
const char *sat_wake_word_id(void) { return got_ww; }
void sat_media_command(int a, int b, int c, float v, int d, const char *u, int e) { (void)a; (void)b; (void)c; (void)v; (void)d; (void)u; (void)e; }
int  sat_media_state(float *v, int *m) { *v = 0.5f; *m = 0; return 1; }
int  sat_mic_muted(void) { return 0; }
void sat_mute_command(int m) { (void)m; }
int  sat_ringing(void) { return 0; }
void sat_stop_ringing(void) {}
void sat_bluetooth_pairing(void) {}
void sat_bluetooth_set_discoverable(int on) { (void)on; }
int  sat_bluetooth_discoverable(void) { return 0; }
void sat_sendspin_unpaired(int on) { (void)on; }
void sat_update_command(int cmd) { got_update_cmd = cmd; }
void sat_room_stream_command(int on) { got_room_cmd = on; }
int  sat_room_stream_enabled(void) { return got_room_cmd > 0; }
void sat_light_state(int *on, int *bri, int *r, int *g, int *b, char *eff, size_t ecap)
{
    if (on) *on = got_light_on > 0;
    if (bri) *bri = got_light_bri >= 0 ? got_light_bri : 100;
    if (r) *r = got_light_r >= 0 ? got_light_r : 0;
    if (g) *g = got_light_g >= 0 ? got_light_g : 180;
    if (b) *b = got_light_b >= 0 ? got_light_b : 255;
    if (eff && ecap) strcopy(eff, ecap, got_light_eff[0] ? got_light_eff : "None");
}
void sat_light_command(int hs, int on, int hb, int bri, int hr, int r, int g, int b, int he, const char *eff)
{
    if (hs) got_light_on = on;
    if (hb) got_light_bri = bri;
    if (hr) { got_light_r = r; got_light_g = g; got_light_b = b; }
    if (he && eff) strcopy(got_light_eff, sizeof(got_light_eff), eff);
}
int  sat_night_mode(void) { return got_night_mode > 0; }
void sat_set_night_mode(int on) { got_night_mode = on; }
int  sat_led_brightness(void) { return got_light_bri >= 0 ? got_light_bri : 100; }
void sat_set_led_brightness(int pct) { got_light_bri = pct; }
void sat_set_mic_gain(int db) { got_mic_gain = db; }
void sat_set_duck_gain(int db) { got_duck_gain = db; }
void sat_set_even_volume(int on) { got_even_vol = on; }
int  sat_wake_sound_enabled(void) { return got_wake_sound > 0; }
void sat_set_wake_sound(int on) { got_wake_sound = on; }
void sat_set_led_idle(const char *pat) { strcopy(got_led_idle, sizeof(got_led_idle), pat); }
void sat_test_chime(void) { got_test_chime++; }
void sat_request_restart(void) { got_restart++; }
void sat_request_reboot(void) { got_reboot++; }
void sat_ble_subscribe(int subscribed) { got_ble_sub = subscribed; }
void sat_ble_set_mode(int mode) { got_ble_mode = mode; api_ble_scanner_state(); }
void sat_ble_set_enabled(int on) { got_ble_enabled = on ? 1 : 0; api_config_states(); }
int  sat_ble_enabled(void) { return got_ble_enabled; }
int  sat_ble_state(void) { return got_ble_sub > 0 ? BLE_SCANNER_RUNNING : BLE_SCANNER_IDLE; }
int  sat_ble_mode(void) { return got_ble_mode; }
const char *sat_ble_mac(void) { return "02:EC:40:00:00:9A"; }
void sat_set_bt_presence_enabled(int on) { bt_presence_set_enabled(on); api_bt_presence_states(); }
const char *sat_config_path(void) { return "/tmp/echo-test-dummy.conf"; }
void sat_local_alarm_fired(const struct local_alarm *a) { (void)a; got_alarm_fired++; }
void sat_recent_logs(char *out, size_t cap) { strcopy(out, cap, "0.001 I test-log-line\n"); }
void sendspin_pairing_token(char *out, size_t cap) { strcopy(out, cap, "TEST-TOKEN"); }
int  sendspin_unpaired(int set) { (void)set; return 0; }

/* ---- helper HTTP client for testing web.c ------------------------------- */

static int http_request(int port, const char *method, const char *path,
                        const char *auth_hdr, const char *body,
                        char *resp, size_t resp_cap)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    assert(connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0);

    char req[2048];
    int n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.1\r\nHost: localhost\r\n%sContent-Length: %zu\r\n\r\n%s",
                     method, path, auth_hdr ? auth_hdr : "",
                     body ? strlen(body) : 0, body ? body : "");
    assert(send(fd, req, (size_t)n, 0) == n);

    size_t got = 0;
    while (got + 1 < resp_cap) {
        ssize_t r = recv(fd, resp + got, resp_cap - 1 - got, 0);
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    resp[got] = 0;
    close(fd);

    int status = 0;
    sscanf(resp, "HTTP/1.1 %d", &status);
    return status;
}

/* ---- minimal loopback OTA fixture server -------------------------------- */

struct ota_srv_ctx {
    int srv_fd;
    char manifest[1024];
    uint8_t binary[2048];
    size_t binary_len;
    int served;
};

static void *ota_fixture_server(void *arg)
{
    struct ota_srv_ctx *ctx = arg;
    while (ctx->served < 2) {
        int cfd = accept(ctx->srv_fd, NULL, NULL);
        if (cfd < 0)
            break;
        char req[1024];
        ssize_t n = recv(cfd, req, sizeof(req) - 1, 0);
        if (n > 0) {
            req[n] = 0;
            char hdr[256];
            if (strstr(req, "GET /manifest.json ")) {
                int hl = snprintf(hdr, sizeof(hdr),
                                  "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                  "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                                  strlen(ctx->manifest));
                (void)send(cfd, hdr, (size_t)hl, 0);
                (void)send(cfd, ctx->manifest, strlen(ctx->manifest), 0);
            } else if (strstr(req, "GET /echo-satellite.bin ")) {
                int hl = snprintf(hdr, sizeof(hdr),
                                  "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                                  "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                                  ctx->binary_len);
                (void)send(cfd, hdr, (size_t)hl, 0);
                (void)send(cfd, ctx->binary, ctx->binary_len, 0);
            }
            ctx->served++;
        }
        close(cfd);
    }
    return NULL;
}

/* ---- test suites -------------------------------------------------------- */

static void test_ota_helpers(void)
{
    assert(ota_version_newer("0.1.0", "0.2.0") == 1);
    assert(ota_version_newer("v0.2.0", "0.10.0") == 1);
    assert(ota_version_newer("0.2.0", "0.2.0") == 0);
    assert(ota_version_newer("1.0.0", "0.9.9") == 0);
    assert(ota_version_newer("0.2.0", "v0.2.1-beta") == 1);

    struct ota_manifest m;
    const char *good =
        "{\"version\":\"0.3.0\","
        "\"url\":\"https://example.com/bin\","
        "\"sha256\":\"0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef\","
        "\"summary\":\"Line 1\\nLine 2\","
        "\"release_url\":\"https://example.com/rel\"}";
    assert(ota_parse_manifest(good, &m) == 0);
    assert(!strcmp(m.version, "0.3.0"));
    assert(!strcmp(m.url, "https://example.com/bin"));
    assert(!strcmp(m.sha256, "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
    assert(!strcmp(m.summary, "Line 1\nLine 2"));

    /* Reject bad URL scheme, bad sha256 length, missing fields */
    assert(ota_parse_manifest("{\"version\":\"1\",\"url\":\"file:///etc/passwd\",\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}", &m) < 0);
    assert(ota_parse_manifest("{\"version\":\"1\",\"url\":\"https://x/a\",\"sha256\":\"deadbeef\"}", &m) < 0);
    assert(ota_parse_manifest("{\"url\":\"https://x/a\"}", &m) < 0);

    /* ELF header checks */
    uint8_t arm_elf[20] = { 0x7f,'E','L','F', 1, 1, 1, 0, 0,0,0,0,0,0,0,0, 2,0, 40,0 };
    uint8_t x86_elf[20] = { 0x7f,'E','L','F', 2, 1, 1, 0, 0,0,0,0,0,0,0,0, 2,0, 62,0 };
    uint8_t bad_elf[20] = { 'H','T','M','L' };
    assert(ota_verify_elf_header(arm_elf, sizeof(arm_elf), 1) == 0);
    assert(ota_verify_elf_header(x86_elf, sizeof(x86_elf), 1) < 0);
    assert(ota_verify_elf_header(x86_elf, sizeof(x86_elf), 0) == 0);
    assert(ota_verify_elf_header(bad_elf, sizeof(bad_elf), 0) < 0);
}

static void test_ota_end_to_end(void)
{
    char dir[] = "/tmp/echoroot_ota_test_XXXXXX";
    assert(mkdtemp(dir) != NULL);

    char bin_path[256], prev_path[256], trial_path[256];
    snprintf(bin_path, sizeof(bin_path), "%s/echo-satellite", dir);
    snprintf(prev_path, sizeof(prev_path), "%s/echo-satellite.prev", dir);
    snprintf(trial_path, sizeof(trial_path), "%s/trial", dir);

    /* Seed old installed binary */
    FILE *f = fopen(bin_path, "wb");
    assert(f != NULL);
    fputs("OLD_BINARY_CONTENT", f);
    fclose(f);

    /* Build fake new ARM32 ELF binary & compute its SHA-256 */
    struct ota_srv_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.binary_len = sizeof(ctx.binary);
    uint8_t arm_hdr[20] = { 0x7f,'E','L','F', 1, 1, 1, 0, 0,0,0,0,0,0,0,0, 2,0, 40,0 };
    memcpy(ctx.binary, arm_hdr, sizeof(arm_hdr));
    for (size_t i = sizeof(arm_hdr); i < ctx.binary_len; i++)
        ctx.binary[i] = (uint8_t)(i & 0xff);

    uint8_t digest[32];
    sha256(ctx.binary, ctx.binary_len, digest);
    char hex[65];
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        hex[i * 2] = hx[digest[i] >> 4];
        hex[i * 2 + 1] = hx[digest[i] & 0x0f];
    }
    hex[64] = 0;

    /* Bind loopback test HTTP server on ephemeral port */
    ctx.srv_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(ctx.srv_fd >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    assert(bind(ctx.srv_fd, (struct sockaddr *)&a, sizeof(a)) == 0);
    socklen_t alen = sizeof(a);
    assert(getsockname(ctx.srv_fd, (struct sockaddr *)&a, &alen) == 0);
    assert(listen(ctx.srv_fd, 4) == 0);
    int port = ntohs(a.sin_port);

    snprintf(ctx.manifest, sizeof(ctx.manifest),
             "{\"version\":\"9.9.9\",\"url\":\"http://127.0.0.1:%d/echo-satellite.bin\","
             "\"sha256\":\"%s\",\"summary\":\"Test OTA\",\"release_url\":\"https://example.com\"}",
             port, hex);

    pthread_t th;
    assert(pthread_create(&th, NULL, ota_fixture_server, &ctx) == 0);

    snprintf(cfg.ota_manifest_url, sizeof(cfg.ota_manifest_url), "http://127.0.0.1:%d/manifest.json", port);
    strcopy(cfg.ota_binary_path, sizeof(cfg.ota_binary_path), bin_path);
    strcopy(cfg.ota_trial_file, sizeof(cfg.ota_trial_file), trial_path);
    ota_init();
    ota_check_async();

    struct ota_status st;
    for (int i = 0; i < 100; i++) {
        ota_get_status(&st);
        if (st.checked && !st.checking)
            break;
        usleep(20000);
    }
    assert(st.checked == 1);
    assert(st.update_available == 1);
    assert(!strcmp(st.latest_version, "9.9.9"));

    ota_install_async();
    for (int i = 0; i < 150; i++) {
        if (ota_restart_wanted())
            break;
        usleep(20000);
    }
    pthread_join(th, NULL);
    close(ctx.srv_fd);

    assert(ota_restart_wanted() == 1);
    assert(access(prev_path, R_OK) == 0);
    assert(access(trial_path, R_OK) == 0);

    char installed_hex[65];
    assert(ota_sha256_file(bin_path, installed_hex) == 0);
    assert(!strcmp(installed_hex, hex));

    unlink(bin_path);
    unlink(prev_path);
    unlink(trial_path);
    rmdir(dir);
}

static void test_alarms(void)
{
    char path[] = "/tmp/echoroot_alarms_test_XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    unlink(path);

    alarms_init(path);
    int id1 = alarms_add(7, 30, 0, 1, "One-shot", "", "");
    int id2 = alarms_add(8, 15, (1 << 1) | (1 << 3), 1, "MonWed", "/tmp/a.wav", "ready_timer");
    assert(id1 > 0 && id2 > 0 && id2 > id1);

    /* Reload from disk and verify persistence */
    alarms_init(path);
    struct local_alarm list[8];
    assert(alarms_list(list, 8) == 2);
    assert(list[0].hour == 7 && list[0].minute == 30 && list[0].days == 0);
    assert(list[1].hour == 8 && list[1].minute == 15 && !strcmp(list[1].label, "MonWed"));

    /* Fire one-shot alarm and verify it auto-disables */
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = 126; t.tm_yday = 100; t.tm_wday = 2; t.tm_hour = 7; t.tm_min = 30;
    struct local_alarm fired;
    assert(alarms_check_time(&t, &fired) == 1);
    assert(fired.id == id1);
    assert(alarms_check_time(&t, &fired) == 0); /* auto-disabled */

    /* Recurring Mon/Wed alarm: Tuesday (wday=2) must NOT fire, Wednesday (wday=3) MUST fire once */
    t.tm_hour = 8; t.tm_min = 15; t.tm_wday = 2;
    assert(alarms_check_time(&t, &fired) == 0);
    t.tm_wday = 3; t.tm_yday = 101;
    assert(alarms_check_time(&t, &fired) == 1);
    assert(fired.id == id2);
    assert(alarms_check_time(&t, &fired) == 0); /* same minute dedup */

    assert(alarms_set_enabled(id2, 0) == 0);
    assert(alarms_delete(id1) == 0);
    assert(alarms_list(list, 8) == 1);
    unlink(path);
}

static void test_web_ui(void)
{
    char dst[128];
    web_json_escape("a\"b\\c\nd", dst, sizeof(dst));
    assert(!strcmp(dst, "a\\\"b\\\\c\\nd"));

    web_url_decode("hello+world%21%2Ftest", dst, sizeof(dst));
    assert(!strcmp(dst, "hello world!/test"));

    assert(web_form_get("a=1&ssid=My+WiFi&psk=abc%2B123", "ssid", dst, sizeof(dst)) == 0);
    assert(!strcmp(dst, "My WiFi"));
    assert(web_form_get("a=1&ssid=My+WiFi&psk=abc%2B123", "psk", dst, sizeof(dst)) == 0);
    assert(!strcmp(dst, "abc+123"));

    assert(web_valid_host_token("192.168.1.50, 10.0.0.2") == 1);
    assert(web_valid_host_token("192.168.1.1; rm -rf /") == 0);
    assert(web_valid_pattern_name("alexa_thinking") == 1);
    assert(web_valid_pattern_name("../etc/passwd") == 0);

    int wfd = web_init();
    assert(wfd >= 0);

    struct web_snapshot snap;
    memset(&snap, 0, sizeof(snap));
    strcopy(snap.name, sizeof(snap.name), "echo-test");
    strcopy(snap.version, sizeof(snap.version), SAT_VERSION);
    snap.volume = 55;
    snap.room_stream_enabled = 0;
    web_update_snapshot(&snap);

    char resp[16384];
    assert(http_request(cfg.web_port, "GET", "/", NULL, NULL, resp, sizeof(resp)) == 200);
    assert(strstr(resp, "Echo Doppler") != NULL);

    assert(http_request(cfg.web_port, "GET", "/api/status", NULL, NULL, resp, sizeof(resp)) == 200);
    assert(strstr(resp, "\"volume\":55") != NULL);

    assert(http_request(cfg.web_port, "POST", "/api/volume", NULL, "value=72", resp, sizeof(resp)) == 200);
    struct web_cmd wc;
    assert(web_next_cmd(&wc) == 1);
    assert(wc.type == WCMD_SET_VOLUME && wc.ival == 72);

    /* LED RGB + brightness + night mode endpoints */
    assert(http_request(cfg.web_port, "POST", "/api/led/light", NULL, "on=1&brightness=45&r=255&g=128&b=0&effect=None", resp, sizeof(resp)) == 200);
    assert(web_next_cmd(&wc) == 1);
    assert(wc.type == WCMD_LED_LIGHT && wc.has_state && wc.ival == 1 && wc.has_brightness && wc.brightness == 45);
    assert(wc.has_rgb && wc.r == 255 && wc.g == 128 && wc.b == 0);

    assert(http_request(cfg.web_port, "POST", "/api/led/light", NULL, "night_mode=1", resp, sizeof(resp)) == 200);
    assert(web_next_cmd(&wc) == 1);
    assert(wc.type == WCMD_SET_NIGHT_MODE && wc.ival == 1);

    assert(http_request(cfg.web_port, "GET", "/api/sounds", NULL, NULL, resp, sizeof(resp)) == 200);
    assert(strstr(resp, "\"sounds\":") != NULL);

    /* Traversal pattern & sound path must be rejected */
    assert(http_request(cfg.web_port, "POST", "/api/led/preview", NULL, "pattern=../bad", resp, sizeof(resp)) == 400);
    assert(http_request(cfg.web_port, "POST", "/api/sound/preview", NULL, "path=/tmp/../etc/passwd", resp, sizeof(resp)) == 400);

    /* Room audio stream must be blocked when disabled */
    assert(http_request(cfg.web_port, "GET", "/api/audio/stream.wav", NULL, NULL, resp, sizeof(resp)) == 403);

    /* Token enforcement */
    strcopy(cfg.web_token, sizeof(cfg.web_token), "secret123");
    assert(http_request(cfg.web_port, "GET", "/api/status", NULL, NULL, resp, sizeof(resp)) == 403);
    assert(http_request(cfg.web_port, "GET", "/api/status", "Authorization: Bearer secret123\r\n", NULL, resp, sizeof(resp)) == 200);
    cfg.web_token[0] = 0;

    web_stop();
}

static size_t put_varint(uint8_t *p, uint64_t v)
{
    size_t n = 0;
    do {
        p[n] = (uint8_t)(v & 0x7f);
        v >>= 7;
        if (v) p[n] |= 0x80;
        n++;
    } while (v);
    return n;
}

static void pump_api(void)
{
    struct pollfd fds[16];
    for (int k = 0; k < 4; k++) {
        int n = api_poll_prepare(fds, 16);
        if (poll(fds, (nfds_t)n, 10) > 0)
            api_poll_handle(fds, n);
    }
}

static void test_esphome_update_and_room_entity(void)
{
    assert(api_init() == 0);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)cfg.port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    assert(connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
    pump_api();

    /* Send Hello (1), ListEntities (11), SubscribeStates (20), UpdateCommand CHECK (118, key=0x65636809, cmd=2) */
    uint8_t req[256];
    size_t n = 0;
    req[n++] = 0; req[n++] = 0; req[n++] = 1;  /* HELLO */
    req[n++] = 0; req[n++] = 0; req[n++] = 11; /* LIST_ENTITIES */
    req[n++] = 0; req[n++] = 0; req[n++] = 20; /* SUBSCRIBE_STATES */

    uint8_t upd_pl[16];
    size_t upl = 0;
    upd_pl[upl++] = (1 << 3) | 5; /* field 1 fixed32 key = 0x65636809 */
    upd_pl[upl++] = 0x09; upd_pl[upl++] = 0x68; upd_pl[upl++] = 0x63; upd_pl[upl++] = 0x65;
    upd_pl[upl++] = (2 << 3) | 0; /* field 2 varint cmd = 2 (CHECK) */
    upd_pl[upl++] = 2;
    req[n++] = 0;
    n += put_varint(req + n, upl);
    n += put_varint(req + n, 118);
    memcpy(req + n, upd_pl, upl);
    n += upl;

    /* SwitchCommand for Room monitor (key=0x6563680a, on=1) */
    uint8_t sw_pl[16];
    size_t spl = 0;
    sw_pl[spl++] = (1 << 3) | 5;
    sw_pl[spl++] = 0x0a; sw_pl[spl++] = 0x68; sw_pl[spl++] = 0x63; sw_pl[spl++] = 0x65;
    sw_pl[spl++] = (2 << 3) | 0;
    sw_pl[spl++] = 1;
    req[n++] = 0;
    n += put_varint(req + n, spl);
    n += put_varint(req + n, 33);
    memcpy(req + n, sw_pl, spl);
    n += spl;

    /* LightCommand for LED Ring (key=0x6563680b, on=1, brightness=0.5, rgb=1,0,0.5) */
    struct pbuf lp = {0};
    pb_fixed32(&lp, 1, 0x6563680bu);
    pb_uint(&lp, 2, 1); pb_uint(&lp, 3, 1);
    pb_uint(&lp, 4, 1); pb_float(&lp, 5, 0.5f);
    pb_uint(&lp, 6, 1); pb_float(&lp, 7, 1.0f); pb_float(&lp, 8, 0.0f); pb_float(&lp, 9, 0.5f);
    req[n++] = 0;
    n += put_varint(req + n, lp.len);
    n += put_varint(req + n, 32);
    memcpy(req + n, lp.p, lp.len);
    n += lp.len;
    pb_free(&lp);

    /* NumberCommand for Mic Gain (key=0x6563680c, val=26.0) */
    struct pbuf np = {0};
    pb_fixed32(&np, 1, 0x6563680cu);
    pb_float(&np, 2, 26.0f);
    req[n++] = 0;
    n += put_varint(req + n, np.len);
    n += put_varint(req + n, 51);
    memcpy(req + n, np.p, np.len);
    n += np.len;
    pb_free(&np);

    /* SelectCommand for Wake Word (key=0x6563680f, val="computer") */
    struct pbuf selp = {0};
    pb_fixed32(&selp, 1, 0x6563680fu);
    pb_str(&selp, 2, "computer");
    req[n++] = 0;
    n += put_varint(req + n, selp.len);
    n += put_varint(req + n, 54);
    memcpy(req + n, selp.p, selp.len);
    n += selp.len;
    pb_free(&selp);

    assert(send(fd, req, n, 0) == (ssize_t)n);
    pump_api();

    uint8_t rx[8192];
    ssize_t r = recv(fd, rx, sizeof(rx), MSG_DONTWAIT);
    assert(r > 0);
    int found_upd = 0, found_room = 0, found_led = 0, found_gain = 0, found_night = 0;
    for (ssize_t i = 0; i + 15 < r; i++) {
        if (memcmp(rx + i, "firmware_update", 15) == 0) found_upd = 1;
        if (memcmp(rx + i, "room_monitor", 12) == 0) found_room = 1;
        if (memcmp(rx + i, "led_ring", 8) == 0) found_led = 1;
        if (memcmp(rx + i, "mic_gain", 8) == 0) found_gain = 1;
        if (memcmp(rx + i, "night_mode", 10) == 0) found_night = 1;
    }
    assert(found_upd == 1);
    assert(found_room == 1);
    assert(found_led == 1);
    assert(found_gain == 1);
    assert(found_night == 1);
    assert(got_update_cmd == 2);
    assert(got_room_cmd == 1);
    assert(got_light_on == 1 && got_light_bri == 50 && got_light_r == 255 && got_light_g == 0 && got_light_b == 128);
    assert(got_mic_gain == 26);
    assert(strcmp(got_ww, "computer") == 0);
    close(fd);
}

static void test_portal_and_ble_proxy(void)
{
    printf("[6/6] Captive portal helpers, BLE HCI parser, ZigZag sint32, & ESPHome BLE Proxy API...\n");

    /* Portal SSID & captive probe helpers */
    char ssid[36];
    portal_build_ssid("00:03:7f:20:a2:74", ssid, sizeof(ssid));
    assert(strcmp(ssid, "Echo-Setup-A274") == 0);
    portal_build_ssid("", ssid, sizeof(ssid));
    assert(strcmp(ssid, "Echo-Setup") == 0);
    assert(portal_is_captive_probe("/generate_204") == 1);
    assert(portal_is_captive_probe("/hotspot-detect.html") == 1);
    assert(portal_is_captive_probe("/connecttest.txt") == 1);
    assert(portal_is_captive_probe("/api/status") == 0);
    assert(portal_is_captive_probe("/") == 0);

    /* ZigZag sint32 encoding check (-65 -> 129, 0 -> omitted, 1 -> 2) */
    struct pbuf zb = {0};
    pb_sint32(&zb, 2, -65);
    assert(zb.len == 3);
    struct pbr zr = { zb.p, zb.p + zb.len };
    struct pbfield zf;
    assert(pb_next(&zr, &zf) == 1 && zf.num == 2 && zf.wire == 0 && zf.v == 129);
    pb_free(&zb);

    /* Raw HCI LE Advertising Report parsing (2 reports in one HCI event) */
    uint8_t hci_pkt[] = {
        0x04, 0x3E, 27,       /* HCI_EVENT_PKT, EVT_LE_META_EVENT, plen=27 */
        0x02,                 /* SUBEVT_LE_ADV_REPORT */
        0x02,                 /* num_reports = 2 */
        /* Report 1: public addr 11:22:33:44:55:66 (LE on wire), 3 bytes data, rssi=-65 (0xBF) */
        0x00, 0x00, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0x03, 0x02, 0x01, 0x06, 0xBF,
        /* Report 2: random addr AA:BB:CC:DD:EE:FF (LE on wire), 2 bytes data, rssi=-80 (0xB0) */
        0x03, 0x01, 0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA, 0x02, 0xAA, 0xBB, 0xB0
    };
    struct ble_adv advs[4];
    int got = ble_proxy_parse_hci_event(hci_pkt, sizeof(hci_pkt), advs, 4);
    assert(got == 2);
    assert(advs[0].address == 0x112233445566ULL);
    assert(advs[0].address_type == 0);
    assert(advs[0].rssi == -65);
    assert(advs[0].data_len == 3 && advs[0].data[0] == 0x02 && advs[0].data[2] == 0x06);
    assert(advs[1].address == 0xAABBCCDDEEFFULL);
    assert(advs[1].address_type == 1);
    assert(advs[1].rssi == -80);
    assert(advs[1].data_len == 2 && advs[1].data[1] == 0xBB);

    /* Truncated/non-LE HCI packets must safely return 0 */
    assert(ble_proxy_parse_hci_event(hci_pkt, 8, advs, 4) == 0);
    uint8_t bad_pkt[] = { 0x04, 0x0E, 0x04, 0x01, 0x0B, 0x20, 0x00 };
    assert(ble_proxy_parse_hci_event(bad_pkt, sizeof(bad_pkt), advs, 4) == 0);

    /* ESPHome API Bluetooth Proxy subscribe + raw adv batch + set mode + unsubscribe */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)cfg.port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    assert(connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0);

    uint8_t req[256];
    size_t n = 0;
    /* Hello (1) + DeviceInfo (9) + SubscribeBLEAdv (66) + SetBLEMode active (127) */
    req[n++] = 0; req[n++] = 0; req[n++] = 1;
    req[n++] = 0; req[n++] = 0; req[n++] = 9;
    req[n++] = 0; req[n++] = 0; req[n++] = 66;
    struct pbuf mp = {0};
    pb_uint(&mp, 1, 1); /* ACTIVE */
    req[n++] = 0;
    n += put_varint(req + n, mp.len);
    n += put_varint(req + n, 127);
    memcpy(req + n, mp.p, mp.len);
    n += mp.len;
    pb_free(&mp);

    assert(send(fd, req, n, 0) == (ssize_t)n);
    pump_api();
    assert(got_ble_sub == 1);
    assert(got_ble_mode == 1);

    /* Emit batched raw BLE advertisements and confirm client receives them */
    api_ble_advertisements(advs, 2);
    pump_api();

    uint8_t rx[4096];
    ssize_t r = recv(fd, rx, sizeof(rx), MSG_DONTWAIT);
    assert(r > 0);
    int found_mac = 0;
    for (ssize_t i = 0; i + 17 <= r; i++)
        if (memcmp(rx + i, "02:EC:40:00:00:9A", 17) == 0) found_mac = 1;
    assert(found_mac == 1);

    /* Unsubscribe (87) -> sat_ble_subscribe(0) */
    uint8_t unsub[3] = { 0, 0, 87 };
    assert(send(fd, unsub, 3, 0) == 3);
    pump_api();
    assert(got_ble_sub == 0);
    close(fd);
}

static void test_bt_presence(void)
{
    printf("[7/7] Classic BT room presence (MAC validation, persistence, hysteresis, summary)...\n");
    const char *path = "/tmp/echo-test-bt.tsv";
    unlink(path);

    char norm[18];
    assert(bt_presence_valid_mac("aa:bb:cc:dd:ee:ff", norm, sizeof(norm)) == 1);
    assert(strcmp(norm, "AA:BB:CC:DD:EE:FF") == 0);
    assert(bt_presence_valid_mac("11-22-33-44-55-66", norm, sizeof(norm)) == 1);
    assert(strcmp(norm, "11:22:33:44:55:66") == 0);
    assert(bt_presence_valid_mac("00:00:00:00:00:00", norm, sizeof(norm)) == 0);
    assert(bt_presence_valid_mac("not-a-mac", norm, sizeof(norm)) == 0);

    cfg.bt_presence = 1;
    cfg.bt_presence_interval_s = 20;
    cfg.bt_presence_away_misses = 3;
    bt_presence_init(path);
    assert(bt_presence_any() == 0);

    int s0 = bt_presence_add("aa:bb:cc:dd:ee:01", "Phone");
    int s1 = bt_presence_add("aa:bb:cc:dd:ee:02", "Watch");
    assert(s0 == 0 && s1 == 1);
    /* Duplicate MAC updates label without taking a new slot */
    assert(bt_presence_add("AA-BB-CC-DD-EE-01", "My Phone") == 0);

    /* Reload from disk verifies persistence */
    bt_presence_init(path);
    char dname[64];
    bt_presence_slot_name(0, dname, sizeof(dname));
    assert(strcmp(dname, "BT Presence: My Phone") == 0);

    /* Hysteresis: 1 hit -> HOME immediately; 2 misses -> still HOME; 3rd miss -> AWAY */
    assert(bt_presence_apply_probe(0, 1, "name", 1000) == 1);
    assert(bt_presence_any() == 1 && bt_presence_slot_present(0) == 1);
    char sum[128];
    bt_presence_summary(sum, sizeof(sum));
    assert(strcmp(sum, "My Phone") == 0);

    assert(bt_presence_apply_probe(0, 0, "none", 1020) == 0);
    assert(bt_presence_slot_present(0) == 1);
    assert(bt_presence_apply_probe(0, 0, "none", 1040) == 0);
    assert(bt_presence_slot_present(0) == 1);
    assert(bt_presence_apply_probe(0, 0, "none", 1060) == 1);
    assert(bt_presence_slot_present(0) == 0 && bt_presence_any() == 0);
    bt_presence_summary(sum, sizeof(sum));
    assert(strcmp(sum, "None") == 0);

    assert(bt_presence_delete("AA:BB:CC:DD:EE:02") == 0);
    assert(bt_presence_delete("AA:BB:CC:DD:EE:02") == -1);
    unlink(path);
}

static void test_hostname_alias_and_allow(void)
{
    printf("[test] Hostname sanitizer, alias & hostname/CIDR allow list...\n");

    char host[32];
    assert(web_sanitize_hostname("Living Room!", host, sizeof(host)) == 1);
    assert(strcmp(host, "living-room") == 0);
    assert(web_sanitize_hostname("  Kitchen__Echo #2  ", host, sizeof(host)) == 1);
    assert(strcmp(host, "kitchen-echo-2") == 0);
    assert(web_sanitize_hostname("Echo-39D2", host, sizeof(host)) == 1);
    assert(strcmp(host, "echo-39d2") == 0);
    assert(web_sanitize_hostname("!!!", host, sizeof(host)) == 0);
    assert(web_sanitize_hostname("", host, sizeof(host)) == 0);

    assert(web_valid_host_token("homeassistant.local, 192.168.1.0/24") == 1);
    assert(web_valid_host_token("*") == 1);
    assert(web_valid_host_token("192.168.1.13;rm -rf /") == 0);
    assert(web_valid_host_token("$(whoami)") == 0);

    assert(api_ip_in_cidr("192.168.1.13", "192.168.1.0/24") == 1);
    assert(api_ip_in_cidr("192.168.2.13", "192.168.1.0/24") == 0);
    assert(api_ip_in_cidr("10.0.5.99", "10.0.0.0/16") == 1);
    assert(api_ip_in_cidr("192.168.1.13", "192.168.1.13/32") == 1);
    assert(api_ip_in_cidr("192.168.1.14", "192.168.1.13/32") == 0);
    assert(api_ip_in_cidr("1.2.3.4", "0.0.0.0/0") == 1);
    assert(api_ip_in_cidr("192.168.1.13", "192.168.1.0/33") == 0);
    assert(api_ip_in_cidr("192.168.1.13", "192.168.1.0/-1") == 0);
    assert(api_ip_in_cidr("notanip", "192.168.1.0/24") == 0);

    assert(api_host_matches_allow("192.168.1.50", "") == 1);
    assert(api_host_matches_allow("192.168.1.50", "*") == 1);
    assert(api_host_matches_allow("192.168.1.13", "192.168.1.13") == 1);
    assert(api_host_matches_allow("192.168.1.14", "192.168.1.13") == 0);
    assert(api_host_matches_allow("192.168.1.42", "10.0.0.1, 192.168.1.0/24") == 1);
    assert(api_host_matches_allow("172.16.0.1", "10.0.0.1, 192.168.1.0/24") == 0);
    assert(api_host_matches_allow("127.0.0.1", "localhost") == 1);
    assert(api_host_matches_allow("192.0.2.99", "localhost") == 0);
}

int main(void)
{
    test_ota_helpers();
    test_ota_end_to_end();
    test_alarms();
    test_web_ui();
    test_esphome_update_and_room_entity();
    test_portal_and_ble_proxy();
    test_bt_presence();
    test_hostname_alias_and_allow();
    printf("ALL UNIT & INTEGRATION TESTS PASSED!\n");
    return 0;
}
