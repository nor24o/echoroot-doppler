/*
 * ota.c: Over-the-air self-updater for echo-satellite.
 *
 * Fetches manifest.json from cfg.ota_manifest_url (e.g. GitHub Releases),
 * compares semver against SAT_VERSION, downloads the replacement binary to
 * <ota_binary_path>.new while streaming SHA-256, verifies digest and ELF
 * header, backs up the current binary to <ota_binary_path>.prev, writes a
 * trial marker (<ota_trial_file>), atomically renames .new into place, and
 * requests a clean exit so S60satellite launches the new binary.
 *
 * If the new binary crashes 3 times before ota_trial_commit_s seconds of
 * healthy uptime, S60satellite automatically restores .prev.
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>

#include "sat.h"
#include "ota.h"
#include "sendspin/hash.h"

#define OTA_MANIFEST_MAX (32 * 1024)
#define OTA_BINARY_MAX   (16 * 1024 * 1024)
#define OTA_CONNECT_TIMEOUT_S 15
#define OTA_CHECK_TIMEOUT_S   30
#define OTA_DL_TIMEOUT_S      300

static pthread_mutex_t ota_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ota_status st;
static struct ota_manifest latest_manifest;
static _Atomic int ota_dirty = 0;
static _Atomic int ota_restart = 0;
static uint64_t started_at_ms;
static uint64_t next_auto_check_ms;

/* ---- pure parsing & verification helpers -------------------------------- */

static int parse_semver_part(const char **p)
{
    int v = 0;
    while (isdigit((unsigned char)**p)) {
        if (v < 100000)
            v = v * 10 + (**p - '0');
        (*p)++;
    }
    return v;
}

static void parse_semver(const char *s, int out[3])
{
    out[0] = out[1] = out[2] = 0;
    if (!s)
        return;
    while (*s && isspace((unsigned char)*s))
        s++;
    if (*s == 'v' || *s == 'V')
        s++;
    for (int i = 0; i < 3; i++) {
        out[i] = parse_semver_part(&s);
        if (*s == '.')
            s++;
        else
            break;
    }
}

int ota_version_newer(const char *current, const char *candidate)
{
    int a[3], b[3];
    if (!candidate || !*candidate)
        return 0;
    parse_semver(current, a);
    parse_semver(candidate, b);
    for (int i = 0; i < 3; i++) {
        if (b[i] != a[i])
            return b[i] > a[i] ? 1 : 0;
    }
    return 0;
}

/* Extract top-level JSON string value for key. Handles standard escapes. */
static int json_get_string(const char *json, const char *key, char *dst, size_t cap)
{
    size_t klen = strlen(key);
    const char *p = json;
    int depth = 0;

    if (!json || !dst || cap == 0)
        return -1;
    dst[0] = 0;

    while (*p) {
        if (*p == '{') {
            depth++;
            p++;
            continue;
        }
        if (*p == '}') {
            if (depth > 0)
                depth--;
            p++;
            continue;
        }
        if (*p != '"') {
            p++;
            continue;
        }
        /* Read string token */
        p++;
        const char *start = p;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1])
                p += 2;
            else
                p++;
        }
        size_t slen = (size_t)(p - start);
        if (*p == '"')
            p++;

        /* Skip whitespace to see if this was a key at depth 1 */
        const char *q = p;
        while (*q && isspace((unsigned char)*q))
            q++;
        if (depth == 1 && *q == ':' && slen == klen && memcmp(start, key, klen) == 0) {
            q++;
            while (*q && isspace((unsigned char)*q))
                q++;
            if (*q != '"')
                return -1;
            q++;
            size_t n = 0;
            while (*q && *q != '"') {
                char c = *q++;
                if (c == '\\' && *q) {
                    char e = *q++;
                    switch (e) {
                    case '"':  c = '"'; break;
                    case '\\': c = '\\'; break;
                    case '/':  c = '/'; break;
                    case 'n':  c = '\n'; break;
                    case 'r':  c = '\r'; break;
                    case 't':  c = '\t'; break;
                    default:   c = e; break;
                    }
                }
                if (n + 1 < cap)
                    dst[n++] = c;
            }
            dst[n] = 0;
            return *q == '"' ? 0 : -1;
        }
    }
    return -1;
}

static int valid_hex64(const char *s)
{
    if (strlen(s) != 64)
        return 0;
    for (int i = 0; i < 64; i++)
        if (!isxdigit((unsigned char)s[i]))
            return 0;
    return 1;
}

int ota_parse_manifest(const char *json, struct ota_manifest *out)
{
    struct ota_manifest m;
    memset(&m, 0, sizeof(m));

    if (json_get_string(json, "version", m.version, sizeof(m.version)) < 0 || !m.version[0])
        return -1;
    if (json_get_string(json, "url", m.url, sizeof(m.url)) < 0)
        return -1;
    if (strncmp(m.url, "https://", 8) != 0 && strncmp(m.url, "http://", 7) != 0)
        return -1;
    if (json_get_string(json, "sha256", m.sha256, sizeof(m.sha256)) < 0 || !valid_hex64(m.sha256))
        return -1;
    for (int i = 0; i < 64; i++)
        m.sha256[i] = (char)tolower((unsigned char)m.sha256[i]);

    json_get_string(json, "summary", m.summary, sizeof(m.summary));
    json_get_string(json, "release_url", m.release_url, sizeof(m.release_url));
    *out = m;
    return 0;
}

int ota_verify_elf_header(const uint8_t *hdr, size_t len, int require_arm)
{
    if (!hdr || len < 20)
        return -1;
    /* Magic: 0x7f 'E' 'L' 'F' */
    if (hdr[0] != 0x7f || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F')
        return -1;
    if (require_arm) {
        /* EI_CLASS = 1 (32-bit), EI_DATA = 1 (little-endian), e_machine = 40 (EM_ARM) */
        if (hdr[4] != 1 || hdr[5] != 1)
            return -1;
        uint16_t machine = (uint16_t)(hdr[18] | ((uint16_t)hdr[19] << 8));
        if (machine != 40)
            return -1;
    }
    return 0;
}

static void hex_encode(const uint8_t digest[32], char out[65])
{
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2]     = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out[64] = 0;
}

int ota_sha256_file(const char *path, char hex_out[65])
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    struct sha256 ctx;
    sha256_init(&ctx);
    uint8_t buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        sha256_update(&ctx, buf, n);
    int err = ferror(f);
    fclose(f);
    if (err)
        return -1;
    uint8_t digest[32];
    sha256_final(&ctx, digest);
    hex_encode(digest, hex_out);
    return 0;
}

/* ---- curl callbacks ----------------------------------------------------- */

struct mem_buf {
    char *data;
    size_t len, cap;
    int overflow;
};

static size_t mem_write_cb(void *ptr, size_t size, size_t nmemb, void *user)
{
    struct mem_buf *b = user;
    size_t total = size * nmemb;
    if (b->len + total + 1 > b->cap) {
        b->overflow = 1;
        return 0;
    }
    memcpy(b->data + b->len, ptr, total);
    b->len += total;
    b->data[b->len] = 0;
    return total;
}

struct dl_ctx {
    FILE *fp;
    struct sha256 sha;
    uint8_t elf_hdr[20];
    size_t elf_got;
    size_t bytes;
    int overflow;
    int last_pct;
};

static size_t dl_write_cb(void *ptr, size_t size, size_t nmemb, void *user)
{
    struct dl_ctx *d = user;
    size_t total = size * nmemb;
    if (d->bytes + total > OTA_BINARY_MAX) {
        d->overflow = 1;
        return 0;
    }
    if (d->elf_got < sizeof(d->elf_hdr)) {
        size_t take = sizeof(d->elf_hdr) - d->elf_got;
        if (take > total)
            take = total;
        memcpy(d->elf_hdr + d->elf_got, ptr, take);
        d->elf_got += take;
    }
    if (fwrite(ptr, 1, total, d->fp) != total)
        return 0;
    sha256_update(&d->sha, ptr, total);
    d->bytes += total;
    return total;
}

static int dl_progress_cb(void *user, curl_off_t dltotal, curl_off_t dlnow,
                          curl_off_t ultotal, curl_off_t ulnow)
{
    struct dl_ctx *d = user;
    (void)ultotal;
    (void)ulnow;
    if (dltotal > 0) {
        int pct = (int)((dlnow * 100) / dltotal);
        if (pct < 0) pct = 0;
        if (pct > 99) pct = 99;
        if (pct >= d->last_pct + 5 || (pct > 0 && d->last_pct == 0)) {
            d->last_pct = pct;
            pthread_mutex_lock(&ota_lock);
            st.has_progress = 1;
            st.progress = (float)pct;
            pthread_mutex_unlock(&ota_lock);
            atomic_store(&ota_dirty, 1);
        }
    }
    return 0;
}

static void ensure_clock_sane(void)
{
    if (time(NULL) >= 1700000000L)
        return;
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
    if (pid > 0) {
        for (int i = 0; i < 50; i++) {
            int status = 0;
            if (waitpid(pid, &status, WNOHANG) == pid)
                return;
            usleep(100000);
        }
    }
}

static CURL *ota_curl_new(const char *url, long timeout_s)
{
    ensure_clock_sane();
    CURL *c = curl_easy_init();
    if (!c)
        return NULL;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, (long)OTA_CONNECT_TIMEOUT_S);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, timeout_s);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "echo-satellite/" SAT_VERSION);
    if (cfg.tls_insecure) {
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    return c;
}

static int fetch_manifest_sync(struct ota_manifest *out, char *err, size_t err_cap)
{
    if (!cfg.ota_manifest_url[0]) {
        strcopy(err, err_cap, "ota_manifest_url not configured");
        return -1;
    }
    char *buf = calloc(1, OTA_MANIFEST_MAX);
    if (!buf) {
        strcopy(err, err_cap, "out of memory");
        return -1;
    }
    struct mem_buf mb = { .data = buf, .len = 0, .cap = OTA_MANIFEST_MAX, .overflow = 0 };
    CURL *c = ota_curl_new(cfg.ota_manifest_url, OTA_CHECK_TIMEOUT_S);
    if (!c) {
        free(buf);
        strcopy(err, err_cap, "curl init failed");
        return -1;
    }
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &mb);

    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);

    if (rc != CURLE_OK) {
        snprintf(err, err_cap, "manifest fetch failed: %s", curl_easy_strerror(rc));
        free(buf);
        return -1;
    }
    if (code < 200 || code >= 300) {
        snprintf(err, err_cap, "manifest HTTP %ld", code);
        free(buf);
        return -1;
    }
    if (mb.overflow) {
        strcopy(err, err_cap, "manifest too large");
        free(buf);
        return -1;
    }
    if (ota_parse_manifest(buf, out) < 0) {
        strcopy(err, err_cap, "invalid manifest JSON");
        free(buf);
        return -1;
    }
    free(buf);
    return 0;
}

static int copy_file(const char *src, const char *dst, mode_t mode)
{
    FILE *in = fopen(src, "rb");
    if (!in)
        return -1;
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    uint8_t buf[4096];
    size_t n;
    int err = 0;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            err = 1;
            break;
        }
    }
    if (ferror(in) || fflush(out) != 0)
        err = 1;
    if (!err)
        fsync(fileno(out));
    fclose(in);
    fclose(out);
    if (err) {
        unlink(dst);
        return -1;
    }
    chmod(dst, mode);
    return 0;
}

static void *check_thread(void *arg)
{
    (void)arg;
    struct ota_manifest m;
    char err[192] = "";
    int ok = fetch_manifest_sync(&m, err, sizeof(err)) == 0;

    pthread_mutex_lock(&ota_lock);
    st.checking = 0;
    if (ok) {
        latest_manifest = m;
        st.checked = 1;
        strcopy(st.latest_version, sizeof(st.latest_version), m.version);
        strcopy(st.summary, sizeof(st.summary), m.summary);
        strcopy(st.release_url, sizeof(st.release_url), m.release_url);
        st.update_available = ota_version_newer(st.current_version, m.version);
        st.last_error[0] = 0;
        logi("ota: check complete: current=%s latest=%s%s",
             st.current_version, st.latest_version,
             st.update_available ? " (update available)" : " (up to date)");
    } else {
        strcopy(st.last_error, sizeof(st.last_error), err);
        logw("ota: %s", err);
    }
    pthread_mutex_unlock(&ota_lock);
    atomic_store(&ota_dirty, 1);
    return NULL;
}

static void *install_thread(void *arg)
{
    (void)arg;
    struct ota_manifest m;
    char err[192] = "";
    int have_manifest = 0;

    pthread_mutex_lock(&ota_lock);
    if (st.checked && latest_manifest.url[0]) {
        m = latest_manifest;
        have_manifest = 1;
    }
    pthread_mutex_unlock(&ota_lock);

    if (!have_manifest) {
        if (fetch_manifest_sync(&m, err, sizeof(err)) < 0)
            goto fail;
        pthread_mutex_lock(&ota_lock);
        latest_manifest = m;
        st.checked = 1;
        strcopy(st.latest_version, sizeof(st.latest_version), m.version);
        strcopy(st.summary, sizeof(st.summary), m.summary);
        strcopy(st.release_url, sizeof(st.release_url), m.release_url);
        st.update_available = ota_version_newer(st.current_version, m.version);
        pthread_mutex_unlock(&ota_lock);
    }

    char new_path[256], prev_path[256];
    snprintf(new_path, sizeof(new_path), "%s.new", cfg.ota_binary_path);
    snprintf(prev_path, sizeof(prev_path), "%s.prev", cfg.ota_binary_path);

    FILE *fp = fopen(new_path, "wb");
    if (!fp) {
        snprintf(err, sizeof(err), "cannot open %.80s: %.80s", new_path, strerror(errno));
        goto fail;
    }

    struct dl_ctx dl;
    memset(&dl, 0, sizeof(dl));
    dl.fp = fp;
    sha256_init(&dl.sha);

    CURL *c = ota_curl_new(m.url, OTA_DL_TIMEOUT_S);
    if (!c) {
        fclose(fp);
        unlink(new_path);
        strcopy(err, sizeof(err), "curl init failed");
        goto fail;
    }
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, dl_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &dl);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, dl_progress_cb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &dl);

    logi("ota: downloading %s (%s)", m.version, m.url);
    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);

    if (rc != CURLE_OK || code < 200 || code >= 300 || dl.overflow || dl.bytes < 1024) {
        unlink(new_path);
        if (dl.overflow)
            strcopy(err, sizeof(err), "binary exceeds size limit");
        else if (rc != CURLE_OK)
            snprintf(err, sizeof(err), "download failed: %.150s", curl_easy_strerror(rc));
        else
            snprintf(err, sizeof(err), "download HTTP %ld (%zu bytes)", code, dl.bytes);
        goto fail;
    }

    /* Verify SHA-256 digest */
    uint8_t digest[32];
    char got_hex[65];
    sha256_final(&dl.sha, digest);
    hex_encode(digest, got_hex);
    if (strcmp(got_hex, m.sha256) != 0) {
        unlink(new_path);
        snprintf(err, sizeof(err), "SHA-256 mismatch (got %.12s..., expected %.12s...)", got_hex, m.sha256);
        goto fail;
    }

    /* Verify ELF architecture (ARM 32-bit on target) */
#ifdef OTA_ALLOW_NATIVE_ELF
    int require_arm = 0;
#else
    int require_arm = 1;
#endif
    if (ota_verify_elf_header(dl.elf_hdr, dl.elf_got, require_arm) < 0) {
        unlink(new_path);
        strcopy(err, sizeof(err), "downloaded file is not a valid ARM32 ELF binary");
        goto fail;
    }

    chmod(new_path, 0755);

    /* Back up current binary before atomic replace */
    if (access(cfg.ota_binary_path, F_OK) == 0) {
        if (copy_file(cfg.ota_binary_path, prev_path, 0755) < 0) {
            unlink(new_path);
            snprintf(err, sizeof(err), "backup to %.80s failed: %.70s", prev_path, strerror(errno));
            goto fail;
        }
    }

    /* Write trial marker (strike count 0) so S60satellite rolls back on crash loop */
    if (cfg.ota_trial_file[0]) {
        FILE *tf = fopen(cfg.ota_trial_file, "w");
        if (tf) {
            fprintf(tf, "0\n");
            fflush(tf);
            fsync(fileno(tf));
            fclose(tf);
        }
    }

    if (rename(new_path, cfg.ota_binary_path) < 0) {
        unlink(new_path);
        if (cfg.ota_trial_file[0])
            unlink(cfg.ota_trial_file);
        snprintf(err, sizeof(err), "atomic install failed: %.150s", strerror(errno));
        goto fail;
    }
    sync();

    pthread_mutex_lock(&ota_lock);
    st.in_progress = 0;
    st.has_progress = 1;
    st.progress = 100.0f;
    st.last_error[0] = 0;
    pthread_mutex_unlock(&ota_lock);
    atomic_store(&ota_dirty, 1);
    logi("ota: installed %s (sha256 %.12s...), restarting into trial mode", m.version, got_hex);
    atomic_store(&ota_restart, 1);
    return NULL;

fail:
    pthread_mutex_lock(&ota_lock);
    st.in_progress = 0;
    st.has_progress = 0;
    st.progress = 0.0f;
    strcopy(st.last_error, sizeof(st.last_error), err);
    pthread_mutex_unlock(&ota_lock);
    atomic_store(&ota_dirty, 1);
    loge("ota: %s", err);
    return NULL;
}

/* ---- public lifecycle --------------------------------------------------- */

void ota_init(void)
{
    pthread_mutex_lock(&ota_lock);
    memset(&st, 0, sizeof(st));
    strcopy(st.current_version, sizeof(st.current_version), SAT_VERSION);
    strcopy(st.latest_version, sizeof(st.latest_version), SAT_VERSION);
    if (cfg.ota_trial_file[0] && access(cfg.ota_trial_file, F_OK) == 0) {
        st.trial_active = 1;
        logi("ota: running in trial mode; will commit after %d s of healthy uptime",
             cfg.ota_trial_commit_s);
    }
    pthread_mutex_unlock(&ota_lock);

    started_at_ms = now_ms();
    if (cfg.ota_check_hours > 0 && cfg.ota_manifest_url[0])
        next_auto_check_ms = started_at_ms + 30000; /* first check 30 s after boot */
    else
        next_auto_check_ms = 0;
}

void ota_check_async(void)
{
    pthread_mutex_lock(&ota_lock);
    if (st.checking || st.in_progress) {
        pthread_mutex_unlock(&ota_lock);
        return;
    }
    st.checking = 1;
    st.last_error[0] = 0;
    pthread_mutex_unlock(&ota_lock);
    atomic_store(&ota_dirty, 1);

    pthread_t th;
    if (pthread_create(&th, NULL, check_thread, NULL) == 0) {
        pthread_detach(th);
    } else {
        pthread_mutex_lock(&ota_lock);
        st.checking = 0;
        strcopy(st.last_error, sizeof(st.last_error), "cannot start check thread");
        pthread_mutex_unlock(&ota_lock);
        atomic_store(&ota_dirty, 1);
    }
}

void ota_install_async(void)
{
    pthread_mutex_lock(&ota_lock);
    if (st.in_progress || st.checking) {
        pthread_mutex_unlock(&ota_lock);
        return;
    }
    st.in_progress = 1;
    st.has_progress = 1;
    st.progress = 0.0f;
    st.last_error[0] = 0;
    pthread_mutex_unlock(&ota_lock);
    atomic_store(&ota_dirty, 1);

    pthread_t th;
    if (pthread_create(&th, NULL, install_thread, NULL) == 0) {
        pthread_detach(th);
    } else {
        pthread_mutex_lock(&ota_lock);
        st.in_progress = 0;
        st.has_progress = 0;
        strcopy(st.last_error, sizeof(st.last_error), "cannot start install thread");
        pthread_mutex_unlock(&ota_lock);
        atomic_store(&ota_dirty, 1);
    }
}

void ota_get_status(struct ota_status *out)
{
    pthread_mutex_lock(&ota_lock);
    *out = st;
    pthread_mutex_unlock(&ota_lock);
}

int ota_poll_dirty(void)
{
    return atomic_exchange(&ota_dirty, 0);
}

int ota_restart_wanted(void)
{
    return atomic_load(&ota_restart);
}

void ota_tick(uint64_t now)
{
    /* Commit trial once daemon has stayed healthy for ota_trial_commit_s */
    int should_commit = 0;
    pthread_mutex_lock(&ota_lock);
    if (st.trial_active && now >= started_at_ms + (uint64_t)cfg.ota_trial_commit_s * 1000ULL) {
        st.trial_active = 0;
        should_commit = 1;
    }
    pthread_mutex_unlock(&ota_lock);

    if (should_commit) {
        if (cfg.ota_trial_file[0])
            unlink(cfg.ota_trial_file);
        logi("ota: trial committed; %s is now permanent", SAT_VERSION);
        atomic_store(&ota_dirty, 1);
    }

    if (next_auto_check_ms && now >= next_auto_check_ms) {
        next_auto_check_ms = now + (uint64_t)cfg.ota_check_hours * 3600ULL * 1000ULL;
        ota_check_async();
    }
}
