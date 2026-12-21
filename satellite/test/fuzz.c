/*
 * Native fuzz of the API server's framing and message parsing, with the
 * sanitizers on. Build and run on the PC, from this directory:
 *
 *   gcc -std=gnu99 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -I.. -o fuzz fuzz.c ../api.c ../pb.c
 *   ./fuzz 60000 1          # iterations, seed: includes garbage and lying lengths
 *   ./fuzz 150000 2 deep    # mostly well-framed messages, reaches the handlers
 */
#include <arpa/inet.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "sat.h"
#include "ota.h"
struct config cfg = { .name = "fuzz", .mac = "02:00:00:00:00:01", .port = 16053, .tts_rate = 48000, .friendly_name = "F" };
int log_level = -1;
const struct wake_word wake_words[] = { { "computer", "Computer", "COMPUTER" } };
const int n_wake_words = 1;
static unsigned long calls;
void logmsg(int l, const char *f, ...) { (void)l; (void)f; }
uint64_t now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000ull + ts.tv_nsec / 1000000; }
void strcopy(char *d, size_t c, const char *s) { size_t n = strlen(s); if (n >= c) n = c - 1; memcpy(d, s, n); d[n] = 0; }
void sat_voice_client_changed(int s) { (void)s; calls++; }
void sat_va_response(int e) { (void)e; calls++; }
void sat_va_event(int t, const struct va_kv *kv, int n) { (void)t; for (int i = 0; i < n; i++) calls += strlen(kv[i].name) + strlen(kv[i].value); api_va_request(0, "", ""); }
void sat_va_timer(int e, const char *id, const char *nm, unsigned t, unsigned l, int a) { (void)e; (void)t; (void)l; (void)a; calls += strlen(id) + strlen(nm); }
void sat_va_announce(const char *m, const char *t, const char *p, int s) { (void)s; calls += strlen(m) + strlen(t) + strlen(p); api_va_announce_finished(1); }
void sat_set_wake_word(const char *id) { calls += strlen(id); }
const char *sat_wake_word_id(void) { return "computer"; }
void sat_media_command(int a, int b, int c, float v, int d, const char *u, int e) { (void)a; (void)b; (void)c; (void)v; (void)d; (void)e; calls += strlen(u); api_media_state(); }
int sat_media_state(float *v, int *m) { *v = 0.5f; *m = 0; return 1; }
int sat_mic_muted(void) { return 0; }
void sat_mute_command(int m) { calls += m; api_mute_state(); }
int sat_ringing(void) { return 1; }
void sat_stop_ringing(void) { calls++; api_ring_state(); }
void sat_bluetooth_pairing(void) { calls++; }
void sat_bluetooth_set_discoverable(int on) { calls += on; api_bluetooth_state(); }
int sat_bluetooth_discoverable(void) { return 0; }
void sat_sendspin_unpaired(int on) { calls += on; api_sendspin_state(); }
void sat_update_command(int cmd) { calls += cmd; api_update_state(); }
void sat_room_stream_command(int on) { calls += on; api_room_stream_state(); }
int sat_room_stream_enabled(void) { return 0; }
void sat_light_state(int *on, int *bri, int *r, int *g, int *b, char *eff, size_t ecap) { if (on) *on = 0; if (bri) *bri = 100; if (r) *r = 0; if (g) *g = 180; if (b) *b = 255; if (eff && ecap) strcopy(eff, ecap, "None"); }
void sat_light_command(int hs, int on, int hb, int bri, int hr, int r, int g, int b, int he, const char *eff) { (void)hs; (void)on; (void)hb; (void)bri; (void)hr; (void)r; (void)g; (void)b; (void)he; if (eff) calls += strlen(eff); api_light_state(); }
int sat_night_mode(void) { return 0; }
void sat_set_night_mode(int on) { calls += on; api_config_states(); }
int sat_led_brightness(void) { return 100; }
void sat_set_led_brightness(int pct) { calls += pct; api_config_states(); }
void sat_set_mic_gain(int db) { calls += db; api_config_states(); }
void sat_set_duck_gain(int db) { calls += db; api_config_states(); }
void sat_set_even_volume(int on) { calls += on; api_config_states(); }
int sat_wake_sound_enabled(void) { return 0; }
void sat_set_wake_sound(int on) { calls += on; api_config_states(); }
void sat_set_led_idle(const char *pat) { calls += strlen(pat); api_config_states(); }
void sat_test_chime(void) { calls++; }
void sat_request_restart(void) { calls++; }
void sat_request_reboot(void) { calls++; }
void sat_ble_subscribe(int s) { calls += (unsigned long)(s != 0); }
void sat_ble_set_mode(int m) { calls += (unsigned long)(m & 3); api_ble_scanner_state(); }
void sat_ble_set_enabled(int on) { calls += (unsigned long)(on != 0); api_config_states(); }
int  sat_ble_enabled(void) { return 1; }
int  sat_ble_state(void) { return 2; }
int  sat_ble_mode(void) { return 0; }
const char *sat_ble_mac(void) { return "02:00:00:00:00:02"; }
void sat_set_bt_presence_enabled(int on) { calls += (unsigned long)(on != 0); api_bt_presence_states(); }
int  bt_presence_any(void) { return 0; }
int  bt_presence_slot_present(int slot) { (void)slot; return 0; }
void bt_presence_slot_name(int slot, char *out, size_t cap) { snprintf(out, cap, "BT Presence %d", slot + 1); }
void bt_presence_summary(char *out, size_t cap) { strcopy(out, cap, "None"); }
int  bt_presence_enabled(void) { return 1; }
const char *sat_config_path(void) { return "/tmp/fuzz.conf"; }
void sendspin_pairing_token(char *out, size_t cap) { strcopy(out, cap, "tok"); }
int sendspin_unpaired(int set) { (void)set; return 0; }
void ota_get_status(struct ota_status *out) { memset(out, 0, sizeof(*out)); strcopy(out->current_version, sizeof(out->current_version), SAT_VERSION); }

static int client(void)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(16053) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) { perror("connect"); exit(1); }
    return fd;
}
static void pump(void)
{
    struct pollfd fds[16];
    for (int k = 0; k < 3; k++) {
        int n = api_poll_prepare(fds, 16);
        if (poll(fds, n, 0) > 0) api_poll_handle(fds, n);
    }
}
static size_t varint(uint8_t *p, uint64_t v) { size_t n = 0; do { p[n] = v & 0x7f; v >>= 7; if (v) p[n] |= 0x80; n++; } while (v); return n; }

int main(int argc, char **argv)
{
    static const int types[] = { 1, 3, 5, 6, 7, 8, 9, 11, 20, 28, 32, 33, 51, 54, 62, 65, 66, 87, 89, 91, 92, 106, 115, 118, 119, 121, 123, 127, 200 };
    unsigned iters = argc > 1 ? atoi(argv[1]) : 20000;
    uint8_t buf[70000], sink[65536];
    srand(argc > 2 ? atoi(argv[2]) : 1);
    if (api_init() < 0) return 1;
    int fd = -1;
    for (unsigned it = 0; it < iters; it++) {
        if (fd < 0) { fd = client(); pump(); uint8_t hello[] = { 0, 0, 1 }; if (argc > 3 || rand() % 4) send(fd, hello, 3, MSG_NOSIGNAL); pump(); }
        size_t n = 0;
        int mode = argc > 3 ? 2 + rand() % 8 : rand() % 10;
        if (mode == 0) {                       /* pure garbage */
            n = rand() % 64; for (size_t i = 0; i < n; i++) buf[i] = rand();
        } else {                               /* framed message, random or structured payload */
            uint8_t pl[4096]; size_t pn = 0, want = rand() % (mode == 1 ? 4000 : 80);
            while (pn < want) {
                if (mode < 5) { pl[pn++] = rand(); continue; }
                int field = 1 + rand() % 12, wire = (int[]){ 0, 2, 5, 0, 2, 1 }[rand() % 6];
                pn += varint(pl + pn, (field << 3) | wire);
                if (wire == 0) pn += varint(pl + pn, rand() % 3 ? rand() % 4 : ((uint64_t)rand() << 32) | rand());
                else if (wire == 5) { memset(pl + pn, rand(), 4); pn += 4; }
                else if (wire == 1) { memset(pl + pn, rand(), 8); pn += 8; }
                else { size_t l = rand() % 5 ? rand() % 40 : rand() % 1500; if (pn + l + 3 > sizeof(pl)) l = 0; pn += varint(pl + pn, rand() % 50 ? l : l + rand() % 9);
                       for (size_t i = 0; i < l; i++) pl[pn++] = rand() % 3 ? 'a' + rand() % 26 : rand(); }
            }
            buf[n++] = 0;
            n += varint(buf + n, (argc > 3 ? rand() % 2000 : rand() % 40) ? pn : (uint64_t)rand() * (rand() % 3));   /* sometimes a lying length */
            n += varint(buf + n, types[rand() % (sizeof(types) / sizeof(types[0]))]);
            memcpy(buf + n, pl, pn); n += pn;
        }
        size_t cut = rand() % 5 ? n : rand() % (n + 1);                                 /* sometimes split the write */
        if (send(fd, buf, cut, MSG_NOSIGNAL) < 0) { close(fd); fd = -1; continue; }
        pump();
        if (cut < n && send(fd, buf + cut, n - cut, MSG_NOSIGNAL) < 0) { close(fd); fd = -1; continue; }
        pump();
        while (recv(fd, sink, sizeof(sink), MSG_DONTWAIT) > 0) ;
        char c; if (recv(fd, &c, 1, MSG_DONTWAIT | MSG_PEEK) == 0 || rand() % 300 == 0) { close(fd); fd = -1; pump(); }
        if (rand() % 50 == 0) api_housekeeping();
    }
    printf("ok: %u iterations, %lu callback units\n", iters, calls);
    return 0;
}
