// Screen capture (<instantos/capture.h>): capture sessions, the question the
// user is asked the first time an app wants to see the screen, the
// taskbar's sharing button and its popup.
//
// A session is a few frames of memory shared with the program (a header and
// ISC_MAX_SLOTS slots, each the screen's size). After every pass that changed
// what the session follows, at most max_fps times a second, the compositor
// copies the changed area into a slot the program does not hold and is not
// the newest, then makes it the newest and wakes the program (a futex on the
// header's seq). Each slot remembers what it misses (what changed since it
// was last written), so a frame is always whole while only changes are
// copied. With no session open nothing here runs but a test of a counter.
#include "common.hpp"
#include "capture.hpp"

#include <instantos/capture.h>
#include <ui/app.hpp>

#ifdef INSTANTOS_MLIBC
#include <pthread.h>
#include <instantos/window.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {

constexpr int kMaxSessions = 8;
constexpr int kMaxAsks = 4;
constexpr int kPromptWidth = 440;
constexpr int kPromptHeight = 224;   // three lines of text, 16 px, then the buttons
constexpr int kPopupWidth = 320;
constexpr int kPopupRow = 52;
constexpr int kBarWidth = 280;
constexpr int kBarHeight = 44;
constexpr std::uint64_t kSavedNs = 4000000000ull;    // "Saved to Videos" shown this long
constexpr std::uint64_t kArmNs = 15000000000ull;     // the recorder's request expected within

std::uint64_t now_ns() {
    return _syscall_impl(static_cast<std::uint64_t>(std::Syscall::GetTimeNs));
}

// What changed: a few rectangles, so a blinking caret at one corner and the
// clock at the other cost their own areas, not the box around both. Past
// kParts the pair whose union grows least is merged.
struct Damage {
    static constexpr int kParts = 6;
    Rect part[kParts];
    int count = 0;

    void clear() { count = 0; }
    bool empty() const { return count == 0; }
    void set(const Rect& r) {
        count = 0;
        add(r);
    }
    static long area(const Rect& r) { return r.empty() ? 0 : static_cast<long>(r.width) * r.height; }
    void add(const Rect& r) {
        if (r.empty()) return;
        for (int i = 0; i < count; ++i) {
            const Rect u = part[i].unite(r);
            // Inside, or overlapping enough that one copy is cheaper.
            if (area(u) <= area(part[i]) + area(r)) {
                part[i] = u;
                absorb(i);
                return;
            }
        }
        if (count < kParts) {
            part[count++] = r;
            return;
        }
        int best = 0;
        long growth = -1;
        for (int i = 0; i < count; ++i) {
            const long g = area(part[i].unite(r)) - area(part[i]);
            if (growth < 0 || g < growth) {
                growth = g;
                best = i;
            }
        }
        part[best] = part[best].unite(r);
        absorb(best);
    }
    void add(const Damage& d) {
        for (int i = 0; i < d.count; ++i) add(d.part[i]);
    }
    // Part i grew: merge the others it now covers or overlaps enough.
    void absorb(int i) {
        for (int j = 0; j < count;) {
            if (j != i) {
                const Rect u = part[i].unite(part[j]);
                if (area(u) <= area(part[i]) + area(part[j])) {
                    part[i] = u;
                    part[j] = part[--count];
                    if (i == count) i = j;
                    j = 0;
                    continue;
                }
            }
            ++j;
        }
    }
    void clip(const Rect& r) {
        int n = 0;
        for (int i = 0; i < count; ++i) {
            const Rect c = part[i].intersect(r);
            if (!c.empty()) part[n++] = c;
        }
        count = n;
    }
    Rect bounds() const {
        Rect b = { 0, 0, 0, 0 };
        for (int i = 0; i < count; ++i) b = b.unite(part[i]);
        return b;
    }
};

struct Session {
    bool used;
    std::uint64_t id;
    std::uint32_t pid;
    std::uint64_t window;          // 0: the screen
    std::uint64_t surface;         // the window's surface when last seen
    std::uint32_t fps;
    bool cursor;
    std::Handle headerHandle;
    std::Handle slotHandles[ISC_MAX_SLOTS];
    isc_header* header;
    std::uint32_t* slots[ISC_MAX_SLOTS];
    std::uint32_t width, height;   // the slots' (the screen's)
    std::uint32_t frameW, frameH;  // what the last frame held
    Damage missing[ISC_MAX_SLOTS]; // what each slot lacks
    Damage pending;                // changed since the last frame
    std::uint64_t dueNs;           // the next frame not before
    char app[40];
    char what[96];                 // "Entire screen" or the window's title
    bool gpuWarned;
    // GPU-buffer windows (Vulkan WSI, EGL): the dma-bufs of the surfaces the
    // window cycles through, mapped for reading (linear XRGB, as the GL
    // backend imports them).
    struct GpuMap {
        std::uint64_t surface;
        void* address;
        std::size_t bytes;
        int fd;
        std::uint64_t used;   // for replacing the oldest
    } gpu[8];
    std::uint64_t gpuUses;
};

struct Ask {
    bool used;
    std::uint64_t messageId;
    std::uint32_t pid;
    isc_options options;
    char app[40];
    char appId[40];
};

Session gSessions[kMaxSessions];
Ask gAsks[kMaxAsks];
std::uint64_t gNextId = 1;
int gSessionCount = 0;
std::uint64_t gGeneration = 1;      // the tray button, its popup, the prompt
std::Handle gQueue = fail;
bool gPopup = false;
int gPopupHover = -1;               // a Stop button
int gPromptHover = -1;              // 0 Don't allow, 1 Allow
bool gGrabbed = false;
std::uint64_t gLastLivenessMs = 0;
std::uint32_t gScreenW = 0, gScreenH = 0;
ui::Image gIcon;                    // the tray button (danger)
ui::Image gPromptIcon;              // the prompt's (accent)
std::uint64_t gIconsGeneration = 0;

// The ticker: wakes the event loop when a held-back frame is due, and once
// a second while sessions are open (to notice programs that went).
volatile int gTickWord = 0;
volatile std::uint64_t gDueNs = 0;

void changed() { ++gGeneration; }

// The recorder (Win+Alt+R): /bin/screenrec, started by us, asks without a
// question while armed; its session is the recording the bar shows.
std::uint64_t gRecordArmUntilNs = 0;
std::uint64_t gRecordSession = 0;
std::uint64_t gRecordStartNs = 0;
std::uint64_t gSavedUntilNs = 0;
std::uint64_t gBarShown = ~0ull;    // what the bar last showed (seconds, or saved)
bool gBarHover = false;
Rect gDirty = { 0, 0, 0, 0 };       // capture_take_dirty

void grab(bool on) {
    if (on == gGrabbed) return;
    gGrabbed = on;
    std::compositor_control_window(0, on ? std::WindowControlAction::GrabKeyboard
                                         : std::WindowControlAction::ReleaseKeyboard);
}

void tick_loop(void*) {
    for (;;) {
        const int seen = gTickWord;
        if (gSessionCount == 0) {
            std::futex_wait(&gTickWord, seen);
            continue;
        }
        const std::uint64_t now = now_ns();
        const std::uint64_t due = gDueNs;
        std::uint64_t wait = 1000000000ull;
        if (due && due > now && due - now < wait) wait = due - now;
        if (due && due <= now) wait = 1000000ull;
        std::futex_wait(&gTickWord, seen, wait);
        if (gQueue != fail) {
            std::IPCMessage wake = {};
            std::queue_send(gQueue, &wake, false);
        }
    }
}

void poke_ticker() {
    __atomic_add_fetch(&gTickWord, 1, __ATOMIC_SEQ_CST);
    std::futex_wake(&gTickWord, 1);
}

void copy_text(char* out, std::size_t size, const char* in) {
    std::size_t i = 0;
    for (; in && in[i] && i + 1 < size; ++i) out[i] = in[i];
    out[i] = '\0';
}

void append(char* out, std::size_t size, const char* in) {
    std::size_t n = 0;
    while (n < size && out[n]) ++n;
    copy_text(out + n, size - n, in);
}

const char* find_text(const char* haystack, const char* needle) {
    const std::size_t n = std::strlen(needle);
    for (const char* p = haystack; *p; ++p) {
        if (std::strncmp(p, needle, n) == 0) return p;
    }
    return nullptr;
}

const char* last_slash(const char* s) {
    const char* last = nullptr;
    for (; *s; ++s) {
        if (*s == '/') last = s;
    }
    return last;
}

// The program file of a process ("" when gone).
bool process_path(std::uint32_t pid, char* out, std::size_t size, std::uint32_t* uid = nullptr) {
    static std::ProcStatsEntry entries[256];
    std::uint64_t total = 0;
    const std::uint64_t n = std::proc_stats(entries, 256, &total);
    out[0] = '\0';
    if (n == fail || n > 256) return false;
    for (std::uint64_t i = 0; i < n; ++i) {
        if (entries[i].pid == pid) {
            copy_text(out, size, entries[i].name);
            if (uid) *uid = entries[i].uid;
            return true;
        }
    }
    return false;
}

// The app a program file belongs to: a bundle (/Apps/<Dir>/..., or a home's
// Apps/<Dir>/...) by its app.json's name, else the file's name. `id` is
// what the answer is kept under (lower case, letters, digits and '-').
void app_of(const char* path, char* name, std::size_t nameSize, char* id, std::size_t idSize) {
    char bundle[128] = {};
    const char* apps = find_text(path, "/Apps/");
    if (apps) {
        const char* dir = apps + 6;
        const char* end = dir;
        while (*end && *end != '/') ++end;
        const std::size_t length = static_cast<std::size_t>(end - path);
        if (length < sizeof(bundle)) {
            std::memcpy(bundle, path, length);
            bundle[length] = '\0';
        }
    }
    ui::AppManifest manifest;
    if (bundle[0] && manifest.load(bundle) && manifest.name[0]) {
        copy_text(name, nameSize, manifest.name);
    } else if (bundle[0]) {
        copy_text(name, nameSize, last_slash(bundle) + 1);
    } else {
        const char* base = last_slash(path);
        copy_text(name, nameSize, base ? base + 1 : path);
    }
    std::size_t n = 0;
    for (std::size_t i = 0; name[i] && n + 1 < idSize; ++i) {
        char c = name[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) c = '-';
        id[n++] = c;
    }
    id[n] = '\0';
    if (n == 0) copy_text(id, idSize, "unknown");
}

// The account's answer for an app: 1 allowed, 0 not, -1 never asked.
int remembered(const char* appId) {
    char key[96] = {};
    char raw[96] = "capture.allow.";
    append(raw, sizeof(raw), appId);
    user_key(key, sizeof(key), raw);
    char value[8] = {};
    if (is_get(key, value, sizeof(value)) <= 0) return -1;
    return value[0] == '1' ? 1 : 0;
}

// "1 Name" or "0 Name": the name for Settings' list (Privacy › Screen capture).
void remember(const char* appId, const char* appName, bool allow) {
    char key[96] = {};
    char raw[96] = "capture.allow.";
    append(raw, sizeof(raw), appId);
    user_key(key, sizeof(key), raw);
    char value[64] = {};
    copy_text(value, sizeof(value), allow ? "1 " : "0 ");
    append(value, sizeof(value), appName);
    is_set(key, value);
}

void log_session(const Session& s, const char* what) {
    write_str("[capture] ");
    write_str(what);
    write_str(" session ");
    write_u64(s.id);
    write_str(" (");
    write_str(s.app);
    write_str(", pid ");
    write_u64(s.pid);
    write_str("): ");
    write_str(s.what);
    write_str("\n");
}

const std::WindowInfo* find_window(const std::WindowInfo* windows, std::uint64_t count, std::uint64_t id) {
    for (std::uint64_t i = 0; i < count; ++i) {
        if (windows[i].id == id && (windows[i].state & std::WindowStateClosed) == 0) return &windows[i];
    }
    return nullptr;
}

// The windows the signed-in user may share: theirs, framed, not popups.
int shareable(const std::WindowInfo* windows, std::uint64_t count, const std::WindowInfo** out, int capacity) {
    int n = 0;
    for (std::uint64_t i = 0; i < count && n < capacity; ++i) {
        const std::WindowInfo& w = windows[i];
        if ((w.state & std::WindowStateClosed) != 0 || is_popup(w) || !session_owns(w)) continue;
        out[n++] = &w;
    }
    return n;
}

void end_session(Session& s, std::uint32_t state, const char* why) {
    if (!s.used) return;
    if (s.id == gRecordSession) {
        gRecordSession = 0;
        gSavedUntilNs = now_ns() + kSavedNs;
        gBarHover = false;
        write_str("[capture] recording stopped: ");
        write_str(why);
        write_str("\n");
    }
    if (s.header) {
        s.header->state = state;
        __atomic_add_fetch(&s.header->seq, 1, __ATOMIC_SEQ_CST);
        std::futex_wake(reinterpret_cast<volatile int*>(&s.header->seq), 64);
        write_str("[capture] ended session ");
        write_u64(s.id);
        write_str(" (");
        write_str(why);
        write_str("): ");
        write_u64(s.header->frames);
        write_str(" frames, ");
        write_u64(s.header->bytes_copied >> 20);
        write_str(" MiB copied in ");
        write_u64(s.header->copy_ns / 1000000ull);
        write_str(" ms\n");
    }
#ifdef INSTANTOS_MLIBC
    for (Session::GpuMap& m : s.gpu) {
        if (m.address) munmap(m.address, m.bytes);
        if (m.fd > 0) close(m.fd);
    }
#endif
    if (s.headerHandle != fail) std::shared_free(s.headerHandle);
    for (std::uint32_t i = 0; i < ISC_MAX_SLOTS; ++i) {
        if (s.slotHandles[i] != fail) std::shared_free(s.slotHandles[i]);
    }
    s = {};
    --gSessionCount;
    if (gSessionCount == 0 && gPopup) {
        gPopup = false;
        grab(false);
    }
    changed();
}

// Makes the memory and grants it to the program; the reply's status.
int start_session(const Ask& ask, const std::WindowInfo* windows, std::uint64_t count, isc_reply* reply) {
    Session* s = nullptr;
    for (Session& candidate : gSessions) {
        if (!candidate.used) {
            s = &candidate;
            break;
        }
    }
    if (!s) return ISC_ERR_BUSY;
    const std::WindowInfo* window = nullptr;
    if (ask.options.window) {
        window = find_window(windows, count, ask.options.window);
        if (!window) return ISC_ERR_NOT_FOUND;
    }
    *s = {};
    s->headerHandle = fail;
    for (std::Handle& h : s->slotHandles) h = fail;
    s->width = gScreenW;
    s->height = gScreenH;
    const std::uint64_t slotBytes = static_cast<std::uint64_t>(s->width) * s->height * 4;
    s->headerHandle = std::shared_alloc(sizeof(isc_header));
    void* header = s->headerHandle == fail ? nullptr : std::shared_map(s->headerHandle);
    bool ok = header && header != reinterpret_cast<void*>(fail);
    for (std::uint32_t i = 0; ok && i < ISC_MAX_SLOTS; ++i) {
        s->slotHandles[i] = std::shared_alloc(slotBytes);
        void* p = s->slotHandles[i] == fail ? nullptr : std::shared_map(s->slotHandles[i]);
        ok = p && p != reinterpret_cast<void*>(fail);
        if (ok) s->slots[i] = static_cast<std::uint32_t*>(p);
    }
    std::uint64_t granted[1 + ISC_MAX_SLOTS] = {};
    if (ok) {
        granted[0] = std::shared_grant(s->headerHandle, ask.pid);
        ok = granted[0] != fail;
        for (std::uint32_t i = 0; ok && i < ISC_MAX_SLOTS; ++i) {
            granted[1 + i] = std::shared_grant(s->slotHandles[i], ask.pid);
            ok = granted[1 + i] != fail;
        }
    }
    s->used = true;
    ++gSessionCount;
    if (!ok) {
        end_session(*s, ISC_STATE_GONE, "no memory");
        return ISC_ERR_NO_MEMORY;
    }
    s->header = static_cast<isc_header*>(header);
    s->id = gNextId++;
    s->pid = ask.pid;
    s->window = ask.options.window;
    s->fps = ask.options.max_fps == 0 ? 30 : ask.options.max_fps > 60 ? 60 : ask.options.max_fps;
    s->cursor = (ask.options.flags & ISC_NO_CURSOR) == 0 &&
                (ask.options.window == 0 || (ask.options.flags & ISC_CURSOR) != 0);
    copy_text(s->app, sizeof(s->app), ask.app);
    copy_text(s->what, sizeof(s->what), window ? window->title : "Entire screen");
    isc_header* h = s->header;
    h->magic = ISC_MAGIC;
    h->version = ISC_VERSION;
    h->latest = ISC_MAX_SLOTS;
    h->state = ISC_STATE_RUNNING;
    h->slot_count = ISC_MAX_SLOTS;
    h->max_width = s->width;
    h->max_height = s->height;
    h->stride = s->width * 4;
    h->max_fps = s->fps;
    const Rect whole = { 0, 0, static_cast<int>(s->width), static_cast<int>(s->height) };
    for (Damage& m : s->missing) m.set(whole);
    s->pending.set(whole);
    s->dueNs = 0;
    reply->session = s->id;
    reply->header = granted[0];
    for (std::uint32_t i = 0; i < ISC_MAX_SLOTS; ++i) reply->slots[i] = granted[1 + i];
    log_session(*s, "opened");
    changed();
    poke_ticker();
    return ISC_OK;
}

void answer(Ask& ask, bool allow, bool rememberIt, const std::WindowInfo* windows, std::uint64_t count) {
    isc_reply reply = {};
    if (rememberIt) remember(ask.appId, ask.app, allow);
    write_str("[capture] ");
    write_str(ask.app);
    write_str(allow ? ": allowed" : ": not allowed");
    write_str(rememberIt ? " (remembered)\n" : "\n");
    reply.status = allow ? start_session(ask, windows, count, &reply) : ISC_ERR_DENIED;
    std::queue_reply(gQueue, ask.messageId, &reply, sizeof(reply));
    ask = {};
    changed();
}

Ask* current_ask() {
    for (Ask& a : gAsks) {
        if (a.used) return &a;
    }
    return nullptr;
}

// Rows that wrap at the width: up to `maxLines` lines of `text` into canvas.
void draw_wrapped(ui::Canvas& canvas, const Rect& r, const char* text, const ui::Font& font, ui::Color color,
                  int lineHeight, int maxLines) {
    const char* p = text;
    int line = 0;
    while (*p && line < maxLines) {
        const char* end = p;
        const char* fit = p;
        while (*end) {
            const char* next = end;
            while (*next == ' ') ++next;
            while (*next && *next != ' ') ++next;
            if (font.width(p, static_cast<std::size_t>(next - p)) > r.width && fit != p) break;
            fit = next;
            end = next;
            if (font.width(p, static_cast<std::size_t>(next - p)) > r.width) break;
        }
        char buffer[160] = {};
        std::size_t length = static_cast<std::size_t>(fit - p);
        if (length >= sizeof(buffer)) length = sizeof(buffer) - 1;
        std::memcpy(buffer, p, length);
        canvas.text({ r.x, r.y + line * lineHeight, r.width, lineHeight }, buffer, font, color,
                    ui::AlignLeft | ui::AlignMiddle);
        p = fit;
        while (*p == ' ') ++p;
        ++line;
    }
}

void draw_button(ui::Canvas& canvas, const Rect& r, const char* label, bool primary, bool hover) {
    const ui::Theme& t = ui::theme();
    if (primary) {
        canvas.fill_rounded(r, t.radius, hover ? t.accentHover : t.accent);
        canvas.text(r, label, t.fontMedium(), t.accentText, ui::AlignCenter | ui::AlignMiddle);
    } else {
        canvas.fill_rounded(r, t.radius, hover ? t.subtle : t.window);
        canvas.frame(r, t.border, 1, t.radius);
        canvas.text(r, label, t.fontMedium(), t.text, ui::AlignCenter | ui::AlignMiddle);
    }
}

void load_icons() {
    if (gIconsGeneration == ui::theme_generation() && gIcon.valid()) return;
    gIconsGeneration = ui::theme_generation();
    const ui::Theme& t = ui::theme();
    if (gIcon.load_svg(INSTANTOS_ICONS_DIR "screen-share.svg", kTrayIconSize, kTrayIconSize)) gIcon.tint(t.danger);
    if (gPromptIcon.load_svg(INSTANTOS_ICONS_DIR "screen-share.svg", 24, 24)) gPromptIcon.tint(t.accent);
}

Rect prompt_button(const Rect& card, int which) {
    // Don't allow (0), Allow (1), right-aligned, 40 px.
    const int w = 120;
    const int x = which == 1 ? card.right() - 24 - w : card.right() - 24 - w - 8 - w;
    return { x, card.bottom() - 24 - 40, w, 40 };
}

Rect popup_stop(const Rect& card, int row) {
    return { card.right() - 16 - 72, card.y + 52 + row * kPopupRow + (kPopupRow - 32) / 2, 72, 32 };
}

// Copies `area` (frame coordinates) of a source into a slot.
void copy_area(std::uint32_t* slot, std::uint32_t slotPitch, const std::uint32_t* src, std::uint32_t srcPitch,
               const Rect& area) {
    for (int y = area.y; y < area.bottom(); ++y) {
        std::memcpy(slot + static_cast<std::size_t>(y) * slotPitch + area.x,
                    src + static_cast<std::size_t>(y) * srcPitch + area.x, static_cast<std::size_t>(area.width) * 4);
    }
}

Rect cursor_rect(const CursorState& c, const CursorImage* image) {
    if (!image || !image->ready()) return { 0, 0, 0, 0 };
    return { c.x - image->hotspotX, c.y - image->hotspotY, image->image.width(), image->image.height() };
}

// Writes the next frame of a session; false when nothing could be written
// (every other slot is held), so it is tried again next pass.
// A GPU-buffer surface's pixels: its dma-buf (SurfaceExportBuffer), mapped
// once per surface and kept while the session lasts (a swapchain cycles
// through a few). Null where there is no mmap (the native build).
const std::uint32_t* gpu_pixels(Session& s, const SurfaceCacheEntry& entry) {
#ifdef INSTANTOS_MLIBC
    Session::GpuMap* oldest = &s.gpu[0];
    for (Session::GpuMap& m : s.gpu) {
        if (m.address && m.surface == entry.id) {
            m.used = ++s.gpuUses;
            return static_cast<const std::uint32_t*>(m.address);
        }
        if (m.used < oldest->used) oldest = &m;
    }
    const std::size_t bytes = static_cast<std::size_t>(entry.info.pitch) * entry.info.height;
    if (bytes == 0 || entry.info.pitch < entry.info.width * 4) return nullptr;
    const std::uint64_t handle = std::surface_export_buffer(entry.id);
    if (std::syscall_failed(handle)) return nullptr;
    const int fd = instantos_handle_fd(static_cast<long>(handle));
    if (fd < 0) return nullptr;
    void* address = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
    if (address == MAP_FAILED) {
        close(fd);
        return nullptr;
    }
    if (oldest->address) munmap(oldest->address, oldest->bytes);
    if (oldest->fd > 0) close(oldest->fd);
    *oldest = { entry.id, address, bytes, fd, ++s.gpuUses };
    if (s.gpuUses == 1) {
        write_str("[capture] session ");
        write_u64(s.id);
        write_str(": the window draws on the GPU, read from its buffers\n");
    }
    return static_cast<const std::uint32_t*>(address);
#else
    (void)s;
    (void)entry;
    return nullptr;
#endif
}

int gpu_fd(const Session& s, std::uint64_t surface) {
    for (const Session::GpuMap& m : s.gpu) {
        if (m.address && m.surface == surface) return m.fd;
    }
    return -1;
}

// DMA_BUF_IOCTL_SYNC around the CPU's read (the kernel flushes what the GPU
// wrote out of the way).
void gpu_sync(int fd, bool start) {
#ifdef INSTANTOS_MLIBC
    if (fd < 0) return;
    struct { std::uint64_t flags; } sync = { (start ? 0u : 4u) | 1u };   // START/END | READ
    ioctl(fd, 0x40086200, &sync);                                        // _IOW('b', 0, u64)
#else
    (void)fd;
    (void)start;
#endif
}

bool produce(Session& s, const CaptureSource& source, const std::WindowInfo* window) {
    isc_header* h = s.header;
    // The source: the scene, or the window's surface.
    const std::uint32_t* src = nullptr;
    std::uint32_t srcPitch = 0, frameW = 0, frameH = 0;
    std::uint32_t* gl = nullptr;
    int gpuSync = -1;
    if (s.window == 0) {
        frameW = s.width;
        frameH = s.height;
        if (source.scene && source.scene->pixels()) {
            src = source.scene->pixels();
            srcPitch = static_cast<std::uint32_t>(source.scene->pitch());
        } else if (source.readScreen) {
            // The GL backend: a copy of the frame of our own, of which only
            // the area this slot needs is drawn and read back (below).
            static std::uint32_t* glFrame = nullptr;
            static std::size_t glBytes = 0;
            const std::size_t bytes = static_cast<std::size_t>(frameW) * frameH * 4;
            if (glBytes != bytes) {
                delete[] glFrame;
                glFrame = new std::uint32_t[bytes / 4];
                glBytes = glFrame ? bytes : 0;
            }
            if (!glFrame) return true;
            gl = glFrame;
            src = gl;
            srcPitch = frameW;
        }
    } else {
        const SurfaceCacheEntry* entry = window ? find_surface_cache(source.cache, window->surfaceID) : nullptr;
        if (!entry || !entry->valid) return true;
        if (entry->info.address == 0) {
            src = gpu_pixels(s, *entry);
            if (!src) {
                if (!s.gpuWarned) {
                    s.gpuWarned = true;
                    write_str("[capture] the window's GPU buffer could not be mapped: not captured\n");
                }
                return true;
            }
            gpuSync = gpu_fd(s, entry->id);
        } else {
            src = reinterpret_cast<const std::uint32_t*>(entry->info.address);
        }
        srcPitch = entry->info.pitch >= 4 ? entry->info.pitch / 4 : entry->info.width;
        frameW = entry->info.width < s.width ? entry->info.width : s.width;
        frameH = entry->info.height < s.height ? entry->info.height : s.height;
    }
    if (!src || frameW == 0 || frameH == 0) return true;

    // A slot that is neither the newest nor held.
    const std::uint32_t latest = __atomic_load_n(&h->latest, __ATOMIC_SEQ_CST);
    std::uint32_t slot = ISC_MAX_SLOTS;
    for (std::uint32_t i = 0; i < ISC_MAX_SLOTS; ++i) {
        if (i != latest && __atomic_load_n(&h->slots[i].busy, __ATOMIC_SEQ_CST) == 0) {
            slot = i;
            break;
        }
    }
    if (slot == ISC_MAX_SLOTS) return false;

    const std::uint64_t started = now_ns();
    const Rect frame = { 0, 0, static_cast<int>(frameW), static_cast<int>(frameH) };
    if (frameW != s.frameW || frameH != s.frameH) {
        // A new size (a window resized): every slot is stale.
        for (Damage& m : s.missing) m.set(frame);
        s.pending.set(frame);
        s.frameW = frameW;
        s.frameH = frameH;
    }
    Damage area = s.missing[slot];
    area.add(s.pending);
    area.clip(frame);
    // The GL backend draws and reads one box (each draw is a whole pass).
    if (gl && !area.empty() && !source.readScreen(gl, area.bounds(), source.context)) return true;
    gpu_sync(gpuSync, true);
    for (int i = 0; i < area.count; ++i) {
        copy_area(s.slots[slot], s.width, src, srcPitch, area.part[i]);
        h->bytes_copied += static_cast<std::uint64_t>(area.part[i].width) * area.part[i].height * 4;
    }
    gpu_sync(gpuSync, false);
    Rect drawn = { 0, 0, 0, 0 };
    if (s.cursor && s.window == 0 && source.cursorImage && source.cursorImage->ready()) {
        drawn = cursor_rect(source.cursor, source.cursorImage).intersect(frame);
        if (!drawn.empty()) {
            ui::Canvas canvas(s.slots[slot], static_cast<int>(frameW), static_cast<int>(frameH), static_cast<int>(s.width));
            canvas.image(source.cursorImage->image, ui::Point { source.cursor.x - source.cursorImage->hotspotX,
                                                                source.cursor.y - source.cursorImage->hotspotY });
        }
    }
    isc_slot& meta = h->slots[slot];
    meta.width = frameW;
    meta.height = frameH;
    meta.flags = drawn.empty() ? 0 : ISC_FRAME_CURSOR_DRAWN;
    meta.frame = h->frames + 1;
    meta.time_ns = now_ns();
    const Rect damage = s.pending.bounds().intersect(frame);
    meta.damage_x = damage.x;
    meta.damage_y = damage.y;
    meta.damage_w = damage.width;
    meta.damage_h = damage.height;
    meta.cursor_x = source.cursor.x;
    meta.cursor_y = source.cursor.y;
    for (std::uint32_t i = 0; i < ISC_MAX_SLOTS; ++i) {
        if (i != slot) s.missing[i].add(s.pending);
    }
    // The pointer drawn into this slot must be painted over when it is next written.
    s.missing[slot].set(drawn);
    s.pending.clear();
    ++h->frames;
    __atomic_store_n(&h->latest, slot, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&h->seq, 1, __ATOMIC_SEQ_CST);
    std::futex_wake(reinterpret_cast<volatile int*>(&h->seq), 64);
    h->copy_ns += meta.time_ns - started;
    s.dueNs = meta.time_ns + 1000000000ull / s.fps;
    if (h->frames == 1) {
        write_str("[capture] session ");
        write_u64(s.id);
        write_str(": first frame ");
        write_u64(frameW);
        write_str("x");
        write_u64(frameH);
        write_str("\n");
    }
    return true;
}

}  // namespace

void capture_start(std::Handle wakeQueue, std::uint32_t screenWidth, std::uint32_t screenHeight) {
    gQueue = wakeQueue;
    gScreenW = screenWidth;
    gScreenH = screenHeight;
    for (Session& s : gSessions) s = {};
#ifdef INSTANTOS_MLIBC
    pthread_t thread;
    if (pthread_create(&thread, nullptr, [](void*) -> void* { tick_loop(nullptr); return nullptr; }, nullptr) != 0) {
        write_str("[capture] ticker thread failed\n");
    }
#else
    if (std::thread_create(tick_loop) == fail) {
        write_str("[capture] ticker thread failed\n");
    }
#endif
}

bool capture_handle_request(const std::IPCMessage& message, const std::WindowInfo* windows, std::uint64_t count) {
    std::services::MessageHeader header = {};
    if (!std::services::decode_message(message, &header)) return false;
    if (header.opcode != ISC_OP_WINDOW_AT && header.opcode != ISC_OP_OPEN && header.opcode != ISC_OP_CLOSE) {
        return false;
    }
    isc_request request = {};
    isc_reply reply = {};
    if (message.size < sizeof(request)) {
        reply.status = ISC_ERR_INVALID;
        std::queue_reply(gQueue, message.id, &reply, sizeof(reply));
        return true;
    }
    std::memcpy(&request, message.data, sizeof(request));

    if (header.opcode == ISC_OP_WINDOW_AT) {
        const std::WindowInfo* list[64];
        const int n = shareable(windows, count, list, 64);
        if (request.index >= static_cast<std::uint32_t>(n)) {
            reply.status = ISC_ERR_NOT_FOUND;
        } else {
            const std::WindowInfo& w = *list[request.index];
            reply.status = ISC_OK;
            reply.window.id = w.id;
            reply.window.width = static_cast<std::uint32_t>(w.width);
            reply.window.height = static_cast<std::uint32_t>(frame_height(w) - kTitleBarHeight - kBorder);
            reply.window.flags = ((w.state & std::WindowStateFocused) ? ISC_WINDOW_FOCUSED : 0) |
                                 ((w.state & std::WindowStateMinimized) ? ISC_WINDOW_MINIMIZED : 0);
            reply.window.owner_pid = w.ownerPID;
            copy_text(reply.window.title, sizeof(reply.window.title), w.title);
            char path[64] = {};
            char id[40] = {};
            if (process_path(w.ownerPID, path, sizeof(path))) {
                app_of(path, reply.window.app, sizeof(reply.window.app), id, sizeof(id));
            }
        }
        std::queue_reply(gQueue, message.id, &reply, sizeof(reply));
        return true;
    }

    if (header.opcode == ISC_OP_CLOSE) {
        reply.status = ISC_ERR_NOT_FOUND;
        for (Session& s : gSessions) {
            if (s.used && s.id == request.session && s.pid == message.senderPID) {
                end_session(s, ISC_STATE_GONE, "closed by the program");
                reply.status = ISC_OK;
            }
        }
        std::queue_reply(gQueue, message.id, &reply, sizeof(reply));
        return true;
    }

    // Open: who asks, and what the account said before.
    Ask ask = {};
    ask.used = true;
    ask.messageId = message.id;
    ask.pid = message.senderPID;
    ask.options = request.options;
    char path[64] = {};
    std::uint32_t uid = 0;
    process_path(message.senderPID, path, sizeof(path), &uid);
    app_of(path[0] ? path : "unknown", ask.app, sizeof(ask.app), ask.appId, sizeof(ask.appId));
    write_str("[capture] ");
    write_str(ask.app);
    write_str(" (pid ");
    write_u64(ask.pid);
    write_str(", ");
    write_str(path);
    write_str(") asks to see ");
    write_str(ask.options.window ? "a window" : "the screen");
    write_str("\n");
    if (ask.options.window && !find_window(windows, count, ask.options.window)) {
        reply.status = ISC_ERR_NOT_FOUND;
        std::queue_reply(gQueue, message.id, &reply, sizeof(reply));
        return true;
    }
    if (greeter_active()) {
        // Nobody to ask on the sign-in screen.
        reply.status = ISC_ERR_DENIED;
        std::queue_reply(gQueue, message.id, &reply, sizeof(reply));
        return true;
    }
    // The recorder we started for Win+Alt+R: the keys were the answer.
    if (gRecordArmUntilNs && now_ns() < gRecordArmUntilNs && !ask.options.window &&
        !std::strcmp(path, "/bin/screenrec")) {
        gRecordArmUntilNs = 0;
        const std::uint32_t pid = ask.pid;
        write_str("[capture] the recorder (Win+Alt+R): allowed without asking\n");
        answer(ask, true, false, windows, count);
        for (Session& s : gSessions) {
            if (s.used && s.pid == pid) {
                gRecordSession = s.id;
                gRecordStartNs = now_ns();
                gSavedUntilNs = 0;
                write_str("[capture] recording started\n");
            }
        }
        changed();
        return true;
    }
    const int before = remembered(ask.appId);
    if (before >= 0) {
        answer(ask, before == 1, false, windows, count);
        return true;
    }
    for (Ask& slot : gAsks) {
        if (!slot.used) {
            slot = ask;
            grab(true);
            gPromptHover = -1;
            changed();
            write_str("[capture] asking: allow ");
            write_str(ask.app);
            write_str(" to see your screen?\n");
            return true;
        }
    }
    reply.status = ISC_ERR_BUSY;
    std::queue_reply(gQueue, message.id, &reply, sizeof(reply));
    return true;
}

void capture_note_damage(const Rect& rect) {
    if (gSessionCount == 0 || rect.empty()) return;
    for (Session& s : gSessions) {
        if (s.used && s.window == 0) s.pending.add(rect);
    }
}

void capture_note_surface(const std::SurfaceInfo& surface) {
    if (gSessionCount == 0) return;
    for (Session& s : gSessions) {
        if (!s.used || s.window == 0 || s.surface != surface.id) continue;
        const Rect dirty = surface.dirtyWidth && surface.dirtyHeight
                               ? Rect { static_cast<int>(surface.dirtyX), static_cast<int>(surface.dirtyY),
                                        static_cast<int>(surface.dirtyWidth), static_cast<int>(surface.dirtyHeight) }
                               : Rect { 0, 0, static_cast<int>(surface.width), static_cast<int>(surface.height) };
        s.pending.add(dirty);
    }
}

void capture_cancel_questions(const std::WindowInfo* windows, std::uint64_t count) {
    for (Ask& a : gAsks) {
        if (a.used) answer(a, false, false, windows, count);
    }
    grab(gPopup);
}

namespace {
bool bar_visible(std::uint64_t now) {
    return gRecordSession != 0 || (gSavedUntilNs && now < gSavedUntilNs);
}

// What the bar shows: the elapsed seconds, or that the file was saved.
std::uint64_t bar_state(std::uint64_t now) {
    if (gRecordSession) return (now - gRecordStartNs) / 1000000000ull;
    return bar_visible(now) ? ~1ull : ~0ull;
}
}  // namespace

Rect capture_recording_bar_rect() {
    if (!bar_visible(now_ns())) return { 0, 0, 0, 0 };
    return { (static_cast<int>(gScreenW) - kBarWidth) / 2, 12, kBarWidth, kBarHeight };
}

std::uint64_t capture_recording_bar_key() { return bar_state(now_ns()) * 4 + (gBarHover ? 1 : 0); }

Rect capture_take_dirty() {
    const Rect d = gDirty;
    gDirty = { 0, 0, 0, 0 };
    return d;
}

bool capture_toggle_recording() {
    for (Session& s : gSessions) {
        if (s.used && s.id == gRecordSession) {
            write_str("[capture] recording: stop (Win+Alt+R)\n");
            end_session(s, ISC_STATE_STOPPED, "stopped by the user");
            changed();
            return true;
        }
    }
    const std::uint64_t now = now_ns();
    if (gRecordArmUntilNs && now < gRecordArmUntilNs) return false;   // starting already
    const char* const argv[] = { "/bin/screenrec", nullptr };
    if (!spawn_in_session("/bin/screenrec", argv)) {
        write_str("[capture] recording: /bin/screenrec did not start\n");
        return false;
    }
    gRecordArmUntilNs = now + kArmNs;
    write_str("[capture] recording: starting /bin/screenrec\n");
    return true;
}

namespace {
Rect bar_stop(const Rect& bar) { return { bar.right() - 10 - 64, bar.y + (bar.height - 28) / 2, 64, 28 }; }
}  // namespace

void draw_capture_recording_bar(ui::Canvas& canvas) {
    const std::uint64_t now = now_ns();
    const Rect bar = capture_recording_bar_rect();
    if (bar.empty()) return;
    const ui::Theme& t = ui::theme();
    canvas.fill_rounded(bar, t.cardRadius, t.window);
    canvas.frame(bar, t.border, 1, t.cardRadius);
    if (gRecordSession) {
        canvas.fill_circle({ bar.x + 22, bar.y + bar.height / 2 }, 5, t.danger);
        canvas.text({ bar.x + 36, bar.y, 100, bar.height }, "Recording", t.fontMedium(), t.text,
                    ui::AlignLeft | ui::AlignMiddle);
        const std::uint64_t secs = (now - gRecordStartNs) / 1000000000ull;
        char time[24] = {};
        std::size_t n = 0;
        auto two = [&](std::uint64_t v) {
            time[n++] = static_cast<char>('0' + v / 10 % 10);
            time[n++] = static_cast<char>('0' + v % 10);
        };
        if (secs >= 3600) {
            two(secs / 3600);
            time[n++] = ':';
        }
        two(secs / 60 % 60);
        time[n++] = ':';
        two(secs % 60);
        canvas.text({ bar.x + 120, bar.y, 80, bar.height }, time, t.font(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        const Rect stop = bar_stop(bar);
        // The library's Danger button: outlined, red text, red-soft under the pointer.
        canvas.fill_rounded(stop, t.radius, gBarHover ? t.dangerSoft : t.window);
        canvas.frame(stop, t.border, 1, t.radius);
        canvas.text(stop, "Stop", t.fontMedium(), t.danger, ui::AlignCenter | ui::AlignMiddle);
    } else {
        canvas.text({ bar.x + 16, bar.y, bar.width - 32, bar.height }, "Recording saved to Videos", t.fontMedium(),
                    t.text, ui::AlignCenter | ui::AlignMiddle);
    }
}

// A press on the bar's Stop (true: the bar took the pointer).
bool capture_bar_pointer(const std::Event& event, std::uint16_t previousButtons) {
    if (event.type != std::EventType::Pointer) return false;
    const Rect bar = capture_recording_bar_rect();
    if (bar.empty() || !gRecordSession) return false;
    const int x = event.pointer.x, y = event.pointer.y;
    const bool hover = bar_stop(bar).contains(x, y);
    if (hover != gBarHover) {
        gBarHover = hover;
        gDirty = gDirty.unite(bar);
    }
    const bool pressed = (event.pointer.buttons & ~previousButtons & 1) != 0;
    if (pressed && hover) {
        for (Session& s : gSessions) {
            if (s.used && s.id == gRecordSession) {
                write_str("[capture] recording: stop (the bar)\n");
                end_session(s, ISC_STATE_STOPPED, "stopped by the user");
                changed();
                break;
            }
        }
        gDirty = gDirty.unite(bar);
        return true;
    }
    return bar.contains(x, y);
}

void capture_after_pass(const CaptureSource& source) {
    static CursorState lastCursor = { -100000, -100000 };
    {
        // The bar's clock, and its "saved" line going.
        const std::uint64_t now = now_ns();
        const std::uint64_t shown = bar_state(now);
        if (shown != gBarShown) {
            const bool appeared = (gBarShown == ~0ull) != (shown == ~0ull);
            gBarShown = shown;
            gDirty = gDirty.unite({ (static_cast<int>(gScreenW) - kBarWidth) / 2, 12, kBarWidth, kBarHeight });
            if (appeared) changed();
        }
        if (gRecordArmUntilNs && now >= gRecordArmUntilNs) {
            gRecordArmUntilNs = 0;
            write_str("[capture] recording: /bin/screenrec never asked\n");
        }
    }
    const bool cursorMoved = source.cursor.x != lastCursor.x || source.cursor.y != lastCursor.y;
    if (gSessionCount == 0) {
        lastCursor = source.cursor;
        return;
    }
    if (cursorMoved) {
        const Rect moved = cursor_rect(lastCursor, source.cursorImage).unite(cursor_rect(source.cursor, source.cursorImage));
        for (Session& s : gSessions) {
            if (s.used && s.window == 0 && s.cursor) s.pending.add(moved);
        }
        lastCursor = source.cursor;
    }
    const std::uint64_t now = now_ns();
    // Programs that went without closing.
    const std::uint64_t nowMs = now / 1000000ull;
    if (nowMs - gLastLivenessMs >= 1000) {
        gLastLivenessMs = nowMs;
        for (Session& s : gSessions) {
            char path[64];
            if (s.used && !process_path(s.pid, path, sizeof(path))) end_session(s, ISC_STATE_GONE, "the program went");
        }
        for (Ask& a : gAsks) {
            char path[64];
            if (a.used && !process_path(a.pid, path, sizeof(path))) {
                a = {};
                changed();
                if (!current_ask()) grab(gPopup);
            }
        }
    }
    std::uint64_t due = 0;
    for (Session& s : gSessions) {
        if (!s.used) continue;
        const std::WindowInfo* window = nullptr;
        if (s.window) {
            window = find_window(source.windows, source.windowCount, s.window);
            if (!window) {
                end_session(s, ISC_STATE_GONE, "the window closed");
                continue;
            }
            if (window->surfaceID != s.surface) {
                s.surface = window->surfaceID;
                s.pending.set({ 0, 0, static_cast<int>(s.width), static_cast<int>(s.height) });
            }
        }
        if (s.pending.empty()) continue;
        if (now < s.dueNs) {
            if (!due || s.dueNs < due) due = s.dueNs;
            continue;
        }
        if (!produce(s, source, window)) {
            // Every other slot is held: try again shortly.
            const std::uint64_t retry = now + 4000000ull;
            if (!due || retry < due) due = retry;
        }
    }
    if (due != gDueNs) {
        gDueNs = due;
        if (due) poke_ticker();
    }
}

bool capture_active() { return gSessionCount > 0; }
std::uint64_t capture_generation() { return gGeneration; }

Rect capture_tray_button(const TaskbarLayout& layout) {
    if (gSessionCount == 0) return { 0, 0, 0, 0 };
    return { layout.network.x - 4 - kTrayButtonSize, layout.network.y, kTrayButtonSize, kTrayButtonSize };
}

void draw_capture_tray(ui::Canvas& canvas, const TaskbarLayout& layout) {
    if (gSessionCount == 0) return;
    load_icons();
    const ui::Theme& t = ui::theme();
    const Rect button = capture_tray_button(layout);
    canvas.fill_rounded(button, t.radius, t.dangerSoft);
    if (gIcon.valid()) {
        canvas.image(gIcon, ui::Point { button.x + (button.width - kTrayIconSize) / 2,
                                        button.y + (button.height - kTrayIconSize) / 2 });
    }
}

// --- the question --------------------------------------------------------

bool capture_prompt_open() { return current_ask() != nullptr; }

Rect capture_prompt_rect(std::uint32_t screenW, std::uint32_t screenH) {
    return { (static_cast<int>(screenW) - kPromptWidth) / 2, (static_cast<int>(screenH) - kPromptHeight) / 2 - 40,
             kPromptWidth, kPromptHeight };
}

void draw_capture_prompt(ui::Canvas& canvas, std::uint32_t screenW, std::uint32_t screenH) {
    const Ask* ask = current_ask();
    if (!ask) return;
    load_icons();
    const ui::Theme& t = ui::theme();
    const Rect card = capture_prompt_rect(screenW, screenH);
    canvas.fill_rounded(card, t.cardRadius, t.window);
    canvas.frame(card, t.border, 1, t.cardRadius);
    const Rect tile = { card.x + 24, card.y + 24, 40, 40 };
    canvas.fill_rounded(tile, 10, t.accentSoft);
    if (gPromptIcon.valid()) canvas.image(gPromptIcon, ui::Point { tile.x + 8, tile.y + 8 });
    char title[96] = "Allow ";
    append(title, sizeof(title), ask->app);
    append(title, sizeof(title), " to see your screen?");
    canvas.text({ card.x + 80, card.y + 24, card.width - 104, 40 }, title, t.fontTitle(), t.text,
                ui::AlignLeft | ui::AlignMiddle);
    char body[192] = {};
    copy_text(body, sizeof(body), ask->app);
    append(body, sizeof(body),
           ask->options.window ? " will see the window it asks for while it shares it."
                               : " will see everything on your screen while it shares it.");
    append(body, sizeof(body), " The taskbar shows when it does; stop it there.");
    draw_wrapped(canvas, { card.x + 80, card.y + 72, card.width - 104, 60 }, body, t.font(), t.textDim, 20, 3);
    draw_button(canvas, prompt_button(card, 0), "Don't allow", false, gPromptHover == 0);
    draw_button(canvas, prompt_button(card, 1), "Allow", true, gPromptHover == 1);
}

bool capture_prompt_key(const std::Event& event, const std::WindowInfo* windows, std::uint64_t count, Rect* dirty,
                        std::uint32_t screenW, std::uint32_t screenH) {
    Ask* ask = current_ask();
    if (!ask || event.type != std::EventType::Key) return false;
    if (event.key.action == std::KeyEventAction::Release) return true;
    const Rect card = capture_prompt_rect(screenW, screenH);
    if (event.key.keycode == std::KeyEnter || event.key.keycode == std::KeypadEnter) {
        answer(*ask, true, true, windows, count);
    } else if (event.key.keycode == std::KeyEscape) {
        answer(*ask, false, true, windows, count);
    } else {
        return true;
    }
    *dirty = dirty->unite(card);
    if (!current_ask()) grab(gPopup);
    return true;
}

bool capture_prompt_pointer(const std::Event& event, std::uint16_t previousButtons, const std::WindowInfo* windows,
                            std::uint64_t count, Rect* dirty, std::uint32_t screenW, std::uint32_t screenH) {
    Ask* ask = current_ask();
    if (!ask || event.type != std::EventType::Pointer) return false;
    const Rect card = capture_prompt_rect(screenW, screenH);
    const int x = event.pointer.x, y = event.pointer.y;
    const int hover = prompt_button(card, 0).contains(x, y) ? 0 : prompt_button(card, 1).contains(x, y) ? 1 : -1;
    if (hover != gPromptHover) {
        gPromptHover = hover;
        changed();
        *dirty = dirty->unite(card);
    }
    const bool pressed = (event.pointer.buttons & ~previousButtons & 1) != 0;
    if (pressed && hover >= 0) {
        answer(*ask, hover == 1, true, windows, count);
        gPromptHover = -1;
        *dirty = dirty->unite(card);
        if (!current_ask()) grab(gPopup);
    }
    return true;   // modal: nothing else gets the pointer meanwhile
}

// --- the popup -------------------------------------------------------------

bool capture_popup_open() { return gPopup && gSessionCount > 0; }

Rect capture_popup_rect(const TaskbarLayout& layout) {
    const Rect button = capture_tray_button(layout);
    const int height = 52 + gSessionCount * kPopupRow + 12;
    int x = button.right() - kPopupWidth;
    if (x < layout.bar.x) x = layout.bar.x;
    return { x, layout.bar.y - 8 - height, kPopupWidth, height };
}

void draw_capture_popup(ui::Canvas& canvas, const TaskbarLayout& layout) {
    if (!capture_popup_open()) return;
    load_icons();
    const ui::Theme& t = ui::theme();
    const Rect card = capture_popup_rect(layout);
    canvas.fill_rounded(card, t.cardRadius, t.window);
    canvas.frame(card, t.border, 1, t.cardRadius);
    canvas.text({ card.x + 16, card.y + 16, card.width - 32, 24 },
                gSessionCount == 1 ? "Sharing your screen" : "Sharing your screen", t.fontTitle(), t.text,
                ui::AlignLeft | ui::AlignMiddle);
    int row = 0;
    for (const Session& s : gSessions) {
        if (!s.used) continue;
        const int y = card.y + 52 + row * kPopupRow;
        canvas.text({ card.x + 16, y + 8, card.width - 16 - 96, 18 }, s.app, t.fontMedium(), t.text,
                    ui::AlignLeft | ui::AlignMiddle);
        canvas.text({ card.x + 16, y + 27, card.width - 16 - 96, 16 }, s.what, t.fontSmall(), t.textDim,
                    ui::AlignLeft | ui::AlignMiddle);
        draw_button(canvas, popup_stop(card, row), "Stop", false, gPopupHover == row);
        ++row;
    }
}

void capture_toggle_popup() {
    gPopup = !gPopup && gSessionCount > 0;
    gPopupHover = -1;
    grab(gPopup || current_ask());
    changed();
    write_str(gPopup ? "[capture] popup opened\n" : "[capture] popup closed\n");
}

bool capture_popup_key(const std::Event& event, Rect* dirty, const TaskbarLayout& layout) {
    if (!capture_popup_open() || event.type != std::EventType::Key) return false;
    if (event.key.action == std::KeyEventAction::Press && event.key.keycode == std::KeyEscape) {
        *dirty = dirty->unite(capture_popup_rect(layout)).unite(layout.bar);
        capture_toggle_popup();
    }
    return true;
}

bool capture_popup_pointer(const std::Event& event, std::uint16_t previousButtons, const TaskbarLayout& layout,
                           Rect* dirty) {
    if (event.type != std::EventType::Pointer) return false;
    const int x = event.pointer.x, y = event.pointer.y;
    const bool pressed = (event.pointer.buttons & ~previousButtons & 1) != 0;
    const Rect button = capture_tray_button(layout);
    if (!capture_popup_open()) {
        if (pressed && !button.empty() && button.contains(x, y)) {
            capture_toggle_popup();
            *dirty = dirty->unite(capture_popup_rect(layout)).unite(layout.bar);
            return true;
        }
        return false;
    }
    const Rect card = capture_popup_rect(layout);
    int hover = -1;
    for (int row = 0; row < gSessionCount; ++row) {
        if (popup_stop(card, row).contains(x, y)) hover = row;
    }
    if (hover != gPopupHover) {
        gPopupHover = hover;
        changed();
        *dirty = dirty->unite(card);
    }
    if (pressed) {
        if (hover >= 0) {
            int row = 0;
            for (Session& s : gSessions) {
                if (!s.used) continue;
                if (row++ == hover) {
                    write_str("[capture] stopped from the taskbar: ");
                    write_str(s.app);
                    write_str("\n");
                    *dirty = dirty->unite(card).unite(layout.bar);
                    end_session(s, ISC_STATE_STOPPED, "stopped from the taskbar");
                    break;
                }
            }
            gPopupHover = -1;
        } else if (!card.contains(x, y)) {
            *dirty = dirty->unite(card).unite(layout.bar);
            capture_toggle_popup();
            return !button.contains(x, y) ? false : true;   // a press elsewhere still acts there
        }
    }
    return card.contains(x, y) || button.contains(x, y);
}
