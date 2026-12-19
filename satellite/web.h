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
    WCMD_SET_ROOM_STREAM,  /* ival = 0/1 */
    WCMD_ROOM_LISTENER,    /* ival = active listener count (0 or 1) */
    WCMD_OTA_CHECK,
    WCMD_OTA_INSTALL,
    WCMD_RESTART,
    WCMD_REBOOT,
    WCMD_APPLY_CONFIG,     /* key=sval, value=sval2 */
};

struct web_cmd {
    enum web_cmd_type type;
    int ival;
    char sval[128];
    char sval2[256];
};

struct web_snapshot {
    char name[32];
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
    int room_stream_enabled;
    int room_listeners;
    int airplay_running;
    int snapcast_running;
    char snapcast_host[128];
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

#endif
