#include "common.hpp"

#ifdef INSTANTOS_MLIBC
#include <pthread.h>
#endif

// How things move (Settings › Accessibility › Visual effects turns it off):
// a window fades in and rises when it first shows its contents, fades out
// and sinks when it closes (from a picture of its last frame, or the GL
// backend's textures), slides toward the taskbar when minimized and back
// when restored; the start menu, the clipboard history and the sound popup
// fade and slide in and out. Every animation is an opacity, an offset and a
// scale (the software backends leave the scale out) eased out over a fixed
// time; the drawing code asks for a thing's motion each frame. While
// anything moves, a thread wakes the event loop about every 15 ms.

namespace {

constexpr int kMaxTracks = 64;
constexpr int kMaxAnims = 24;

// The times, in ms (times the store's motion.slowdown, a testing aid).
constexpr std::uint32_t kOpenMs = 180;
constexpr std::uint32_t kCloseMs = 140;
constexpr std::uint32_t kMinimizeMs = 200;
constexpr std::uint32_t kPopupOpenMs = 170;
constexpr std::uint32_t kPopupCloseMs = 120;
constexpr std::uint32_t kBootFadeMs = 400;
// A new window without contents is kept off screen this long at most (it
// fades in once its first frame is there).
constexpr std::uint64_t kWaitForContentMs = 600;

enum class Target : std::uint8_t { Window, WindowGhost, Popup, PopupGhost };

struct Track {
    std::uint64_t id;
    std::uint64_t born;        // when first listed (0: there at start)
    bool used;
    bool seen;                 // listed this pass
    bool shown;                // drawn with contents once
    bool visible;              // is_window_visible last pass
    std::WindowInfo last;
};

struct Anim {
    bool used;
    Target target;
    std::uint64_t id;          // the window's id, or the popup
    const char* what;          // for the log: "opened", "closed", ...
    std::uint64_t start;
    std::uint32_t duration;
    float o0, o1, dy0, dy1, s0, s1;
    std::WindowInfo info;      // a window's (the ghost's last)
    Rect rect;                 // a ghost's or popup's rectangle
    int radius;
    std::uint32_t* pixels;     // a ghost's picture (software backends)
    std::uint32_t frames;
    bool done;                 // reached its end this pass
};

struct Popup {
    bool open;
    Rect card;
    int radius;
};

Track gTracks[kMaxTracks];
Anim gAnims[kMaxAnims];
Popup gPopups[4];
bool gFirstPass = true;
std::uint64_t gNow = 0;
MotionCapture gCapture = nullptr;
void* gCaptureContext = nullptr;
std::int32_t gSettingsSeen = -1;
bool gEnabled = true;
std::uint32_t gSlowdown = 1;

volatile int gTickWord = 0;
volatile bool gTicking = false;
std::Handle gWakeQueue = fail;

const char* const kPopupNames[4] = { "start menu", "clipboard history", "sound popup", "boot screen" };

void read_settings() {
    if (is_sequence() == gSettingsSeen) return;
    gSettingsSeen = is_sequence();
    char key[96];
    user_key(key, sizeof(key), "desktop.animations");
    gEnabled = is_get_int(key, 1) != 0;
    const std::int64_t slow = is_get_int("motion.slowdown", 1);
    gSlowdown = slow < 1 ? 1 : slow > 50 ? 50 : static_cast<std::uint32_t>(slow);
}

bool enabled() {
    read_settings();
    return gEnabled && !greeter_active();
}

float ease_out(float t) {
    const float u = 1.0f - t;
    return 1.0f - u * u * u;
}

float progress(const Anim& a) {
    if (a.duration == 0 || gNow >= a.start + a.duration) return 1.0f;
    return static_cast<float>(gNow - a.start) / static_cast<float>(a.duration);
}

Motion motion_of(const Anim& a) {
    const float e = ease_out(progress(a));
    Motion m;
    m.opacity = a.o0 + (a.o1 - a.o0) * e;
    m.dx = 0.0f;
    m.dy = a.dy0 + (a.dy1 - a.dy0) * e;
    m.scale = a.s0 + (a.s1 - a.s0) * e;
    return m;
}

Anim* find_anim(Target target, std::uint64_t id) {
    for (Anim& a : gAnims) {
        if (a.used && a.target == target && a.id == id) return &a;
    }
    return nullptr;
}

// A log line, written in one piece (other programs' lines would split it).
struct Line {
    char text[160] = {};
    std::size_t n = 0;
    Line& add(const char* s) {
        while (s && *s && n + 1 < sizeof(text)) text[n++] = *s++;
        return *this;
    }
    Line& add(std::uint64_t v) {
        char digits[24];
        int k = 0;
        do {
            digits[k++] = static_cast<char>('0' + v % 10);
            v /= 10;
        } while (v && k < 24);
        while (k > 0 && n + 1 < sizeof(text)) text[n++] = digits[--k];
        return *this;
    }
    // "window id=N" or "start menu".
    Line& thing(const Anim& a) {
        if (a.target == Target::Window || a.target == Target::WindowGhost) return add("window id=").add(a.id);
        return add(kPopupNames[a.id < 4 ? a.id : 0]);
    }
    void write() {
        text[n] = '\0';
        write_str(text);
    }
};

void drop(Anim& a) {
    delete[] a.pixels;
    a = {};
}

// A new animation (replacing one of the same thing).
Anim* begin(Target target, std::uint64_t id, const char* what, std::uint32_t duration) {
    Anim* a = find_anim(target, id);
    if (a) {
        drop(*a);
    } else {
        for (Anim& slot : gAnims) {
            if (!slot.used) {
                a = &slot;
                break;
            }
        }
    }
    if (!a) return nullptr;
    *a = {};
    a->used = true;
    a->target = target;
    a->id = id;
    a->what = what;
    a->start = gNow;
    a->duration = duration * gSlowdown;
    a->o0 = a->o1 = 1.0f;
    a->s0 = a->s1 = 1.0f;
    Line().add("[motion] ").thing(*a).add(" ").add(what).add(": starts\n").write();
    if (!gTicking) {
        gTicking = true;
        gTickWord = gTickWord + 1;
        std::futex_wake(&gTickWord, 1);
    }
    return a;
}

// A picture of `rect` from the last frame (software backends), or null.
std::uint32_t* capture(const Rect& rect) {
    if (!gCapture || rect.empty()) return nullptr;
    auto* pixels = new (std::nothrow) std::uint32_t[static_cast<std::size_t>(rect.width) * rect.height];
    if (pixels && !gCapture(rect, pixels, gCaptureContext)) {
        delete[] pixels;
        pixels = nullptr;
    }
    return pixels;
}

Track* find_track(std::uint64_t id) {
    for (Track& t : gTracks) {
        if (t.used && t.id == id) return &t;
    }
    return nullptr;
}

bool has_contents(const std::WindowInfo& window, SurfaceCacheEntry* cache) {
    if (window.surfaceID == 0) return false;
    const SurfaceCacheEntry* entry = find_surface_cache(cache, window.surfaceID);
    return entry && entry->valid && entry->info.width != 0;
}

// How far a minimized window sinks toward the taskbar: a third of the way
// from its middle to the bottom of the screen, 40 to 160 px.
float sink_of(const std::WindowInfo& window) {
    std::FBInfo screen = {};
    std::fb_info(&screen);
    const int middle = window.y + frame_height(window) / 2;
    int sink = (static_cast<int>(screen.height) - middle) / 3;
    sink = sink < 40 ? 40 : sink > 160 ? 160 : sink;
    return static_cast<float>(sink);
}

void tick_loop(void*) {
    for (;;) {
        const int seen = gTickWord;
        if (!gTicking) {
            std::futex_wait(&gTickWord, seen);
            continue;
        }
        std::sleep(15);
        if (gWakeQueue != fail) {
            std::IPCMessage wake = {};
            std::queue_send(gWakeQueue, &wake, false);
        }
    }
}

}  // namespace

void motion_set_capture(MotionCapture capture, void* context) {
    gCapture = capture;
    gCaptureContext = context;
}

void motion_start_ticker(std::Handle wakeQueue) {
    gWakeQueue = wakeQueue;
#ifdef INSTANTOS_MLIBC
    pthread_t thread;
    if (pthread_create(&thread, nullptr, [](void*) -> void* { tick_loop(nullptr); return nullptr; }, nullptr) != 0) {
        write_str("[motion] ticker thread failed\n");
    }
#else
    if (std::thread_create(tick_loop) == fail) {
        write_str("[motion] ticker thread failed\n");
    }
#endif
}

void motion_track_windows(const std::WindowInfo* windows, std::uint64_t count, SurfaceCacheEntry* cache) {
    gNow = std::gettime();
    const bool on = enabled();
    for (Track& t : gTracks) t.seen = false;

    for (std::uint64_t i = 0; i < count; ++i) {
        const std::WindowInfo& w = windows[i];
        if (is_popup(w)) continue;   // menus and tooltips come and go at once
        const bool visible = is_window_visible(w);
        const bool contents = has_contents(w, cache);
        Track* t = find_track(w.id);
        if (!t) {
            for (Track& slot : gTracks) {
                if (!slot.used) {
                    t = &slot;
                    break;
                }
            }
            if (!t) continue;
            *t = {};
            t->used = true;
            t->id = w.id;
            t->born = gFirstPass ? 0 : gNow;
            t->shown = gFirstPass || (visible && contents);
            t->visible = visible;
            // Listed with its contents at once: it fades in from now.
            if (!gFirstPass && t->shown && on && visible) {
                if (Anim* a = begin(Target::Window, w.id, "opened", kOpenMs)) {
                    a->o0 = 0.0f;
                    a->dy0 = 16.0f;
                    a->s0 = 0.94f;
                }
            }
        } else if (!t->shown) {
            if (visible && contents) {
                t->shown = true;
                if (on) {
                    if (Anim* a = begin(Target::Window, w.id, "opened", kOpenMs)) {
                        a->o0 = 0.0f;
                        a->dy0 = 16.0f;
                        a->s0 = 0.94f;
                    }
                }
            } else if (gNow - t->born > kWaitForContentMs) {
                t->shown = true;   // it never drew: shown as it is
            }
        } else if (on) {
            const bool minimized = (w.state & std::WindowStateMinimized) != 0;
            if (t->visible && !visible && minimized) {
                if (Anim* a = begin(Target::Window, w.id, "minimized", kMinimizeMs)) {
                    a->o1 = 0.0f;
                    a->dy1 = sink_of(w);
                    a->s1 = 0.7f;
                }
            } else if (!t->visible && visible && (t->last.state & std::WindowStateMinimized) != 0) {
                if (Anim* a = begin(Target::Window, w.id, "restored", kMinimizeMs)) {
                    a->o0 = 0.0f;
                    a->dy0 = sink_of(w);
                    a->s0 = 0.7f;
                }
            }
        }
        t->seen = true;
        t->visible = visible;
        t->last = w;
        if (Anim* a = find_anim(Target::Window, w.id)) a->info = w;
    }

    // Gone: a picture of its last frame fades out.
    for (Track& t : gTracks) {
        if (!t.used || t.seen) continue;
        if (Anim* live = find_anim(Target::Window, t.id)) drop(*live);
        if (on && t.shown && t.visible) {
            const Rect rect = window_frame_rect(t.last);
            std::uint32_t* pixels = capture(rect);
            if (gCapture && !pixels) {
                t = {};
                continue;   // no picture: it just goes
            }
            if (Anim* a = begin(Target::WindowGhost, t.id, "closed", kCloseMs)) {
                a->info = t.last;
                a->rect = rect;
                a->radius = is_fullscreen(t.last) ? 0 : kWindowCornerRadius;
                a->pixels = pixels;
                a->o1 = 0.0f;
                a->dy1 = 10.0f;
                a->s1 = 0.96f;
            } else {
                delete[] pixels;
            }
        }
        t = {};
    }
    gFirstPass = false;
}

void motion_track_popup(MotionPopup popup, bool open, const Rect& card, int radius) {
    Popup& p = gPopups[static_cast<int>(popup)];
    const std::uint64_t id = static_cast<std::uint64_t>(popup);
    const bool on = enabled();
    if (open && !p.open) {
        if (Anim* ghost = find_anim(Target::PopupGhost, id)) drop(*ghost);
        if (on) {
            if (Anim* a = begin(Target::Popup, id, "opened", kPopupOpenMs)) {
                a->rect = card;
                a->radius = radius;
                a->o0 = 0.0f;
                a->dy0 = 24.0f;
            }
        }
    } else if (!open && p.open) {
        if (Anim* live = find_anim(Target::Popup, id)) drop(*live);
        std::uint32_t* pixels = on ? capture(p.card) : nullptr;
        if (on && (!gCapture || pixels)) {
            if (Anim* a = begin(Target::PopupGhost, id, "closed", kPopupCloseMs)) {
                a->rect = p.card;
                a->radius = p.radius;
                a->pixels = pixels;
                a->o1 = 0.0f;
                a->dy1 = 16.0f;
                pixels = nullptr;
            }
        }
        delete[] pixels;
    }
    p.open = open;
    if (open) {
        p.card = card;
        p.radius = radius;
        if (Anim* a = find_anim(Target::Popup, id)) a->rect = card;
    }
}

void motion_boot_fade(std::uint32_t* pixels, int width, int height) {
    gNow = std::gettime();
    read_settings();
    if (!gEnabled || !pixels) {
        delete[] pixels;
        return;
    }
    if (Anim* a = begin(Target::PopupGhost, static_cast<std::uint64_t>(MotionPopup::Boot), "faded", kBootFadeMs)) {
        a->rect = { 0, 0, width, height };
        a->radius = 0;
        a->pixels = pixels;
        a->o1 = 0.0f;
        a->duration = kBootFadeMs;   // (not slowed: it is not a thing to watch)
    } else {
        delete[] pixels;
    }
}

bool motion_active() {
    for (const Anim& a : gAnims) {
        if (a.used) return true;
    }
    return false;
}

Rect motion_dirty() {
    Rect dirty = {};
    for (const Anim& a : gAnims) {
        if (!a.used) continue;
        Rect r = {};
        if (a.target == Target::Window || a.target == Target::WindowGhost) {
            r = window_damage_rect(a.info);
        } else {
            r = { a.rect.x - 40, a.rect.y - 40, a.rect.width + 80, a.rect.height + 80 };
        }
        const int far = static_cast<int>(a.dy0 > a.dy1 ? a.dy0 : a.dy1) + 1;
        dirty = dirty.unite(r).unite(r.offset(0, far));
    }
    return dirty;
}

bool motion_window(const std::WindowInfo& window, Motion* out) {
    const Anim* a = find_anim(Target::Window, window.id);
    if (!a) return false;
    *out = motion_of(*a);
    return true;
}

bool motion_draws_hidden(const std::WindowInfo& window) {
    const Anim* a = find_anim(Target::Window, window.id);
    return a && a->what && a->what[0] == 'm' && (window.state & std::WindowStateClosed) == 0;
}

bool motion_hides(const std::WindowInfo& window) {
    const Track* t = find_track(window.id);
    return t && !t->shown;
}

bool motion_popup(MotionPopup popup, Motion* out) {
    const Anim* a = find_anim(Target::Popup, static_cast<std::uint64_t>(popup));
    if (!a) return false;
    *out = motion_of(*a);
    return true;
}

int motion_ghost_count() {
    return kMaxAnims;
}

bool motion_ghost(int index, MotionGhost* out) {
    if (index < 0 || index >= kMaxAnims) return false;
    const Anim& a = gAnims[index];
    if (!a.used || (a.target != Target::WindowGhost && a.target != Target::PopupGhost)) return false;
    out->window = a.target == Target::WindowGhost;
    out->info = a.info;
    out->popup = static_cast<MotionPopup>(a.target == Target::PopupGhost ? a.id : 0);
    out->rect = a.rect;
    out->radius = a.radius;
    out->pixels = a.pixels;
    out->motion = motion_of(a);
    return true;
}

void motion_end_pass() {
    bool any = false;
    for (Anim& a : gAnims) {
        if (!a.used) continue;
        ++a.frames;
        if (progress(a) >= 1.0f) {
            Line().add("[motion] ").thing(a).add(" ").add(a.what).add(" in ").add(gNow - a.start).add(" ms, ")
                .add(static_cast<std::uint64_t>(a.frames)).add(" frames\n").write();
            drop(a);
            continue;
        }
        any = true;
    }
    if (!any) gTicking = false;
}
