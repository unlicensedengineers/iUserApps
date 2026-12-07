#include "common.hpp"

#include <ui/app.hpp>
#ifdef INSTANTOS_MLIBC
#include <pthread.h>
#endif

void write_str(const char* s) {
    std::serial_write(s, std::strlen(s));
}

void write_u64(std::uint64_t value) {
    char digits[21] = {};
    int count = 0;
    if (value == 0) {
        std::serial_write("0", 1);
        return;
    }
    while (value > 0 && count < static_cast<int>(sizeof(digits))) {
        digits[count++] = static_cast<char>('0' + (value % 10U));
        value /= 10U;
    }
    while (count > 0) {
        const char ch = digits[--count];
        std::serial_write(&ch, 1);
    }
}

void add_elapsed(std::uint64_t startMs, std::uint64_t* counter) {
    if (!counter) {
        return;
    }
    const std::uint64_t now = std::gettime();
    if (now >= startMs) {
        *counter += now - startMs;
    }
}

void report_timing_if_needed() {
    if (gTiming.frames == 0 || (gTiming.frames % 120ULL) != 0) {
        return;
    }

    write_str("[graphics.compositor] timing frames=");
    write_u64(gTiming.frames);
    write_str(" bg=");
    write_u64(gTiming.backgroundMs);
    write_str("ms frame=");
    write_u64(gTiming.windowFrameMs);
    write_str("ms blit=");
    write_u64(gTiming.surfaceBlitMs);
    write_str("ms redraw=");
    write_u64(gTiming.sceneRedrawMs);
    write_str("ms present=");
    write_u64(gTiming.presentMs);
    if (gTiming.flips != 0) {
        write_str("ms flips=");
        write_u64(gTiming.flips);
        write_str(" flipwait=");
        write_u64(gTiming.flipWaitMs);
    }
    write_str("ms\n");
}

// The pinned apps, in the taskbar's order (Super+T/F/B/C/W): each slot is
// the first of its choices whose bundle is in /Apps or ~/Apps (ui/app.hpp),
// else whose old program is still there (an installed system not updated
// yet has /opt/ladybird). The defaults stand in for what app.json leaves out.
namespace {
struct PinnedChoice {
    const char* bundle;
    const char* legacy;   // the program before bundles ("" none)
    const char* window;   // the title of its windows
    const char* icon;     // a line icon of /System/Assets/icons
};
struct PinnedSlot {
    PinnedChoice choices[3];
    int count;
    int iconIndex;        // in the title-bar set (common.hpp, kTitleIconCount)
};
constexpr PinnedSlot kPinnedSlots[kPinnedCount] = {
    { { { "Files", "/bin/file-browser", "Files", "folder" } }, 1, 1 },
    { { { "Terminal", "/bin/terminal", "Terminal", "terminal" } }, 1, 0 },
    // The browser: Ladybird when it is installed, else Browser (NetSurf,
    // part of the system image).
    { { { "Ladybird", "/opt/ladybird/bin/ladybird", "Ladybird", "globe" },
        { "Browser", "/bin/netsurf", "Browser", "globe" } }, 2, 4 },
    { { { "Store", "", "Store", "package" } }, 1, 9 },
    { { { "Music", "", "Music", "music" } }, 1, 10 },
    { { { "Settings", "", "Settings", "settings" } }, 1, 7 },
};

struct PinnedApp {
    char label[64];
    char launch[256];
    char window[64];
    char icon[256];
    bool present;
};
PinnedApp gPinned[kPinnedCount];
bool gPinnedResolved = false;

void copy_text(char* out, std::size_t capacity, const char* a, const char* b = "", const char* c = "") {
    std::size_t n = 0;
    const char* const parts[3] = { a, b, c };
    for (const char* part : parts) {
        for (std::size_t i = 0; part[i] != '\0' && n + 1 < capacity; ++i) {
            out[n++] = part[i];
        }
    }
    out[n] = '\0';
}

void resolve_slot(int slot) {
    PinnedApp& app = gPinned[slot];
    const PinnedSlot& choices = kPinnedSlots[slot];
    static ui::AppManifest manifest;
    for (int i = 0; i < choices.count; ++i) {
        const PinnedChoice& choice = choices.choices[i];
        if (ui::find_app(choice.bundle, manifest)) {
            copy_text(app.label, sizeof(app.label), manifest.name);
            copy_text(app.launch, sizeof(app.launch), manifest.launch);
            copy_text(app.window, sizeof(app.window), manifest.window);
            // The design's icon for the slot (its app.json may name another).
            copy_text(app.icon, sizeof(app.icon), kIconDirectory, choice.icon, ".svg");
            app.present = true;
            write_str("[graphics.compositor] pinned ");
            write_str(manifest.name);
            write_str(": ");
            write_str(manifest.dir);
            if (manifest.error[0] != '\0') {
                write_str(" (");
                write_str(manifest.error);
                write_str(")");
            }
            write_str("\n");
            return;
        }
        if (manifest.error[0] != '\0' && manifest.name[0] == '\0') {
            write_str("[graphics.compositor] bundle ");
            write_str(choice.bundle);
            write_str(": ");
            write_str(manifest.error);
            write_str("\n");
        }
        std::Stat found = {};
        if (choice.legacy[0] && std::stat(choice.legacy, &found) == 0) {
            copy_text(app.label, sizeof(app.label), choice.bundle);
            copy_text(app.launch, sizeof(app.launch), choice.legacy);
            copy_text(app.window, sizeof(app.window), choice.window);
            copy_text(app.icon, sizeof(app.icon), kIconDirectory, choice.icon, ".svg");
            app.present = true;
            return;
        }
    }
    // Not installed: the slot keeps its first choice's name and icon, and its
    // tile is left out.
    const PinnedChoice& first = choices.choices[0];
    copy_text(app.label, sizeof(app.label), first.bundle);
    copy_text(app.launch, sizeof(app.launch), first.legacy);
    copy_text(app.window, sizeof(app.window), first.window);
    copy_text(app.icon, sizeof(app.icon), kIconDirectory, first.icon, ".svg");
    app.present = false;
}

void resolve_pinned() {
    if (gPinnedResolved) {
        return;
    }
    gPinnedResolved = true;
    for (int slot = 0; slot < kPinnedCount; ++slot) {
        resolve_slot(slot);
    }
}

// `title` is `window`, or ends in " - `window`" ("Page - Ladybird").
bool title_names(const char* title, const char* window) {
    if (window[0] == '\0') {
        return false;
    }
    if (std::strcmp(title, window) == 0) {
        return true;
    }
    const std::size_t length = std::strlen(title);
    const std::size_t windowLength = std::strlen(window);
    return length > windowLength + 3 && std::strcmp(title + length - windowLength, window) == 0 &&
           std::strncmp(title + length - windowLength - 3, " - ", 3) == 0;
}
}  // namespace

bool launch_taskbar_slot(int slot) {
    if (slot < 0 || slot >= kPinnedCount) {
        return false;
    }
    resolve_pinned();
    const char* argv[] = { gPinned[slot].launch, nullptr };
    if (spawn_in_session(gPinned[slot].launch, argv)) {
        return true;
    }
    resolve_slot(slot);   // installed or removed since
    argv[0] = gPinned[slot].launch;
    return spawn_in_session(gPinned[slot].launch, argv);
}

bool launch_terminal() {
    return launch_taskbar_slot(SlotTerminal);
}

bool launch_file_browser() {
    return launch_taskbar_slot(SlotFiles);
}

bool launch_app_bundle(const char* name) {
    return launch_app_bundle_with(name, nullptr, nullptr);
}

bool launch_app_bundle_with(const char* name, const char* first, const char* second) {
    static ui::AppManifest manifest;
    if (!ui::find_app(name, manifest) || manifest.launch[0] == '\0') {
        return false;
    }
    const char* argv[] = { manifest.launch, first, first ? second : nullptr, nullptr };
    return spawn_in_session(manifest.launch, argv);
}

bool launch_background_switcher() {
    static const char* const argv[] = { "/bin/background-switcher", nullptr };
    return launch_app_bundle("Wallpapers") || spawn_in_session(argv[0], argv);
}

bool launch_cube() {
    static const char* const argv[] = { "/bin/cube", nullptr };
    return launch_app_bundle("Cube") || spawn_in_session(argv[0], argv);
}

bool launch_browser() {
    return launch_taskbar_slot(SlotBrowser);
}

int taskbar_slot_icon_index(int slot) {
    return slot >= 0 && slot < kPinnedCount ? kPinnedSlots[slot].iconIndex : kTitleIconCount - 1;
}

bool taskbar_slot_present(int slot) {
    resolve_pinned();
    return slot >= 0 && slot < kPinnedCount && gPinned[slot].present;
}

const char* taskbar_slot_label(int slot) {
    resolve_pinned();
    return slot >= 0 && slot < kPinnedCount ? gPinned[slot].label : "";
}

const char* taskbar_slot_window_title(int slot) {
    resolve_pinned();
    return slot >= 0 && slot < kPinnedCount ? gPinned[slot].window : "";
}

const char* taskbar_slot_icon(int slot) {
    resolve_pinned();
    return slot >= 0 && slot < kPinnedCount ? gPinned[slot].icon : "";
}

// A window belongs to the app its title names: the slot's app, or any of the
// slot's other choices (NetSurf started by hand while Ladybird is pinned).
bool title_is_slot(const char* title, int slot) {
    if (slot < 0 || slot >= kPinnedCount) {
        return false;
    }
    resolve_pinned();
    if (title_names(title, gPinned[slot].window)) {
        return true;
    }
    for (int i = 0; i < kPinnedSlots[slot].count; ++i) {
        if (title_names(title, kPinnedSlots[slot].choices[i].window)) {
            return true;
        }
    }
    return false;
}

volatile bool gNetworkOnline = false;
volatile bool gNetworkPresent = true;
volatile bool gNetworkLinkUp = false;
volatile std::uint32_t gNetworkAddress = 0;

bool launch_task_manager() {
    ui::AppManifest manifest;
    if (!ui::find_app("TaskManager", manifest)) {
        write_str("[graphics.compositor] no Task Manager to open\n");
        return false;
    }
    const char* argv[] = { manifest.launch, nullptr };
    return spawn_in_session(manifest.launch, argv);
}

bool launch_settings(const char* page) {
    ui::AppManifest manifest;
    if (!ui::find_app("Settings", manifest)) {
        write_str("[graphics.compositor] no Settings app to open\n");
        return false;
    }
    // One Settings window (plans/settings-app.md §2.1): when it runs, it is
    // brought forward and reads the page from /tmp/settings.open when it
    // gets the focus.
    std::WindowInfo windows[64];
    const std::uint64_t count = fetch_windows(windows, 64);
    for (std::uint64_t i = 0; i < count; ++i) {
        if ((windows[i].state & std::WindowStateClosed) != 0 || std::strcmp(windows[i].title, manifest.window) != 0 ||
            !session_owns(windows[i])) {
            continue;
        }
        if (page && page[0]) {
            const std::FileHandle file = std::open("/tmp/settings.open", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (file != fail) {
                std::write(file, page, std::strlen(page));
                std::close(file);
            }
        }
        std::compositor_focus_window(windows[i].id);
        write_str("[graphics.compositor] settings: brought forward\n");
        return true;
    }
    const char* argv[] = { manifest.launch, page, nullptr };
    return spawn_in_session(manifest.launch, argv);
}

namespace {
std::Handle gNetworkWakeQueue = fail;

// Blocks in NetGetConfig until the configuration changes; on a change of
// online/offline it pokes the compositor's queue so the taskbar is redrawn.
void watch_network(void*) {
    std::uint64_t generation = 0;
    for (;;) {
        std::NetConfig config = {};
        const std::uint64_t result = _syscall_impl(static_cast<std::uint64_t>(std::Syscall::NetGetConfig),
            reinterpret_cast<std::uint64_t>(&config), generation, static_cast<std::uint64_t>(-1));
        if (result >= static_cast<std::uint64_t>(-4095)) {
            if (result == static_cast<std::uint64_t>(-2)) {
                gNetworkPresent = false;   // no network device
                std::IPCMessage wake = {};
                std::queue_send(gNetworkWakeQueue, &wake, false);
                return;
            }
            std::sleep(1000);
            continue;
        }
        generation = config.generation;
        const bool online = (config.flags & std::NetConfigUp) != 0;
        const bool link = config.linkUp != 0;
        const std::uint32_t address = online ? config.address : 0;
        if (online != gNetworkOnline || link != gNetworkLinkUp || address != gNetworkAddress) {
            gNetworkOnline = online;
            gNetworkLinkUp = link;
            gNetworkAddress = address;
            std::IPCMessage wake = {};   // neither event nor request: just wakes the loop
            std::queue_send(gNetworkWakeQueue, &wake, false);
        }
    }
}
}

void start_network_watch(std::Handle wakeQueue) {
    gNetworkWakeQueue = wakeQueue;
#ifdef INSTANTOS_MLIBC
    // On mlibc a thread must be mlibc's (its TLS and errno): a raw kernel
    // thread would fault in the first libc call it makes.
    pthread_t thread;
    if (pthread_create(&thread, nullptr, [](void*) -> void* { watch_network(nullptr); return nullptr; }, nullptr) != 0) {
        write_str("[graphics.compositor] network watch thread failed\n");
    }
#else
    if (std::thread_create(watch_network) == fail) {
        write_str("[graphics.compositor] network watch thread failed\n");
    }
#endif
}

bool decode_event_message(const std::IPCMessage& message, std::Event* event) {
    return std::event_from_message(message, event);
}
