/*
 * web.h: Built-in local Web UI, JSON API, Wi-Fi manager, LED ring studio,
 * local alarm manager, AirPlay/Snapcast controls, OTA trigger, and opt-in
 * room audio monitor (16 kHz WAV stream over HTTP).
 */
#ifndef WEB_H
#define WEB_H

#include <stddef.h>
#include <stdint.h>

enum web_cmd_type {
    WCMD_NONE = 0,
    WCMD_SET_VOLUME,       /* ival = 0..100 */
    WCMD_SET_SPEAKER_MUTE, /* ival = 0/1 */
    WCMD_SET_MIC_MUTE,     /* ival = 0/1 */
    WCMD_SET_WAKE_WORD,    /* sval = wake word id */
    WCMD_STOP_RINGING,
    WCMD_TEST_ALARM,
    WCMD_BT_PAIRING,
    WCMD_BT_DISCOVERABLE,  /* ival = 0/1 */
    WCMD_SENDSPIN_UNPAIRED,/* ival = 0/1 */
    WCMD_LED_PREVIEW,      /* sval = pattern name (empty = restore normal) */
    WCMD_LED_LIGHT,        /* has_state/ival, has_brightness/brightness, has_rgb/r,g,b, has_effect/sval */
    WCMD_SET_NIGHT_MODE,   /* ival = 0/1 */
    WCMD_SET_LED_BRIGHTNESS, /* ival = 0..100 */
    WCMD_PLAY_SOUND,       /* sval = sound file path */
    WCMD_NTP_SYNC,
    WCMD_SET_ROOM_STREAM,  /* ival = 0/1 */
    WCMD_ROOM_LISTENER,    /* ival = active listener count (0 or 1) */
    WCMD_OTA_CHECK,
    WCMD_OTA_INSTALL,
    WCMD_RESTART,
    WCMD_REBOOT,
    WCMD_PORTAL_START,
    WCMD_PORTAL_STOP,
    WCMD_WIFI_SAVED,
    WCMD_SET_BLE_PROXY,    /* ival = 0/1 */
    WCMD_SET_BLE_MODE,     /* ival = 0(passive)/1(active) */
    WCMD_BT_PRESENCE_EN,   /* ival = 0/1 */
    WCMD_BT_PRESENCE_SCAN, /* trigger immediate probe */
    WCMD_APPLY_CONFIG,     /* key=sval, value=sval2 */
};

struct web_cmd {
    enum web_cmd_type type;
    int ival;
    int has_state, has_brightness, has_rgb, has_effect;
    int brightness, r, g, b;
    char sval[128];
    char sval2[256];
};

struct web_snapshot {
    char name[32];
    char alias[64];
    char mdns_host[64];
    char friendly_name[121];
    char mac[18];
    char version[32];
    char state[24];
    char wake_word[16];
    char led_current[48];
    char allow[256];
    char sendspin_token[160];
    int volume;
    int speaker_muted;
    int mic_muted;
    int ringing;
    int ha_connected;
    int bt_discoverable;
    int sendspin_enabled;
    int sendspin_unpaired;
    int sendspin_linked;
    int mic_gain_db;
    int even_volume;
    int noise_suppression;
    int auto_gain;
    double volume_multiplier;
    int tts_rate;
    char locale[16];
    int sendspin_duck_gain_db;
    int sendspin_output_latency_ms;
    int start_timeout_ms, listen_timeout_ms, think_timeout_ms, conversation_timeout_s, ring_seconds;
    int ota_check_hours;
    int tls_insecure;
    int led_brightness;
    int led_night_mode;
    int led_ring_on;
    int led_ring_r, led_ring_g, led_ring_b;
    char led_ring_effect[48];
    char led_idle[48], led_wake[48], led_listening[48], led_thinking[48];
    char led_speaking[48], led_error[48], led_timer[48], led_muted[48], led_monitor[48];
    char sound_wake[160], sound_done[160], sound_error[160];
    char sound_timer[160], sound_mute[160], sound_unmute[160];
    int room_stream_enabled;
    int room_listeners;
    int airplay_running;
    int snapcast_running;
    char snapcast_host[128];
    char sys_time[48];
    long uptime_s;
    int captive_portal;
    int captive_portal_timeout_s;
    int portal_active;
    char portal_ssid[36];
    int ble_proxy_enabled;
    int ble_proxy_supported;
    int ble_proxy_state;
    int ble_proxy_mode;
    unsigned long ble_proxy_advs;
    char ble_proxy_mac[18];
    int bt_presence_enabled;
    int bt_presence_interval_s;
    int bt_presence_away_misses;
    int bt_presence_any;
    char bt_presence_names[192];
};

int  web_init(void);             /* returns pollable event fd, or -1 if disabled/error */
void web_stop(void);
int  web_next_cmd(struct web_cmd *out);
void web_update_snapshot(const struct web_snapshot *snap);
int  web_active_listeners(void);

/* Pure helpers exposed for unit testing */
int  web_json_escape(const char *src, char *dst, size_t cap);
int  web_url_decode(const char *src, char *dst, size_t cap);
int  web_form_get(const char *body, const char *key, char *dst, size_t cap);
int  web_valid_host_token(const char *s);
int  web_valid_pattern_name(const char *s);
int  web_sanitize_hostname(const char *in, char *out, size_t cap);

#endif
