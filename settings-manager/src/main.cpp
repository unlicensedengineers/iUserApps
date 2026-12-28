// settings-manager: the settings store (plans/settings-app.md §9.1;
// <instantos/settings.h>). A boot service, started before audio-manager
// and the compositor, which read their settings at start.
//
// Every setting is a key and a short text value. They are kept, sorted, in
// a page of shared memory every client maps (granted at IS_OP_HELLO) and
// reads directly under a sequence lock; changes come over IPC. On an
// installed system they are kept in /config/settings.conf on the root disk
// ("key=value" lines, written to a new file and renamed over the old one,
// half a second after the last change); on the live image (no disk at /)
// in memory only, and the page says so (persistent = 0).
#include <cstdint.hpp>
#include <cstring.hpp>
#include <syscall.hpp>   // before pthread.h (its signal macros)
#include <fcntl.h>
#include <instantos/accounts.h>
#include <instantos/settings.h>
#include <pthread.h>
#include <timezone.hpp>   // the table only: its prefs() would ask this very service

namespace {

constexpr std::uint64_t kFail = static_cast<std::uint64_t>(-1);
constexpr int kMaxEntries = 400;
constexpr const char* kDir = "/config";
constexpr const char* kFile = "/config/settings.conf";
constexpr const char* kTemp = "/config/settings.conf.new";

struct Entry {
    char key[IS_KEY_MAX];
    char value[IS_VALUE_MAX];
};

Entry g_entries[kMaxEntries];
int g_count = 0;
is_region* g_region = nullptr;
std::Handle g_regionHandle = kFail;
pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
volatile int g_dirty = 0;
bool g_persistent = false;

bool failed(std::uint64_t v) { return v >= static_cast<std::uint64_t>(-4095); }

void log(const char* a, const char* b = "", const char* c = "") {
    char line[320] = "[settings-manager] ";
    std::size_t n = std::strlen(line);
    const char* const parts[] = { a, b, c };
    for (const char* part : parts) {
        for (; part && *part && n + 2 < sizeof(line); ++part) line[n++] = *part;
    }
    line[n++] = '\n';
    std::serial_write(line, n);
}

void log_count(const char* what, int count, const char* rest) {
    char number[16];
    int n = 0;
    char digits[16];
    unsigned v = static_cast<unsigned>(count);
    do {
        digits[n++] = static_cast<char>('0' + v % 10);
        v /= 10;
    } while (v);
    for (int i = 0; i < n; ++i) number[i] = digits[n - 1 - i];
    number[n] = '\0';
    log(what, number, rest);
}

void copy(char* out, std::size_t size, const char* text) {
    std::size_t n = 0;
    for (; text && text[n] && n + 1 < size; ++n) out[n] = text[n];
    out[n] = '\0';
}

bool valid_key(const char* key) {
    if (!key[0]) return false;
    for (const char* c = key; *c; ++c) {
        const bool ok = (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '.' || *c == '-' || *c == '_';
        if (!ok) return false;
    }
    return std::strlen(key) < IS_KEY_MAX;
}

bool valid_value(const char* value) {
    for (const char* c = value; *c; ++c) {
        if (*c == '\n' || *c == '\r') return false;
    }
    return std::strlen(value) < IS_VALUE_MAX;
}

int find(const char* key) {
    for (int i = 0; i < g_count; ++i) {
        if (std::strcmp(g_entries[i].key, key) == 0) return i;
    }
    return -1;
}

int set(const char* key, const char* value) {
    const int at = find(key);
    if (at >= 0) {
        if (std::strcmp(g_entries[at].value, value) == 0) return IS_OK;
        copy(g_entries[at].value, sizeof(g_entries[at].value), value);
        return IS_OK;
    }
    if (g_count >= kMaxEntries) return IS_ERR_NO_SPACE;
    // Sorted by key.
    int i = g_count;
    while (i > 0 && std::strcmp(g_entries[i - 1].key, key) > 0) {
        g_entries[i] = g_entries[i - 1];
        --i;
    }
    copy(g_entries[i].key, sizeof(g_entries[i].key), key);
    copy(g_entries[i].value, sizeof(g_entries[i].value), value);
    ++g_count;
    return IS_OK;
}

void remove_at(int at) {
    for (int i = at; i + 1 < g_count; ++i) g_entries[i] = g_entries[i + 1];
    --g_count;
}

// The page, rewritten under the sequence lock (odd while it changes).
void publish() {
    if (!g_region) return;
    __atomic_add_fetch(&g_region->seq, 1, __ATOMIC_SEQ_CST);
    std::uint32_t bytes = 0;
    int shown = 0;
    for (int i = 0; i < g_count; ++i) {
        const std::size_t k = std::strlen(g_entries[i].key);
        const std::size_t v = std::strlen(g_entries[i].value);
        if (bytes + k + v + 2 > sizeof(g_region->text)) break;
        std::memcpy(g_region->text + bytes, g_entries[i].key, k);
        bytes += static_cast<std::uint32_t>(k);
        g_region->text[bytes++] = '=';
        std::memcpy(g_region->text + bytes, g_entries[i].value, v);
        bytes += static_cast<std::uint32_t>(v);
        g_region->text[bytes++] = '\n';
        ++shown;
    }
    g_region->bytes = bytes;
    g_region->count = static_cast<std::uint32_t>(shown);
    g_region->persistent = g_persistent ? 1 : 0;
    __atomic_add_fetch(&g_region->seq, 1, __ATOMIC_SEQ_CST);
    std::futex_wake(const_cast<int*>(reinterpret_cast<volatile int*>(&g_region->seq)), 1u << 30);
}

// ---- the file ------------------------------------------------------------------

void load() {
    static char text[IS_REGION_BYTES];
    std::FileHandle file = std::open(kFile, O_RDONLY);
    if (file == kFail) {
        // A save cut short between the unlink and the rename.
        file = std::open(kTemp, O_RDONLY);
    }
    if (file == kFail) {
        log("no ", kFile, " yet: the defaults");
        return;
    }
    std::size_t total = 0;
    while (total + 1 < sizeof(text)) {
        const std::uint64_t got = std::read(file, text + total, sizeof(text) - 1 - total);
        if (got == kFail || got == 0) break;
        total += got;
    }
    std::close(file);
    text[total] = '\0';
    char* line = text;
    while (*line) {
        char* end = line;
        while (*end && *end != '\n') ++end;
        const bool more = *end != '\0';
        *end = '\0';
        char* eq = line;
        while (*eq && *eq != '=') ++eq;
        if (*line != '#' && *eq == '=') {
            *eq = '\0';
            if (valid_key(line) && valid_value(eq + 1)) set(line, eq + 1);
        }
        line = more ? end + 1 : end;
    }
    log_count("read ", g_count, " settings from /config/settings.conf");
}

bool save() {
    static char text[IS_REGION_BYTES + 128];
    pthread_mutex_lock(&g_lock);
    std::size_t n = 0;
    const char header[] = "# InstantOS settings (settings-manager). key=value, one a line.\n";
    std::memcpy(text, header, sizeof(header) - 1);
    n = sizeof(header) - 1;
    for (int i = 0; i < g_count; ++i) {
        const std::size_t k = std::strlen(g_entries[i].key);
        const std::size_t v = std::strlen(g_entries[i].value);
        if (n + k + v + 2 >= sizeof(text)) break;
        std::memcpy(text + n, g_entries[i].key, k);
        n += k;
        text[n++] = '=';
        std::memcpy(text + n, g_entries[i].value, v);
        n += v;
        text[n++] = '\n';
    }
    pthread_mutex_unlock(&g_lock);
    const std::FileHandle file = std::open(kTemp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file == kFail) return false;
    const bool written = std::write(file, text, n) == n;
    std::close(file);
    if (!written) return false;
    std::unlink(kFile);
    return !failed(_syscall_impl(static_cast<std::uint64_t>(std::Syscall::Rename), reinterpret_cast<std::uint64_t>(kTemp),
                                 reinterpret_cast<std::uint64_t>(kFile)));
}

// Half a second after the last change, the file is written.
void* saver(void*) {
    for (;;) {
        std::futex_wait(&g_dirty, 0);
        for (;;) {
            const int seen = g_dirty;
            std::sleep(500);
            if (g_dirty == seen) break;   // more changes: wait for them to settle
        }
        g_dirty = 0;
        if (!save()) log("could not write ", kFile);
    }
    return nullptr;
}

void changed() {
    publish();
    if (g_persistent) {
        g_dirty = g_dirty + 1;
        std::futex_wake(&g_dirty, 1);
    }
}

// The root is a disk we may write: /etc/mtab has "/dev/root / TYPE rw".
bool root_is_writable_disk() {
    static char mtab[4096];
    const std::FileHandle file = std::open("/etc/mtab", O_RDONLY);
    if (file == kFail) return false;
    const std::uint64_t got = std::read(file, mtab, sizeof(mtab) - 1);
    std::close(file);
    if (got == kFail) return false;
    mtab[got] = '\0';
    const char* line = mtab;
    while (*line) {
        if (std::strncmp(line, "/dev/root / ", 12) == 0) {
            const char* end = line;
            while (*end && *end != '\n') ++end;
            for (const char* p = line; p + 4 <= end; ++p) {
                if (std::strncmp(p, " rw ", 4) == 0) return true;
            }
            return false;
        }
        while (*line && *line != '\n') ++line;
        if (*line) ++line;
    }
    return false;
}

// ---- the boot screen's look ---------------------------------------------------------

// The uid of process `pid` (the kernel's process list), or -1.
long uid_of(std::uint32_t pid) {
    static std::ProcInfoEntry entries[256];
    std::uint64_t total = 0;
    const std::uint64_t n = _syscall_impl(static_cast<std::uint64_t>(std::Syscall::ProcInfo),
                                          reinterpret_cast<std::uint64_t>(entries), 256, reinterpret_cast<std::uint64_t>(&total));
    if (n >= kFail - 4095) return -1;
    for (std::uint64_t i = 0; i < n && i < 256; ++i) {
        if (entries[i].pid == pid) return entries[i].uid;
    }
    return -1;
}

// The boot screen comes before anyone signs in, so it follows the last mode
// an account chose: "user.NAME.theme.mode" ("light" or "dark"), set by NAME
// itself (or root), goes to the firmware variable ZandexBootLook, which iboot
// reads (iboot/splash.hpp). The firmware's flash wears, and any program may
// set its own account's keys, so: only real changes of the store, never the
// value last written (kept here, so a failed read writes nothing twice), and
// at most kMaxWrites a boot. Nothing happens without UEFI runtime services.
void follow_boot_look(std::uint32_t senderPid, const char* key, const char* value) {
    constexpr int kMaxWrites = 16;
    static char lastWritten[8] = {};
    static int writes = 0;
    if (std::strcmp(value, "light") != 0 && std::strcmp(value, "dark") != 0) return;
    // Exactly user.NAME.theme.mode, NAME the sender's account (root: anyone's).
    static const char kPrefix[] = "user.", kSuffix[] = ".theme.mode";
    const std::size_t n = std::strlen(key), p = sizeof(kPrefix) - 1, s = sizeof(kSuffix) - 1;
    if (n <= p + s || std::strncmp(key, kPrefix, p) != 0 || std::strcmp(key + n - s, kSuffix) != 0) return;
    char name[32] = {};
    if (n - p - s >= sizeof(name)) return;
    std::memcpy(name, key + p, n - p - s);
    const long uid = uid_of(senderPid);
    if (uid < 0) return;
    if (uid != 0) {
        ac_account account = {};
        if (ac_find_uid(static_cast<std::uint32_t>(uid), &account) != 0 || std::strcmp(account.name, name) != 0) return;
    }
    if (std::strcmp(lastWritten, value) == 0) return;
    // The same vendor GUID as iboot's (EFI_GUID's layout: the first three fields little-endian).
    static const std::uint8_t kGuid[16] = { 0x9c, 0x3e, 0x1d, 0x5a, 0x42, 0x7b, 0x8e, 0x4c,
                                            0x9f, 0x16, 0x2a, 0x0d, 0x6e, 0x8b, 0x3c, 0x71 };
    std::EfiVariableRequest request {};
    const char* variable = "ZandexBootLook";
    for (std::size_t i = 0; variable[i] && i + 1 < 128; ++i) request.name[i] = static_cast<std::uint16_t>(variable[i]);
    std::memcpy(request.guid, kGuid, sizeof(kGuid));
    char now[16] = {};
    request.data = reinterpret_cast<std::uint64_t>(now);
    request.size = sizeof(now) - 1;
    const std::uint64_t got = _syscall_impl(static_cast<std::uint64_t>(std::Syscall::EfiVariable), std::EfiVarGet,
                                            reinterpret_cast<std::uint64_t>(&request), 0);
    if (got < kFail - 4095 && request.size == std::strlen(value) && std::strncmp(now, value, request.size) == 0) {
        std::memcpy(lastWritten, value, std::strlen(value) + 1);
        return;
    }
    if (writes >= kMaxWrites) {
        log("boot screen: not written (16 changes this boot already)");
        return;
    }
    ++writes;
    std::memcpy(lastWritten, value, std::strlen(value) + 1);   // once tried, not again for the same value
    request.attributes = 1 | 2 | 4;   // non-volatile, boot service, runtime
    request.data = reinterpret_cast<std::uint64_t>(value);
    request.size = std::strlen(value);
    const std::uint64_t set = _syscall_impl(static_cast<std::uint64_t>(std::Syscall::EfiVariable), std::EfiVarSet,
                                            reinterpret_cast<std::uint64_t>(&request), 0);
    log(set < kFail - 4095 ? (value[0] == 'l' ? "boot screen: light" : "boot screen: dark")
                           : "boot screen: the firmware variable could not be written");
}

// ---- the time zone of programs ---------------------------------------------------------

// The desktop reads time.zone itself; everything else (libc's localtime, the
// browsers' ICU, Java) looks at /etc/localtime, a link into the zone files,
// and /etc/timezone, its name. /etc is in memory, so they are made at every
// start. The link names the files' real place: ICU takes the zone's name from
// its realpath, and /usr/share (an alias's parent) may not exist. Any account may set the key: only names of the table get here.
void follow_time_zone() {
    static const std::tz::Zone* shown = nullptr;
    const int at = find("time.zone");
    const std::tz::Zone* zone = at >= 0 ? std::tz::find(g_entries[at].value) : nullptr;
    if (!zone) zone = &std::tz::kZones[0];   // UTC, as the desktop's clocks
    if (zone == shown) return;

    constexpr const char* kLink = "/etc/localtime";
    constexpr const char* kLinkNew = "/etc/localtime.new";
    char target[96] = "/System/Assets/zoneinfo/";
    const std::size_t dir = std::strlen(target);
    copy(target + dir, sizeof(target) - dir, zone->name);
    std::unlink(kLinkNew);
    if (failed(_syscall_impl(static_cast<std::uint64_t>(std::Syscall::Symlink), reinterpret_cast<std::uint64_t>(target),
                             reinterpret_cast<std::uint64_t>(kLinkNew))) ||
        failed(_syscall_impl(static_cast<std::uint64_t>(std::Syscall::Rename), reinterpret_cast<std::uint64_t>(kLinkNew),
                             reinterpret_cast<std::uint64_t>(kLink)))) {
        log("time zone: cannot write ", kLink);
        return;
    }
    const std::FileHandle file = std::open("/etc/timezone", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file != kFail) {
        std::write(file, zone->name, std::strlen(zone->name));
        std::write(file, "\n", 1);
        std::close(file);
    }
    shown = zone;
    log("time zone: ", zone->name);
}

// ---- requests -------------------------------------------------------------------

void handle(const std::IPCMessage& message, is_reply& reply) {
    is_request request {};
    std::memcpy(&request, message.data, message.size < sizeof(request) ? message.size : sizeof(request));
    request.key[IS_KEY_MAX - 1] = '\0';
    request.value[IS_VALUE_MAX - 1] = '\0';
    reply.status = IS_OK;
    if (request.op == IS_OP_HELLO) {
        const std::uint64_t granted = std::shared_grant(g_regionHandle, message.senderPID);
        if (failed(granted)) {
            reply.status = IS_ERR_NO_SPACE;
        } else {
            reply.handle = granted;
        }
        return;
    }
    if (!valid_key(request.key) || !valid_value(request.value)) {
        reply.status = IS_ERR_INVALID;
        return;
    }
    pthread_mutex_lock(&g_lock);
    // Whether a set changes the stored value (the boot screen follows only real changes).
    bool changes = false;
    if (request.op == IS_OP_SET) {
        const int at = find(request.key);
        changes = at < 0 || std::strcmp(g_entries[at].value, request.value) != 0;
    }
    switch (request.op) {
    case IS_OP_SET:
        reply.status = set(request.key, request.value);
        break;
    case IS_OP_DELETE: {
        const int at = find(request.key);
        if (at >= 0) remove_at(at);
        else reply.status = IS_ERR_NOT_FOUND;
        break;
    }
    case IS_OP_DELETE_PREFIX: {
        const std::size_t n = std::strlen(request.key);
        for (int i = g_count - 1; i >= 0; --i) {
            if (std::strncmp(g_entries[i].key, request.key, n) == 0) remove_at(i);
        }
        break;
    }
    case IS_OP_PUSH: {
        const std::uint32_t max = request.max == 0 ? 20 : request.max > 50 ? 50 : request.max;
        // The list as it is (key.0 ... key.N), then the new one in front.
        static char items[50][IS_VALUE_MAX];
        std::uint32_t count = 0;
        copy(items[count++], sizeof(items[0]), request.value);
        char name[IS_KEY_MAX + 8];
        for (std::uint32_t i = 0; i < 50; ++i) {
            copy(name, sizeof(name), request.key);
            const std::size_t len = std::strlen(name);
            name[len] = '.';
            if (i >= 10) {
                name[len + 1] = static_cast<char>('0' + i / 10);
                name[len + 2] = static_cast<char>('0' + i % 10);
                name[len + 3] = '\0';
            } else {
                name[len + 1] = static_cast<char>('0' + i);
                name[len + 2] = '\0';
            }
            const int at = find(name);
            if (at < 0) continue;
            if (count < max && std::strcmp(g_entries[at].value, request.value) != 0) {
                copy(items[count++], sizeof(items[0]), g_entries[at].value);
            }
            remove_at(at);
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            copy(name, sizeof(name), request.key);
            const std::size_t len = std::strlen(name);
            if (len + 4 >= IS_KEY_MAX) {
                reply.status = IS_ERR_TOO_LONG;
                break;
            }
            name[len] = '.';
            if (i >= 10) {
                name[len + 1] = static_cast<char>('0' + i / 10);
                name[len + 2] = static_cast<char>('0' + i % 10);
                name[len + 3] = '\0';
            } else {
                name[len + 1] = static_cast<char>('0' + i);
                name[len + 2] = '\0';
            }
            set(name, items[i]);
        }
        break;
    }
    default:
        reply.status = IS_ERR_INVALID;
        break;
    }
    changed();
    follow_time_zone();
    pthread_mutex_unlock(&g_lock);
    if (changes && reply.status == IS_OK) follow_boot_look(message.senderPID, request.key, request.value);
}

}  // namespace

int main(int, char**) {
    g_regionHandle = std::shared_alloc(IS_REGION_BYTES);
    void* mapped = g_regionHandle == kFail ? nullptr : std::shared_map(g_regionHandle);
    if (!mapped || mapped == reinterpret_cast<void*>(kFail)) {
        log("cannot make the shared page");
        return 1;
    }
    g_region = static_cast<is_region*>(mapped);
    std::memset(g_region, 0, 32);
    g_region->magic = IS_REGION_MAGIC;
    g_region->version = IS_VERSION;

    g_persistent = root_is_writable_disk();
    if (g_persistent) {
        std::mkdir(kDir, 0755);
        load();
        // A first write tells whether the disk takes it.
        if (!save()) {
            log("cannot write ", kFile, ": kept in memory only");
            g_persistent = false;
        }
    } else {
        log("the live image: settings are kept in memory until the restart");
    }
    publish();
    follow_time_zone();

    pthread_t thread;
    if (g_persistent && pthread_create(&thread, nullptr, saver, nullptr) != 0) {
        log("cannot start the saver thread");
    }

    const std::Handle queue = std::queue_create();
    if (queue == kFail || std::service_register(IS_SERVICE, queue) == kFail) {
        log("cannot register the service");
        return 1;
    }
    log_count("ready: ", g_count, g_persistent ? " settings, kept on the disk" : " settings, in memory only");
    for (;;) {
        std::IPCMessage message {};
        if (std::queue_receive(queue, &message, true) == kFail) {
            log("queue_receive failed");
            return 1;
        }
        if ((message.flags & std::IPC_MESSAGE_REQUEST) == 0) continue;
        is_reply reply {};
        handle(message, reply);
        std::queue_reply(queue, message.id, &reply, sizeof(reply));
    }
}
