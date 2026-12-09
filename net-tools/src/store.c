// store: the InstantOS Store from the command line, and the engine the Store
// window runs (plans/store.md).
//
//   store refresh                 fetch the catalog
//   store list [KIND] [--installed|--updates] [--machine]
//   store search WORDS...
//   store info ID
//   store install ID...           with everything it depends on, first
//   store remove ID... [--force]
//   store update [ID...]          install newer versions of what is installed
//   store rate ID STARS [TEXT]    1-5
//   store reviews ID
//
// root installs for everyone (/Apps, /usr, /System/Themes, /drivers); anyone
// else for themselves (~/Apps, ~/.local, ~/.config/themes). --progress prints
// lines starting with '@' for a program that follows along.
//
// The catalog is one signed text file from pkg.zandex.org (the zandex-web
// services): https with the system's CAs, an Ed25519 signature over the
// catalog (the key every Zandex carries), and a SHA-256 in it for every
// download. A mirror is trusted as much as the signature: store.conf's url=
// may point anywhere.

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>
#include <openssl/pem.h>

#define STORE_DEFAULT_URL "https://pkg.zandex.org"
#define STORE_DEFAULT_CA "/etc/ssl/certs/ca-certificates.crt"
#define STORE_DEFAULT_KEY "/etc/ssl/store-key.pem"

enum { kMaxItems = 1024, kMaxDeps = 32, kMaxFiles = 65536 };

typedef struct {
    char* id;
    char* kind;      // app, package, theme, wallpaper, driver
    char* name;
    char* version;
    char* summary;
    char* description;
    char* category;
    char* publisher;
    char* license;
    char* file;      // path on the server
    char* sha256;
    char* icon;      // a glyph of assets/icons
    char* tone;      // violet, green, blue, amber, red, grey
    char* devices;   // drivers: vendor:device,...
    char* deps[kMaxDeps];
    int depCount;
    long long size;       // the download
    long long installed;  // on disk
    int restart;
    // ratings (unsigned extra data)
    int ratingTenths;
    int ratingCount;
    // resolve state
    int mark;
} Item;

static Item gItems[kMaxItems];
static int gItemCount;
static long long gSerial;

static int gProgress;   // --progress
static int gMachine;    // --machine
static int gForce;
static int gIsRoot;
static const char* gUrl;
static const char* gCa;
static const char* gKey;
static char gDb[512], gCache[512], gSysDb[] = "/config/store/installed";   // on the root disk (/var is memory)
static char gHome[384];

static void say(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    fflush(stdout);
}

static void at(const char* format, ...) {
    if (!gProgress) return;
    va_list args;
    va_start(args, format);
    putchar('@');
    vprintf(format, args);
    putchar('\n');
    va_end(args);
    fflush(stdout);
}

static int fail(const char* format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    fprintf(stderr, "store: %s\n", text);
    at("error %s", text);
    return 1;
}

// --- small helpers ---------------------------------------------------------

static int mkdirs(const char* path) {
    char buffer[1024];
    snprintf(buffer, sizeof(buffer), "%s", path);
    for (char* p = buffer + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(buffer, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    if (mkdir(buffer, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int exists(const char* path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

// A child's stdin: /dev/null. Ours may be a handle that exec does not pass on
// (the console's), and curl will not start without descriptors 0-2.
static void childStdin(void) {
    int null = open("/dev/null", O_RDONLY);
    if (null > 0) { dup2(null, 0); close(null); }
}

static int run(char* const argv[], int outFd, int quiet) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (outFd >= 0) dup2(outFd, 1);
        if (quiet) {
            int null = open("/dev/null", O_WRONLY);
            if (null >= 0) {
                if (outFd < 0) dup2(null, 1);
                dup2(null, 2);
            }
        }
        childStdin();
        execv(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}

static char* readFile(const char* path, size_t* sizeOut) {
    FILE* file = fopen(path, "rb");
    if (!file) return NULL;
    size_t capacity = 65536, size = 0;
    char* data = malloc(capacity + 1);
    for (;;) {
        size_t got = fread(data + size, 1, capacity - size, file);
        size += got;
        if (got == 0) break;
        if (size == capacity) data = realloc(data, (capacity *= 2) + 1);
    }
    fclose(file);
    data[size] = 0;
    if (sizeOut) *sizeOut = size;
    return data;
}

static int sha256File(const char* path, char hex[65]) {
    FILE* file = fopen(path, "rb");
    if (!file) return -1;
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    EVP_DigestInit_ex(context, EVP_sha256(), NULL);
    static unsigned char buffer[65536];
    size_t got;
    while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0) EVP_DigestUpdate(context, buffer, got);
    fclose(file);
    unsigned char digest[32];
    unsigned int length = 0;
    EVP_DigestFinal_ex(context, digest, &length);
    EVP_MD_CTX_free(context);
    for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", digest[i]);
    return 0;
}

// The catalog's Ed25519 signature against the key shipped with the system.
static int verifySignature(const char* data, size_t size, const char* signaturePath) {
    size_t signatureSize = 0;
    char* signature = readFile(signaturePath, &signatureSize);
    if (!signature) return -1;
    FILE* keyFile = fopen(gKey, "r");
    if (!keyFile) { free(signature); return -2; }
    EVP_PKEY* key = PEM_read_PUBKEY(keyFile, NULL, NULL, NULL);
    fclose(keyFile);
    if (!key) { free(signature); return -2; }
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    int ok = EVP_DigestVerifyInit(context, NULL, NULL, NULL, key) == 1
        && EVP_DigestVerify(context, (const unsigned char*)signature, signatureSize,
               (const unsigned char*)data, size) == 1;
    EVP_MD_CTX_free(context);
    EVP_PKEY_free(key);
    free(signature);
    return ok ? 0 : -3;
}

// --- the network -----------------------------------------------------------

// GET (or POST with a body) to a file. Shows progress when expected > 0.
static int fetch(const char* path, const char* target, long long expected, const char* postBody) {
    char url[1024];
    snprintf(url, sizeof(url), "%s/%s", gUrl, path);
    unlink(target);
    char* argv[20];
    int n = 0;
    argv[n++] = "/bin/curl";
    argv[n++] = "-fsS";
    argv[n++] = "--connect-timeout"; argv[n++] = "15";
    argv[n++] = "--cacert"; argv[n++] = (char*)gCa;
    argv[n++] = "-o"; argv[n++] = (char*)target;
    if (postBody) { argv[n++] = "--data-binary"; argv[n++] = (char*)postBody; }
    argv[n++] = url;
    argv[n] = NULL;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int null = open("/dev/null", O_WRONLY);
        if (null >= 0) { dup2(null, 1); dup2(null, 2); }
        childStdin();
        execv(argv[0], argv);
        _exit(127);
    }
    int status = 0, lastPercent = -1;
    for (;;) {
        pid_t done = waitpid(pid, &status, expected > 0 ? WNOHANG : 0);
        if (done == pid) break;
        if (done < 0 && errno != EINTR) return -1;
        if (expected > 0) {
            struct stat st;
            int percent = stat(target, &st) == 0 ? (int)(st.st_size * 100 / expected) : 0;
            if (percent > 100) percent = 100;
            if (percent != lastPercent) {
                lastPercent = percent;
                at("progress %d", percent);
                if (!gProgress && isatty(1)) say("\r  downloading %3d%%", percent);
            }
            struct timespec nap = {0, 100 * 1000 * 1000};
            nanosleep(&nap, NULL);
        }
    }
    if (expected > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 && lastPercent != 100) at("progress 100");
    if (expected > 0 && !gProgress && isatty(1)) say("\r                      \r");
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}

static const char* curlReason(int code) {
    switch (code) {
        case 6: return "the store's address was not found";
        case 7: return "the store did not answer";
        case 22: return "the store refused the request";
        case 28: return "the store took too long to answer";
        case 35: case 60: return "the store's certificate is not the one this system trusts";
        case 127: return "curl is not installed";
        default: { static char text[48]; snprintf(text, sizeof(text), "the network failed (curl %d)", code); return text; }
    }
}

// --- the catalog -----------------------------------------------------------

static Item* findItem(const char* id) {
    for (int i = 0; i < gItemCount; i++)
        if (strcmp(gItems[i].id, id) == 0) return &gItems[i];
    return NULL;
}

static void parseCatalog(char* text) {
    gItemCount = 0;
    gSerial = 0;
    Item* item = NULL;
    for (char* line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        size_t length = strlen(line);
        while (length && (line[length - 1] == '\r' || line[length - 1] == ' ')) line[--length] = 0;
        if (!length || line[0] == '#') continue;
        if (line[0] == '[' && line[length - 1] == ']') {
            if (gItemCount == kMaxItems) break;
            line[length - 1] = 0;
            item = &gItems[gItemCount++];
            memset(item, 0, sizeof(*item));
            item->id = strdup(line + 1);
            item->kind = item->name = item->version = item->summary = item->description = "";
            item->category = item->publisher = item->license = item->file = item->sha256 = "";
            item->icon = "app"; item->tone = "violet"; item->devices = "";
            continue;
        }
        char* equals = strchr(line, '=');
        if (!equals) continue;
        *equals = 0;
        char* value = strdup(equals + 1);
        if (!item) {
            if (strcmp(line, "serial") == 0) gSerial = atoll(value);
            continue;
        }
#define FIELD(key, member) if (strcmp(line, key) == 0) { item->member = value; continue; }
        FIELD("kind", kind) FIELD("name", name) FIELD("version", version) FIELD("summary", summary)
        FIELD("description", description) FIELD("category", category) FIELD("publisher", publisher)
        FIELD("license", license) FIELD("file", file) FIELD("sha256", sha256) FIELD("icon", icon)
        FIELD("tone", tone) FIELD("devices", devices)
#undef FIELD
        if (strcmp(line, "size") == 0) item->size = atoll(value);
        else if (strcmp(line, "installed") == 0) item->installed = atoll(value);
        else if (strcmp(line, "restart") == 0) item->restart = atoi(value);
        else if (strcmp(line, "depends") == 0) {
            for (char* dep = value; dep && *dep && item->depCount < kMaxDeps;) {
                char* comma = strchr(dep, ',');
                if (comma) *comma = 0;
                while (*dep == ' ') dep++;
                if (*dep) item->deps[item->depCount++] = dep;
                dep = comma ? comma + 1 : NULL;
            }
        }
    }
}

static void loadRatings(void) {
    char path[600];
    snprintf(path, sizeof(path), "%s/ratings", gCache);
    char* text = readFile(path, NULL);
    if (!text) return;
    for (char* line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        char id[128];
        int tenths = 0, count = 0;
        if (sscanf(line, "%127s %d %d", id, &tenths, &count) != 3) continue;
        Item* item = findItem(id);
        if (item) { item->ratingTenths = tenths; item->ratingCount = count; }
    }
    free(text);
}

static int loadCatalog(void) {
    char path[600];
    snprintf(path, sizeof(path), "%s/catalog", gCache);
    char* text = readFile(path, NULL);
    if (!text) return -1;
    parseCatalog(text);   // keeps pointers into text
    loadRatings();
    return 0;
}

static int refresh(int quiet) {
    char fresh[600], signature[600], current[600], ratings[600], ratingsNew[600];
    snprintf(fresh, sizeof(fresh), "%s/catalog.new", gCache);
    snprintf(signature, sizeof(signature), "%s/catalog.sig", gCache);
    snprintf(current, sizeof(current), "%s/catalog", gCache);
    snprintf(ratings, sizeof(ratings), "%s/ratings", gCache);
    snprintf(ratingsNew, sizeof(ratingsNew), "%s/ratings.new", gCache);
    if (mkdirs(gCache) != 0) return fail("cannot write %s", gCache);
    at("step refresh");
    int code = fetch("catalog", fresh, 0, NULL);
    if (code == 0) code = fetch("catalog.sig", signature, 0, NULL);
    if (code != 0) return fail("cannot reach the store: %s", curlReason(code));
    size_t size = 0;
    char* text = readFile(fresh, &size);
    if (!text) return fail("the catalog did not arrive");
    int verdict = verifySignature(text, size, signature);
    if (verdict == -2) return fail("this system has no store key (%s)", gKey);
    if (verdict != 0) { unlink(fresh); return fail("the catalog's signature is wrong; it was not used"); }
    // An older catalog than the one we have is refused (a replayed copy).
    long long oldSerial = 0;
    if (loadCatalog() == 0) oldSerial = gSerial;
    char* copy = strdup(text);
    parseCatalog(copy);
    if (gSerial < oldSerial) { unlink(fresh); loadCatalog(); return fail("the store sent an older catalog (%lld, have %lld); it was not used", gSerial, oldSerial); }
    if (rename(fresh, current) != 0) return fail("cannot write %s", current);
    if (fetch("ratings", ratingsNew, 0, NULL) == 0) rename(ratingsNew, ratings);
    loadCatalog();
    if (!quiet) say("Catalog %lld: %d items\n", gSerial, gItemCount);
    at("catalog %lld %d", gSerial, gItemCount);
    return 0;
}

// The catalog, fetched when there is none or it is older than a day.
static int needCatalog(void) {
    char path[600];
    snprintf(path, sizeof(path), "%s/catalog", gCache);
    struct stat st;
    if (stat(path, &st) != 0) return refresh(1);
    if (time(NULL) - st.st_mtime > 24 * 3600) refresh(1);   // a stale one still works offline
    return loadCatalog() == 0 ? 0 : fail("the catalog cannot be read");
}

// --- what is installed -----------------------------------------------------

typedef struct {
    char version[64];
    int automatic;
    int system;   // found in the system's records, not the user's
} Record;

static int readRecordIn(const char* db, const char* id, Record* record) {
    char path[700];
    snprintf(path, sizeof(path), "%s/%s", db, id);
    FILE* file = fopen(path, "r");
    if (!file) return -1;
    memset(record, 0, sizeof(*record));
    char line[1200];
    while (fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\n")] = 0;
        if (strncmp(line, "version=", 8) == 0) snprintf(record->version, sizeof(record->version), "%.60s", line + 8);
        else if (strncmp(line, "auto=", 5) == 0) record->automatic = atoi(line + 5);
        else if (line[0] == 'f' && line[1] == ' ') break;
    }
    fclose(file);
    return 0;
}

// The user's own record first, then the system's (which serves everyone).
static int readRecord(const char* id, Record* record) {
    if (readRecordIn(gDb, id, record) == 0) { record->system = gIsRoot; return 0; }
    if (!gIsRoot && readRecordIn(gSysDb, id, record) == 0) { record->system = 1; return 0; }
    return -1;
}

static const char* stateOf(const Item* item, Record* record) {
    if (readRecord(item->id, record) != 0) return "none";
    return strcmp(record->version, item->version) == 0 ? "installed" : "update";
}

// Where a kind's files go for whoever runs this.
static int destinationFor(const Item* item, char* out, size_t size) {
    const char* kind = item->kind;
    if (strcmp(kind, "app") == 0) snprintf(out, size, gIsRoot ? "/Apps" : "%s/Apps", gHome);
    else if (strcmp(kind, "package") == 0) snprintf(out, size, gIsRoot ? "/usr" : "%s/.local", gHome);
    else if (strcmp(kind, "theme") == 0) snprintf(out, size, gIsRoot ? "/System/Themes" : "%s/.config/themes", gHome);
    else if (strcmp(kind, "wallpaper") == 0) snprintf(out, size, gIsRoot ? "/System/Assets/backgrounds" : "%s/Pictures/Wallpapers", gHome);
    else if (strcmp(kind, "driver") == 0) {
        if (!gIsRoot) return -2;
        snprintf(out, size, "/drivers");
    } else return -1;
    return 0;
}

// --- install ---------------------------------------------------------------

static char* gFiles[kMaxFiles];
static int gFileCount;

// The archive's file list. Refuses names that would leave the destination.
static int listArchive(const char* archive) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    char* argv[] = {"/bin/tar", "tzf", (char*)archive, NULL};
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], 1);
        childStdin();
        execv(argv[0], argv);
        _exit(127);
    }
    close(fds[1]);
    FILE* in = fdopen(fds[0], "r");
    char line[1100];
    int bad = 0;
    gFileCount = 0;
    while (fgets(line, sizeof(line), in)) {
        line[strcspn(line, "\n")] = 0;
        char* name = line;
        while (name[0] == '.' && name[1] == '/') name += 2;
        if (!*name || strcmp(name, ".") == 0) continue;
        if (name[0] == '/' || strstr(name, "../") || strcmp(name, "..") == 0) { bad = 1; continue; }
        if (gFileCount < kMaxFiles) gFiles[gFileCount++] = strdup(name);
    }
    fclose(in);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return -1;
    return bad ? -2 : 0;
}

static void removePath(const char* path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) rmdir(path);   // only when empty
    else unlink(path);
}

// Removes what an installed record lists (files first, then the folders they
// leave empty), except the names in keep.
static void removeRecordedFiles(const char* id, char** keep, int keepCount) {
    char path[700];
    snprintf(path, sizeof(path), "%s/%s", gDb, id);
    FILE* file = fopen(path, "r");
    if (!file) return;
    static char* old[kMaxFiles];
    int count = 0;
    char line[1300];
    while (fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\n")] = 0;
        if (line[0] == 'f' && line[1] == ' ' && count < kMaxFiles) old[count++] = strdup(line + 2);
    }
    fclose(file);
    for (int i = count - 1; i >= 0; i--) {   // children come after their folders
        int kept = 0;
        for (int k = 0; k < keepCount && !kept; k++) kept = strcmp(old[i], keep[k]) == 0;
        if (!kept) removePath(old[i]);
        free(old[i]);
    }
}

static int installOne(Item* item, int automatic) {
    char destination[512];
    int where = destinationFor(item, destination, sizeof(destination));
    if (where == -2) return fail("%s is a driver: only root can install it (su -c 'store install %s')", item->name, item->id);
    if (where != 0) return fail("%s has a kind this store does not know (%s)", item->id, item->kind);

    at("item %s %s", item->id, item->name);
    say("%s %s\n", item->name, item->version);
    if (mkdirs(destination) != 0 || mkdirs(gDb) != 0 || mkdirs(gCache) != 0)
        return fail("cannot write to %s: %s", destination, errno == EROFS ? "this system runs from the live image; install InstantOS first" : strerror(errno));

    if (access(destination, W_OK) != 0)
        return fail("cannot write to %s: %s", destination, errno == EROFS || errno == ENOENT ? "it is not on this system's disk (a live image?)" : strerror(errno));

    char archive[700];
    snprintf(archive, sizeof(archive), "%s/%s-%s.tar.gz", gCache, item->id, item->version);
    char hex[65] = "";
    if (!(exists(archive) && sha256File(archive, hex) == 0 && strcmp(hex, item->sha256) == 0)) {
        at("step download %lld", item->size);
        int code = fetch(item->file, archive, item->size > 0 ? item->size : 1, NULL);
        if (code != 0) { unlink(archive); return fail("the download stopped: %s", curlReason(code)); }
        at("step verify");
        if (sha256File(archive, hex) != 0 || strcmp(hex, item->sha256) != 0) {
            unlink(archive);
            return fail("%s did not arrive whole (its checksum is wrong); nothing was installed", item->name);
        }
    }

    at("step install");
    int listed = listArchive(archive);
    if (listed == -2) return fail("%s holds files outside its folder; it was not installed", item->name);
    if (listed != 0) return fail("%s cannot be unpacked", item->name);

    char* tar[] = {"/bin/tar", "xzf", archive, "-C", destination, NULL};
    if (run(tar, -1, 1) != 0) return fail("unpacking %s failed: %s", item->name, strerror(errno));

    // The record: written whole, then renamed over the old one.
    static char* full[kMaxFiles];
    for (int i = 0; i < gFileCount; i++) {
        size_t length = strlen(destination) + strlen(gFiles[i]) + 2;
        full[i] = malloc(length);
        snprintf(full[i], length, "%s/%s", destination, gFiles[i]);
        size_t end = strlen(full[i]);
        if (end && full[i][end - 1] == '/') full[i][end - 1] = 0;
    }
    removeRecordedFiles(item->id, full, gFileCount);   // an older version's leftovers
    char record[700], recordNew[720];
    snprintf(record, sizeof(record), "%s/%s", gDb, item->id);
    snprintf(recordNew, sizeof(recordNew), "%s.new", record);
    FILE* out = fopen(recordNew, "w");
    if (!out) return fail("cannot write %s", recordNew);
    fprintf(out, "version=%s\nkind=%s\nauto=%d\n", item->version, item->kind, automatic);
    for (int i = 0; i < gFileCount; i++) { fprintf(out, "f %s\n", full[i]); free(full[i]); free(gFiles[i]); }
    fclose(out);
    if (rename(recordNew, record) != 0) return fail("cannot write %s", record);
    unlink(archive);

    if (strcmp(item->kind, "driver") == 0) {
        // Loaded at once when the kernel takes it; else it waits for a restart.
        char module[700];
        snprintf(module, sizeof(module), "/drivers/%s.idrv", item->id);
        char* load[] = {"/bin/modload", module, NULL};
        int loaded = exists(module) && run(load, -1, 1) == 0;
        if (loaded) say("  the driver is loaded\n");
        else { say("  the driver works after a restart\n"); at("restart %s", item->id); }
    }
    at("installed %s %s", item->id, item->version);
    return 0;
}

// Everything id needs, in the order to install it (dependencies first).
static int resolve(Item* item, Item** order, int* count, Item* chain[], int depth) {
    if (item->mark == 2) return 0;
    if (item->mark == 1 || depth >= 64) {
        fprintf(stderr, "store: %s depends on itself:", item->id);
        for (int i = 0; i < depth; i++) fprintf(stderr, " %s ->", chain[i]->id);
        fprintf(stderr, " %s\n", item->id);
        at("error %s depends on itself", item->id);
        return 1;
    }
    item->mark = 1;
    chain[depth] = item;
    for (int i = 0; i < item->depCount; i++) {
        Item* dep = findItem(item->deps[i]);
        if (!dep) return fail("%s needs %s, which the store does not have", item->id, item->deps[i]);
        if (resolve(dep, order, count, chain, depth + 1) != 0) return 1;
    }
    item->mark = 2;
    order[(*count)++] = item;
    return 0;
}

static int commandInstall(int count, char** ids, int updating) {
    if (needCatalog() != 0) return 1;
    static Item* order[kMaxItems];
    Item* chain[65];
    int total = 0;
    for (int i = 0; i < gItemCount; i++) gItems[i].mark = 0;
    static char asked[kMaxItems];
    memset(asked, 0, sizeof(asked));
    for (int i = 0; i < count; i++) {
        Item* item = findItem(ids[i]);
        if (!item) return fail("the store has no %s (try: store search %s)", ids[i], ids[i]);
        asked[item - gItems] = 1;
        if (resolve(item, order, &total, chain, 0) != 0) return 1;
    }
    // Leave out what is already there in this version.
    static Item* todo[kMaxItems];
    int todoCount = 0;
    long long bytes = 0;
    for (int i = 0; i < total; i++) {
        Record record;
        const char* state = stateOf(order[i], &record);
        int isAsked = asked[order[i] - gItems];
        if (strcmp(state, "installed") == 0) {
            if (isAsked && !updating) say("%s %s is already installed\n", order[i]->name, order[i]->version);
            continue;
        }
        // A dependency the system already has in another version is good enough.
        if (strcmp(state, "update") == 0 && !isAsked) continue;
        if (strcmp(state, "update") == 0 && record.system && !gIsRoot) {
            say("%s is installed for everyone; root updates it\n", order[i]->name);
            continue;
        }
        todo[todoCount++] = order[i];
        bytes += order[i]->size;
    }
    if (!todoCount) { at("done"); return 0; }
    at("plan %d %lld", todoCount, bytes);
    if (todoCount > 1) {
        say("Installing %d items (%lld KB):", todoCount, bytes / 1024);
        for (int i = 0; i < todoCount; i++) say(" %s", todoCount && todo[i] ? todo[i]->id : "");
        say("\n");
    }
    for (int i = 0; i < todoCount; i++) {
        Record record;
        int had = readRecordIn(gDb, todo[i]->id, &record) == 0;
        int automatic = asked[todo[i] - gItems] ? 0 : (had ? record.automatic : 1);
        if (installOne(todo[i], automatic) != 0) return 1;
    }
    at("done");
    return 0;
}

static int commandRemove(int count, char** ids) {
    loadCatalog();   // for names and the dependency check; fine without
    for (int n = 0; n < count; n++) {
        const char* id = ids[n];
        Record record;
        if (readRecordIn(gDb, id, &record) != 0) {
            if (!gIsRoot && readRecordIn(gSysDb, id, &record) == 0)
                return fail("%s is installed for everyone; root removes it", id);
            return fail("%s is not installed", id);
        }
        if (!gForce) {
            for (int i = 0; i < gItemCount; i++) {
                Record other;
                if (strcmp(gItems[i].id, id) == 0 || readRecordIn(gDb, gItems[i].id, &other) != 0) continue;
                for (int d = 0; d < gItems[i].depCount; d++)
                    if (strcmp(gItems[i].deps[d], id) == 0)
                        return fail("%s needs %s; remove %s first (or --force)", gItems[i].name, id, gItems[i].id);
            }
        }
        at("step remove %s", id);
        removeRecordedFiles(id, NULL, 0);
        char path[700];
        snprintf(path, sizeof(path), "%s/%s", gDb, id);
        unlink(path);
        say("Removed %s\n", id);
        at("removed %s", id);
    }
    at("done");
    return 0;
}

static int commandUpdate(int count, char** ids) {
    if (refresh(1) != 0) return 1;
    static char* list[kMaxItems];
    int total = 0;
    for (int i = 0; i < gItemCount; i++) {
        Record record;
        if (readRecordIn(gDb, gItems[i].id, &record) != 0) continue;
        if (strcmp(record.version, gItems[i].version) == 0) continue;
        int wanted = count == 0;
        for (int k = 0; k < count; k++) wanted |= strcmp(ids[k], gItems[i].id) == 0;
        if (wanted) list[total++] = gItems[i].id;
    }
    if (!total) { say("Everything is up to date\n"); at("done"); return 0; }
    return commandInstall(total, list, 1);
}

// --- looking ---------------------------------------------------------------

static void printItem(const Item* item) {
    Record record;
    const char* state = stateOf(item, (Record*)&record);
    if (gMachine) {
        say("%s\t%s\t%s\t%s\t%s\t%s\t%lld\t%lld\t%s\t%s\t%s\t%d\t%d\t%s\t%s", item->id, item->kind, item->name,
            item->version, state, strcmp(state, "none") ? record.version : "", item->size, item->installed,
            item->category, item->icon, item->tone, item->ratingTenths, item->ratingCount, item->publisher, item->summary);
        // 16-20: the license, what it needs (ids, commas), 1 when it needs a
        // restart, 1 when the system's copy is the one installed, the description.
        say("\t%s\t", item->license);
        for (int i = 0; i < item->depCount; i++) say("%s%s", i ? "," : "", item->deps[i]);
        say("\t%d\t%d\t%s\n", item->restart, strcmp(state, "none") && record.system && !gIsRoot, item->description);
        return;
    }
    const char* tag = strcmp(state, "installed") == 0 ? "[installed]" : strcmp(state, "update") == 0 ? "[update]" : "";
    say("%-18s %-10s %-9s %s %s\n", item->id, item->version, item->kind, item->summary, tag);
}

static int containsWord(const char* text, const char* word) {
    size_t length = strlen(word);
    for (; *text; text++)
        if (strncasecmp(text, word, length) == 0) return 1;
    return 0;
}

static int commandList(const char* kind, int onlyInstalled, int onlyUpdates, int words, char** word) {
    if (needCatalog() != 0) return 1;
    int shown = 0;
    for (int i = 0; i < gItemCount; i++) {
        Item* item = &gItems[i];
        if (kind && strcmp(kind, item->kind) != 0) continue;
        Record record;
        const char* state = stateOf(item, &record);
        if (onlyInstalled && strcmp(state, "none") == 0) continue;
        if (onlyUpdates && strcmp(state, "update") != 0) continue;
        int match = 1;
        for (int w = 0; w < words && match; w++)
            match = containsWord(item->id, word[w]) || containsWord(item->name, word[w])
                || containsWord(item->summary, word[w]) || containsWord(item->category, word[w]);
        if (!match) continue;
        printItem(item);
        shown++;
    }
    if (!shown && !gMachine) say(words ? "Nothing found\n" : "Nothing to show\n");
    return 0;
}

static int commandInfo(const char* id) {
    if (needCatalog() != 0) return 1;
    Item* item = findItem(id);
    if (!item) return fail("the store has no %s", id);
    Record record;
    const char* state = stateOf(item, &record);
    say("%s %s (%s)\n%s\n\n", item->name, item->version, item->kind, item->summary);
    if (*item->description) say("%s\n\n", item->description);
    say("Publisher: %s\nLicense:   %s\nCategory:  %s\nDownload:  %lld KB\nInstalled: %lld KB\n", item->publisher, item->license,
        item->category, item->size / 1024, item->installed / 1024);
    if (item->ratingCount) say("Rating:    %d.%d (%d)\n", item->ratingTenths / 10, item->ratingTenths % 10, item->ratingCount);
    if (item->depCount) {
        say("Needs:    ");
        for (int i = 0; i < item->depCount; i++) say(" %s", item->deps[i]);
        say("\n");
    }
    if (strcmp(state, "none") != 0)
        say("State:     %s %s%s\n", strcmp(state, "update") == 0 ? "update available, installed" : "installed", record.version,
            record.system && !gIsRoot ? " (for everyone)" : "");
    return 0;
}

// --- ratings ---------------------------------------------------------------

// One rating per account and item: the account is a random id made once.
static int raterId(char out[40]) {
    char path[512];
    snprintf(path, sizeof(path), "%s/.config", gHome);
    mkdirs(path);
    snprintf(path, sizeof(path), "%s/.config/store-id", gHome);
    FILE* file = fopen(path, "r");
    if (file) {
        int ok = fscanf(file, "%32s", out) == 1 && strlen(out) == 32;
        fclose(file);
        if (ok) return 0;
    }
    unsigned char bytes[16];
    if (getentropy(bytes, sizeof(bytes)) != 0) return -1;
    for (int i = 0; i < 16; i++) sprintf(out + i * 2, "%02x", bytes[i]);
    file = fopen(path, "w");
    if (!file) return -1;
    fprintf(file, "%s\n", out);
    fclose(file);
    chmod(path, 0600);
    return 0;
}

static void urlEncode(const char* in, char* out, size_t size) {
    size_t n = 0;
    for (; *in && n + 4 < size; in++) {
        unsigned char c = (unsigned char)*in;
        if (isalnum(c) || c == '-' || c == '_' || c == '.') out[n++] = (char)c;
        else n += (size_t)sprintf(out + n, "%%%02X", c);
    }
    out[n] = 0;
}

static int commandRate(const char* id, int stars, const char* text) {
    if (needCatalog() != 0) return 1;
    Item* item = findItem(id);
    if (!item) return fail("the store has no %s", id);
    Record record;
    if (readRecord(id, &record) != 0) return fail("install %s before you rate it", item->name);
    if (stars < 1 || stars > 5) return fail("a rating is 1 to 5 stars");
    char who[40];
    if (raterId(who) != 0) return fail("cannot keep your store id in %s/.config", gHome);
    const char* user = getenv("USER");
    char name[200], review[2048], body[2600], path[256], answer[600];
    urlEncode(user ? user : "someone", name, sizeof(name));
    urlEncode(text ? text : "", review, sizeof(review));
    snprintf(body, sizeof(body), "who=%s&stars=%d&name=%s&version=%s&text=%s", who, stars, name, record.version, review);
    snprintf(path, sizeof(path), "ratings/%s", id);
    snprintf(answer, sizeof(answer), "%s/rate.out", gCache);
    mkdirs(gCache);
    int code = fetch(path, answer, 0, body);
    unlink(answer);
    if (code != 0) return fail("the rating was not sent: %s", curlReason(code));
    say("Rated %s %d of 5\n", item->name, stars);
    at("rated %s %d", id, stars);
    char ratings[600], fresh[600];
    snprintf(ratings, sizeof(ratings), "%s/ratings", gCache);
    snprintf(fresh, sizeof(fresh), "%s/ratings.new", gCache);
    if (fetch("ratings", fresh, 0, NULL) == 0) rename(fresh, ratings);
    return 0;
}

static int commandReviews(const char* id) {
    char path[256], target[600];
    snprintf(path, sizeof(path), "ratings/%s", id);
    snprintf(target, sizeof(target), "%s/reviews.out", gCache);
    mkdirs(gCache);
    int code = fetch(path, target, 0, NULL);
    if (code != 0) return fail("the reviews did not arrive: %s", curlReason(code));
    char* text = readFile(target, NULL);
    unlink(target);
    if (text) say("%s", text);   // "summary TENTHS COUNT N1..N5", then "STARS\tDATE\tNAME\tVERSION\tTEXT"
    return 0;
}

static int usage(void) {
    fprintf(stderr,
        "usage: store refresh | list [KIND] [--installed|--updates] | search WORDS | info ID\n"
        "       store install ID... | remove ID... [--force] | update [ID...]\n"
        "       store rate ID STARS [TEXT] | reviews ID\n"
        "root installs for everyone; anyone else for themselves.\n");
    return 2;
}

int main(int argc, char** argv) {
    gIsRoot = geteuid() == 0;
    const char* home = getenv("HOME");
    snprintf(gHome, sizeof(gHome), "%s", home && *home ? home : "/root");
    gUrl = STORE_DEFAULT_URL;
    gCa = STORE_DEFAULT_CA;
    gKey = STORE_DEFAULT_KEY;
    // Another store (a mirror, the tests'): /config/store.conf on the root
    // disk, root's to write, with url=, ca= and key= lines; then the environment.
    static char confUrl[256], confCa[256], confKey[256];
    FILE* conf = fopen("/config/store.conf", "r");
    if (conf) {
        char text[300];
        while (fgets(text, sizeof(text), conf)) {
            text[strcspn(text, "\r\n")] = 0;
            if (strncmp(text, "url=", 4) == 0) { snprintf(confUrl, sizeof(confUrl), "%.250s", text + 4); gUrl = confUrl; }
            else if (strncmp(text, "ca=", 3) == 0) { snprintf(confCa, sizeof(confCa), "%.250s", text + 3); gCa = confCa; }
            else if (strncmp(text, "key=", 4) == 0) { snprintf(confKey, sizeof(confKey), "%.250s", text + 4); gKey = confKey; }
        }
        fclose(conf);
    }
    if (getenv("STORE_URL")) gUrl = getenv("STORE_URL");
    if (getenv("STORE_CA")) gCa = getenv("STORE_CA");
    if (getenv("STORE_KEY")) gKey = getenv("STORE_KEY");
    if (gIsRoot) {
        snprintf(gDb, sizeof(gDb), "%s", gSysDb);
        // Downloads go to the disk too; a live image has only memory.
        snprintf(gCache, sizeof(gCache), "%s", access("/config", W_OK) == 0 ? "/config/store/cache" : "/tmp/store-cache");
    } else {
        snprintf(gDb, sizeof(gDb), "%s/.local/share/store", gHome);
        snprintf(gCache, sizeof(gCache), "%s/.cache/store", gHome);
    }

    char* words[64];
    int wordCount = 0, onlyInstalled = 0, onlyUpdates = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--progress") == 0) gProgress = 1;
        else if (strcmp(argv[i], "--machine") == 0) gMachine = 1;
        else if (strcmp(argv[i], "--force") == 0) gForce = 1;
        else if (strcmp(argv[i], "--installed") == 0) onlyInstalled = 1;
        else if (strcmp(argv[i], "--updates") == 0) onlyUpdates = 1;
        else if (wordCount < 64) words[wordCount++] = argv[i];
    }
    if (!wordCount) return usage();
    const char* command = words[0];
    char** rest = words + 1;
    int restCount = wordCount - 1;

    if (strcmp(command, "refresh") == 0) return refresh(0);
    if (strcmp(command, "list") == 0) return commandList(restCount ? rest[0] : NULL, onlyInstalled, onlyUpdates, 0, NULL);
    if (strcmp(command, "search") == 0) return restCount ? commandList(NULL, 0, 0, restCount, rest) : usage();
    if (strcmp(command, "info") == 0) return restCount == 1 ? commandInfo(rest[0]) : usage();
    if (strcmp(command, "install") == 0) return restCount ? commandInstall(restCount, rest, 0) : usage();
    if (strcmp(command, "remove") == 0) return restCount ? commandRemove(restCount, rest) : usage();
    if (strcmp(command, "update") == 0) return commandUpdate(restCount, rest);
    if (strcmp(command, "rate") == 0)
        return restCount >= 2 ? commandRate(rest[0], atoi(rest[1]), restCount > 2 ? rest[2] : NULL) : usage();
    if (strcmp(command, "reviews") == 0) return restCount == 1 ? commandReviews(rest[0]) : usage();
    return usage();
}
