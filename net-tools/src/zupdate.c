// zupdate: Zandex's system updates (plans/update-service.md).
//
//   zupdate status                 the installed version, the state, what is offered
//   zupdate check                  read the signed list of releases, say what is new
//   zupdate download [--progress]  fetch what changed (patches or whole files), check
//                                  every file, stage it; ready for the next restart
//   zupdate channel [NAME]         show or choose stable, beta, nightly or alpha
//   zupdate install [--no-restart] put a staged update's boot files on the ESP, mark
//                                  it for the kernel and restart (the restart button)
//   zupdate cancel                 drop a staged or half-downloaded update
//
// As /bin/update-manager (a boot service) it is the daemon: it checks once
// UPDATE_FIRST_CHECK seconds (600) after it starts and then every day, never
// downloads by itself, and acts on what Settings asks through the settings
// store (update.request = "check N" | "download N" | "cancel N" | "restart N" |
// "shutdown N"). What it finds
// it publishes there too: update.state (idle, checking, uptodate, available,
// downloading, ready, failed, none), update.version, update.size, update.done,
// update.error, update.notes, update.checked, update.current, update.older.
//
// Trust: releases/updates.json is signed with the release key
// (/etc/ssl/release-key.pem); its serial never goes back (/config/update/state);
// it names each release's manifest by SHA-256, and the manifest every file.
// Files come from releases/objects/AB/SHA256 (gzip) or, for a file whose
// installed copy is known, releases/patches/FROM-TO.zst (zstd --patch-from).
// Every file is checked against the manifest before it is staged.
//
// Staged updates live in /config/update/staged/VERSION (files/ and manifest);
// /config/update/pending names the one to put in place at the next start.
// UPDATE_URL, UPDATE_KEY, UPDATE_CA (or url=, key=, ca= in /config/update.conf)
// point it at another server (the tests').
#include "../../outside/ilibcxx/include/instantos/settings.h"
#include "instantos_net.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <zlib.h>
#include <zstd.h>

#define DEFAULT_URL "https://pkg.zandex.org/releases"
#define DEFAULT_KEY "/etc/ssl/release-key.pem"
#define DEFAULT_CA "/etc/ssl/certs/ca-certificates.crt"
#define STATE_DIR "/config/update"
#define INSTALLED_MANIFEST "/System/manifest"
#define INSTALLED_VERSION "/System/version"

static char gUrl[512] = DEFAULT_URL, gKey[256] = DEFAULT_KEY, gCa[256] = DEFAULT_CA;
static int gProgress, gDaemon, gUseStore;
static char gCurrent[64] = "unknown", gChannel[32] = "alpha";
static long gCancelSeq;   // daemon: the request number a cancel must exceed

// --- output -----------------------------------------------------------------

static void say(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    fflush(stdout);
}

// "@" lines for programs that follow the command (Settings, tests).
static void at(const char* format, ...) {
    if (!gProgress) return;
    va_list args;
    va_start(args, format);
    printf("@");
    vprintf(format, args);
    printf("\n");
    va_end(args);
    fflush(stdout);
}

static void logline(const char* format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (gDaemon) {
        fprintf(stderr, "[update] %s\n", text);
    } else {
        fprintf(stderr, "zupdate: %s\n", text);
    }
}

static void store(const char* key, const char* value) {
    if (gUseStore) is_set(key, value);
}

static void store_int(const char* key, long long value) {
    char text[32];
    snprintf(text, sizeof(text), "%lld", value);
    store(key, text);
}

static void set_state(const char* state) { store("update.state", state); }

static void fail_state(const char* why) {
    store("update.error", why);
    set_state("failed");
    at("error %s", why);
}

// --- files ------------------------------------------------------------------

static char* read_file(const char* path, size_t* sizeOut) {
    FILE* file = fopen(path, "rb");
    if (!file) return NULL;
    size_t capacity = 65536, size = 0;
    char* data = malloc(capacity + 1);
    if (!data) { fclose(file); return NULL; }
    for (;;) {
        size_t got = fread(data + size, 1, capacity - size, file);
        size += got;
        if (got == 0) break;
        if (size == capacity) {
            char* bigger = realloc(data, (capacity *= 2) + 1);
            if (!bigger) { free(data); fclose(file); return NULL; }
            data = bigger;
        }
    }
    fclose(file);
    data[size] = 0;
    if (sizeOut) *sizeOut = size;
    return data;
}

static int mkdirs(const char* path) {
    char buffer[1024];
    snprintf(buffer, sizeof(buffer), "%s", path);
    for (char* p = buffer + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(buffer, 0755) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    return mkdir(buffer, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

static int mkparent(const char* path) {
    char buffer[1024];
    snprintf(buffer, sizeof(buffer), "%s", path);
    char* slash = strrchr(buffer, '/');
    if (!slash || slash == buffer) return 0;
    *slash = 0;
    return mkdirs(buffer);
}

static void remove_tree(const char* path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR* dir = opendir(path);
        if (dir) {
            struct dirent* e;
            while ((e = readdir(dir))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char child[1024];
                snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
                remove_tree(child);
            }
            closedir(dir);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static int write_file(const char* path, const char* data, size_t size) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE* f = fopen(tmp, "wb");
    if (!f) return -1;
    int ok = fwrite(data, 1, size, f) == size;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

// The root is a disk we may write: /etc/mtab has "/dev/root / TYPE rw".
static int root_writable(void) {
    char* mtab = read_file("/etc/mtab", NULL);
    if (!mtab) return 0;
    int writable = 0;
    for (char* line = strtok(mtab, "\n"); line; line = strtok(NULL, "\n")) {
        if (strncmp(line, "/dev/root / ", 12) == 0) writable = strstr(line, " rw") != NULL;
    }
    free(mtab);
    return writable;
}

// --- hashes and the signature -----------------------------------------------

typedef struct {
    EVP_MD_CTX* context;
} hasher;

static void hash_begin(hasher* h) {
    h->context = EVP_MD_CTX_new();
    EVP_DigestInit_ex(h->context, EVP_sha256(), NULL);
}

static void hash_add(hasher* h, const void* data, size_t size) { EVP_DigestUpdate(h->context, data, size); }

static void hash_end(hasher* h, char hex[65]) {
    unsigned char digest[32];
    unsigned int length = 0;
    EVP_DigestFinal_ex(h->context, digest, &length);
    EVP_MD_CTX_free(h->context);
    for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", digest[i]);
}

static int sha256_file(const char* path, char hex[65]) {
    FILE* file = fopen(path, "rb");
    if (!file) return -1;
    hasher h;
    hash_begin(&h);
    static unsigned char buffer[65536];
    size_t got;
    while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0) hash_add(&h, buffer, got);
    fclose(file);
    hash_end(&h, hex);
    return 0;
}

static void sha256_data(const void* data, size_t size, char hex[65]) {
    hasher h;
    hash_begin(&h);
    hash_add(&h, data, size);
    hash_end(&h, hex);
}

static int verify_signature(const char* data, size_t size, const char* signature, size_t signatureSize) {
    FILE* keyFile = fopen(gKey, "r");
    if (!keyFile) return -2;
    EVP_PKEY* key = PEM_read_PUBKEY(keyFile, NULL, NULL, NULL);
    fclose(keyFile);
    if (!key) return -2;
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    int ok = EVP_DigestVerifyInit(context, NULL, NULL, NULL, key) == 1 &&
             EVP_DigestVerify(context, (const unsigned char*)signature, signatureSize, (const unsigned char*)data, size) == 1;
    EVP_MD_CTX_free(context);
    EVP_PKEY_free(key);
    return ok ? 0 : -3;
}

// --- the network ------------------------------------------------------------

static CURL* gCurl;
static long long gDoneBefore, gTotal;   // bytes of the whole download, for progress
static int gLastPermille = -1;
static time_t gLastStore;

static int check_cancel(void);

static int on_progress(void* user, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    (void)user; (void)dltotal; (void)ultotal; (void)ulnow;
    if (gTotal > 0) {
        long long done = gDoneBefore + dlnow;
        int permille = (int)(done * 1000 / gTotal);
        if (permille > 1000) permille = 1000;
        if (permille != gLastPermille) {
            gLastPermille = permille;
            at("progress %d", permille / 10);
            time_t now = time(NULL);
            if (now != gLastStore) {
                gLastStore = now;
                store_int("update.done", done);
            }
        }
    }
    return check_cancel() ? 1 : 0;
}

static size_t to_file(char* data, size_t size, size_t count, void* file) {
    return fwrite(data, size, count, (FILE*)file);
}

// GET url (relative to gUrl) into path. Returns 0, or the HTTP status, or -1.
static int fetch(const char* relative, const char* path) {
    if (!gCurl) {
        gCurl = curl_easy_init();
        if (!gCurl) return -1;
    }
    char url[1024];
    snprintf(url, sizeof(url), "%s/%s", gUrl, relative);
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s.part", path);
    FILE* out = fopen(tmp, "wb");
    if (!out) return -1;
    curl_easy_reset(gCurl);
    curl_easy_setopt(gCurl, CURLOPT_URL, url);
    curl_easy_setopt(gCurl, CURLOPT_CAINFO, gCa);
    curl_easy_setopt(gCurl, CURLOPT_PROTOCOLS_STR, "https,http");
    curl_easy_setopt(gCurl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(gCurl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(gCurl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(gCurl, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(gCurl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(gCurl, CURLOPT_USERAGENT, "zupdate/1");
    curl_easy_setopt(gCurl, CURLOPT_WRITEFUNCTION, to_file);
    curl_easy_setopt(gCurl, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(gCurl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(gCurl, CURLOPT_XFERINFOFUNCTION, on_progress);
    CURLcode result = curl_easy_perform(gCurl);
    int closed = fclose(out);
    if (result != CURLE_OK || closed != 0) {
        long status = 0;
        curl_easy_getinfo(gCurl, CURLINFO_RESPONSE_CODE, &status);
        unlink(tmp);
        if (result == CURLE_ABORTED_BY_CALLBACK) return -2;
        logline("%s: %s (HTTP %ld)", url, curl_easy_strerror(result), status);
        return status > 0 ? (int)status : -1;
    }
    curl_off_t got = 0;
    curl_easy_getinfo(gCurl, CURLINFO_SIZE_DOWNLOAD_T, &got);
    gDoneBefore += (long long)got;
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

// --- manifests --------------------------------------------------------------

typedef struct {
    char* path;
    char sha[65];
    long long size;
    int mode;
} entry;

typedef struct {
    char from[65], to[65];
    long long size;
} patch;

typedef struct {
    char version[64], channel[32];
    entry* files;
    int count, capacity;
    patch* patches;
    int patchCount, patchCapacity;
} manifest;

static void manifest_free(manifest* m) {
    for (int i = 0; i < m->count; i++) free(m->files[i].path);
    free(m->files);
    free(m->patches);
    memset(m, 0, sizeof(*m));
}

static int is_hex64(const char* s) {
    for (int i = 0; i < 64; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    return s[64] == 0 || s[64] == ' ' || s[64] == '\n';
}

static int path_ok(const char* p) {
    if (!*p || *p == '/' || strstr(p, "//") || p[strlen(p) - 1] == '/') return 0;
    const char* part = p;
    for (;;) {
        const char* slash = strchr(part, '/');
        size_t length = slash ? (size_t)(slash - part) : strlen(part);
        if ((length == 1 && part[0] == '.') || (length == 2 && part[0] == '.' && part[1] == '.')) return 0;
        if (!slash) break;
        part = slash + 1;
    }
    for (const char* c = p; *c; c++)
        if ((unsigned char)*c < 0x20 || *c == '\\') return 0;
    return 1;
}

static int by_path(const void* a, const void* b) { return strcmp(((const entry*)a)->path, ((const entry*)b)->path); }

// Parses a manifest (see zandex-web's internal/update). 0 or -1.
static int manifest_parse(char* text, manifest* m) {
    memset(m, 0, sizeof(*m));
    int line = 0;
    for (char* next = text; next && *next;) {
        char* s = next;
        char* nl = strchr(s, '\n');
        if (nl) { *nl = 0; next = nl + 1; } else next = NULL;
        line++;
        if (line == 1) {
            if (strcmp(s, "zandex-manifest 1") != 0) return -1;
            continue;
        }
        if (!strncmp(s, "version ", 8)) {
            snprintf(m->version, sizeof(m->version), "%s", s + 8);
        } else if (!strncmp(s, "channel ", 8)) {
            snprintf(m->channel, sizeof(m->channel), "%s", s + 8);
        } else if (!strncmp(s, "f ", 2)) {
            char* sha = s + 2;
            if (!is_hex64(sha)) return -1;
            char* rest = sha + 65;
            char* end;
            long long size = strtoll(rest, &end, 10);
            if (*end != ' ' || size < 0) return -1;
            long mode = strtol(end + 1, &end, 8);
            if (*end != ' ' || mode & ~0777) return -1;
            const char* path = end + 1;
            if (!path_ok(path)) return -1;
            if (m->count == m->capacity) {
                m->capacity = m->capacity ? m->capacity * 2 : 1024;
                m->files = realloc(m->files, (size_t)m->capacity * sizeof(entry));
            }
            entry* e = &m->files[m->count++];
            memcpy(e->sha, sha, 64);
            e->sha[64] = 0;
            e->size = size;
            e->mode = (int)mode;
            e->path = strdup(path);
        } else if (!strncmp(s, "p ", 2)) {
            if (!is_hex64(s + 2) || !is_hex64(s + 67)) return -1;
            if (m->patchCount == m->patchCapacity) {
                m->patchCapacity = m->patchCapacity ? m->patchCapacity * 2 : 64;
                m->patches = realloc(m->patches, (size_t)m->patchCapacity * sizeof(patch));
            }
            patch* p = &m->patches[m->patchCount++];
            memcpy(p->from, s + 2, 64);
            p->from[64] = 0;
            memcpy(p->to, s + 67, 64);
            p->to[64] = 0;
            p->size = atoll(s + 132);
        } else if (*s && *s != '#' && strncmp(s, "r ", 2)) {
            return -1;
        }
    }
    if (!m->version[0] || m->count == 0) return -1;
    qsort(m->files, (size_t)m->count, sizeof(entry), by_path);
    return 0;
}

static const entry* manifest_find(const manifest* m, const char* path) {
    entry key = {.path = (char*)path};
    return bsearch(&key, m->files, (size_t)m->count, sizeof(entry), by_path);
}

static const patch* manifest_patch(const manifest* m, const char* from, const char* to) {
    for (int i = 0; i < m->patchCount; i++)
        if (!strcmp(m->patches[i].from, from) && !strcmp(m->patches[i].to, to)) return &m->patches[i];
    return NULL;
}

static int load_manifest(const char* path, manifest* m) {
    char* text = read_file(path, NULL);
    if (!text) return -1;
    int r = manifest_parse(text, m);
    free(text);
    return r;
}

// --- the feed (a small JSON reader for updates.json) ------------------------

typedef struct {
    char version[64], channel[32], notes[256], manifest[65];
    long long manifestSize;
} release;

typedef struct {
    const char* p;
    const char* end;
} cursor;

static void skip_ws(cursor* c) {
    while (c->p < c->end && isspace((unsigned char)*c->p)) c->p++;
}

static int read_string(cursor* c, char* out, size_t capacity) {
    skip_ws(c);
    if (c->p >= c->end || *c->p != '"') return -1;
    c->p++;
    size_t n = 0;
    while (c->p < c->end && *c->p != '"') {
        char ch = *c->p++;
        if (ch == '\\' && c->p < c->end) {
            ch = *c->p++;
            if (ch == 'n') ch = ' ';
            else if (ch == 'u') { c->p += 4; ch = '?'; if (c->p > c->end) return -1; }
        }
        if (out && n + 1 < capacity) out[n++] = ch;
    }
    if (c->p >= c->end) return -1;
    c->p++;
    if (out) out[n] = 0;
    return 0;
}

static int skip_value(cursor* c);

static int skip_container(cursor* c, char close) {
    c->p++;
    for (;;) {
        skip_ws(c);
        if (c->p >= c->end) return -1;
        if (*c->p == close) { c->p++; return 0; }
        if (*c->p == ',') { c->p++; continue; }
        if (close == '}') {
            if (read_string(c, NULL, 0)) return -1;
            skip_ws(c);
            if (c->p >= c->end || *c->p != ':') return -1;
            c->p++;
        }
        if (skip_value(c)) return -1;
    }
}

static int skip_value(cursor* c) {
    skip_ws(c);
    if (c->p >= c->end) return -1;
    if (*c->p == '"') return read_string(c, NULL, 0);
    if (*c->p == '{') return skip_container(c, '}');
    if (*c->p == '[') return skip_container(c, ']');
    while (c->p < c->end && !strchr(",}] \t\r\n", *c->p)) c->p++;
    return 0;
}

static long long read_number(cursor* c) {
    skip_ws(c);
    char* end;
    long long v = strtoll(c->p, &end, 10);
    c->p = end;
    return v;
}

// One release object: {"version": ..., "manifest": {"sha256": ..., "size": N}, ...}
static int read_release(cursor* c, release* r) {
    memset(r, 0, sizeof(*r));
    skip_ws(c);
    if (c->p >= c->end || *c->p != '{') return -1;
    c->p++;
    for (;;) {
        skip_ws(c);
        if (c->p < c->end && *c->p == '}') { c->p++; break; }
        if (c->p < c->end && *c->p == ',') { c->p++; continue; }
        char key[32];
        if (read_string(c, key, sizeof(key))) return -1;
        skip_ws(c);
        if (c->p >= c->end || *c->p != ':') return -1;
        c->p++;
        if (!strcmp(key, "version")) { if (read_string(c, r->version, sizeof(r->version))) return -1; }
        else if (!strcmp(key, "channel")) { if (read_string(c, r->channel, sizeof(r->channel))) return -1; }
        else if (!strcmp(key, "notes")) { if (read_string(c, r->notes, sizeof(r->notes))) return -1; }
        else if (!strcmp(key, "manifest")) {
            skip_ws(c);
            if (c->p >= c->end || *c->p != '{') return -1;
            c->p++;
            for (;;) {
                skip_ws(c);
                if (c->p < c->end && *c->p == '}') { c->p++; break; }
                if (c->p < c->end && *c->p == ',') { c->p++; continue; }
                char k2[16];
                if (read_string(c, k2, sizeof(k2))) return -1;
                skip_ws(c);
                if (c->p >= c->end || *c->p != ':') return -1;
                c->p++;
                if (!strcmp(k2, "sha256")) { if (read_string(c, r->manifest, sizeof(r->manifest))) return -1; }
                else if (!strcmp(k2, "size")) r->manifestSize = read_number(c);
                else if (skip_value(c)) return -1;
            }
        } else if (skip_value(c)) return -1;
    }
    return r->version[0] && strlen(r->manifest) == 64 ? 0 : -1;
}

typedef struct {
    long long serial;
    release* releases;
    int count;
} feed;

static int parse_feed(const char* data, size_t size, feed* f) {
    memset(f, 0, sizeof(*f));
    cursor c = {data, data + size};
    skip_ws(&c);
    if (c.p >= c.end || *c.p != '{') return -1;
    c.p++;
    for (;;) {
        skip_ws(&c);
        if (c.p >= c.end) return -1;
        if (*c.p == '}') break;
        if (*c.p == ',') { c.p++; continue; }
        char key[32];
        if (read_string(&c, key, sizeof(key))) return -1;
        skip_ws(&c);
        if (c.p >= c.end || *c.p != ':') return -1;
        c.p++;
        if (!strcmp(key, "serial")) {
            f->serial = read_number(&c);
        } else if (!strcmp(key, "releases")) {
            skip_ws(&c);
            if (c.p >= c.end || *c.p != '[') return -1;
            c.p++;
            for (;;) {
                skip_ws(&c);
                if (c.p >= c.end) return -1;
                if (*c.p == ']') { c.p++; break; }
                if (*c.p == ',') { c.p++; continue; }
                f->releases = realloc(f->releases, (size_t)(f->count + 1) * sizeof(release));
                if (read_release(&c, &f->releases[f->count])) return -1;
                f->count++;
            }
        } else if (skip_value(&c)) return -1;
    }
    return f->serial > 0 ? 0 : -1;
}

// --- state ------------------------------------------------------------------

static long long saved_serial(void) {
    char* text = read_file(STATE_DIR "/state", NULL);
    if (!text) return 0;
    long long serial = 0;
    char* s = strstr(text, "serial=");
    if (s) serial = atoll(s + 7);
    free(text);
    return serial;
}

static void save_serial(long long serial) {
    if (mkdirs(STATE_DIR) != 0) return;
    char text[64];
    int n = snprintf(text, sizeof(text), "serial=%lld\n", serial);
    write_file(STATE_DIR "/state", text, (size_t)n);
}

static void read_config(void) {
    char* conf = read_file("/config/update.conf", NULL);
    if (conf) {
        for (char* line = strtok(conf, "\n"); line; line = strtok(NULL, "\n")) {
            if (!strncmp(line, "url=", 4)) snprintf(gUrl, sizeof(gUrl), "%s", line + 4);
            else if (!strncmp(line, "key=", 4)) snprintf(gKey, sizeof(gKey), "%s", line + 4);
            else if (!strncmp(line, "ca=", 3)) snprintf(gCa, sizeof(gCa), "%s", line + 3);
        }
        free(conf);
    }
    const char* v;
    if ((v = getenv("UPDATE_URL")) && *v) snprintf(gUrl, sizeof(gUrl), "%s", v);
    if ((v = getenv("UPDATE_KEY")) && *v) snprintf(gKey, sizeof(gKey), "%s", v);
    if ((v = getenv("UPDATE_CA")) && *v) snprintf(gCa, sizeof(gCa), "%s", v);
    char* version = read_file(INSTALLED_VERSION, NULL);
    if (version) {
        for (char* line = strtok(version, "\n"); line; line = strtok(NULL, "\n")) {
            if (!strncmp(line, "version=", 8)) snprintf(gCurrent, sizeof(gCurrent), "%s", line + 8);
            else if (!strncmp(line, "channel=", 8)) snprintf(gChannel, sizeof(gChannel), "%s", line + 8);
        }
        free(version);
    }
    char chosen[32];
    if (is_get("update.channel", chosen, sizeof(chosen)) > 0) snprintf(gChannel, sizeof(gChannel), "%s", chosen);
}

static int channel_ok(const char* c) {
    return !strcmp(c, "stable") || !strcmp(c, "beta") || !strcmp(c, "nightly") || !strcmp(c, "alpha");
}

// --- check ------------------------------------------------------------------

typedef struct {
    release rel;
    manifest m;           // the new release's
    long long download;   // bytes to fetch (patch sizes, else plain sizes: at most)
    int changed, removed;
    int older;            // the installed version is newer than this one
} offer;

// Reads the feed and the newest release of the channel. 1: something to
// offer, 0: up to date / nothing on the channel (state set), -1: failed.
static int check(offer* o) {
    memset(o, 0, sizeof(*o));
    set_state("checking");
    at("step check");
    if (mkdirs(STATE_DIR "/cache") != 0) { fail_state("cannot write /config/update"); return -1; }
    gTotal = 0;
    if (fetch("updates.json", STATE_DIR "/cache/updates.json") != 0 ||
        fetch("updates.json.sig", STATE_DIR "/cache/updates.json.sig") != 0) {
        fail_state("could not reach the update server");
        return -1;
    }
    size_t size = 0, sigSize = 0;
    char* data = read_file(STATE_DIR "/cache/updates.json", &size);
    char* sig = read_file(STATE_DIR "/cache/updates.json.sig", &sigSize);
    int verified = data && sig ? verify_signature(data, size, sig, sigSize) : -1;
    free(sig);
    if (verified != 0) {
        free(data);
        fail_state(verified == -2 ? "the release key is missing" : "the list of releases is not signed by Zandex");
        return -1;
    }
    feed f;
    if (parse_feed(data, size, &f) != 0) {
        free(data);
        free(f.releases);
        fail_state("the list of releases cannot be read");
        return -1;
    }
    free(data);
    long long seen = saved_serial();
    if (f.serial < seen) {
        free(f.releases);
        fail_state("the server sent an older list of releases");
        return -1;
    }
    if (root_writable()) save_serial(f.serial);
    store_int("update.checked", (long long)time(NULL));

    int pick = -1, installedAt = -1;
    for (int i = 0; i < f.count; i++) {
        if (!strcmp(f.releases[i].version, gCurrent)) installedAt = i;
        if (pick < 0 && !strcmp(f.releases[i].channel, gChannel)) pick = i;
    }
    if (pick < 0) {
        free(f.releases);
        store("update.version", "");
        set_state("none");
        at("none %s", gChannel);
        say("Nothing has been published on the %s channel yet.\n", gChannel);
        return 0;
    }
    o->rel = f.releases[pick];
    o->older = installedAt >= 0 && installedAt < pick;   // the feed is newest first
    free(f.releases);
    if (!strcmp(o->rel.version, gCurrent)) {
        store("update.version", "");
        set_state("uptodate");
        at("uptodate %s", gCurrent);
        say("Zandex %s is up to date (%s).\n", gCurrent, gChannel);
        return 0;
    }

    // its manifest, checked against the signed hash
    char rel[160], path[256];
    snprintf(rel, sizeof(rel), "%s/manifest", o->rel.version);
    snprintf(path, sizeof(path), STATE_DIR "/cache/%s.manifest", o->rel.version);
    if (fetch(rel, path) != 0) { fail_state("could not fetch the release's manifest"); return -1; }
    size_t msize = 0;
    char* mtext = read_file(path, &msize);
    char hex[65];
    if (!mtext) { fail_state("could not read the manifest"); return -1; }
    sha256_data(mtext, msize, hex);
    if (strcmp(hex, o->rel.manifest) != 0 || manifest_parse(mtext, &o->m) != 0 || strcmp(o->m.version, o->rel.version)) {
        free(mtext);
        fail_state("the release's manifest does not match the signed list");
        return -1;
    }
    free(mtext);

    // what changed against the installed system
    manifest installed;
    int haveInstalled = load_manifest(INSTALLED_MANIFEST, &installed) == 0;
    for (int i = 0; i < o->m.count; i++) {
        const entry* e = &o->m.files[i];
        char was[65] = "";
        if (haveInstalled) {
            const entry* old = manifest_find(&installed, e->path);
            if (old) memcpy(was, old->sha, 65);
        } else {
            char live[1100];
            snprintf(live, sizeof(live), "/%s", e->path);
            if (sha256_file(live, was) != 0) was[0] = 0;
        }
        if (!strcmp(was, e->sha)) continue;
        o->changed++;
        const patch* p = was[0] ? manifest_patch(&o->m, was, e->sha) : NULL;
        o->download += p ? p->size : e->size;
    }
    if (haveInstalled) {
        for (int i = 0; i < installed.count; i++)
            if (!manifest_find(&o->m, installed.files[i].path)) o->removed++;
        manifest_free(&installed);
    }
    store("update.version", o->rel.version);
    store("update.notes", o->rel.notes);
    store_int("update.size", o->download);
    store("update.older", o->older ? "1" : "0");
    store("update.error", "");
    at("available %s %lld %d %d", o->rel.version, o->download, o->changed, o->removed);
    say("Zandex %s is available on the %s channel%s: %d files changed, %d removed, %.1f MB to download at most.\n",
        o->rel.version, gChannel, o->older ? " (older than this one)" : "", o->changed, o->removed,
        (double)o->download / 1e6);
    // a download already staged for it?
    char pending[256];
    char* text = read_file(STATE_DIR "/pending", NULL);
    snprintf(pending, sizeof(pending), "version=%s\n", o->rel.version);
    if (text && !strncmp(text, pending, strlen(pending))) {
        set_state("ready");
    } else {
        set_state("available");
    }
    free(text);
    return 1;
}

// --- download ---------------------------------------------------------------

// gunzip src into dst, checking the result's hash.
static int gunzip_checked(const char* src, const char* dst, const char* sha) {
    gzFile in = gzopen(src, "rb");
    if (!in) return -1;
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s.new", dst);
    FILE* out = fopen(tmp, "wb");
    if (!out) { gzclose(in); return -1; }
    hasher h;
    hash_begin(&h);
    static char buffer[1 << 16];
    int got, ok = 1;
    while ((got = gzread(in, buffer, sizeof(buffer))) > 0) {
        hash_add(&h, buffer, (size_t)got);
        if (fwrite(buffer, 1, (size_t)got, out) != (size_t)got) { ok = 0; break; }
    }
    if (got < 0) ok = 0;
    gzclose(in);
    ok = fclose(out) == 0 && ok;
    char hex[65];
    hash_end(&h, hex);
    if (!ok || strcmp(hex, sha) != 0 || rename(tmp, dst) != 0) { unlink(tmp); return -1; }
    return 0;
}

// Applies a zstd --patch-from patch to the installed file `base`.
static int unpatch_checked(const char* patchPath, const char* base, const char* dst, const char* sha) {
    size_t baseSize = 0, patchSize = 0;
    char* baseData = read_file(base, &baseSize);
    char* patchData = read_file(patchPath, &patchSize);
    int r = -1;
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s.new", dst);
    FILE* out = NULL;
    ZSTD_DCtx* dctx = ZSTD_createDCtx();
    if (!baseData || !patchData || !dctx) goto done;
    ZSTD_DCtx_setParameter(dctx, ZSTD_d_windowLogMax, 31);
    if (ZSTD_isError(ZSTD_DCtx_refPrefix(dctx, baseData, baseSize))) goto done;
    out = fopen(tmp, "wb");
    if (!out) goto done;
    hasher h;
    hash_begin(&h);
    static char buffer[1 << 17];
    ZSTD_inBuffer input = {patchData, patchSize, 0};
    int complete = 0, broken = 0;
    for (;;) {
        ZSTD_outBuffer output = {buffer, sizeof(buffer), 0};
        size_t left = ZSTD_decompressStream(dctx, &output, &input);
        if (ZSTD_isError(left)) { broken = 1; break; }
        hash_add(&h, buffer, output.pos);
        if (fwrite(buffer, 1, output.pos, out) != output.pos) { broken = 1; break; }
        if (left == 0) { complete = 1; break; }   // the frame is whole
        // no input left and the decoder had room: the patch is cut short
        if (input.pos == input.size && output.pos < output.size) { broken = 1; break; }
    }
    char hex[65];
    hash_end(&h, hex);
    if (!broken && complete && input.pos == input.size && strcmp(hex, sha) == 0) r = 0;
done:
    if (out && fclose(out) != 0) r = -1;
    if (r == 0 && rename(tmp, dst) != 0) r = -1;
    if (r != 0) unlink(tmp);
    ZSTD_freeDCtx(dctx);
    free(baseData);
    free(patchData);
    return r;
}

static int download(void) {
    if (!root_writable()) {
        fail_state("this is a live image: get the new image instead");
        return 1;
    }
    offer o;
    int r = check(&o);
    if (r <= 0) return r < 0 ? 1 : 0;
    set_state("downloading");
    char dir[256], files[300];
    snprintf(dir, sizeof(dir), STATE_DIR "/staged/%s", o.rel.version);
    snprintf(files, sizeof(files), "%s/files", dir);
    // an older staged version is dropped; this one's files are kept (resume)
    DIR* staged = opendir(STATE_DIR "/staged");
    if (staged) {
        struct dirent* e;
        while ((e = readdir(staged))) {
            if (e->d_name[0] == '.' || !strcmp(e->d_name, o.rel.version)) continue;
            char old[600];
            snprintf(old, sizeof(old), STATE_DIR "/staged/%s", e->d_name);
            remove_tree(old);
        }
        closedir(staged);
    }
    unlink(STATE_DIR "/pending");
    if (mkdirs(files) != 0 || mkdirs(STATE_DIR "/cache/dl") != 0) { fail_state("cannot write /config/update"); return 1; }
    manifest installed;
    int haveInstalled = load_manifest(INSTALLED_MANIFEST, &installed) == 0;
    gTotal = o.download > 0 ? o.download : 1;
    gDoneBefore = 0;
    gLastPermille = -1;
    store_int("update.size", o.download);
    store_int("update.done", 0);
    at("step download %lld", o.download);
    long long patched = 0, whole = 0;
    int fetched = 0;
    for (int i = 0; i < o.m.count; i++) {
        const entry* e = &o.m.files[i];
        char live[1100], target[1400], was[65] = "";
        snprintf(live, sizeof(live), "/%s", e->path);
        if (haveInstalled) {
            const entry* old = manifest_find(&installed, e->path);
            if (old) memcpy(was, old->sha, 65);
        } else if (sha256_file(live, was) != 0) {
            was[0] = 0;
        }
        if (!strcmp(was, e->sha)) continue;
        snprintf(target, sizeof(target), "%s/%s", files, e->path);
        char have[65];
        if (sha256_file(target, have) == 0 && !strcmp(have, e->sha)) {
            // staged by an earlier, interrupted download
            const patch* p = was[0] ? manifest_patch(&o.m, was, e->sha) : NULL;
            gDoneBefore += p ? p->size : e->size;
            continue;
        }
        if (mkparent(target) != 0) { fail_state("cannot write /config/update"); goto failed; }
        int done = -1;
        const patch* p = was[0] ? manifest_patch(&o.m, was, e->sha) : NULL;
        char liveSha[65];
        if (p && sha256_file(live, liveSha) == 0 && !strcmp(liveSha, was)) {
            char rel[200], tmp[300];
            snprintf(rel, sizeof(rel), "patches/%s-%s.zst", p->from, p->to);
            snprintf(tmp, sizeof(tmp), STATE_DIR "/cache/dl/patch");
            int got = fetch(rel, tmp);
            if (got == -2) goto cancelled;
            if (got == 0 && unpatch_checked(tmp, live, target, e->sha) == 0) {
                done = 0;
                patched += p->size;
            }
            unlink(tmp);
            if (done != 0) logline("%s: the patch did not apply, fetching the whole file", e->path);
        }
        if (done != 0) {
            char rel[200], tmp[300];
            snprintf(rel, sizeof(rel), "objects/%.2s/%s", e->sha, e->sha);
            snprintf(tmp, sizeof(tmp), STATE_DIR "/cache/dl/object");
            int got = fetch(rel, tmp);
            if (got == -2) goto cancelled;
            if (got != 0 || gunzip_checked(tmp, target, e->sha) != 0) {
                unlink(tmp);
                char why[300];
                snprintf(why, sizeof(why), "%s could not be downloaded or is damaged", e->path);
                fail_state(why);
                goto failed;
            }
            unlink(tmp);
            whole += e->size;
        }
        chmod(target, (mode_t)e->mode);
        fetched++;
    }
    // the manifest, then the pending mark: the update is complete
    {
        char src[300], dst[300];
        snprintf(src, sizeof(src), STATE_DIR "/cache/%s.manifest", o.rel.version);
        snprintf(dst, sizeof(dst), "%s/manifest", dir);
        size_t size = 0;
        char* text = read_file(src, &size);
        if (!text || write_file(dst, text, size) != 0) { free(text); fail_state("cannot write /config/update"); goto failed; }
        free(text);
        char pending[256];
        int n = snprintf(pending, sizeof(pending), "version=%s\nmanifest=%s\n", o.rel.version, o.rel.manifest);
        if (write_file(STATE_DIR "/pending", pending, (size_t)n) != 0) { fail_state("cannot write /config/update"); goto failed; }
    }
    if (haveInstalled) manifest_free(&installed);
    manifest_free(&o.m);
    store_int("update.done", o.download);
    set_state("ready");
    at("ready %s %d", o.rel.version, fetched);
    logline("Zandex %s is ready: %d files (%lld bytes by patch, %lld whole); it goes in at the next restart",
            o.rel.version, fetched, patched, whole);
    say("Zandex %s is ready: restart to install it.\n", o.rel.version);
    return 0;
cancelled:
    set_state("available");
    at("cancelled");
    say("Cancelled.\n");
    if (haveInstalled) manifest_free(&installed);
    manifest_free(&o.m);
    return 2;
failed:
    if (haveInstalled) manifest_free(&installed);
    manifest_free(&o.m);
    return 1;
}

static void cancel(void) {
    remove_tree(STATE_DIR "/staged");
    unlink(STATE_DIR "/pending");
    store_int("update.done", 0);
}

// --- the restart ------------------------------------------------------------
//
// "Update and restart": the staged update's boot files go to the ESP's
// \EFI\InstantOS (each current one kept as NAME.old, which Troubleshoot's
// Go back and Start the previous version once boot), /config/update/apply
// tells the next start's kernel to put the rest in place (src/update/apply.cpp),
// and the PC restarts.

#define SYS_REBOOT 153
// The image's /System/Boot (CMakeLists.txt) and the names on the ESP. Until
// 0.1.0-alpha.27 the first column still had the build's own names
// (INSTANTOS.EFI ...), which no image has, so no update reached the ESP;
// sync_boot_files mends such a system at its next start.
static const char* kBootFiles[][2] = {
    {"System/Boot/iboot.efi", "iboot.efi"},
    {"System/Boot/kernel.efi", "kernel.efi"},
    {"System/Boot/initrd", "initrd"},
};

// ZandexBootTries (iboot counts the starts of a new version; Troubleshoot
// opens by itself after two that never got here): back to 0 once the system
// has been up a while.
static const uint8_t kZandexVendor[16] = {0x9c, 0x3e, 0x1d, 0x5a, 0x42, 0x7b, 0x8e, 0x4c,
                                          0x9f, 0x16, 0x2a, 0x0d, 0x6e, 0x8b, 0x3c, 0x71};
static void clear_boot_tries(void) {
    struct efi_variable_request req;
    memset(&req, 0, sizeof(req));
    const char* name = "ZandexBootTries";
    for (size_t i = 0; name[i]; i++) req.name[i] = (unsigned char)name[i];
    memcpy(req.guid, kZandexVendor, 16);
    uint8_t value = 0;
    req.data = (uint64_t)(uintptr_t)&value;
    req.size = 1;
    if (instantos_syscall(INSTANTOS_SYS_EFI_VARIABLE, EFI_VAR_GET, (long)&req, 0) != 0 || value == 0) return;
    value = 0;
    req.attributes = 1 | 2 | 4;   // non-volatile, boot and runtime
    req.size = 1;
    if (instantos_syscall(INSTANTOS_SYS_EFI_VARIABLE, EFI_VAR_SET, (long)&req, 0) == 0)
        logline("start count back to 0 (Zandex %s)", gCurrent);
}

// Seconds since the start, for waiting: the wall clock jumps when network time
// sets it (by hours on a PC whose clock Windows keeps in local time).
static time_t uptime(void) {
    struct timespec now = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

// Where the ESP's \EFI\InstantOS is, mounted if it was not; 0 when found.
static int esp_dir(char* out, size_t size) {
    static struct partition_record parts[64];
    long n = instantos_syscall(INSTANTOS_SYS_PARTITION_LIST, (long)parts, 64, 0);
    if (n <= 0) return -1;
    const struct partition_record *root = NULL, *esp = NULL;
    for (long i = 0; i < n; i++) {
        struct partition_details d;
        memset(&d, 0, sizeof(d));
        instantos_syscall(INSTANTOS_SYS_PARTITION_INFO, parts[i].disk, parts[i].index, (long)&d);
        if ((parts[i].flags & PARTITION_MOUNTED) && !strcmp(d.mount_path, "/")) root = &parts[i];
    }
    for (long i = 0; i < n; i++) {
        if (!(parts[i].flags & PARTITION_ESP)) continue;
        if (!esp || (root && parts[i].disk == root->disk && esp->disk != root->disk)) esp = &parts[i];
    }
    if (!esp) return -1;
    struct partition_details d;
    memset(&d, 0, sizeof(d));
    instantos_syscall(INSTANTOS_SYS_PARTITION_INFO, esp->disk, esp->index, (long)&d);
    char where[128];
    if ((esp->flags & PARTITION_MOUNTED) && d.mount_path[0]) {
        snprintf(where, sizeof(where), "%s", d.mount_path);
    } else {
        mkdir("/target-esp", 0755);
        if (instantos_syscall(INSTANTOS_SYS_PARTITION_MOUNT, esp->disk, esp->index, (long)"/target-esp") < 0) return -1;
        snprintf(where, sizeof(where), "/target-esp");
    }
    snprintf(out, size, "%s/EFI/InstantOS", where);
    struct stat st;
    return stat(out, &st) == 0 && S_ISDIR(st.st_mode) ? 0 : -1;
}

static int copy_file(const char* from, const char* to) {
    size_t size = 0;
    char* data = read_file(from, &size);
    if (!data) return -1;
    char temporary[600];
    snprintf(temporary, sizeof(temporary), "%s.new", to);
    int r = write_file(temporary, data, size);
    free(data);
    if (r == 0 && rename(temporary, to) != 0) r = -1;
    if (r != 0) unlink(temporary);
    return r;
}

// The boot files of `version` (staged) to the ESP. Files it does not change
// keep no .old (an older update's would boot an even older kernel).
static int boot_files_to_esp(const char* version) {
    char dir[256];
    if (esp_dir(dir, sizeof(dir)) != 0) {
        logline("no \\EFI\\InstantOS on an EFI system partition: the boot files stay as they are");
        return 0;
    }
    int changed = 0;
    for (size_t i = 0; i < sizeof(kBootFiles) / sizeof(kBootFiles[0]); i++) {
        char staged[600], live[400], old[420];
        snprintf(staged, sizeof(staged), STATE_DIR "/staged/%s/files/%s", version, kBootFiles[i][0]);
        snprintf(live, sizeof(live), "%s/%s", dir, kBootFiles[i][1]);
        snprintf(old, sizeof(old), "%s.old", live);
        if (access(staged, F_OK) != 0) {
            unlink(old);
            continue;
        }
        if (access(live, F_OK) == 0 && copy_file(live, old) != 0) {
            logline("%s could not be kept as %s", live, old);
            return -1;
        }
        if (copy_file(staged, live) != 0) {
            logline("%s could not be written", live);
            if (access(old, F_OK) == 0) copy_file(old, live);
            return -1;
        }
        changed++;
    }
    // \EFI\InstantOS\previous: iboot offers Go back (and counts the starts)
    // while it is there.
    char marker[300];
    snprintf(marker, sizeof(marker), "%s/previous", dir);
    char text[160];
    snprintf(text, sizeof(text), "version=%s\n", gCurrent);
    if (write_file(marker, text, strlen(text)) != 0) logline("%s could not be written", marker);
    logline("boot files: %d new on the EFI system partition (%s)", changed, dir);
    return 0;
}

// The root partition's GUID as text (iboot.cfg's root=), 0 when found; -1 on
// a live system (no partition at /).
static int root_guid(char out[37]) {
    static struct partition_record parts[64];
    long n = instantos_syscall(INSTANTOS_SYS_PARTITION_LIST, (long)parts, 64, 0);
    for (long i = 0; i < n; i++) {
        struct partition_details d;
        memset(&d, 0, sizeof(d));
        instantos_syscall(INSTANTOS_SYS_PARTITION_INFO, parts[i].disk, parts[i].index, (long)&d);
        if (!(parts[i].flags & PARTITION_MOUNTED) || strcmp(d.mount_path, "/")) continue;
        static const int order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
        char* p = out;
        for (int k = 0; k < 16; k++) {
            if (k == 4 || k == 6 || k == 8 || k == 10) *p++ = '-';
            p += sprintf(p, "%02x", parts[i].unique_guid[order[k]]);
        }
        *p = 0;
        return 0;
    }
    return -1;
}

static int same_contents(const char* a, const char* b) {
    size_t na = 0, nb = 0;
    char* da = read_file(a, &na);
    char* db = read_file(b, &nb);
    const int same = da && db && na == nb && memcmp(da, db, na) == 0;
    free(da);
    free(db);
    return same;
}

// At the start: the ESP's boot files are this system's own (/System/Boot,
// which updates and instant-install --update keep current), or they are made
// so, each old one kept as NAME.old. Only for the system \EFI\InstantOS
// boots (its iboot.cfg names this root partition), never on a live system.
static void sync_boot_files(void) {
    char guid[37];
    char dir[256];
    if (root_guid(guid) != 0 || esp_dir(dir, sizeof(dir)) != 0) return;
    char path[300];
    snprintf(path, sizeof(path), "%s/iboot.cfg", dir);
    char* cfg = read_file(path, NULL);
    int ours = 0;
    if (cfg) {
        for (char* c = cfg; *c; c++) *c = (char)tolower((unsigned char)*c);
        ours = strstr(cfg, guid) != NULL;
        free(cfg);
    }
    if (!ours) return;
    int changed = 0;
    for (size_t i = 0; i < sizeof(kBootFiles) / sizeof(kBootFiles[0]); i++) {
        char mine[300], live[400], old[420];
        snprintf(mine, sizeof(mine), "/%s", kBootFiles[i][0]);
        snprintf(live, sizeof(live), "%s/%s", dir, kBootFiles[i][1]);
        snprintf(old, sizeof(old), "%s.old", live);
        if (access(mine, F_OK) != 0 || same_contents(mine, live)) continue;
        if (access(live, F_OK) == 0 && copy_file(live, old) != 0) {
            logline("%s could not be kept as %s", live, old);
            return;
        }
        if (copy_file(mine, live) != 0) {
            logline("%s could not be written", live);
            if (access(old, F_OK) == 0) copy_file(old, live);
            return;
        }
        logline("boot files: %s was not this system's; it is now (the old one is %s.old)", live, kBootFiles[i][1]);
        changed++;
    }
    if (changed) logline("boot files: %d brought up to date; they start at the next restart", changed);
}

// After Troubleshoot's Go back (the kernel wrote rolled-back): the ESP's
// .old boot files become the current ones again.
static void finish_rollback(void) {
    char* text = read_file(STATE_DIR "/rolled-back", NULL);
    if (!text) return;
    free(text);
    char dir[256];
    if (esp_dir(dir, sizeof(dir)) == 0) {
        for (size_t i = 0; i < sizeof(kBootFiles) / sizeof(kBootFiles[0]); i++) {
            char live[400], old[420];
            snprintf(live, sizeof(live), "%s/%s", dir, kBootFiles[i][1]);
            snprintf(old, sizeof(old), "%s.old", live);
            if (access(old, F_OK) == 0 && rename(old, live) != 0) logline("%s could not be put back", old);
        }
        char marker[300];
        snprintf(marker, sizeof(marker), "%s/previous", dir);
        unlink(marker);
    }
    unlink(STATE_DIR "/rolled-back");
    logline("went back to Zandex %s", gCurrent);
}

// 0, or -1 when nothing is ready (or the ESP could not be written). With
// `reboot`, restarts and does not return on success.
static int install_at_restart(int reboot) {
    char version[256] = "";
    char* text = read_file(STATE_DIR "/pending", NULL);
    if (!text || sscanf(text, "version=%250s", version) != 1) {
        free(text);
        say("zupdate: no update is ready\n");
        return -1;
    }
    free(text);
    if (boot_files_to_esp(version) != 0) {
        fail_state("the boot files could not be written");
        return -1;
    }
    char marker[300];
    snprintf(marker, sizeof(marker), "version=%s\n", version);
    if (write_file(STATE_DIR "/apply", marker, strlen(marker)) != 0) {
        fail_state("the update could not be marked for the restart");
        return -1;
    }
    clear_boot_tries();   // the new version starts its own count
    sync();
    set_state("restarting");
    logline("Zandex %s goes in now: restarting", version);
    if (reboot) instantos_syscall(SYS_REBOOT, 0, 0, 0);
    return 0;
}

// --- the daemon -------------------------------------------------------------

static long gRequestSeen;

// The daemon's current request, as "verb N" in update.request.
static int read_request(char verb[16], long* n) {
    char value[64];
    if (is_get("update.request", value, sizeof(value)) <= 0) return 0;
    long seq = 0;
    if (sscanf(value, "%15s %ld", verb, &seq) != 2) return 0;
    *n = seq;
    return 1;
}

static int check_cancel(void) {
    if (!gDaemon) return 0;
    char verb[16];
    long n;
    if (read_request(verb, &n) && n > gRequestSeen && !strcmp(verb, "cancel")) {
        gCancelSeq = n;
        return 1;
    }
    return 0;
}

static int daemon_main(void) {
    gDaemon = 1;
    gUseStore = 1;
    // stdout/stderr of a boot service go to the console log
    store("update.current", gCurrent);
    finish_rollback();
    sync_boot_files();
    char chosen[32];
    if (is_get("update.channel", chosen, sizeof(chosen)) <= 0) store("update.channel", gChannel);
    char pending[256];
    char* text = read_file(STATE_DIR "/pending", NULL);
    if (text && sscanf(text, "version=%250s", pending) == 1 && strcmp(pending, gCurrent)) {
        store("update.version", pending);
        set_state("ready");
    } else {
        if (text) unlink(STATE_DIR "/pending");   // it is what runs now
        set_state("idle");
    }
    free(text);
    // requests made before we started are old
    char verb[16];
    long n = 0;
    if (read_request(verb, &n)) gRequestSeen = n;
    const char* first = getenv("UPDATE_FIRST_CHECK");
    time_t nextCheck = uptime() + (first ? atol(first) : 600);
    time_t goodAt = uptime() + 60;   // up a minute: this start was good
    logline("update-manager: Zandex %s, channel %s, %s", gCurrent, gChannel, gUrl);
    for (;;) {
        int32_t seq = is_sequence();
        if (read_request(verb, &n) && n > gRequestSeen) {
            gRequestSeen = n;
            char channel[32];
            if (is_get("update.channel", channel, sizeof(channel)) > 0 && channel_ok(channel))
                snprintf(gChannel, sizeof(gChannel), "%s", channel);
            logline("request: %s (channel %s)", verb, gChannel);
            if (!strcmp(verb, "check")) {
                offer o;
                if (check(&o) > 0) manifest_free(&o.m);
                nextCheck = uptime() + 24 * 3600;
            } else if (!strcmp(verb, "download")) {
                download();
                if (gCancelSeq > gRequestSeen) gRequestSeen = gCancelSeq;
            } else if (!strcmp(verb, "restart") || !strcmp(verb, "shutdown")) {
                // "Update and restart" / "Update and shut down": the kernel
                // installs it at the next start either way.
                if (install_at_restart(0) == 0)
                    instantos_syscall(SYS_REBOOT, strcmp(verb, "shutdown") ? 0 : 1, 0, 0);
            } else if (!strcmp(verb, "cancel")) {
                cancel();
                set_state(access(STATE_DIR "/cache/updates.json", F_OK) == 0 ? "available" : "idle");
            }
            continue;
        }
        if (goodAt && uptime() >= goodAt) {
            clear_boot_tries();
            goodAt = 0;
        }
        if (uptime() >= nextCheck) {
            char state[32] = "";
            is_get("update.state", state, sizeof(state));
            if (strcmp(state, "ready") != 0) {
                offer o;
                if (check(&o) > 0) manifest_free(&o.m);
            }
            nextCheck = uptime() + 24 * 3600;
        }
        long wait = (long)((goodAt && goodAt < nextCheck ? goodAt : nextCheck) - uptime());
        if (wait < 1) wait = 1;
        if (wait > 60) wait = 60;
        is_wait(seq, (uint64_t)wait * 1000);
    }
}

// --- the command ------------------------------------------------------------

static int usage(void) {
    fprintf(stderr, "usage: zupdate status | check | download [--progress] | install [--no-restart] |\n"
                    "               channel [stable|beta|nightly|alpha] | cancel\n");
    return 2;
}

int main(int argc, char** argv) {
    const char* name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    curl_global_init(CURL_GLOBAL_DEFAULT);
    read_config();
    if (!strcmp(name, "update-manager") || (argc > 1 && !strcmp(argv[1], "daemon"))) return daemon_main();
    if (argc < 2) return usage();
    for (int i = 2; i < argc; i++)
        if (!strcmp(argv[i], "--progress")) gProgress = 1;
    // the command keeps the settings store in step when the service is there
    gUseStore = is_region_get() != NULL;
    const char* cmd = argv[1];
    if (!strcmp(cmd, "status")) {
        char state[32] = "", version[64] = "";
        is_get("update.state", state, sizeof(state));
        is_get("update.version", version, sizeof(version));
        say("Zandex %s, channel %s\n", gCurrent, gChannel);
        say("server %s\n", gUrl);
        if (state[0]) say("state %s%s%s\n", state, version[0] ? " " : "", version);
        char* pending = read_file(STATE_DIR "/pending", NULL);
        if (pending) { say("pending: %s", pending); free(pending); }
        return 0;
    }
    if (!strcmp(cmd, "check")) {
        offer o;
        int r = check(&o);
        if (r > 0) manifest_free(&o.m);
        return r < 0 ? 1 : 0;
    }
    if (!strcmp(cmd, "download")) {
        if (geteuid() != 0) { fprintf(stderr, "zupdate: downloading needs root\n"); return 1; }
        return download();
    }
    if (!strcmp(cmd, "install")) {
        // install [--no-restart]: what the restart button does
        if (geteuid() != 0) { fprintf(stderr, "zupdate: needs root\n"); return 1; }
        int restart = !(argc > 2 && !strcmp(argv[2], "--no-restart"));
        return install_at_restart(restart) == 0 ? 0 : 1;
    }
    if (!strcmp(cmd, "cancel")) {
        if (geteuid() != 0) { fprintf(stderr, "zupdate: needs root\n"); return 1; }
        cancel();
        set_state("idle");
        return 0;
    }
    if (!strcmp(cmd, "channel")) {
        if (argc < 3) { say("%s\n", gChannel); return 0; }
        if (!channel_ok(argv[2])) return usage();
        if (is_set("update.channel", argv[2]) != IS_OK) { fprintf(stderr, "zupdate: the settings store is not running\n"); return 1; }
        say("channel %s\n", argv[2]);
        return 0;
    }
    return usage();
}
