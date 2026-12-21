/*
 * echo-satellite: Home Assistant voice satellite for the Amazon Echo gen 1
 * running echoroot. See README.md in this directory.
 */
#ifndef SAT_H
#define SAT_H

#include <stddef.h>
#include <stdint.h>

#define SAT_VERSION "0.5.1"
#define ESPHOME_VERSION "2026.11.0"   /* release line of the api.proto we follow */

/* ---- util.c ----------------------------------------------------------- */

enum { LOG_ERR_ = 0, LOG_WARN_, LOG_INFO_, LOG_DEBUG_ };
extern int log_level;
void log_init(int use_syslog);
void logmsg(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define loge(...) logmsg(LOG_ERR_, __VA_ARGS__)
#define logw(...) logmsg(LOG_WARN_, __VA_ARGS__)
#define logi(...) logmsg(LOG_INFO_, __VA_ARGS__)
#define logd(...) logmsg(LOG_DEBUG_, __VA_ARGS__)

uint64_t now_ms(void);                       /* monotonic */
void strcopy(char *dst, size_t cap, const char *src);

/* ---- config ----------------------------------------------------------- */

struct config {
    char name[32];             /* ESPHome unique node name (e.g. echo-39d2) */
    char name_file[128];       /* persisted automatically chosen name */
    char alias[64];            /* optional user alias (display name & .local hostname) */
    int friendly_name_explicit;
    char friendly_name[121];
    char iface[16];            /* interface whose MAC identifies the device */
    char mac[18];
    int port;
    char allow[256];           /* client addresses allowed to connect; empty: any */
    char mdns_file[128];       /* avahi service file to write; empty: none */

    char mic_shm[64];
    char pulse_server[128];    /* empty: libpulse default */
    char pulse_sink[64];       /* empty: default sink */
    int tts_rate;              /* sample rate requested from Home Assistant */
    int tls_insecure;

    char locale[16];           /* wake-word model locale, e.g. en-US */
    char wake_word[16];        /* default wake word id */
    char state_file[128];
    char model_dir[128];       /* asrd's wake-word models; empty: do not store the choice */
    char asr_restart_cmd[128]; /* run when asrd has to be restarted to load a model */
    int asr_runtime_switch;    /* try asrd's WWModel property before restarting it */

    int mic_gain_db;           /* applied to the microphone samples before sending */
    int noise_suppression;     /* passed to Home Assistant with each request */
    int auto_gain;
    double volume_multiplier;
    int even_volume;           /* even volume steps: mixer at a curve point, PCM gain takes the rest */

    int start_timeout_ms;      /* request sent -> Home Assistant accepts */
    int listen_timeout_ms;     /* streaming microphone */
    int think_timeout_ms;      /* end of speech -> response */
    int conversation_timeout_s;
    int ring_seconds;          /* how long a finished timer rings */
    int ring_gap_ms;

    char led_idle[48], led_wake[48], led_listening[48], led_thinking[48];
    char led_speaking[48], led_error[48], led_timer[48], led_muted[48];
    int led_brightness;          /* 0..100 hardware LP5523 current scaling */
    int led_night_mode;          /* 1 = force all ring LEDs off (except alarms) */
    int led_ring_on;             /* 1 = persistent user ring light (RGB or effect) */
    int led_ring_r, led_ring_g, led_ring_b; /* 0..255 solid RGB color */
    char led_ring_effect[48];    /* "None" for solid RGB, or stock ledd animation */

    char sound_wake[160], sound_done[160], sound_error[160];
    char sound_timer[160], sound_mute[160], sound_unmute[160];

    /* Sendspin (Music Assistant) music player */
    int sendspin;
    int sendspin_port;
    char sendspin_state_dir[128];
    int sendspin_duck_gain_db;
    int sendspin_output_latency_ms;
    int sendspin_unpaired;       /* -1: keep the state file, 0/1: force */
    char sendspin_codecs[64];

    /* Built-in Web UI, OTA self-updater, local alarms, LED studio, room monitor */
    int web_port;                /* HTTP port for built-in Web UI (0 disables) */
    char web_token[96];          /* optional bearer/query token for API endpoints */
    char wpa_conf[128];          /* wpa_supplicant.conf path managed by Web UI */
    char led_dir[128];           /* directory of stock .animation files */
    char led_monitor[48];        /* LED pattern while room audio monitor streams */
    char alarms_file[128];       /* persisted standalone local alarms */
    int room_stream;             /* opt-in room audio monitor (0 = off by default) */

    char ota_manifest_url[512];  /* GitHub Releases manifest.json URL */
    int ota_check_hours;         /* periodic update check interval (0 = manual only) */
    char ota_binary_path[160];   /* path to installed echo-satellite binary */
    char ota_trial_file[160];    /* trial rollback marker shared with S60satellite */
    int ota_trial_commit_s;      /* healthy uptime seconds before committing trial */

    /* Captive portal Wi-Fi fallback & Home Assistant BLE Proxy (v0.4.0) */
    int captive_portal;          /* 1 = start Echo-Setup-XXXX AP if Wi-Fi offline */
    int captive_portal_timeout_s;/* seconds without IPv4 before starting AP (default 90) */
    int ble_proxy;               /* 1 = expose ESPHome BLE advertisement proxy on hci0 */
    int bt_presence;             /* 1 = periodic Classic BT room presence tracker */
    int bt_presence_interval_s;  /* probe interval in seconds (default 20) */
    int bt_presence_away_misses; /* consecutive misses before Away (default 3) */
    char bt_presence_file[128];  /* persisted tracked Classic BT MACs */
};
extern struct config cfg;

/* ---- pb.c: minimal protobuf ------------------------------------------- */

struct pbuf {
    uint8_t *p;
    size_t len, cap;
};
void pb_reset(struct pbuf *b);
void pb_free(struct pbuf *b);
void pb_raw(struct pbuf *b, const void *data, size_t len);
void pb_varint(struct pbuf *b, uint64_t v);
void pb_uint(struct pbuf *b, int field, uint64_t v);         /* omitted if 0 */
void pb_sint32(struct pbuf *b, int field, int32_t v);        /* ZigZag varint, omitted if 0 */
void pb_str(struct pbuf *b, int field, const char *s);       /* omitted if empty */
void pb_bytes(struct pbuf *b, int field, const void *d, size_t len);
void pb_fixed32(struct pbuf *b, int field, uint32_t v);      /* always written */
void pb_float(struct pbuf *b, int field, float v);           /* omitted if 0 */
void pb_sub(struct pbuf *b, int field, const struct pbuf *sub);

struct pbr {
    const uint8_t *p, *end;
};
struct pbfield {
    uint32_t num;
    int wire;               /* 0 varint, 1 fixed64, 2 bytes, 5 fixed32 */
    uint64_t v;             /* varint or fixed value */
    const uint8_t *data;    /* wire type 2 */
    size_t len;
};
int pb_read_varint(struct pbr *r, uint64_t *v);
int pb_next(struct pbr *r, struct pbfield *f);  /* 1 field, 0 end, -1 error */
void pb_field_str(const struct pbfield *f, char *dst, size_t cap);

/* ---- mic.c: DSP output ring (/BMicsOut.shm) ---------------------------- */

int mic_open(void);
int mic_seek(uint64_t seq);      /* start reading at sample sequence number */
void mic_seek_now(void);
int mic_read(int16_t *buf, int max_samples);   /* samples read, 0 if none */
int mic_monitor_start(void);     /* independent reader handle for opt-in room stream */
int mic_monitor_read(int16_t *buf, int max_samples);
void mic_set_gain_db(int db);

/* ---- bus.c: D-Bus system bus (Amazon "lipc") --------------------------- */

#define SVC_ASR     "com.doppler.asr"
#define SVC_LEDD    "com.doppler.ledd"
#define SVC_BUTTOND "com.doppler.buttond"
#define SVC_AUDIOD  "com.doppler.audiod"
#define SVC_BTMD    "com.doppler.btmd.bluetooth"

int bus_init(void);
int bus_fd(void);
int bus_dispatch(void);          /* -1 if the bus connection was lost */
void bus_set_str(const char *svc, const char *prop, const char *val);
void bus_bluez_discoverable(int on);   /* set BlueZ Adapter.Discoverable */
void bus_bluez_set_name(const char *name);  /* set BlueZ Adapter.Name */
void bus_set_int(const char *svc, const char *prop, int val);
int bus_get_int(const char *svc, const char *prop, int *out);
int bus_get_str(const char *svc, const char *prop, char *out, size_t cap);

/* ---- player.c: playback thread ----------------------------------------- */

enum { PLAYER_STARTED = 1, PLAYER_FINISHED = 2 };
enum { PLAY_OK = 0, PLAY_FAILED = 1, PLAY_CANCELLED = 2 };
#define PLAYER_MAX_ITEMS 3

int player_init(void);           /* returns fd that becomes readable on events */
unsigned player_play(const char *const *items, int n, int loop, int gap_ms);
void player_stop(void);
int player_next_event(unsigned *job, int *what, int *status);

/* ---- api.c: ESPHome native API server ---------------------------------- */

struct pollfd;
int api_init(void);
int api_poll_prepare(struct pollfd *fds, int max);
void api_poll_handle(struct pollfd *fds, int n);
void api_housekeeping(void);
int api_voice_client(void);      /* 1 if Home Assistant is subscribed */

void api_va_request(int start, const char *conversation_id, const char *wake_word_phrase);
int api_va_ready(void);          /* 0 while the connection is backed up */
void api_va_audio(const int16_t *samples, int n);
void api_va_announce_finished(int success);
void api_media_state(void);
void api_mute_state(void);       /* tell Home Assistant the "Mute" switch's state */
void api_ring_state(void);       /* ... and the "Timer ringing" sensor's */
void api_sendspin_state(void);   /* ... and the Sendspin unpaired switch / pairing token */
void api_bluetooth_state(void);  /* ... and the Bluetooth discoverable switch */
void api_update_state(void);     /* ... and the OTA firmware Update entity */
void api_room_stream_state(void);/* ... and the opt-in Room monitor switch */
void api_light_state(void);      /* ... and the RGB LED Ring light entity */
void api_config_states(void);    /* ... and config numbers/selects/switches */
struct ble_adv;
void api_ble_advertisements(const struct ble_adv *advs, int n);
void api_ble_scanner_state(void);
void api_bt_presence_states(void);
int  api_ip_in_cidr(const char *ip, const char *cidr);
int  api_host_matches_allow(const char *peer_ip, const char *allow_list);

/* ---- main.c: callbacks into the state machine -------------------------- */

struct va_kv {
    char name[32];
    char value[1024];
};

/* from api.c */
void sat_voice_client_changed(int subscribed);
void sat_va_response(int error);
void sat_va_event(int type, const struct va_kv *kv, int n);
void sat_va_timer(int event, const char *id, const char *name, unsigned total, unsigned left, int active);
void sat_va_announce(const char *media_id, const char *text, const char *preannounce, int start_conversation);
void sat_set_wake_word(const char *id);
const char *sat_wake_word_id(void);
void sat_media_command(int has_command, int command, int has_volume, float volume,
                       int has_url, const char *url, int announcement);
int sat_media_state(float *volume, int *muted);   /* returns MediaPlayerState */
int sat_mic_muted(void);
void sat_mute_command(int muted);                 /* Home Assistant's "Mute" switch */
int sat_ringing(void);
void sat_stop_ringing(void);                      /* Home Assistant's "Stop ringing" button */
void sat_bluetooth_pairing(void);                 /* Home Assistant's "Bluetooth pairing" button */
void sat_bluetooth_set_discoverable(int on);      /* Home Assistant's "Bluetooth discoverable" switch */
int sat_bluetooth_discoverable(void);
void sat_bluetooth_pairing_changed(int pairing);  /* btmd PairingModeChanged signal */
void sat_sendspin_unpaired(int on);               /* Home Assistant's "Sendspin unpaired" switch */
void sat_update_command(int cmd);                 /* Home Assistant's "Firmware" Update entity (1=update, 2=check) */
void sat_room_stream_command(int on);             /* Home Assistant's "Room monitor" switch */
int  sat_room_stream_enabled(void);
void sat_light_state(int *on, int *brightness, int *r, int *g, int *b, char *effect, size_t ecap);
void sat_light_command(int has_state, int on, int has_brightness, int brightness,
                       int has_rgb, int r, int g, int b, int has_effect, const char *effect);
int  sat_night_mode(void);
void sat_set_night_mode(int on);
int  sat_led_brightness(void);
void sat_set_led_brightness(int pct);
void sat_set_mic_gain(int db);
void sat_set_duck_gain(int db);
void sat_set_even_volume(int on);
int  sat_wake_sound_enabled(void);
void sat_set_wake_sound(int on);
void sat_set_led_idle(const char *pat);
void sat_test_chime(void);
void sat_request_restart(void);
void sat_request_reboot(void);
void sat_ble_subscribe(int subscribed);
void sat_ble_set_mode(int mode);
void sat_ble_set_enabled(int on);
int  sat_ble_enabled(void);
int  sat_ble_state(void);
int  sat_ble_mode(void);
const char *sat_ble_mac(void);
void sat_set_bt_presence_enabled(int on);
const char *sat_config_path(void);

struct local_alarm;
void sat_local_alarm_fired(const struct local_alarm *alarm);
void sat_recent_logs(char *out, size_t cap);

struct wake_word {
    const char *id, *phrase, *model;
};
extern const struct wake_word wake_words[];
extern const int n_wake_words;

/* from bus.c */
void sat_keyword(uint64_t stream_start, uint64_t ww_begin, uint64_t ww_end);
void sat_local_command(const char *cmd);
void sat_asr_ready(int ready);
void sat_button(const char *name, int state);
void sat_volume_changed(int volume);
void sat_audio_mute_changed(int muted);

/* from main.c for the Sendspin shims */
int sat_volume_get(void);
void sat_volume_set(int volume);
float sat_digital_gain(void);            /* software PCM gain from the even-volume curve (1.0 if off) */
int sat_volume_mix_target(int percent);  /* MainVolume point to use for a logical volume */
float sat_volume_gain(int percent);      /* software gain that completes sat_volume_mix_target() */
int sat_duck_active(void);

#include "sendspin/sendspin.h"
#endif
