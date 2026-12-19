/*
 * alarms.c: Standalone local alarms persisted in /etc/echo-satellite.alarms.
 *
 * File format (tab-separated, one alarm per line):
 *   id \t enabled \t hour \t minute \t days \t label \t sound \t led \n
 */
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "sat.h"
#include "alarms.h"

static pthread_mutex_t al_lock = PTHREAD_MUTEX_INITIALIZER;
static struct local_alarm list[ALARMS_MAX];
static int count;
static int next_id = 1;
static char store_path[160];

static void sanitize_field(char *dst, size_t cap, const char *src)
{
    size_t n = 0;
    if (!src) {
        dst[0] = 0;
        return;
    }
    while (*src && n + 1 < cap) {
        char c = *src++;
        if (c == '\t' || c == '\r' || c == '\n')
            c = ' ';
        dst[n++] = c;
    }
    dst[n] = 0;
}

static void save_locked(void)
{
    if (!store_path[0])
        return;
    char tmp[192];
    snprintf(tmp, sizeof(tmp), "%s.tmp", store_path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        logw("alarms: cannot write %s: %s", tmp, strerror(errno));
        return;
    }
    for (int i = 0; i < count; i++) {
        const struct local_alarm *a = &list[i];
        fprintf(f, "%d\t%d\t%d\t%d\t%d\t%s\t%s\t%s\n",
                a->id, a->enabled ? 1 : 0, a->hour, a->minute, a->days & 0x7f,
                a->label, a->sound, a->led);
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    chmod(tmp, 0644);
    if (rename(tmp, store_path) < 0) {
        logw("alarms: rename %s -> %s failed: %s", tmp, store_path, strerror(errno));
        unlink(tmp);
    }
}

void alarms_init(const char *path)
{
    pthread_mutex_lock(&al_lock);
    count = 0;
    next_id = 1;
    strcopy(store_path, sizeof(store_path), path ? path : "");

    FILE *f = store_path[0] ? fopen(store_path, "r") : NULL;
    if (f) {
        char line[512];
        while (count < ALARMS_MAX && fgets(line, sizeof(line), f)) {
            char *nl = strpbrk(line, "\r\n");
            if (nl)
                *nl = 0;
            if (!line[0] || line[0] == '#')
                continue;
            char *fields[8];
            int nf = 0;
            char *p = line;
            while (nf < 8) {
                fields[nf++] = p;
                char *tab = strchr(p, '\t');
                if (!tab)
                    break;
                *tab = 0;
                p = tab + 1;
            }
            if (nf < 5)
                continue;
            int id  = atoi(fields[0]);
            int en  = atoi(fields[1]) != 0;
            int hr  = atoi(fields[2]);
            int mn  = atoi(fields[3]);
            int day = atoi(fields[4]) & 0x7f;
            if (id <= 0 || hr < 0 || hr > 23 || mn < 0 || mn > 59)
                continue;
            struct local_alarm *a = &list[count++];
            memset(a, 0, sizeof(*a));
            a->id = id;
            a->enabled = en;
            a->hour = hr;
            a->minute = mn;
            a->days = day;
            sanitize_field(a->label, sizeof(a->label), nf > 5 ? fields[5] : "");
            sanitize_field(a->sound, sizeof(a->sound), nf > 6 ? fields[6] : "");
            sanitize_field(a->led, sizeof(a->led), nf > 7 ? fields[7] : "");
            a->last_fired_key = -1;
            if (id >= next_id)
                next_id = id + 1;
        }
        fclose(f);
        logi("alarms: loaded %d local alarm(s) from %s", count, store_path);
    }
    pthread_mutex_unlock(&al_lock);
}

int alarms_list(struct local_alarm *out, int max)
{
    pthread_mutex_lock(&al_lock);
    int n = count < max ? count : max;
    if (n > 0 && out)
        memcpy(out, list, (size_t)n * sizeof(*out));
    pthread_mutex_unlock(&al_lock);
    return n;
}

int alarms_add(int hour, int minute, int days, int enabled,
               const char *label, const char *sound, const char *led)
{
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59)
        return -1;
    pthread_mutex_lock(&al_lock);
    if (count >= ALARMS_MAX) {
        pthread_mutex_unlock(&al_lock);
        return -1;
    }
    struct local_alarm *a = &list[count++];
    memset(a, 0, sizeof(*a));
    a->id = next_id++;
    a->enabled = enabled ? 1 : 0;
    a->hour = hour;
    a->minute = minute;
    a->days = days & 0x7f;
    sanitize_field(a->label, sizeof(a->label), label);
    sanitize_field(a->sound, sizeof(a->sound), sound);
    sanitize_field(a->led, sizeof(a->led), led);
    a->last_fired_key = -1;
    int id = a->id;
    save_locked();
    pthread_mutex_unlock(&al_lock);
    logi("alarms: added #%d at %02d:%02d (days=0x%02x) \"%s\"", id, hour, minute, (unsigned)(days & 0x7f), a->label);
    return id;
}

int alarms_set_enabled(int id, int enabled)
{
    int found = -1;
    pthread_mutex_lock(&al_lock);
    for (int i = 0; i < count; i++) {
        if (list[i].id == id) {
            list[i].enabled = enabled ? 1 : 0;
            list[i].last_fired_key = -1;
            save_locked();
            found = 0;
            break;
        }
    }
    pthread_mutex_unlock(&al_lock);
    return found;
}

int alarms_delete(int id)
{
    int found = -1;
    pthread_mutex_lock(&al_lock);
    for (int i = 0; i < count; i++) {
        if (list[i].id == id) {
            if (i + 1 < count)
                memmove(&list[i], &list[i + 1], (size_t)(count - i - 1) * sizeof(list[0]));
            count--;
            save_locked();
            found = 0;
            break;
        }
    }
    pthread_mutex_unlock(&al_lock);
    return found;
}

int alarms_check_time(const struct tm *tm_now, struct local_alarm *fired)
{
    if (!tm_now)
        return 0;
    long key = (long)(tm_now->tm_year + 1900) * 1000000L +
               (long)tm_now->tm_yday * 1440L +
               (long)tm_now->tm_hour * 60L +
               (long)tm_now->tm_min;
    int day_bit = 1 << (tm_now->tm_wday % 7);
    int hit = 0;

    pthread_mutex_lock(&al_lock);
    for (int i = 0; i < count; i++) {
        struct local_alarm *a = &list[i];
        if (!a->enabled)
            continue;
        if (a->hour != tm_now->tm_hour || a->minute != tm_now->tm_min)
            continue;
        if (a->days != 0 && !(a->days & day_bit))
            continue;
        if (a->last_fired_key == key)
            continue;
        a->last_fired_key = key;
        if (a->days == 0) {
            a->enabled = 0;   /* one-shot alarm auto-disables */
            save_locked();
        }
        if (fired)
            *fired = *a;
        hit = 1;
        break;
    }
    pthread_mutex_unlock(&al_lock);
    return hit;
}

int alarms_tick(void)
{
    time_t now = time(NULL);
    struct tm tm_now;
    if (!localtime_r(&now, &tm_now))
        return 0;
    struct local_alarm fired;
    if (alarms_check_time(&tm_now, &fired)) {
        sat_local_alarm_fired(&fired);
        return 1;
    }
    return 0;
}
