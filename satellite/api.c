/*
 * ESPHome native API server (plaintext framing), the subset a voice
 * satellite needs. Home Assistant connects to us on TCP port 6053.
 *
 * Written against esphome/components/api/api.proto as of 2026-11 (API 1.20).
 * We announce API 1.14: from 1.15 on clients expect DeviceCapabilities and
 * other newer messages that this server does not implement, and they keep a
 * compatibility path for older devices.
 *
 * Frame: 0x00, varint payload length, varint message type, payload.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "sat.h"
#include "ota.h"
#include "ble_proxy.h"
#include "bt_presence.h"

#define API_MAJOR 1
#define API_MINOR 14

enum {
    MSG_HELLO_REQ = 1, MSG_HELLO_RESP = 2, MSG_AUTH_REQ = 3, MSG_AUTH_RESP = 4,
    MSG_DISCONNECT_REQ = 5, MSG_DISCONNECT_RESP = 6, MSG_PING_REQ = 7, MSG_PING_RESP = 8,
    MSG_DEVICE_INFO_REQ = 9, MSG_DEVICE_INFO_RESP = 10,
    MSG_LIST_ENTITIES_REQ = 11, MSG_LIST_BINARY_SENSOR = 12, MSG_LIST_LIGHT = 15,
    MSG_LIST_SWITCH = 17, MSG_LIST_TEXT_SENSOR = 18, MSG_LIST_ENTITIES_DONE = 19,
    MSG_SUBSCRIBE_STATES = 20, MSG_BINARY_SENSOR_STATE = 21, MSG_LIGHT_STATE = 24,
    MSG_SWITCH_STATE = 26, MSG_TEXT_SENSOR_STATE = 27,
    MSG_LIGHT_COMMAND = 32, MSG_SWITCH_COMMAND = 33,
    MSG_LIST_NUMBER = 49, MSG_NUMBER_STATE = 50, MSG_NUMBER_COMMAND = 51,
    MSG_LIST_SELECT = 52, MSG_SELECT_STATE = 53, MSG_SELECT_COMMAND = 54,
    MSG_LIST_BUTTON = 61, MSG_BUTTON_COMMAND = 62,
    MSG_LIST_MEDIA_PLAYER = 63, MSG_MEDIA_PLAYER_STATE = 64, MSG_MEDIA_PLAYER_COMMAND = 65,
    MSG_SUBSCRIBE_BLE_ADV = 66, MSG_UNSUBSCRIBE_BLE_ADV = 87,
    MSG_VA_SUBSCRIBE = 89, MSG_VA_REQUEST = 90, MSG_VA_RESPONSE = 91, MSG_VA_EVENT = 92,
    MSG_BLE_RAW_ADV = 93,
    MSG_VA_AUDIO = 106, MSG_VA_TIMER = 115,
    MSG_LIST_UPDATE = 116, MSG_UPDATE_STATE = 117, MSG_UPDATE_COMMAND = 118,
    MSG_VA_ANNOUNCE = 119,
    MSG_VA_ANNOUNCE_FINISHED = 120, MSG_VA_CONFIG_REQ = 121, MSG_VA_CONFIG_RESP = 122,
    MSG_VA_SET_CONFIG = 123,
    MSG_BLE_SCANNER_STATE = 126, MSG_BLE_SCANNER_SET_MODE = 127,
};

#define COLOR_MODE_RGB      35
#define NUMBER_MODE_SLIDER  2
#define ENTITY_CAT_CONFIG   1
#define ENTITY_CAT_DIAG     2

/* VoiceAssistantFeature bits (aioesphomeapi model.py) */
#define VA_FEATURE_VOICE_ASSISTANT    (1 << 0)
#define VA_FEATURE_API_AUDIO          (1 << 2)
#define VA_FEATURE_TIMERS             (1 << 3)
#define VA_FEATURE_ANNOUNCE           (1 << 4)
#define VA_FEATURE_START_CONVERSATION (1 << 5)

/* MediaPlayerEntityFeature bits */
#define MP_VOLUME_SET     (1 << 2)
#define MP_VOLUME_MUTE    (1 << 3)
#define MP_PLAY_MEDIA     (1 << 9)
#define MP_VOLUME_STEP    (1 << 10)
#define MP_STOP           (1 << 12)
#define MP_BROWSE_MEDIA   (1 << 17)
#define MP_MEDIA_ANNOUNCE (1 << 20)

/* BluetoothProxyFeature bits (aioesphomeapi model.py) */
#define BLE_PROXY_PASSIVE_SCAN       (1 << 0)
#define BLE_PROXY_RAW_ADVERTISEMENTS (1 << 5)
#define BLE_PROXY_STATE_AND_MODE     (1 << 6)

#define VA_REQUEST_USE_VAD 1

/* Entity keys: Home Assistant tells entities apart by these. */
#define MEDIA_PLAYER_KEY  0x65636801u
#define MUTE_KEY          0x65636802u   /* switch: microphones off */
#define RINGING_KEY       0x65636803u   /* binary sensor: a finished timer rings */
#define STOP_RINGING_KEY  0x65636804u   /* button */
#define UNPAIRED_KEY      0x65636805u   /* switch: unpaired Sendspin servers may play */
#define TOKEN_KEY         0x65636806u   /* text sensor: Sendspin pairing token */
#define BT_PAIRING_KEY    0x65636807u   /* button: make Echo discoverable as A2DP sink */
#define BT_DISCOVERABLE_KEY 0x65636808u /* switch: Bluetooth discoverable on/off */
#define UPDATE_KEY           0x65636809u /* update: OTA firmware update entity */
#define ROOM_STREAM_KEY      0x6563680au /* switch: opt-in room audio monitor */
#define LED_RING_KEY         0x6563680bu /* light: RGB + brightness + animations */
#define MIC_GAIN_KEY         0x6563680cu /* number: mic gain dB */
#define LED_BRIGHTNESS_KEY   0x6563680du /* number: hardware LP5523 brightness % */
#define DUCK_GAIN_KEY        0x6563680eu /* number: Sendspin ducking dB */
#define WAKE_WORD_SELECT_KEY 0x6563680fu /* select: offline DSP wake word */
#define LED_IDLE_SELECT_KEY  0x65636810u /* select: idle LED animation */
#define NIGHT_MODE_KEY       0x65636811u /* switch: Night Mode (all ring LEDs off) */
#define EVEN_VOLUME_KEY      0x65636812u /* switch: even volume curve */
#define WAKE_SOUND_KEY       0x65636813u /* switch: local wake/done chimes */
#define TEST_CHIME_KEY       0x65636814u /* button: play test chime */
#define RESTART_SAT_KEY      0x65636815u /* button: restart echo-satellite */
#define REBOOT_ECHO_KEY      0x65636816u /* button: reboot Echo */
#define BLE_PROXY_KEY        0x65636817u /* switch: Home Assistant BLE proxy */
#define BT_PRESENCE_ANY_KEY  0x65636820u /* binary_sensor: any tracked Classic BT device home */
#define BT_PRESENCE_DEV_BASE 0x65636821u /* binary_sensor: tracked Classic BT slots 0..3 */
#define BT_PRESENCE_EN_KEY   0x65636825u /* switch: enable Classic BT presence scan */
#define BT_PRESENCE_LIST_KEY 0x65636826u /* text_sensor: currently home BT device names */

#define MAX_CONN 4
#define RX_MAX (64 * 1024)
#define TX_LIMIT (1024 * 1024)       /* a client this far behind is dropped */
#define TX_AUDIO_LIMIT (128 * 1024)  /* microphone audio waits in the ring instead */
#define PING_AFTER_MS 60000
#define DEAD_AFTER_MS 150000

struct conn {
    int fd;
    char peer[64];
    uint8_t *rx;
    size_t rx_len;
    struct pbuf tx;
    size_t tx_off;
    int hello, states, ble_sub, closing;
    uint64_t last_rx, last_ping;
};

static int listen_fd = -1;
static struct conn conns[MAX_CONN];
static struct conn *voice;           /* the connection subscribed to the voice assistant */
static struct pbuf scratch, scratch2;

static void conn_close(struct conn *c, const char *why)
{
    if (c->fd < 0)
        return;
    logi("api: %s disconnected (%s)", c->peer, why);
    close(c->fd);
    c->fd = -1;
    /* rx is kept for the next client in this slot: a caller further up the
     * stack may still be parsing a message out of it. */
    pb_free(&c->tx);
    c->tx_off = 0;
    int had_ble = c->ble_sub;
    c->ble_sub = 0;
    if (voice == c) {
        voice = NULL;
        sat_voice_client_changed(0);
    }
    if (had_ble) {
        int any = 0;
        for (int i = 0; i < MAX_CONN; i++)
            if (conns[i].fd >= 0 && conns[i].ble_sub)
                any = 1;
        if (!any)
            sat_ble_subscribe(0);
    }
}

static void conn_flush(struct conn *c)
{
    while (c->fd >= 0 && c->tx_off < c->tx.len) {
        ssize_t n = send(c->fd, c->tx.p + c->tx_off, c->tx.len - c->tx_off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            conn_close(c, strerror(errno));
            return;
        }
        c->tx_off += (size_t)n;
    }
    if (c->fd >= 0) {
        c->tx.len = 0;
        c->tx_off = 0;
        if (c->closing)
            conn_close(c, "closed by request");
    }
}

static void conn_send(struct conn *c, int type, const struct pbuf *payload)
{
    uint8_t zero = 0;

    if (!c || c->fd < 0)
        return;
    if (c->tx.len - c->tx_off > TX_LIMIT) {
        conn_close(c, "send queue overflow");
        return;
    }
    if (c->tx_off > 65536) {   /* partly sent: drop the part that is gone */
        memmove(c->tx.p, c->tx.p + c->tx_off, c->tx.len - c->tx_off);
        c->tx.len -= c->tx_off;
        c->tx_off = 0;
    }
    pb_raw(&c->tx, &zero, 1);
    pb_varint(&c->tx, payload ? payload->len : 0);
    pb_varint(&c->tx, (uint64_t)type);
    if (payload)
        pb_raw(&c->tx, payload->p, payload->len);
    conn_flush(c);
}

/* ---- outgoing messages -------------------------------------------------- */

static void send_hello(struct conn *c)
{
    pb_reset(&scratch);
    pb_uint(&scratch, 1, API_MAJOR);
    pb_uint(&scratch, 2, API_MINOR);
    pb_str(&scratch, 3, "echo-satellite " SAT_VERSION);
    pb_str(&scratch, 4, cfg.name);
    conn_send(c, MSG_HELLO_RESP, &scratch);
}

static void send_device_info(struct conn *c)
{
    pb_reset(&scratch);
    pb_str(&scratch, 2, cfg.name);
    pb_str(&scratch, 3, cfg.mac);
    pb_str(&scratch, 4, ESPHOME_VERSION);
    pb_str(&scratch, 5, __DATE__ ", " __TIME__);
    pb_str(&scratch, 6, "Amazon Echo (1st generation)");
    pb_str(&scratch, 8, "echoroot.echo-satellite");
    pb_str(&scratch, 9, SAT_VERSION);
    if (cfg.web_port > 0)
        pb_uint(&scratch, 10, (uint64_t)cfg.web_port);
    pb_str(&scratch, 12, "Amazon");
    pb_str(&scratch, 13, cfg.friendly_name);
    if (sat_ble_enabled()) {
        pb_uint(&scratch, 15, BLE_PROXY_PASSIVE_SCAN | BLE_PROXY_RAW_ADVERTISEMENTS |
                                  BLE_PROXY_STATE_AND_MODE);
        pb_str(&scratch, 18, sat_ble_mac());
    }
    pb_uint(&scratch, 17, VA_FEATURE_VOICE_ASSISTANT | VA_FEATURE_API_AUDIO | VA_FEATURE_TIMERS |
                              VA_FEATURE_ANNOUNCE | VA_FEATURE_START_CONVERSATION);
    conn_send(c, MSG_DEVICE_INFO_RESP, &scratch);
}

static void add_format(struct pbuf *b, int purpose)
{
    /* What we ask Home Assistant's ffmpeg proxy and TTS to produce: WAV at
     * the speaker sink's own rate, so the Cortex-A8 neither decodes nor
     * resamples. */
    pb_reset(&scratch2);
    pb_str(&scratch2, 1, "wav");
    pb_uint(&scratch2, 2, (uint64_t)cfg.tts_rate);
    pb_uint(&scratch2, 3, 1);
    pb_uint(&scratch2, 4, (uint64_t)purpose);
    pb_uint(&scratch2, 5, 2);
    pb_sub(b, 9, &scratch2);
}

static void send_entities(struct conn *c)
{
    pb_reset(&scratch);
    pb_str(&scratch, 1, "media_player");
    pb_fixed32(&scratch, 2, MEDIA_PLAYER_KEY);
    pb_str(&scratch, 3, "Media player");
    add_format(&scratch, 0);   /* default */
    add_format(&scratch, 1);   /* announcement: also selects the TTS format */
    pb_uint(&scratch, 11, MP_VOLUME_SET | MP_VOLUME_MUTE | MP_PLAY_MEDIA | MP_VOLUME_STEP |
                              MP_STOP | MP_BROWSE_MEDIA | MP_MEDIA_ANNOUNCE);
    conn_send(c, MSG_LIST_MEDIA_PLAYER, &scratch);

    /* Switch, binary sensor and button share the first three fields; the
     * icon is field 5 for switch and button, 8 for the binary sensor. */
    pb_reset(&scratch);
    pb_str(&scratch, 1, "mute");
    pb_fixed32(&scratch, 2, MUTE_KEY);
    pb_str(&scratch, 3, "Mute");
    pb_str(&scratch, 5, "mdi:microphone-off");
    conn_send(c, MSG_LIST_SWITCH, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "sendspin_unpaired");
    pb_fixed32(&scratch, 2, UNPAIRED_KEY);
    pb_str(&scratch, 3, "Sendspin unpaired");
    pb_str(&scratch, 5, "mdi:account-arrow-right-outline");
    conn_send(c, MSG_LIST_SWITCH, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "bluetooth_discoverable");
    pb_fixed32(&scratch, 2, BT_DISCOVERABLE_KEY);
    pb_str(&scratch, 3, "Bluetooth discoverable");
    pb_str(&scratch, 5, "mdi:bluetooth");
    conn_send(c, MSG_LIST_SWITCH, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "sendspin_pairing_token");
    pb_fixed32(&scratch, 2, TOKEN_KEY);
    pb_str(&scratch, 3, "Sendspin pairing token");
    pb_str(&scratch, 5, "mdi:link-variant");
    pb_uint(&scratch, 6, 1);
    pb_uint(&scratch, 7, 2);
    conn_send(c, MSG_LIST_TEXT_SENSOR, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "timer_ringing");
    pb_fixed32(&scratch, 2, RINGING_KEY);
    pb_str(&scratch, 3, "Timer ringing");
    pb_str(&scratch, 8, "mdi:timer-alert");
    conn_send(c, MSG_LIST_BINARY_SENSOR, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "stop_ringing");
    pb_fixed32(&scratch, 2, STOP_RINGING_KEY);
    pb_str(&scratch, 3, "Stop ringing");
    pb_str(&scratch, 5, "mdi:timer-off");
    conn_send(c, MSG_LIST_BUTTON, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "bluetooth_pairing");
    pb_fixed32(&scratch, 2, BT_PAIRING_KEY);
    pb_str(&scratch, 3, "Bluetooth pairing");
    pb_str(&scratch, 5, "mdi:bluetooth-connect");
    conn_send(c, MSG_LIST_BUTTON, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "room_monitor");
    pb_fixed32(&scratch, 2, ROOM_STREAM_KEY);
    pb_str(&scratch, 3, "Room monitor");
    pb_str(&scratch, 5, "mdi:ear-hearing");
    conn_send(c, MSG_LIST_SWITCH, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "firmware_update");
    pb_fixed32(&scratch, 2, UPDATE_KEY);
    pb_str(&scratch, 3, "Firmware");
    pb_str(&scratch, 5, "mdi:package-up");
    pb_uint(&scratch, 7, ENTITY_CAT_CONFIG);
    pb_str(&scratch, 8, "firmware");
    conn_send(c, MSG_LIST_UPDATE, &scratch);

    /* LED Ring RGB + Brightness + Effects Light */
    static const char *const led_effects[] = {
        "None", "active_start", "alexa_thinking", "dialog-talk", "ready_timer",
        "zzz_rainbow", "zzz_fireflies", "zzz_overlappers", "do_not_disturb",
        "notice", "mics-off_on", "error",
    };
    pb_reset(&scratch);
    pb_str(&scratch, 1, "led_ring");
    pb_fixed32(&scratch, 2, LED_RING_KEY);
    pb_str(&scratch, 3, "LED Ring");
    for (size_t i = 0; i < sizeof(led_effects) / sizeof(led_effects[0]); i++)
        pb_str(&scratch, 11, led_effects[i]);
    pb_uint(&scratch, 12, COLOR_MODE_RGB);
    pb_str(&scratch, 14, "mdi:led-strip-variant");
    conn_send(c, MSG_LIST_LIGHT, &scratch);

    /* Config switches */
    pb_reset(&scratch);
    pb_str(&scratch, 1, "night_mode");
    pb_fixed32(&scratch, 2, NIGHT_MODE_KEY);
    pb_str(&scratch, 3, "Night mode (LEDs off)");
    pb_str(&scratch, 5, "mdi:weather-night");
    pb_uint(&scratch, 8, ENTITY_CAT_CONFIG);
    conn_send(c, MSG_LIST_SWITCH, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "even_volume");
    pb_fixed32(&scratch, 2, EVEN_VOLUME_KEY);
    pb_str(&scratch, 3, "Even volume");
    pb_str(&scratch, 5, "mdi:volume-equal");
    pb_uint(&scratch, 8, ENTITY_CAT_CONFIG);
    conn_send(c, MSG_LIST_SWITCH, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "wake_sound");
    pb_fixed32(&scratch, 2, WAKE_SOUND_KEY);
    pb_str(&scratch, 3, "Wake chime");
    pb_str(&scratch, 5, "mdi:bell-ring-outline");
    pb_uint(&scratch, 8, ENTITY_CAT_CONFIG);
    conn_send(c, MSG_LIST_SWITCH, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "ble_proxy");
    pb_fixed32(&scratch, 2, BLE_PROXY_KEY);
    pb_str(&scratch, 3, "Bluetooth proxy");
    pb_str(&scratch, 5, "mdi:bluetooth-transfer");
    pb_uint(&scratch, 8, ENTITY_CAT_CONFIG);
    conn_send(c, MSG_LIST_SWITCH, &scratch);

    /* Classic Bluetooth Room Presence sensors & switch (v0.5.0) */
    pb_reset(&scratch);
    pb_str(&scratch, 1, "bt_presence_any");
    pb_fixed32(&scratch, 2, BT_PRESENCE_ANY_KEY);
    pb_str(&scratch, 3, "BT Presence (Any)");
    pb_str(&scratch, 5, "presence");
    pb_str(&scratch, 8, "mdi:account-check");
    conn_send(c, MSG_LIST_BINARY_SENSOR, &scratch);

    for (int i = 0; i < BT_PRESENCE_MAX; i++) {
        char oid[32], dname[64];
        snprintf(oid, sizeof(oid), "bt_presence_%d", i + 1);
        bt_presence_slot_name(i, dname, sizeof(dname));
        pb_reset(&scratch);
        pb_str(&scratch, 1, oid);
        pb_fixed32(&scratch, 2, BT_PRESENCE_DEV_BASE + (uint32_t)i);
        pb_str(&scratch, 3, dname);
        pb_str(&scratch, 5, "presence");
        pb_str(&scratch, 8, "mdi:bluetooth-connect");
        conn_send(c, MSG_LIST_BINARY_SENSOR, &scratch);
    }

    pb_reset(&scratch);
    pb_str(&scratch, 1, "bt_presence_names");
    pb_fixed32(&scratch, 2, BT_PRESENCE_LIST_KEY);
    pb_str(&scratch, 3, "BT Presence Names");
    pb_str(&scratch, 5, "mdi:account-multiple");
    pb_uint(&scratch, 7, ENTITY_CAT_DIAG);
    conn_send(c, MSG_LIST_TEXT_SENSOR, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "bt_presence_scan");
    pb_fixed32(&scratch, 2, BT_PRESENCE_EN_KEY);
    pb_str(&scratch, 3, "BT Presence scan");
    pb_str(&scratch, 5, "mdi:radar");
    pb_uint(&scratch, 8, ENTITY_CAT_CONFIG);
    conn_send(c, MSG_LIST_SWITCH, &scratch);

    /* Config number sliders */
    pb_reset(&scratch);
    pb_str(&scratch, 1, "led_brightness");
    pb_fixed32(&scratch, 2, LED_BRIGHTNESS_KEY);
    pb_str(&scratch, 3, "LED brightness");
    pb_str(&scratch, 5, "mdi:brightness-6");
    pb_float(&scratch, 6, 0.0f);
    pb_float(&scratch, 7, 100.0f);
    pb_float(&scratch, 8, 1.0f);
    pb_uint(&scratch, 10, ENTITY_CAT_CONFIG);
    pb_str(&scratch, 11, "%");
    pb_uint(&scratch, 12, NUMBER_MODE_SLIDER);
    conn_send(c, MSG_LIST_NUMBER, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "mic_gain");
    pb_fixed32(&scratch, 2, MIC_GAIN_KEY);
    pb_str(&scratch, 3, "Microphone gain");
    pb_str(&scratch, 5, "mdi:microphone-settings");
    pb_float(&scratch, 6, -20.0f);
    pb_float(&scratch, 7, 48.0f);
    pb_float(&scratch, 8, 1.0f);
    pb_uint(&scratch, 10, ENTITY_CAT_CONFIG);
    pb_str(&scratch, 11, "dB");
    pb_uint(&scratch, 12, NUMBER_MODE_SLIDER);
    conn_send(c, MSG_LIST_NUMBER, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "sendspin_ducking");
    pb_fixed32(&scratch, 2, DUCK_GAIN_KEY);
    pb_str(&scratch, 3, "Voice ducking");
    pb_str(&scratch, 5, "mdi:volume-medium");
    pb_float(&scratch, 6, 0.0f);
    pb_float(&scratch, 7, 40.0f);
    pb_float(&scratch, 8, 1.0f);
    pb_uint(&scratch, 10, ENTITY_CAT_CONFIG);
    pb_str(&scratch, 11, "dB");
    pb_uint(&scratch, 12, NUMBER_MODE_SLIDER);
    conn_send(c, MSG_LIST_NUMBER, &scratch);

    /* Config selects */
    pb_reset(&scratch);
    pb_str(&scratch, 1, "wake_word_select");
    pb_fixed32(&scratch, 2, WAKE_WORD_SELECT_KEY);
    pb_str(&scratch, 3, "Wake word");
    pb_str(&scratch, 5, "mdi:account-voice");
    for (int i = 0; i < n_wake_words; i++)
        pb_str(&scratch, 6, wake_words[i].id);
    pb_uint(&scratch, 8, ENTITY_CAT_CONFIG);
    conn_send(c, MSG_LIST_SELECT, &scratch);

    static const char *const idle_opts[] = {
        "off", "active_start", "do_not_disturb", "notice", "ready_timer",
        "zzz_rainbow", "zzz_fireflies", "zzz_overlappers", "mics-off_on",
    };
    pb_reset(&scratch);
    pb_str(&scratch, 1, "idle_led_pattern");
    pb_fixed32(&scratch, 2, LED_IDLE_SELECT_KEY);
    pb_str(&scratch, 3, "Idle LED pattern");
    pb_str(&scratch, 5, "mdi:lightbulb-auto-outline");
    for (size_t i = 0; i < sizeof(idle_opts) / sizeof(idle_opts[0]); i++)
        pb_str(&scratch, 6, idle_opts[i]);
    pb_uint(&scratch, 8, ENTITY_CAT_CONFIG);
    conn_send(c, MSG_LIST_SELECT, &scratch);

    /* Action / System buttons */
    pb_reset(&scratch);
    pb_str(&scratch, 1, "test_chime");
    pb_fixed32(&scratch, 2, TEST_CHIME_KEY);
    pb_str(&scratch, 3, "Test chime");
    pb_str(&scratch, 5, "mdi:music-note");
    pb_uint(&scratch, 7, ENTITY_CAT_DIAG);
    conn_send(c, MSG_LIST_BUTTON, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "restart_satellite");
    pb_fixed32(&scratch, 2, RESTART_SAT_KEY);
    pb_str(&scratch, 3, "Restart satellite");
    pb_str(&scratch, 5, "mdi:restart");
    pb_uint(&scratch, 7, ENTITY_CAT_CONFIG);
    conn_send(c, MSG_LIST_BUTTON, &scratch);

    pb_reset(&scratch);
    pb_str(&scratch, 1, "reboot_echo");
    pb_fixed32(&scratch, 2, REBOOT_ECHO_KEY);
    pb_str(&scratch, 3, "Reboot Echo");
    pb_str(&scratch, 5, "mdi:power-cycle");
    pb_uint(&scratch, 7, ENTITY_CAT_CONFIG);
    conn_send(c, MSG_LIST_BUTTON, &scratch);

    conn_send(c, MSG_LIST_ENTITIES_DONE, NULL);
}

/* Switch and binary sensor states have the same form: key, then the state. */
static void send_bool_state(struct conn *c, int type, uint32_t key, int on)
{
    pb_reset(&scratch);
    pb_fixed32(&scratch, 1, key);
    pb_uint(&scratch, 2, on ? 1 : 0);
    conn_send(c, type, &scratch);
}

void api_mute_state(void)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && conns[i].states)
            send_bool_state(&conns[i], MSG_SWITCH_STATE, MUTE_KEY, sat_mic_muted());
}

void api_ring_state(void)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && conns[i].states)
            send_bool_state(&conns[i], MSG_BINARY_SENSOR_STATE, RINGING_KEY, sat_ringing());
}

static void send_token_state(struct conn *c)
{
    char token[160] = "";
    if (cfg.sendspin)
        sendspin_pairing_token(token, sizeof(token));
    pb_reset(&scratch);
    pb_fixed32(&scratch, 1, TOKEN_KEY);
    pb_str(&scratch, 2, token);
    conn_send(c, MSG_TEXT_SENSOR_STATE, &scratch);
}

void api_sendspin_state(void)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && conns[i].states) {
            send_bool_state(&conns[i], MSG_SWITCH_STATE, UNPAIRED_KEY,
                            cfg.sendspin && sendspin_unpaired(-1));
            send_token_state(&conns[i]);
        }
}

void api_bluetooth_state(void)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && conns[i].states)
            send_bool_state(&conns[i], MSG_SWITCH_STATE, BT_DISCOVERABLE_KEY,
                            sat_bluetooth_discoverable());
}

void api_room_stream_state(void)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && conns[i].states)
            send_bool_state(&conns[i], MSG_SWITCH_STATE, ROOM_STREAM_KEY,
                            sat_room_stream_enabled());
}

static void send_update_state(struct conn *c)
{
    struct ota_status o;
    ota_get_status(&o);
    pb_reset(&scratch);
    pb_fixed32(&scratch, 1, UPDATE_KEY);
    pb_uint(&scratch, 3, o.in_progress ? 1 : 0);
    pb_uint(&scratch, 4, o.has_progress ? 1 : 0);
    if (o.has_progress)
        pb_float(&scratch, 5, o.progress);
    pb_str(&scratch, 6, o.current_version);
    pb_str(&scratch, 7, o.latest_version[0] ? o.latest_version : o.current_version);
    pb_str(&scratch, 8, "echoroot-doppler");
    pb_str(&scratch, 9, o.summary);
    pb_str(&scratch, 10, o.release_url);
    conn_send(c, MSG_UPDATE_STATE, &scratch);
}

void api_update_state(void)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && conns[i].states)
            send_update_state(&conns[i]);
}

static void send_light_state(struct conn *c)
{
    int on = 0, bri = 100, r = 0, g = 180, b = 255;
    char eff[48] = "None";
    sat_light_state(&on, &bri, &r, &g, &b, eff, sizeof(eff));
    pb_reset(&scratch);
    pb_fixed32(&scratch, 1, LED_RING_KEY);
    pb_uint(&scratch, 2, on ? 1 : 0);
    pb_float(&scratch, 3, (float)bri / 100.0f);
    pb_float(&scratch, 4, (float)r / 255.0f);
    pb_float(&scratch, 5, (float)g / 255.0f);
    pb_float(&scratch, 6, (float)b / 255.0f);
    pb_str(&scratch, 9, eff);
    pb_float(&scratch, 10, 1.0f);
    pb_uint(&scratch, 11, COLOR_MODE_RGB);
    conn_send(c, MSG_LIGHT_STATE, &scratch);
}

void api_light_state(void)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && conns[i].states)
            send_light_state(&conns[i]);
}

static void send_number_state(struct conn *c, uint32_t key, float val)
{
    pb_reset(&scratch);
    pb_fixed32(&scratch, 1, key);
    pb_float(&scratch, 2, val);
    conn_send(c, MSG_NUMBER_STATE, &scratch);
}

static void send_select_state(struct conn *c, uint32_t key, const char *val)
{
    pb_reset(&scratch);
    pb_fixed32(&scratch, 1, key);
    pb_str(&scratch, 2, val ? val : "");
    conn_send(c, MSG_SELECT_STATE, &scratch);
}

static void send_ble_scanner_state(struct conn *c)
{
    pb_reset(&scratch);
    pb_uint(&scratch, 1, (uint64_t)sat_ble_state());
    pb_uint(&scratch, 2, (uint64_t)sat_ble_mode());
    pb_uint(&scratch, 3, (uint64_t)sat_ble_mode());
    conn_send(c, MSG_BLE_SCANNER_STATE, &scratch);
}

void api_ble_scanner_state(void)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && (conns[i].ble_sub || conns[i].states))
            send_ble_scanner_state(&conns[i]);
}

void api_ble_advertisements(const struct ble_adv *advs, int n)
{
    if (!advs || n <= 0)
        return;
    int any = 0;
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && conns[i].ble_sub)
            any = 1;
    if (!any)
        return;
    pb_reset(&scratch);
    for (int i = 0; i < n; i++) {
        pb_reset(&scratch2);
        pb_uint(&scratch2, 1, advs[i].address);
        pb_sint32(&scratch2, 2, advs[i].rssi);
        pb_uint(&scratch2, 3, advs[i].address_type);
        if (advs[i].data_len > 0)
            pb_bytes(&scratch2, 4, advs[i].data, advs[i].data_len);
        pb_sub(&scratch, 1, &scratch2);
    }
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && conns[i].ble_sub)
            conn_send(&conns[i], MSG_BLE_RAW_ADV, &scratch);
}

static void send_bt_presence_states(struct conn *c)
{
    send_bool_state(c, MSG_BINARY_SENSOR_STATE, BT_PRESENCE_ANY_KEY, bt_presence_any());
    for (int i = 0; i < BT_PRESENCE_MAX; i++)
        send_bool_state(c, MSG_BINARY_SENSOR_STATE, BT_PRESENCE_DEV_BASE + (uint32_t)i,
                        bt_presence_slot_present(i));
    send_bool_state(c, MSG_SWITCH_STATE, BT_PRESENCE_EN_KEY, bt_presence_enabled());
    char sum[192];
    bt_presence_summary(sum, sizeof(sum));
    pb_reset(&scratch);
    pb_fixed32(&scratch, 1, BT_PRESENCE_LIST_KEY);
    pb_str(&scratch, 2, sum);
    conn_send(c, MSG_TEXT_SENSOR_STATE, &scratch);
}

void api_bt_presence_states(void)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && conns[i].states)
            send_bt_presence_states(&conns[i]);
}

static void send_config_states(struct conn *c)
{
    send_bool_state(c, MSG_SWITCH_STATE, NIGHT_MODE_KEY, sat_night_mode());
    send_bool_state(c, MSG_SWITCH_STATE, EVEN_VOLUME_KEY, cfg.even_volume);
    send_bool_state(c, MSG_SWITCH_STATE, WAKE_SOUND_KEY, sat_wake_sound_enabled());
    send_bool_state(c, MSG_SWITCH_STATE, BLE_PROXY_KEY, sat_ble_enabled());
    send_number_state(c, LED_BRIGHTNESS_KEY, (float)sat_led_brightness());
    send_number_state(c, MIC_GAIN_KEY, (float)cfg.mic_gain_db);
    send_number_state(c, DUCK_GAIN_KEY, (float)cfg.sendspin_duck_gain_db);
    send_select_state(c, WAKE_WORD_SELECT_KEY, sat_wake_word_id());
    send_select_state(c, LED_IDLE_SELECT_KEY, cfg.led_idle[0] ? cfg.led_idle : "off");
}

void api_config_states(void)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && conns[i].states)
            send_config_states(&conns[i]);
}

static void send_media_state(struct conn *c)
{
    float volume = 0;
    int muted = 0;
    int state = sat_media_state(&volume, &muted);

    pb_reset(&scratch);
    pb_fixed32(&scratch, 1, MEDIA_PLAYER_KEY);
    pb_uint(&scratch, 2, (uint64_t)state);
    pb_float(&scratch, 3, volume);
    pb_uint(&scratch, 4, (uint64_t)muted);
    conn_send(c, MSG_MEDIA_PLAYER_STATE, &scratch);
}

void api_media_state(void)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0 && conns[i].states)
            send_media_state(&conns[i]);
}

static void send_va_config(struct conn *c)
{
    pb_reset(&scratch);
    for (int i = 0; i < n_wake_words; i++) {
        pb_reset(&scratch2);
        pb_str(&scratch2, 1, wake_words[i].id);
        pb_str(&scratch2, 2, wake_words[i].phrase);
        pb_str(&scratch2, 3, "en");
        pb_sub(&scratch, 1, &scratch2);
    }
    pb_str(&scratch, 2, sat_wake_word_id());
    pb_uint(&scratch, 3, 1);
    conn_send(c, MSG_VA_CONFIG_RESP, &scratch);
}

int api_voice_client(void) { return voice != NULL; }

void api_va_request(int start, const char *conversation_id, const char *wake_word_phrase)
{
    pb_reset(&scratch);
    pb_uint(&scratch, 1, (uint64_t)start);
    if (start) {
        pb_str(&scratch, 2, conversation_id);
        /* The wake word was already detected here; Home Assistant only has
         * to find the end of the command. */
        pb_uint(&scratch, 3, VA_REQUEST_USE_VAD);
        pb_reset(&scratch2);
        pb_uint(&scratch2, 1, (uint64_t)cfg.noise_suppression);
        pb_uint(&scratch2, 2, (uint64_t)cfg.auto_gain);
        pb_float(&scratch2, 3, (float)cfg.volume_multiplier);
        pb_sub(&scratch, 4, &scratch2);
        pb_str(&scratch, 5, wake_word_phrase);
    }
    conn_send(voice, MSG_VA_REQUEST, &scratch);
}

/* 0 while the connection is backed up: leave the audio in the ring for now. */
int api_va_ready(void)
{
    return voice && voice->tx.len - voice->tx_off <= TX_AUDIO_LIMIT;
}

void api_va_audio(const int16_t *samples, int n)
{
    pb_reset(&scratch);
    /* ARM and the wire format are both little-endian 16-bit. */
    pb_bytes(&scratch, 1, samples, (size_t)n * 2);
    conn_send(voice, MSG_VA_AUDIO, &scratch);
}

void api_va_announce_finished(int success)
{
    pb_reset(&scratch);
    pb_uint(&scratch, 1, (uint64_t)success);
    conn_send(voice, MSG_VA_ANNOUNCE_FINISHED, &scratch);
}

/* ---- incoming messages -------------------------------------------------- */

static void on_va_event(const uint8_t *p, size_t len)
{
    static struct va_kv kv[8];
    struct pbr r = { p, p + len }, sub;
    struct pbfield f, g;
    int type = 0, n = 0;

    while (pb_next(&r, &f) > 0) {
        if (f.num == 1 && f.wire == 0) {
            type = (int)f.v;
        } else if (f.num == 2 && f.wire == 2 && n < 8) {
            kv[n].name[0] = kv[n].value[0] = 0;
            sub.p = f.data;
            sub.end = f.data + f.len;
            while (pb_next(&sub, &g) > 0) {
                if (g.num == 1)
                    pb_field_str(&g, kv[n].name, sizeof(kv[n].name));
                else if (g.num == 2)
                    pb_field_str(&g, kv[n].value, sizeof(kv[n].value));
            }
            n++;
        }
    }
    sat_va_event(type, kv, n);
}

static void on_va_timer(const uint8_t *p, size_t len)
{
    struct pbr r = { p, p + len };
    struct pbfield f;
    char id[64] = "", name[64] = "";
    unsigned event = 0, total = 0, left = 0, active = 0;

    while (pb_next(&r, &f) > 0) {
        switch (f.num) {
        case 1: event = (unsigned)f.v; break;
        case 2: pb_field_str(&f, id, sizeof(id)); break;
        case 3: pb_field_str(&f, name, sizeof(name)); break;
        case 4: total = (unsigned)f.v; break;
        case 5: left = (unsigned)f.v; break;
        case 6: active = (unsigned)f.v; break;
        }
    }
    sat_va_timer((int)event, id, name, total, left, (int)active);
}

static void on_va_announce(const uint8_t *p, size_t len)
{
    static char media[1024], text[1024], pre[1024];
    struct pbr r = { p, p + len };
    struct pbfield f;
    int start_conversation = 0;

    media[0] = text[0] = pre[0] = 0;
    while (pb_next(&r, &f) > 0) {
        switch (f.num) {
        case 1: pb_field_str(&f, media, sizeof(media)); break;
        case 2: pb_field_str(&f, text, sizeof(text)); break;
        case 3: pb_field_str(&f, pre, sizeof(pre)); break;
        case 4: start_conversation = (int)f.v; break;
        }
    }
    sat_va_announce(media, text, pre, start_conversation);
}

static void on_media_command(const uint8_t *p, size_t len)
{
    static char url[1024];
    struct pbr r = { p, p + len };
    struct pbfield f;
    int has_command = 0, command = 0, has_volume = 0, has_url = 0, announcement = 0;
    float volume = 0;

    url[0] = 0;
    while (pb_next(&r, &f) > 0) {
        switch (f.num) {
        case 2: has_command = (int)f.v; break;
        case 3: command = (int)f.v; break;
        case 4: has_volume = (int)f.v; break;
        case 5: {
            uint32_t u = (uint32_t)f.v;
            memcpy(&volume, &u, 4);
            break;
        }
        case 6: has_url = (int)f.v; break;
        case 7: pb_field_str(&f, url, sizeof(url)); break;
        case 9: announcement = (int)f.v; break;
        }
    }
    sat_media_command(has_command, command, has_volume, volume, has_url, url, announcement);
}

/* Switch and button commands: the key, and for a switch the wanted state. */
static void on_entity_command(int type, const uint8_t *p, size_t len)
{
    struct pbr r = { p, p + len };
    struct pbfield f;
    uint32_t key = 0;
    int on = 0;

    while (pb_next(&r, &f) > 0) {
        if (f.num == 1 && f.wire == 5)
            key = (uint32_t)f.v;
        else if (f.num == 2 && f.wire == 0)
            on = f.v != 0;
    }
    if (type == MSG_SWITCH_COMMAND && key == MUTE_KEY)
        sat_mute_command(on);
    else if (type == MSG_SWITCH_COMMAND && key == UNPAIRED_KEY)
        sat_sendspin_unpaired(on);
    else if (type == MSG_SWITCH_COMMAND && key == BT_DISCOVERABLE_KEY)
        sat_bluetooth_set_discoverable(on);
    else if (type == MSG_SWITCH_COMMAND && key == ROOM_STREAM_KEY)
        sat_room_stream_command(on);
    else if (type == MSG_SWITCH_COMMAND && key == NIGHT_MODE_KEY)
        sat_set_night_mode(on);
    else if (type == MSG_SWITCH_COMMAND && key == EVEN_VOLUME_KEY)
        sat_set_even_volume(on);
    else if (type == MSG_SWITCH_COMMAND && key == WAKE_SOUND_KEY)
        sat_set_wake_sound(on);
    else if (type == MSG_SWITCH_COMMAND && key == BLE_PROXY_KEY)
        sat_ble_set_enabled(on);
    else if (type == MSG_SWITCH_COMMAND && key == BT_PRESENCE_EN_KEY)
        sat_set_bt_presence_enabled(on);
    else if (type == MSG_BUTTON_COMMAND && key == STOP_RINGING_KEY)
        sat_stop_ringing();
    else if (type == MSG_BUTTON_COMMAND && key == BT_PAIRING_KEY)
        sat_bluetooth_pairing();
    else if (type == MSG_BUTTON_COMMAND && key == TEST_CHIME_KEY)
        sat_test_chime();
    else if (type == MSG_BUTTON_COMMAND && key == RESTART_SAT_KEY)
        sat_request_restart();
    else if (type == MSG_BUTTON_COMMAND && key == REBOOT_ECHO_KEY)
        sat_request_reboot();
    else
        logd("api: command for unknown entity %08x", (unsigned)key);
}

static int round_f(float v)
{
    return v >= 0.0f ? (int)(v + 0.5f) : (int)(v - 0.5f);
}

static float u32_to_f(uint64_t raw)
{
    uint32_t u = (uint32_t)raw;
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static void on_light_command(const uint8_t *p, size_t len)
{
    struct pbr r = { p, p + len };
    struct pbfield f;
    uint32_t key = 0;
    int has_state = 0, on = 0, has_bri = 0, has_rgb = 0, has_eff = 0;
    float bri = 1.0f, rf = 0.0f, gf = 0.0f, bf = 0.0f;
    char eff[48] = "";

    while (pb_next(&r, &f) > 0) {
        switch (f.num) {
        case 1: key = (uint32_t)f.v; break;
        case 2: has_state = f.v != 0; break;
        case 3: on = f.v != 0; break;
        case 4: has_bri = f.v != 0; break;
        case 5: bri = u32_to_f(f.v); break;
        case 6: has_rgb = f.v != 0; break;
        case 7: rf = u32_to_f(f.v); break;
        case 8: gf = u32_to_f(f.v); break;
        case 9: bf = u32_to_f(f.v); break;
        case 18: has_eff = f.v != 0; break;
        case 19: pb_field_str(&f, eff, sizeof(eff)); break;
        }
    }
    if (key == LED_RING_KEY)
        sat_light_command(has_state, on, has_bri, round_f(bri * 100.0f),
                          has_rgb, round_f(rf * 255.0f), round_f(gf * 255.0f),
                          round_f(bf * 255.0f), has_eff, eff);
}

static void on_number_command(const uint8_t *p, size_t len)
{
    struct pbr r = { p, p + len };
    struct pbfield f;
    uint32_t key = 0;
    float val = 0.0f;

    while (pb_next(&r, &f) > 0) {
        if (f.num == 1 && f.wire == 5)
            key = (uint32_t)f.v;
        else if (f.num == 2 && f.wire == 5)
            val = u32_to_f(f.v);
    }
    if (key == LED_BRIGHTNESS_KEY)
        sat_set_led_brightness(round_f(val));
    else if (key == MIC_GAIN_KEY)
        sat_set_mic_gain(round_f(val));
    else if (key == DUCK_GAIN_KEY)
        sat_set_duck_gain(round_f(val));
}

static void on_select_command(const uint8_t *p, size_t len)
{
    struct pbr r = { p, p + len };
    struct pbfield f;
    uint32_t key = 0;
    char val[64] = "";

    while (pb_next(&r, &f) > 0) {
        if (f.num == 1 && f.wire == 5)
            key = (uint32_t)f.v;
        else if (f.num == 2 && f.wire == 2)
            pb_field_str(&f, val, sizeof(val));
    }
    if (key == WAKE_WORD_SELECT_KEY && val[0])
        sat_set_wake_word(val);
    else if (key == LED_IDLE_SELECT_KEY && val[0])
        sat_set_led_idle(val);
}

static void handle(struct conn *c, int type, const uint8_t *p, size_t len)
{
    struct pbr r = { p, p + len };
    struct pbfield f;

    if (!c->hello && type != MSG_HELLO_REQ) {
        conn_close(c, "message before hello");
        return;
    }
    switch (type) {
    case MSG_HELLO_REQ: {
        char info[96] = "";
        while (pb_next(&r, &f) > 0)
            if (f.num == 1)
                pb_field_str(&f, info, sizeof(info));
        logi("api: %s is \"%s\"", c->peer, info);
        c->hello = 1;
        send_hello(c);
        break;
    }
    case MSG_AUTH_REQ:   /* clients older than 2026.1 still send it */
        conn_send(c, MSG_AUTH_RESP, NULL);
        break;
    case MSG_DISCONNECT_REQ:
        c->closing = 1;
        conn_send(c, MSG_DISCONNECT_RESP, NULL);
        break;
    case MSG_DISCONNECT_RESP:
        conn_close(c, "disconnect acknowledged");
        break;
    case MSG_PING_REQ:
        conn_send(c, MSG_PING_RESP, NULL);
        break;
    case MSG_PING_RESP:
        break;
    case MSG_DEVICE_INFO_REQ:
        send_device_info(c);
        break;
    case MSG_LIST_ENTITIES_REQ:
        send_entities(c);
        break;
    case MSG_SUBSCRIBE_STATES:
        c->states = 1;
        send_media_state(c);
        send_bool_state(c, MSG_SWITCH_STATE, MUTE_KEY, sat_mic_muted());
        send_bool_state(c, MSG_SWITCH_STATE, UNPAIRED_KEY, cfg.sendspin && sendspin_unpaired(-1));
        send_bool_state(c, MSG_SWITCH_STATE, BT_DISCOVERABLE_KEY, sat_bluetooth_discoverable());
        send_bool_state(c, MSG_SWITCH_STATE, ROOM_STREAM_KEY, sat_room_stream_enabled());
        send_update_state(c);
        send_token_state(c);
        send_bool_state(c, MSG_BINARY_SENSOR_STATE, RINGING_KEY, sat_ringing());
        send_light_state(c);
        send_config_states(c);
        send_bt_presence_states(c);
        break;
    case MSG_UPDATE_COMMAND: {
        uint32_t key = 0;
        int cmd = 0;
        while (pb_next(&r, &f) > 0) {
            if (f.num == 1 && f.wire == 5)
                key = (uint32_t)f.v;
            else if (f.num == 2 && f.wire == 0)
                cmd = (int)f.v;
        }
        if (key == UPDATE_KEY)
            sat_update_command(cmd);
        break;
    }
    case MSG_MEDIA_PLAYER_COMMAND:
        on_media_command(p, len);
        break;
    case MSG_LIGHT_COMMAND:
        on_light_command(p, len);
        break;
    case MSG_NUMBER_COMMAND:
        on_number_command(p, len);
        break;
    case MSG_SELECT_COMMAND:
        on_select_command(p, len);
        break;
    case MSG_SWITCH_COMMAND:
    case MSG_BUTTON_COMMAND:
        on_entity_command(type, p, len);
        break;
    case MSG_SUBSCRIBE_BLE_ADV:
        c->ble_sub = 1;
        sat_ble_subscribe(1);
        send_ble_scanner_state(c);
        break;
    case MSG_UNSUBSCRIBE_BLE_ADV: {
        c->ble_sub = 0;
        int any = 0;
        for (int i = 0; i < MAX_CONN; i++)
            if (conns[i].fd >= 0 && conns[i].ble_sub)
                any = 1;
        if (!any)
            sat_ble_subscribe(0);
        break;
    }
    case MSG_BLE_SCANNER_SET_MODE: {
        int mode = 0;
        while (pb_next(&r, &f) > 0)
            if (f.num == 1)
                mode = (int)f.v;
        sat_ble_set_mode(mode);
        break;
    }
    case MSG_VA_SUBSCRIBE: {
        int subscribe = 0;
        while (pb_next(&r, &f) > 0)
            if (f.num == 1)
                subscribe = (int)f.v;
        if (subscribe) {
            if (voice && voice != c)
                logw("api: voice assistant moves from %s to %s", voice->peer, c->peer);
            voice = c;
            sat_voice_client_changed(1);
        } else if (voice == c) {
            voice = NULL;
            sat_voice_client_changed(0);
        }
        break;
    }
    case MSG_VA_RESPONSE: {
        int error = 0;
        while (pb_next(&r, &f) > 0)
            if (f.num == 2)
                error = (int)f.v;
        if (c == voice)
            sat_va_response(error);
        break;
    }
    case MSG_VA_EVENT:
        if (c == voice)
            on_va_event(p, len);
        break;
    case MSG_VA_TIMER:
        on_va_timer(p, len);
        break;
    case MSG_VA_ANNOUNCE:
        if (c == voice)
            on_va_announce(p, len);
        break;
    case MSG_VA_CONFIG_REQ:
        send_va_config(c);
        break;
    case MSG_VA_SET_CONFIG: {
        char id[32] = "";
        while (pb_next(&r, &f) > 0)
            if (f.num == 1 && !id[0])
                pb_field_str(&f, id, sizeof(id));
        if (id[0])
            sat_set_wake_word(id);
        break;
    }
    default:
        /* Log, service and state subscriptions, time, audio for a speaker
         * we did not declare: nothing to do. */
        logd("api: ignoring message type %d (%u bytes)", type, (unsigned)len);
        break;
    }
}

static void conn_read(struct conn *c)
{
    for (;;) {
        ssize_t n = recv(c->fd, c->rx + c->rx_len, RX_MAX - c->rx_len, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                conn_close(c, strerror(errno));
            return;
        }
        if (n == 0) {
            conn_close(c, "closed by peer");
            return;
        }
        c->rx_len += (size_t)n;
        c->last_rx = now_ms();

        size_t off = 0;
        while (c->fd >= 0 && off < c->rx_len) {
            struct pbr r = { c->rx + off, c->rx + c->rx_len };
            uint64_t size, type;

            if (*r.p != 0) {
                conn_close(c, *r.p == 1
                                  ? "client uses Noise encryption, which this server does not support: "
                                    "remove the encryption key for this device"
                                  : "bad frame");
                return;
            }
            r.p++;
            if (pb_read_varint(&r, &size) < 0 || pb_read_varint(&r, &type) < 0)
                break;   /* header incomplete */
            if (size > RX_MAX - 16) {
                conn_close(c, "frame too large");
                return;
            }
            if ((uint64_t)(r.end - r.p) < size)
                break;
            handle(c, (int)type, r.p, (size_t)size);
            off = (size_t)(r.p - c->rx) + (size_t)size;
        }
        if (c->fd < 0)
            return;
        memmove(c->rx, c->rx + off, c->rx_len - off);
        c->rx_len -= off;
    }
}

/* Check if an IPv4 string matches an IPv4 CIDR token like "192.168.1.0/24". */
int api_ip_in_cidr(const char *ip, const char *cidr)
{
    if (!ip || !cidr)
        return 0;
    const char *slash = strchr(cidr, '/');
    if (!slash || slash == cidr)
        return 0;
    size_t nlen = (size_t)(slash - cidr);
    if (nlen >= 48)
        return 0;
    char net[48];
    memcpy(net, cidr, nlen);
    net[nlen] = 0;

    char *end = NULL;
    long prefix = strtol(slash + 1, &end, 10);
    if (!end || *end != '\0' || end == slash + 1 || prefix < 0 || prefix > 32)
        return 0;

    struct in_addr ip_a, net_a;
    if (inet_pton(AF_INET, ip, &ip_a) != 1 || inet_pton(AF_INET, net, &net_a) != 1)
        return 0;
    uint32_t mask = prefix == 0 ? 0u : (0xFFFFFFFFu << (32 - prefix));
    return (ntohl(ip_a.s_addr) & mask) == (ntohl(net_a.s_addr) & mask);
}

#define ALLOW_CACHE_MAX 16
#define ALLOW_CACHE_TTL_MS 60000ULL

struct allow_cache_entry {
    char host[128];
    char ip[48];
    uint64_t ts;
};
static struct allow_cache_entry allow_cache[ALLOW_CACHE_MAX];

static int ends_with_local(const char *s)
{
    size_t n = strlen(s);
    return n > 6 && strcasecmp(s + n - 6, ".local") == 0;
}

static int resolve_avahi_ipv4(const char *hostname, char *out, size_t cap)
{
    const char *bin = "/usr/bin/avahi-resolve-host-name";
    if (access(bin, X_OK) != 0)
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
        execl(bin, "avahi-resolve-host-name", "-4", hostname, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    char buf[256] = "";
    ssize_t n = read(pfd[0], buf, sizeof(buf) - 1);
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    if (n <= 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
        return -1;
    buf[n] = 0;
    /* Output format: "homeassistant.local\t192.168.1.13\n" */
    char *p = buf;
    while (*p && !isspace((unsigned char)*p))
        p++;
    while (*p && isspace((unsigned char)*p))
        p++;
    char *e = p;
    while (*e && !isspace((unsigned char)*e))
        e++;
    *e = 0;
    struct in_addr tmp;
    if (inet_pton(AF_INET, p, &tmp) != 1)
        return -1;
    strcopy(out, cap, p);
    return 0;
}

static int hostname_matches_ip(const char *hostname, const char *peer_ip)
{
    if (!hostname || !*hostname || strlen(hostname) >= sizeof(allow_cache[0].host))
        return 0;
    /* Only resolve tokens that look like hostnames (contain a letter) */
    int has_alpha = 0;
    for (const char *p = hostname; *p; p++) {
        unsigned char ch = (unsigned char)*p;
        if (isalpha(ch))
            has_alpha = 1;
        else if (!(isdigit(ch) || ch == '.' || ch == '-'))
            return 0;
    }
    if (!has_alpha)
        return 0;

    uint64_t now = now_ms();
    int free_slot = 0;
    uint64_t oldest_ts = UINT64_MAX;
    for (int i = 0; i < ALLOW_CACHE_MAX; i++) {
        if (allow_cache[i].host[0] && !strcasecmp(allow_cache[i].host, hostname)) {
            if (now - allow_cache[i].ts < ALLOW_CACHE_TTL_MS) {
                if (allow_cache[i].ip[0] && !strcmp(allow_cache[i].ip, peer_ip))
                    return 1;
                /* If peer doesn't match cached IP, only return 0 when cache is fresh (<5s)
                 * so a DHCP change on the HA host recovers promptly. */
                if (now - allow_cache[i].ts < 5000ULL)
                    return 0;
            }
            free_slot = i;
            break;
        }
        if (allow_cache[i].ts < oldest_ts) {
            oldest_ts = allow_cache[i].ts;
            free_slot = i;
        }
    }

    char resolved[48] = "";
    int matched = 0;

    /* For .local mDNS names, prefer avahi-resolve-host-name (Echo glibc lacks nss-mdns) */
    if (ends_with_local(hostname) && resolve_avahi_ipv4(hostname, resolved, sizeof(resolved)) == 0) {
        if (!strcmp(resolved, peer_ip))
            matched = 1;
    }

    if (!matched) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(hostname, NULL, &hints, &res) == 0 && res) {
            for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
                char addr[48] = "";
                if (ai->ai_family == AF_INET) {
                    struct sockaddr_in *a4 = (struct sockaddr_in *)ai->ai_addr;
                    inet_ntop(AF_INET, &a4->sin_addr, addr, sizeof(addr));
                } else if (ai->ai_family == AF_INET6) {
                    struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)ai->ai_addr;
                    inet_ntop(AF_INET6, &a6->sin6_addr, addr, sizeof(addr));
                    if (!strncmp(addr, "::ffff:", 7))
                        memmove(addr, addr + 7, strlen(addr + 7) + 1);
                }
                if (addr[0]) {
                    if (!resolved[0])
                        strcopy(resolved, sizeof(resolved), addr);
                    if (!strcmp(addr, peer_ip)) {
                        strcopy(resolved, sizeof(resolved), addr);
                        matched = 1;
                        break;
                    }
                }
            }
            freeaddrinfo(res);
        }
    }

    strcopy(allow_cache[free_slot].host, sizeof(allow_cache[free_slot].host), hostname);
    strcopy(allow_cache[free_slot].ip, sizeof(allow_cache[free_slot].ip), resolved);
    allow_cache[free_slot].ts = now;
    return matched;
}

/* The API is unauthenticated, and whoever connects can open the microphone.
 * allow_list accepts comma/space-separated exact IPs, IPv4 CIDRs (e.g.
 * 192.168.1.0/24), DNS/mDNS hostnames (e.g. homeassistant.local), or "*". */
int api_host_matches_allow(const char *peer_ip, const char *allow_list)
{
    if (!allow_list || !allow_list[0])
        return 1;
    if (!peer_ip || !peer_ip[0])
        return 0;

    char list[256], *save = NULL;
    strcopy(list, sizeof(list), allow_list);
    for (char *t = strtok_r(list, ", \t", &save); t; t = strtok_r(NULL, ", \t", &save)) {
        if (!strcmp(t, "*") || !strcmp(t, peer_ip))
            return 1;
        if (strchr(t, '/') && api_ip_in_cidr(peer_ip, t))
            return 1;
        if (hostname_matches_ip(t, peer_ip))
            return 1;
    }
    return 0;
}

static int allowed(const char *host)
{
    return api_host_matches_allow(host, cfg.allow);
}

static void accept_client(void)
{
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    int one = 1, fd = accept(listen_fd, (struct sockaddr *)&ss, &sl);
    struct conn *c = NULL;
    char host[48] = "?";
    int port = 0;

    if (fd < 0)
        return;

    if (ss.ss_family == AF_INET) {
        struct sockaddr_in *a = (struct sockaddr_in *)&ss;
        inet_ntop(AF_INET, &a->sin_addr, host, sizeof(host));
        port = ntohs(a->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        struct sockaddr_in6 *a = (struct sockaddr_in6 *)&ss;
        inet_ntop(AF_INET6, &a->sin6_addr, host, sizeof(host));
        port = ntohs(a->sin6_port);
        if (!strncmp(host, "::ffff:", 7))   /* IPv4 client on the dual-stack socket */
            memmove(host, host + 7, strlen(host + 7) + 1);
    }
    if (!allowed(host)) {
        logw("api: connection from %s refused, not in \"allow\"", host);
        close(fd);
        return;
    }
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd < 0) {
            c = &conns[i];
            break;
        }
    if (!c || (!c->rx && !(c->rx = malloc(RX_MAX)))) {
        logw("api: connection from %s refused, too many clients", host);
        close(fd);
        return;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));

    c->fd = fd;
    snprintf(c->peer, sizeof(c->peer), "%s:%d", host, port);
    c->rx_len = 0;
    c->tx.len = c->tx_off = 0;
    c->hello = c->states = c->closing = 0;
    c->last_rx = c->last_ping = now_ms();
    logi("api: %s connected", c->peer);
}

int api_init(void)
{
    int one = 1, zero = 0, fd;

    for (int i = 0; i < MAX_CONN; i++)
        conns[i].fd = -1;

    /* One dual-stack socket if the kernel has IPv6, otherwise IPv4. */
    fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd >= 0) {
        struct sockaddr_in6 a6;
        memset(&a6, 0, sizeof(a6));
        a6.sin6_family = AF_INET6;
        a6.sin6_port = htons((uint16_t)cfg.port);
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
        a4.sin_port = htons((uint16_t)cfg.port);
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
            return -1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, (struct sockaddr *)&a4, sizeof(a4)) < 0) {
            loge("api: cannot bind port %d: %s", cfg.port, strerror(errno));
            close(fd);
            return -1;
        }
    }
    if (listen(fd, 4) < 0) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    listen_fd = fd;
    logi("api: listening on port %d as \"%s\" (%s)", cfg.port, cfg.name, cfg.mac);
    return 0;
}

int api_poll_prepare(struct pollfd *fds, int max)
{
    int n = 0;

    if (max < MAX_CONN + 1)
        return 0;
    fds[n].fd = listen_fd;
    fds[n].events = POLLIN;
    fds[n++].revents = 0;
    for (int i = 0; i < MAX_CONN; i++) {
        struct conn *c = &conns[i];
        if (c->fd < 0)
            continue;
        fds[n].fd = c->fd;
        fds[n].events = POLLIN | (c->tx_off < c->tx.len ? POLLOUT : 0);
        fds[n++].revents = 0;
    }
    return n;
}

void api_poll_handle(struct pollfd *fds, int n)
{
    for (int k = 0; k < n; k++) {
        if (!fds[k].revents)
            continue;
        if (fds[k].fd == listen_fd) {
            accept_client();
            continue;
        }
        for (int i = 0; i < MAX_CONN; i++) {
            struct conn *c = &conns[i];
            if (c->fd != fds[k].fd)
                continue;
            if (fds[k].revents & POLLOUT)
                conn_flush(c);
            if (c->fd >= 0 && (fds[k].revents & (POLLIN | POLLHUP | POLLERR)))
                conn_read(c);
            break;
        }
    }
}

void api_housekeeping(void)
{
    uint64_t now = now_ms();

    for (int i = 0; i < MAX_CONN; i++) {
        struct conn *c = &conns[i];
        if (c->fd < 0)
            continue;
        if (now - c->last_rx > DEAD_AFTER_MS) {
            conn_close(c, "no data from client");
        } else if (now - c->last_rx > PING_AFTER_MS && now - c->last_ping > PING_AFTER_MS) {
            c->last_ping = now;
            conn_send(c, MSG_PING_REQ, NULL);
        }
    }
}
