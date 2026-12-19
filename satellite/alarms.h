/*
 * alarms.h: Standalone local recurring & one-shot alarms stored on disk
 * (works even when Home Assistant or Wi-Fi is unreachable).
 */
#ifndef ALARMS_H
#define ALARMS_H

#include <stddef.h>
#include <time.h>

#define ALARMS_MAX 32

struct local_alarm {
    int id;
    int enabled;
    int hour;              /* 0..23 */
    int minute;            /* 0..59 */
    int days;              /* bitmask bit0=Sun .. bit6=Sat; 0 = one-shot */
    char label[64];
    char sound[160];       /* optional custom WAV path; empty = cfg.sound_timer */
    char led[48];          /* optional custom LED pattern; empty = cfg.led_timer */
    long last_fired_key;   /* internal deduplication within the same minute */
};

void alarms_init(const char *path);
int  alarms_list(struct local_alarm *out, int max);
int  alarms_add(int hour, int minute, int days, int enabled,
                const char *label, const char *sound, const char *led);
int  alarms_set_enabled(int id, int enabled);
int  alarms_delete(int id);
/* Check wall clock (local time); if an alarm fires, fills *fired and returns 1. */
int  alarms_check_time(const struct tm *tm_now, struct local_alarm *fired);
int  alarms_tick(void);

#endif
