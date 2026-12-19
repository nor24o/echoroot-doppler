/*
 * ota.h: Over-the-air self-updater with SHA-256 verification, ELF validation,
 * atomic swap, and trial-mode rollback (paired with S60satellite).
 */
#ifndef OTA_H
#define OTA_H

#include <stddef.h>
#include <stdint.h>

struct ota_manifest {
    char version[32];
    char url[512];
    char sha256[65];
    char summary[512];
    char release_url[512];
};

struct ota_status {
    int checked;              /* 1 once a manifest check has succeeded */
    int checking;             /* 1 while checking manifest */
    int in_progress;          /* 1 while downloading / installing */
    int has_progress;         /* 1 when progress 0..100 is meaningful */
    float progress;           /* 0..100 */
    int update_available;     /* 1 if latest_version > current_version */
    int trial_active;         /* 1 if running an uncommitted OTA trial */
    char current_version[32];
    char latest_version[32];
    char summary[512];
    char release_url[512];
    char last_error[192];
};

void ota_init(void);
void ota_check_async(void);
void ota_install_async(void);
void ota_get_status(struct ota_status *out);
int  ota_poll_dirty(void);       /* returns 1 once when status changed */
int  ota_restart_wanted(void);   /* returns 1 when binary was swapped and daemon should exit to restart */
void ota_tick(uint64_t now);     /* periodic check & trial commit */

/* Pure helpers exposed for unit testing */
int  ota_parse_manifest(const char *json, struct ota_manifest *out);
int  ota_version_newer(const char *current, const char *candidate);
int  ota_verify_elf_header(const uint8_t *hdr, size_t len, int require_arm);
int  ota_sha256_file(const char *path, char hex_out[65]);

#endif
