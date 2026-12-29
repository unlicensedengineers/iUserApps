#include "common.hpp"
#include "backend.hpp"
#include "capture.hpp"
#include "hosted.hpp"
#include <ui/notify.hpp>

class GraphicsCompositor {
public:
    GraphicsCompositor() = default;
    GraphicsCompositor(const GraphicsCompositor&) = delete;
    GraphicsCompositor& operator=(const GraphicsCompositor&) = delete;

    ~GraphicsCompositor() {
        delete[] background.pixels;
        if (queue != fail) {
            std::close(queue);
        }
    }

    int run(int argc, char** argv) {
        if (!initializeService() ||
            !applyResolution() ||
            !initializeFramebuffer() ||
            !initializeBackend(argc, argv) ||
            !initializeFonts() ||
            !initializeBuffers()) {
            return 1;
        }

        initializePointerState();
        initializeAssets();
        // The boot screen the kernel left on the framebuffer: the first
        // frames fade from it.
        {
            const int w = static_cast<int>(fbInfo.width), h = static_cast<int>(fbInfo.height);
            auto* picture = new (std::nothrow) std::uint32_t[static_cast<std::size_t>(w) * h];
            if (picture) {
                for (int y = 0; y < h; ++y) {
                    std::memcpy(picture + static_cast<std::size_t>(y) * w,
                                framebuffer.pixels + static_cast<std::size_t>(y) * framebuffer.pitch,
                                static_cast<std::size_t>(w) * 4);
                }
            }
#ifdef ZANDEX_HOSTED
            delete[] picture;   // no boot screen to fade from
#else
            motion_boot_fade(picture, w, h);
#endif
        }
        // login starts us with --greeter: the sign-in and lock screens.
        // --recovered: again, after the last compositor crashed.
        bool greeter = false;
        // --resized (with it): it ended by itself, for another resolution.
        bool recovered = false;
        bool resized = false;
        for (int i = 1; i < argc; ++i) {
            if (argv[i] && std::strcmp(argv[i], "--greeter") == 0) greeter = true;
            if (argv[i] && std::strcmp(argv[i], "--recovered") == 0) recovered = true;
            if (argv[i] && std::strcmp(argv[i], "--resized") == 0) resized = true;
        }
        greeter_start(greeter, recovered, fbInfo.width, fbInfo.height);
        if (greeter_take_wallpaper()) {
            followSessionTheme();
            load_session_background(&background, fbInfo.width, fbInfo.height);
        }
        readThemeKey(shownThemeKey, sizeof(shownThemeKey));
        start_greeter_ticker(queue);
        start_settings_watch(queue);
        // A closing window's or popup's picture: the last frame (the GL
        // backend draws them from its textures instead).
        if (!backend->drawsScene()) {
            motion_set_capture(
                [](const Rect& rect, std::uint32_t* out, void* context) {
                    const ui::Canvas* scene = static_cast<GraphicsCompositor*>(context)->sceneBuffer;
                    if (!scene) return false;
                    const Rect area = rect.intersect({ 0, 0, scene->width(), scene->height() });
                    for (int y = 0; y < rect.height; ++y) {
                        for (int x = 0; x < rect.width; ++x) {
                            const int sx = rect.x + x, sy = rect.y + y;
                            out[static_cast<std::size_t>(y) * rect.width + x] =
                                area.contains(sx, sy) ? scene->pixels()[static_cast<std::size_t>(sy) * scene->pitch() + sx]
                                                      : 0xff000000u;
                        }
                    }
                    return true;
                },
                this);
        }
        motion_start_ticker(queue);
        capture_start(queue, fbInfo.width, fbInfo.height);
        screenshot_init(fbInfo.width, fbInfo.height);
        if (resized) fitWindowsToScreen();
        renderInitialScene();
        start_network_watch(queue);
        start_sound_watch(queue);
        write_str(resized ? "[graphics.compositor] ready at the new resolution\n"
                  : recovered ? "[graphics.compositor] ready again after a crash\n" : "[graphics.compositor] ready\n");
        if (recovered && !resized && session_user()[0]) {
            ui::Notification note;
            note.app = "Desktop";
            note.icon = "alert";
            note.title = "The desktop restarted";
            note.body = "It stopped working. Your apps were kept open.";
            ui::notify(note, session_user());
        }
        eventLoop();
        return 1;
    }

private:
    std::Handle queue = fail;
    std::FBInfo fbInfo = {};
    FramebufferView framebuffer = {};
    CompositorBackend* backend = nullptr;
    TripleBufferState buffers = {};
    ui::Canvas* sceneBuffer = nullptr;
    CursorState cursor = {};
    DragState drag = {};
    std::uint16_t pointerButtons = 0;
    // Pointer lock (games): the focused window that asked for it gets every
    // pointer event, the motion in deltaX/deltaY, and the pointer is hidden
    // (parked off the screen) until it lets go, loses the focus or something
    // of ours opens; then the pointer comes back where it was.
    std::uint64_t lockedWindow = 0;
    CursorState lockedCursorHome = {};
    DesktopBackground background = {};
    CursorImage cursorImage = {};
    int loadedPointerPixels_ = kMaxCursorSize;
    TaskbarAssets taskbar = {};
    WindowControlAssets windowControls = {};
    std::WindowInfo windowSnapshot[kMaxWindows] = {};
    std::uint64_t windowSnapshotCount = 0;
    bool windowSnapshotReady = false;
    std::uint64_t shownNetworkKey = 0;
    std::uint32_t shownSoundGeneration = 0;
    std::uint64_t shownStartGeneration = 0;
    std::uint64_t shownGreeterGeneration = 0;
    std::uint64_t shownCaptureGeneration = 0;
    std::int32_t shownSettingsSequence = -1;
    char shownThemeKey[48] = {};   // the account's theme.mode/theme.accent as last seen
    PointerRoute pointerRoute = {};

    bool initializeService() {
        queue = std::queue_create();
        if (queue == fail) {
            write_str("[graphics.compositor] queue_create failed\n");
            return false;
        }

        if (std::service_register(std::services::graphics_compositor::NAME, queue) == fail) {
            write_str("[graphics.compositor] service_register failed\n");
            return false;
        }
        return true;
    }

    // ---- the resolution ----
    // display.resolution ("1600x900"; Settings > Display) is applied before
    // anything is made at the screen's size, so changing it means starting
    // again: this process ends with kRestartStatus, login starts the next
    // one at once, and windows and session go on as after a crash.
    static constexpr std::uint64_t kRestartStatus = 75;
    char startResolution_[24] = {};

    static void readResolution(char* out, std::size_t size) {
        out[0] = '\0';
        if (is_get("display.resolution", out, size) < 0) out[0] = '\0';
        out[size - 1] = '\0';
    }

    // What the setting asks for on this display: the largest mode when it is
    // empty or does not fit. False where the size cannot change.
    static bool wantedMode(const char* text, std::DisplayModesInfo* modes, std::uint32_t* width, std::uint32_t* height) {
        *modes = {};
        if (std::syscall_failed(std::display(std::DisplayCommand::Modes, reinterpret_cast<std::uint64_t>(modes))) ||
            modes->maxWidth == 0) {
            return false;
        }
        std::uint32_t part[2] = {};
        int at = 0;
        for (const char* c = text; *c; ++c) {
            if (*c >= '0' && *c <= '9' && part[at] < 100000) part[at] = part[at] * 10 + static_cast<std::uint32_t>(*c - '0');
            else if (*c == 'x' && at == 0) at = 1;
            else return false;
        }
        if (part[0] < std::kDisplayMinWidth || part[1] < std::kDisplayMinHeight || part[0] > modes->maxWidth ||
            part[1] > modes->maxHeight || (part[0] & 1) || (part[1] & 1)) {
            part[0] = modes->maxWidth;
            part[1] = modes->maxHeight;
        }
        *width = part[0];
        *height = part[1];
        return true;
    }

    bool applyResolution() {
        readResolution(startResolution_, sizeof(startResolution_));
        // Troubleshoot's safe settings leave the screen as it started.
        const std::FileHandle safe = std::open("/etc/zandex-safe", O_RDONLY);
        if (safe != fail) {
            std::close(safe);
            return true;
        }
        std::DisplayModesInfo modes = {};
        std::uint32_t width = 0, height = 0;
        if (wantedMode(startResolution_, &modes, &width, &height) && (width != modes.width || height != modes.height)) {
            const bool ok = !std::syscall_failed(std::display(
                std::DisplayCommand::SetMode, width | static_cast<std::uint64_t>(height) << 32));
            char line[96];   // (written whole: services start beside us and log too)
            withSize(line, sizeof(line), "[graphics.compositor] resolution ", width, height,
                     ok ? "\n" : ": the display did not take it\n");
            write_str(line);
        }
        return true;   // (at whatever size there is)
    }

    // Settings chose another resolution: start again at it. Compared with the
    // setting this process started with, so a refused one cannot go round.
    void followResolution() {
        char now[sizeof(startResolution_)];
        readResolution(now, sizeof(now));
        if (std::strcmp(now, startResolution_) == 0) return;
        std::memcpy(startResolution_, now, sizeof(now));
        std::DisplayModesInfo modes = {};
        std::uint32_t width = 0, height = 0;
        if (!wantedMode(now, &modes, &width, &height) || (width == modes.width && height == modes.height)) return;
        savePlaces();
        write_str("[graphics.compositor] starting again for another resolution\n");
        std::exit(kRestartStatus);
    }

    // Where the windows are at this resolution, for when it comes back (a
    // size tried and not kept must not leave them shrunk). /etc is in memory
    // and root's; window ids are good for as long.
    struct Place {
        std::uint64_t id;
        std::int32_t x, y, width, height;
    };

    void placesPath(char* out, std::size_t size) const {
        withSize(out, size, "/etc/desktop-windows-", fbInfo.width, fbInfo.height, "");
    }

    // BEFORE, "WxH", AFTER.
    static void withSize(char* out, std::size_t size, const char* before, std::uint64_t w, std::uint64_t h,
                         const char* after) {
        std::size_t n = 0;
        const auto add = [&](const char* s) { while (*s && n + 1 < size) out[n++] = *s++; };
        const auto number = [&](std::uint64_t v) {
            char digits[20];
            int d = 0;
            do { digits[d++] = static_cast<char>('0' + v % 10); v /= 10; } while (v);
            while (d && n + 1 < size) out[n++] = digits[--d];
        };
        add(before);
        number(w);
        add("x");
        number(h);
        add(after);
        out[n] = '\0';
    }

    void savePlaces() const {
        std::WindowInfo windows[kMaxWindows] = {};
        const std::uint64_t count = fetch_windows(windows, kMaxWindows);
        Place places[kMaxWindows] = {};
        std::uint64_t n = 0;
        for (std::uint64_t i = 0; i < count && i < kMaxWindows; ++i) {
            const std::WindowInfo& w = windows[i];
            if (is_popup(w) || is_fullscreen(w) || (w.state & (std::WindowStateClosed | std::WindowStateMaximized)) != 0) continue;
            places[n++] = { w.id, w.x, w.y, w.width, w.height };
        }
        char path[48];
        placesPath(path, sizeof(path));
        const std::FileHandle file = std::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (file == fail) return;
        std::write(file, places, n * sizeof(Place));
        std::close(file);
    }

    // After a change of resolution: maximized and fullscreen windows take the
    // new size, the others go where they were at it, or move (and shrink)
    // into the screen.
    void fitWindowsToScreen() {
        Place places[kMaxWindows] = {};
        std::uint64_t known = 0;
        {
            char path[48];
            placesPath(path, sizeof(path));
            const std::FileHandle file = std::open(path, O_RDONLY);
            if (file != fail) {
                const std::uint64_t got = std::read(file, places, sizeof(places));
                std::close(file);
                if (!std::syscall_failed(got)) known = got / sizeof(Place);
            }
        }
        bool raised = false;
        const int width = static_cast<int>(fbInfo.width), height = static_cast<int>(fbInfo.height);
        std::WindowInfo windows[kMaxWindows] = {};
        const std::uint64_t count = fetch_windows(windows, kMaxWindows);
        for (std::uint64_t i = 0; i < count && i < kMaxWindows; ++i) {
            const std::WindowInfo& w = windows[i];
            if (is_popup(w) || (w.state & std::WindowStateClosed) != 0) continue;
            const bool minimized = (w.state & std::WindowStateMinimized) != 0;
            if (is_fullscreen(w)) {
                raised = true;   // (Fullscreen also brings it to the front)
                std::compositor_control_window(w.id, std::WindowControlAction::Fullscreen, -kBorder, -kTitleBarHeight,
                                               width, height);
            } else if ((w.state & std::WindowStateMaximized) != 0) {
                maximize_window(w.id, fbInfo.width, fbInfo.height);
            } else {
                const Place* before = nullptr;
                for (std::uint64_t p = 0; p < known && !before; ++p) {
                    if (places[p].id == w.id) before = &places[p];
                }
                if (before) {
                    std::compositor_resize_window(w.id, before->width, before->height);
                    std::compositor_move_window(w.id, before->x, before->y);
                    continue;
                }
                const int roomX = width - 16;
                const int roomY = work_area_bottom(fbInfo.height) - 8;
                const int wide = frame_width(w) > roomX ? w.width - (frame_width(w) - roomX) : w.width;
                const int tall = frame_height(w) > roomY ? w.height - (frame_height(w) - roomY) : w.height;
                if (wide != w.width || tall != w.height) std::compositor_resize_window(w.id, wide, tall);
                const int right = width - 8 - (frame_width(w) - w.width + wide);
                const int bottom = work_area_bottom(fbInfo.height) - (frame_height(w) - w.height + tall);
                int x = w.x > right ? right : w.x;
                int y = w.y > bottom ? bottom : w.y;
                if (x != w.x || y != w.y) std::compositor_move_window(w.id, x, y);
                continue;
            }
            if (minimized) std::compositor_control_window(w.id, std::WindowControlAction::Minimize);
        }
        // Back in the order they were, the front one last.
        std::uint32_t done = 0;
        for (bool more = raised; more;) {
            const std::WindowInfo* next = nullptr;
            for (std::uint64_t i = 0; i < count && i < kMaxWindows; ++i) {
                const std::WindowInfo& w = windows[i];
                if (is_popup(w) || !is_window_visible(w) || w.zOrder <= done) continue;
                if (!next || w.zOrder < next->zOrder) next = &w;
            }
            more = next != nullptr;
            if (next) {
                done = next->zOrder;
                std::compositor_focus_window(next->id);
            }
        }
    }

    // A window put back where it was on a larger screen (restored after a
    // change of resolution) comes into reach again.
    bool rescueWindows(const std::WindowInfo* windows, std::uint64_t count) {
        if (drag.moving || drag.resizing) return false;
        const int right = static_cast<int>(fbInfo.width) - 16, bottom = work_area_bottom(fbInfo.height);
        bool moved = false;
        for (std::uint64_t i = 0; i < count && i < kMaxWindows; ++i) {
            const std::WindowInfo& w = windows[i];
            if (is_popup(w) || is_fullscreen(w) || !is_window_visible(w) || (w.x < right && w.y < bottom)) continue;
            const int x = w.x >= right ? static_cast<int>(fbInfo.width) - 8 - frame_width(w) : w.x;
            const int y = w.y >= bottom ? bottom - frame_height(w) : w.y;
            if (std::compositor_move_window(w.id, x < 8 && w.x >= right ? 8 : x, y < 8 && w.y >= bottom ? 8 : y) != fail) {
                moved = true;
            }
        }
        return moved;
    }

    bool initializeFramebuffer() {
        if (std::fb_info(&fbInfo) == fail) {
            write_str("[graphics.compositor] fb_info failed\n");
            return false;
        }

        auto* pixels = static_cast<std::uint32_t*>(std::fb_map());
        if (pixels == reinterpret_cast<std::uint32_t*>(fail)) {
            pixels = reinterpret_cast<std::uint32_t*>(fbInfo.addr);
        }
        if (pixels == nullptr || pixels == reinterpret_cast<std::uint32_t*>(fail)) {
            write_str("[graphics.compositor] fb_map failed\n");
            return false;
        }

        framebuffer = {
            pixels,
            fbInfo.width,
            fbInfo.height,
            fbInfo.pitch
        };
        return true;
    }

    bool initializeBackend(int argc, char** argv) {
        backend = compositor_backend_select(framebuffer, argc, argv);
#ifdef INSTANTOS_COMPOSITOR_GL
        if (backend && backend->kind() == CompositorBackendKind::Gl) {
            gl_backend_set_scene(windowSnapshot, &windowSnapshotCount, gSurfaceCache, &background, &taskbar,
                                 &windowControls);
        }
#endif
#ifdef ZANDEX_HOSTED
        if (backend) {
            hosted_backend_set_scene(windowSnapshot, &windowSnapshotCount, gSurfaceCache, &background, &taskbar,
                                     &windowControls);
        }
#endif
        return backend != nullptr;
    }

    bool initializeFonts() {
        if (!ui::Font::ui().valid()) {
            write_str("[graphics.compositor] ui font load failed, continuing without text\n");
        }
        return true;
    }

    bool initializeBuffers() {
        if (!buffers.initialize(fbInfo.width, fbInfo.height)) {
            write_str("[graphics.compositor] triple buffer allocation failed\n");
            return false;
        }
        return true;
    }

    void initializePointerState() {
        cursor.x = static_cast<int>(fbInfo.width / 2);
        cursor.y = static_cast<int>(fbInfo.height / 2);
        std::memset(gSurfaceCache, 0, sizeof(gSurfaceCache));
    }

    void initializeAssets() {
        load_first_available_background(&background, fbInfo.width, fbInfo.height);
        if (!cursorImage.loadFromFile(kDefaultCursorPath)) {
            write_str("[graphics.compositor] cursor load failed\n");
        }
        taskbar.load();
        windowControls.load();
    }

    void renderInitialScene() {
        sceneBuffer = &buffers.acquire();
        updateWindowSnapshot();
        if (!backend->drawsScene()) {
            redraw_scene(*sceneBuffer, windowSnapshot, windowSnapshotCount, gSurfaceCache, &background, &taskbar, &windowControls);
        }
        backend->presentFull(*sceneBuffer, cursor, cursorImage);
        backend->commit();
        ++gTiming.frames;
    }

    void eventLoop() {
        for (;;) {
            runOnce();
            motion_end_pass();
            backend->commit();
            if (capture_active()) {
                CaptureSource source = {};
                source.scene = backend->drawsScene() ? nullptr : sceneBuffer;
                source.readScreen = backend->drawsScene() ? &GraphicsCompositor::captureArea : nullptr;
                source.context = this;
                source.cursor = cursor;
                source.cursorImage = &cursorImage;
                source.windows = windowSnapshot;
                source.windowCount = windowSnapshotCount;
                source.cache = gSurfaceCache;
                capture_after_pass(source);
            } else {
                CaptureSource idle = {};
                idle.cursor = cursor;
                capture_after_pass(idle);
            }
        }
    }

    // One pass: wait for something to happen, take everything that is
    // queued, redraw what changed (the backend shows it at commit()).
    void runOnce() {
        bool fullSceneDirty = false;
        bool surfaceDirty = pumpSurfaceUpdatesOnce();
        Rect windowDirty = { 0, 0, 0, 0 };

        if (!surfaceDirty) {
            std::IPCMessage message = {};
            if (std::queue_receive(queue, &message, true) != fail) {
                handleMessage(message, &fullSceneDirty, &windowDirty);
            }
        }

        drainMessages(&fullSceneDirty, &windowDirty);
        overlays_update(&fullSceneDirty);
#ifdef ZANDEX_HOSTED
        if (hosted_take_changed()) fullSceneDirty = true;
#endif
        if (gPointerPixels != loadedPointerPixels_) {
            loadedPointerPixels_ = gPointerPixels;
            cursorImage.loadFromFile(kDefaultCursorPath, gPointerPixels);
            fullSceneDirty = true;
        }
        const std::uint64_t networkKey = (gNetworkOnline ? 1u : 0u) | (gNetworkLinkUp ? 2u : 0u) |
                                         (gNetworkPresent ? 4u : 0u) | (static_cast<std::uint64_t>(gNetworkAddress) << 8);
        if (networkKey != shownNetworkKey) {
            shownNetworkKey = networkKey;
            fullSceneDirty = true;
        }
        // The sound changed (the watch thread, a key, the popup): the tray
        // and the popup.
        if (sound_generation() != shownSoundGeneration) {
            shownSoundGeneration = sound_generation();
            const TaskbarLayout layout = taskbar_layout(fbInfo.width, fbInfo.height, windowSnapshot, windowSnapshotCount);
            windowDirty = windowDirty.unite(layout.bar).unite(sound_popup_layout(layout).card);
        }
        if (clipboard_popup_open()) {
            const TaskbarLayout layout = taskbar_layout(fbInfo.width, fbInfo.height, windowSnapshot, windowSnapshotCount);
            clipboard_refresh(layout, fbInfo.width, fbInfo.height, &windowDirty);
        }
        // The sign-in or lock screen changed (or someone signed in or out).
        greeter_tick();
        if (greeter_take_wallpaper()) {
            // Someone signed in or out: their theme, then their wallpaper
            // (the theme's own is drawn in its mode).
            followSessionTheme();
            readThemeKey(shownThemeKey, sizeof(shownThemeKey));
            load_session_background(&background, fbInfo.width, fbInfo.height);
            fullSceneDirty = true;
        }
        // Settings › Colors switched light/dark or the accent: theme.mode or
        // theme.accent moved.
        if (is_sequence() != shownSettingsSequence) {
            shownSettingsSequence = is_sequence();
            followResolution();
            char key[sizeof(shownThemeKey)];
            readThemeKey(key, sizeof(key));
            if (std::strcmp(key, shownThemeKey) != 0) {
                std::memcpy(shownThemeKey, key, sizeof(shownThemeKey));
                followSessionTheme();
                load_session_background(&background, fbInfo.width, fbInfo.height);
                fullSceneDirty = true;
            }
        }
        // The recording bar's clock.
        windowDirty = windowDirty.unite(capture_take_dirty());
        // The sharing button, its popup or the question changed.
        if (capture_generation() != shownCaptureGeneration) {
            shownCaptureGeneration = capture_generation();
            fullSceneDirty = true;
        }
        if (greeter_active() && capture_prompt_open()) {
            capture_cancel_questions(windowSnapshot, windowSnapshotCount);
        }
        if (greeter_generation() != shownGreeterGeneration) {
            shownGreeterGeneration = greeter_generation();
            fullSceneDirty = true;
        }
        // The start menu opened, closed or changed: it and the start button.
        if (start_menu_generation() != shownStartGeneration) {
            shownStartGeneration = start_menu_generation();
            const TaskbarLayout layout = taskbar_layout(fbInfo.width, fbInfo.height, windowSnapshot, windowSnapshotCount);
            windowDirty = windowDirty.unite(layout.bar).unite(start_menu_rect(layout, fbInfo.width, fbInfo.height));
        }

        if (pumpSurfaceUpdatesOnce()) {
            surfaceDirty = true;
        }
        if (updateWindowSnapshot()) {
            fullSceneDirty = true;
        }
        if (updatePointerLock()) {
            fullSceneDirty = true;
        }
        // A program commits a surface before it attaches it: one the list
        // names that was committed after the poll above is in the queue now.
        // Without this the window was drawn empty for a pass (a GPU program
        // swapping buffers blinked).
        if (pumpSurfaceUpdatesOnce()) {
            surfaceDirty = true;
        }

        // Motion: what opened, closed, was minimized or restored since the
        // last pass (a closing thing's picture comes from the last frame, so
        // before drawing), and what moves now.
#ifdef ZANDEX_HOSTED   // (the system moves its windows itself; the clock still runs)
        motion_track_windows(windowSnapshot, 0, gSurfaceCache);
#else
        motion_track_windows(windowSnapshot, windowSnapshotCount, gSurfaceCache);
#endif
        {
            const TaskbarLayout layout = taskbar_layout(fbInfo.width, fbInfo.height, windowSnapshot, windowSnapshotCount);
            const ui::Theme& t = ui::theme();
            motion_track_popup(MotionPopup::Start, start_menu_open(), start_menu_rect(layout, fbInfo.width, fbInfo.height),
                               t.windowRadius);
            motion_track_popup(MotionPopup::Clipboard, clipboard_popup_open(),
                               clipboard_popup_rect(layout, fbInfo.width, fbInfo.height), t.cardRadius);
            motion_track_popup(MotionPopup::Sound, gSoundPopup, sound_popup_layout(layout).card, t.cardRadius);
        }
        if (motion_active()) {
            windowDirty = windowDirty.unite(motion_dirty());
        }

        if (fullSceneDirty) {
            redrawFullScene();
            return;
        }

        if (surfaceDirty) {
            const Rect dirty = consume_surface_dirty_rect(windowSnapshot, windowSnapshotCount, gSurfaceCache, fbInfo.width, fbInfo.height);
            windowDirty = windowDirty.unite(dirty);
        }

        if (!windowDirty.empty()) {
            redrawDirtyRect(windowDirty);
        }
    }

    // The signed-in account's theme keys as one string,
    // "mode/accent" (theme.mode, theme.accent; either may be empty).
    static void readThemeKey(char* out, std::size_t size) {
        char key[96];
        char accent[24] = {};
        user_key(key, sizeof(key), "theme.mode");
        out[0] = '\0';
        if (is_get(key, out, size) < 0) out[0] = '\0';
        out[size - 1] = '\0';
        user_key(key, sizeof(key), "theme.accent");
        if (is_get(key, accent, sizeof(accent)) < 0) accent[0] = '\0';
        accent[sizeof(accent) - 1] = '\0';
        std::size_t n = std::strlen(out);
        if (n + 1 < size) out[n++] = '/';
        for (std::size_t i = 0; accent[i] && n + 1 < size; ++i) out[n++] = accent[i];
        out[n] = '\0';
    }

    // Reads the on-screen account's theme (its ~/.config/theme.json) again;
    // when it changed, the desktop's icons are made again and every window
    // is told (ThemeChanged: the UI library reads its own user's file).
    void followSessionTheme() {
        if (!ui::reload_theme(session_home())) return;
        taskbar.load();
        windowControls.load();
        start_menu_theme_changed();
        clipboard_theme_changed();
        greeter_theme_changed();
        std::WindowInfo windows[kMaxWindows] = {};
        const std::uint64_t count = fetch_windows(windows, kMaxWindows);
        std::Event event = {};
        event.type = std::EventType::Window;
        event.window.action = std::WindowEventAction::ThemeChanged;
        std::uint64_t told = 0;
        for (std::uint64_t i = 0; i < count && i < kMaxWindows; ++i) {
            event.window.windowId = static_cast<std::uint32_t>(windows[i].id);
            if (std::window_post_event(windows[i].id, &event) == 0) ++told;
        }
        write_str("[graphics.compositor] theme: ");
        write_str(ui::theme().name());
        write_str(" ");
        write_str(ui::theme().mode());
        write_str(" ");
        write_str(ui::theme().accent_id());
        write_str(", told ");
        write_u64(told);
        write_str(" windows\n");
    }

    static bool sameWindow(const std::WindowInfo& a, const std::WindowInfo& b) {
        return a.id == b.id &&
               a.ownerPID == b.ownerPID &&
               a.flags == b.flags &&
               a.state == b.state &&
#ifndef ZANDEX_HOSTED   // (where a window is changes nothing we draw)
               a.x == b.x &&
               a.y == b.y &&
               a.width == b.width &&
               a.height == b.height &&
#endif
               a.surfaceID == b.surfaceID &&
               a.zOrder == b.zOrder &&
               std::strncmp(a.title, b.title, sizeof(a.title)) == 0;
    }

    // A program asked for fullscreen (or to leave it): its content goes over
    // the whole screen, the frame just off it (the content starts kBorder
    // right of x and kTitleBarHeight below y), or back. True if any changed.
    bool applyFullscreenRequests(const std::WindowInfo* windows, std::uint64_t count) {
        bool changed = false;
        for (std::uint64_t i = 0; i < count; ++i) {
            const std::WindowInfo& window = windows[i];
            const bool wants = (window.state & std::WindowStateWantsFullscreen) != 0;
            const bool is = (window.state & std::WindowStateFullscreen) != 0;
            if (wants == is || (window.state & std::WindowStateClosed) != 0) {
                continue;
            }
            const std::uint64_t result = wants
                ? std::compositor_control_window(window.id, std::WindowControlAction::Fullscreen, -kBorder,
                                                 -kTitleBarHeight, static_cast<std::int32_t>(fbInfo.width),
                                                 static_cast<std::int32_t>(fbInfo.height))
                : std::compositor_control_window(window.id, std::WindowControlAction::ExitFullscreen);
            if (result != fail) {
                changed = true;
                gSoundPopup = false;   // under the window otherwise
                write_str(wants ? "[graphics.compositor] fullscreen window id=" : "[graphics.compositor] windowed again id=");
                write_u64(window.id);
                write_str("\n");
            }
        }
        return changed;
    }

    // A program's own windows asked to be maximized (RequestMaximize: Electron,
    // Chromium): only the compositor knows the work area.
    bool applyMaximizeRequests(const std::WindowInfo* windows, std::uint64_t count) {
        bool changed = false;
        for (std::uint64_t i = 0; i < count; ++i) {
            const std::WindowInfo& window = windows[i];
            if ((window.state & std::WindowStateWantsMaximize) == 0 ||
                (window.state & (std::WindowStateClosed | std::WindowStateFullscreen)) != 0) {
                continue;
            }
            if (maximize_window(window.id, fbInfo.width, fbInfo.height) != fail) {
                changed = true;
                write_str("[graphics.compositor] maximized at its request id=");
                write_u64(window.id);
                write_str("\n");
            }
        }
        return changed;
    }

    bool updateWindowSnapshot() {
        std::WindowInfo current[kMaxWindows] = {};
        std::uint64_t count = fetch_windows(current, kMaxWindows);
        if (applyMaximizeRequests(current, count)) {
            count = fetch_windows(current, kMaxWindows);
        }
        if (applyFullscreenRequests(current, count)) {
            count = fetch_windows(current, kMaxWindows);
        }
        if (rescueWindows(current, count)) {
            count = fetch_windows(current, kMaxWindows);
        }
        bool changed = !windowSnapshotReady || count != windowSnapshotCount;

        if (!changed) {
            for (std::uint64_t i = 0; i < count; ++i) {
                if (!sameWindow(current[i], windowSnapshot[i])) {
                    changed = true;
                    break;
                }
            }
        }

        if (changed) {
            logNewWindows(current, count);
            forget_unshown_surfaces(gSurfaceCache, current, count);
        }
        std::memset(windowSnapshot, 0, sizeof(windowSnapshot));
        for (std::uint64_t i = 0; i < count && i < kMaxWindows; ++i) {
            windowSnapshot[i] = current[i];
        }
        windowSnapshotCount = count;
        windowSnapshotReady = true;
        return changed;
    }

    // A new window whose frame would reach under the taskbar moves up, and
    // shrinks if it is taller than the work area.
    void keepAboveTaskbar(std::WindowInfo* window) {
        if (is_fullscreen(*window)) {
            return;
        }
        const int bottom = work_area_bottom(fbInfo.height);
        if (window->y + frame_height(*window) <= bottom) {
            return;
        }
        int y = bottom - frame_height(*window);
        if (y < 8) {
            y = 8;
        }
        if (y != window->y && std::compositor_move_window(window->id, window->x, y) != fail) {
            window->y = y;
        }
        const int room = bottom - window->y - kTitleBarHeight - kBorder;
        if (window->height > room && room > 48 &&
            std::compositor_resize_window(window->id, window->width, room) != fail) {
            window->height = room;
        }
    }

    // One serial line per window that was not there before: where it opened
    // (the content area starts kBorder right of x and kTitleBarHeight below y).
    void logNewWindows(std::WindowInfo* current, std::uint64_t count) {
        for (std::uint64_t i = 0; i < count && i < kMaxWindows; ++i) {
            bool known = false;
            for (std::uint64_t j = 0; j < windowSnapshotCount && !known; ++j) {
                known = windowSnapshot[j].id == current[i].id;
            }
            if (known || is_popup(current[i]) || current[i].x < 0 || current[i].y < 0) {
                continue;
            }
            keepAboveTaskbar(&current[i]);
            char title[sizeof(current[i].title) + 1] = {};
            std::memcpy(title, current[i].title, sizeof(current[i].title));
            write_str("[graphics.compositor] window id=");
            write_u64(current[i].id);
            write_str(" x=");
            write_u64(static_cast<std::uint64_t>(current[i].x));
            write_str(" y=");
            write_u64(static_cast<std::uint64_t>(current[i].y));
            write_str(" w=");
            write_u64(static_cast<std::uint64_t>(current[i].width));
            write_str(" h=");
            write_u64(static_cast<std::uint64_t>(current[i].height));
            write_str(" title=");
            write_str(title);
            write_str("\n");
        }
    }

    bool pumpSurfaceUpdatesOnce() {
        return pump_surface_updates(gSurfaceCache);
    }

    void drainMessages(bool* fullSceneDirty, Rect* windowDirty) {
        for (;;) {
            std::IPCMessage message = {};
            if (std::queue_receive(queue, &message, false) == fail) {
                break;
            }
            handleMessage(message, fullSceneDirty, windowDirty);
        }
    }

    void handleMessage(const std::IPCMessage& message, bool* fullSceneDirty, Rect* windowDirty) {
        if ((message.flags & std::IPC_MESSAGE_EVENT) != 0) {
            handleEventMessage(message, fullSceneDirty, windowDirty);
            return;
        }

        if ((message.flags & std::IPC_MESSAGE_REQUEST) != 0) {
            handleRequestMessage(message, fullSceneDirty);
        }
    }

    void handleEventMessage(const std::IPCMessage& message, bool* fullSceneDirty, Rect* windowDirty) {
        std::Event event = {};
        if (!decode_event_message(message, &event)) {
            return;
        }

        if (event.type == std::EventType::Pointer) {
            handlePointerEventMessage(event, fullSceneDirty, windowDirty);
            return;
        }

        // The sign-in and lock screens take every key (and Super+L locks).
        {
            Rect greeterDirty = { 0, 0, 0, 0 };
            if (greeter_key(event, &greeterDirty)) {
                *fullSceneDirty = true;
                return;
            }
        }
        // The power dialog takes every key while it is up.
        if (power_dialog_key(event)) {
            *fullSceneDirty = true;
            return;
        }
        // Renaming a desktop icon, or Escape on its menu.
        if (desktop_key(event)) {
            *fullSceneDirty = true;
            return;
        }
        // Alt+Tab, and every key while the switcher is up.
        if (switcher_key(event, windowSnapshot, windowSnapshotCount)) {
            *fullSceneDirty = true;
            return;
        }
        {
            // "Allow X to see your screen?" takes every key while it is up;
            // the sharing popup takes Escape.
            Rect captureDirty = { 0, 0, 0, 0 };
            const TaskbarLayout layout = taskbar_layout(fbInfo.width, fbInfo.height, windowSnapshot, windowSnapshotCount);
            if (capture_prompt_key(event, windowSnapshot, windowSnapshotCount, &captureDirty, fbInfo.width, fbInfo.height) ||
                capture_popup_key(event, &captureDirty, layout)) {
                *windowDirty = windowDirty->unite(captureDirty);
                return;
            }
        }
        if (screenshot_key(event, &GraphicsCompositor::captureScreen, this, fullSceneDirty)) {
            return;   // PrintScreen, or any key while an area is being selected
        }
        if (!clipboard_popup_open()) {
            const TaskbarLayout layout = taskbar_layout(fbInfo.width, fbInfo.height, windowSnapshot, windowSnapshotCount);
            Rect startDirty = { 0, 0, 0, 0 };
            if (start_key(event, layout, fbInfo.width, fbInfo.height, &startDirty)) {
                *windowDirty = windowDirty->unite(startDirty).unite(layout.bar);
                return;   // a tap of Super, Ctrl+Esc, or any key while the menu is open
            }
        }
        {
            const TaskbarLayout layout = taskbar_layout(fbInfo.width, fbInfo.height, windowSnapshot, windowSnapshotCount);
            Rect clipDirty = { 0, 0, 0, 0 };
            if (clipboard_key(event, layout, fbInfo.width, fbInfo.height, &clipDirty)) {
                *windowDirty = windowDirty->unite(clipDirty);
                if (clipboard_take_paste()) {
                    pasteIntoFocusedWindow();
                }
                return;   // Super+V, or any key while the history is open
            }
        }
        {
            const TaskbarLayout layout = taskbar_layout(fbInfo.width, fbInfo.height, windowSnapshot, windowSnapshotCount);
            Rect soundDirty = { 0, 0, 0, 0 };
            if (sound_key(event, layout, &soundDirty)) {
                *windowDirty = windowDirty->unite(soundDirty);
                return;   // a volume key, whatever has the focus, or Escape on the tray popup
            }
            if (notify_key(event, &soundDirty, layout)) {
                *windowDirty = windowDirty->unite(soundDirty);
                return;   // Escape on the notification centre
            }
        }
        if (event.type == std::EventType::Key && event.key.action == std::KeyEventAction::Press) {
            handleKeyPress(event);
        }
    }

    // The window that has the pointer locked now, or 0.
    std::uint64_t pointerLockTarget() const {
        if (greeter_active() || switcher_open() || power_dialog_active() || screenshot_selecting() ||
            capture_prompt_open() || clipboard_popup_open() || start_menu_open() || drag.moving || drag.resizing) {
            return 0;
        }
        for (std::uint64_t i = 0; i < windowSnapshotCount; ++i) {
            const std::WindowInfo& w = windowSnapshot[i];
            if ((w.state & std::WindowStateFocused) != 0 && (w.state & std::WindowStateWantsPointerLock) != 0 &&
                is_window_visible(w)) {
                return w.id;
            }
        }
        return 0;
    }

    // Takes or gives back the pointer; true when the scene must be drawn
    // again (the pointer hidden or shown).
    bool updatePointerLock() {
        const std::uint64_t target = pointerLockTarget();
        if (target == lockedWindow) {
            return false;
        }
        if (lockedWindow == 0) {
            lockedCursorHome = cursor;
            cursor.x = -100000;   // drawn nowhere (cursor_rect clips it away)
            cursor.y = -100000;
            // One write, so other programs' output never lands inside the line.
            char line[80] = "[graphics.compositor] pointer locked to window id=";
            std::size_t at = std::strlen(line);
            char digits[24];
            int n = 0;
            std::uint64_t v = target;
            do { digits[n++] = static_cast<char>('0' + v % 10); v /= 10; } while (v && n < 20);
            while (n) line[at++] = digits[--n];
            line[at++] = '\n';
            line[at] = 0;
            write_str(line);
        } else if (target == 0) {
            cursor = lockedCursorHome;
            // The kernel's pointer moved on unseen: put it back where it shows.
            std::compositor_control_window(lockedWindow, std::WindowControlAction::WarpPointer, cursor.x, cursor.y);
            write_str("[graphics.compositor] pointer unlocked\n");
        }
        lockedWindow = target;
        return true;
    }

    void handlePointerEventMessage(const std::Event& event, bool* fullSceneDirty, Rect* windowDirty) {
        // A locked pointer: everything goes to the window, nothing moves.
        if (updatePointerLock()) {
            *fullSceneDirty = true;
        }
        if (lockedWindow != 0) {
            for (std::uint64_t i = 0; i < windowSnapshotCount; ++i) {
                if (windowSnapshot[i].id == lockedWindow) {
                    std::Event local = event;
                    local.pointer.x = windowSnapshot[i].width / 2;
                    local.pointer.y = windowSnapshot[i].height / 2;
                    std::window_post_event(lockedWindow, &local);
                    break;
                }
            }
            pointerButtons = event.pointer.buttons;
            return;
        }
        // The sign-in and lock screens: the pointer is theirs.
        if (greeter_active()) {
            const CursorState previousCursor = cursor;
            move_cursor(framebuffer, &cursor, event.pointer.x, event.pointer.y);
            Rect greeterDirty = { 0, 0, 0, 0 };
            const std::uint64_t before = greeter_generation();
            greeter_pointer(event, pointerButtons, &greeterDirty);
            pointerButtons = event.pointer.buttons;
            if (greeter_generation() != before) {
                *fullSceneDirty = true;
            } else if (previousCursor.x != cursor.x || previousCursor.y != cursor.y) {
                backend->presentCursorMove(*sceneBuffer, previousCursor, cursor, cursorImage);
            }
            return;
        }
        // The window switcher: the pointer is its own while it is up.
        if (switcher_open()) {
            move_cursor(framebuffer, &cursor, event.pointer.x, event.pointer.y);
            switcher_pointer(event, pointerButtons, static_cast<int>(fbInfo.width), static_cast<int>(fbInfo.height));
            pointerButtons = event.pointer.buttons;
            *fullSceneDirty = true;
            return;
        }
        // The power dialog: the pointer is its own while it is up.
        if (power_dialog_active()) {
            const CursorState previousCursor = cursor;
            move_cursor(framebuffer, &cursor, event.pointer.x, event.pointer.y);
            power_dialog_pointer(event, pointerButtons);
            pointerButtons = event.pointer.buttons;
            *fullSceneDirty = true;
            (void)previousCursor;
            return;
        }
        // Selecting a screenshot's area: the pointer is the selection's alone.
        if (screenshot_selecting()) {
            const CursorState previousCursor = cursor;
            move_cursor(framebuffer, &cursor, event.pointer.x, event.pointer.y);
            Rect selectionDirty = { 0, 0, 0, 0 };
            screenshot_pointer(event, pointerButtons, &selectionDirty, fullSceneDirty);
            pointerButtons = event.pointer.buttons;
            *windowDirty = windowDirty->unite(selectionDirty);
            // Also when the selection is about to be repainted, which would
            // not clear the pointer from its old place.
            if (!*fullSceneDirty && (previousCursor.x != cursor.x || previousCursor.y != cursor.y)) {
                backend->presentCursorMove(*sceneBuffer, previousCursor, cursor, cursorImage);
            }
            return;
        }
        // The capture question is modal; the sharing popup takes the pointer
        // over it, and a press on the sharing button opens it.
        {
            const CursorState previousCursor = cursor;
            const TaskbarLayout layout = taskbar_layout(fbInfo.width, fbInfo.height, windowSnapshot, windowSnapshotCount);
            Rect captureDirty = { 0, 0, 0, 0 };
            bool taken = false;
            if (capture_prompt_open()) {
                move_cursor(framebuffer, &cursor, event.pointer.x, event.pointer.y);
                taken = capture_prompt_pointer(event, pointerButtons, windowSnapshot, windowSnapshotCount, &captureDirty,
                                               fbInfo.width, fbInfo.height);
            } else if (capture_popup_pointer(event, pointerButtons, layout, &captureDirty)) {
                move_cursor(framebuffer, &cursor, event.pointer.x, event.pointer.y);
                taken = true;
            } else if (capture_bar_pointer(event, pointerButtons)) {
                move_cursor(framebuffer, &cursor, event.pointer.x, event.pointer.y);
                taken = true;   // the recording bar (its Stop)
            }
            *windowDirty = windowDirty->unite(captureDirty).unite(capture_take_dirty());
            if (taken) {
                pointerButtons = event.pointer.buttons;
                if (!*fullSceneDirty && (previousCursor.x != cursor.x || previousCursor.y != cursor.y)) {
                    backend->presentCursorMove(*sceneBuffer, previousCursor, cursor, cursorImage);
                }
                return;
            }
        }
        // The clipboard's history: the pointer is its alone while it is open.
        if (clipboard_popup_open()) {
            const CursorState previousCursor = cursor;
            move_cursor(framebuffer, &cursor, event.pointer.x, event.pointer.y);
            const TaskbarLayout layout = taskbar_layout(fbInfo.width, fbInfo.height, windowSnapshot, windowSnapshotCount);
            Rect clipDirty = { 0, 0, 0, 0 };
            clipboard_pointer(event, pointerButtons, layout, fbInfo.width, fbInfo.height, &clipDirty);
            pointerButtons = event.pointer.buttons;
            *windowDirty = windowDirty->unite(clipDirty);
            if (clipboard_take_paste()) {
                pasteIntoFocusedWindow();
            }
            if (!*fullSceneDirty && (previousCursor.x != cursor.x || previousCursor.y != cursor.y)) {
                backend->presentCursorMove(*sceneBuffer, previousCursor, cursor, cursorImage);
            }
            return;
        }
        // The start menu: the pointer over it (and a press anywhere) is its.
        if (start_menu_open()) {
            const CursorState previousCursor = cursor;
            const TaskbarLayout layout = taskbar_layout(fbInfo.width, fbInfo.height, windowSnapshot, windowSnapshotCount);
            Rect startDirty = { 0, 0, 0, 0 };
            if (start_pointer(event, pointerButtons, layout, fbInfo.width, fbInfo.height, &startDirty)) {
                move_cursor(framebuffer, &cursor, event.pointer.x, event.pointer.y);
                pointerButtons = event.pointer.buttons;
                *windowDirty = windowDirty->unite(startDirty).unite(layout.bar);
                if (!*fullSceneDirty && (previousCursor.x != cursor.x || previousCursor.y != cursor.y)) {
                    backend->presentCursorMove(*sceneBuffer, previousCursor, cursor, cursorImage);
                }
                return;
            }
            *windowDirty = windowDirty->unite(startDirty).unite(layout.bar);
        }
        // Before our own handling, which may start a drag from this press.
        route_pointer_to_window(event, windowSnapshot, windowSnapshotCount, fbInfo.width, fbInfo.height, drag, &pointerRoute);
        const CursorState previousCursor = cursor;
        move_cursor(framebuffer, &cursor, event.pointer.x, event.pointer.y);
        if (handle_pointer_event(event, windowSnapshot, windowSnapshotCount, fbInfo.width, fbInfo.height, &drag, &pointerButtons, windowDirty)) {
            *fullSceneDirty = true;
        } else if (!*fullSceneDirty && (previousCursor.x != cursor.x || previousCursor.y != cursor.y)) {
            // Also when part of the scene is about to be repainted (a hovered
            // button): that repaint draws the pointer at its new place but
            // would not clear it from the old one.
            backend->presentCursorMove(*sceneBuffer, previousCursor, cursor, cursorImage);
        }
    }

    // An area of the screen as shown, without the pointer, for a capture
    // session (the GL backend: the scene buffer is read directly otherwise).
    static bool captureArea(std::uint32_t* out, const Rect& area, void* context) {
#ifdef INSTANTOS_COMPOSITOR_GL
        auto* self = static_cast<GraphicsCompositor*>(context);
        if (self->backend->kind() == CompositorBackendKind::Gl) {
            return gl_backend_capture_area(out, area.x, area.y, area.width, area.height);
        }
#else
        (void)out; (void)area; (void)context;
#endif
        return false;
    }

    // The screen as shown, without the pointer, for a screenshot.
    static bool captureScreen(std::uint32_t* out, void* context) {
        auto* self = static_cast<GraphicsCompositor*>(context);
#ifdef INSTANTOS_COMPOSITOR_GL
        if (self->backend->kind() == CompositorBackendKind::Gl) {
            return gl_backend_capture(out);
        }
#endif
        if (self->backend->drawsScene() || !self->sceneBuffer || !self->sceneBuffer->pixels()) {
            return false;
        }
        const ui::Canvas& scene = *self->sceneBuffer;
        const std::uint32_t width = self->fbInfo.width;
        for (std::uint32_t y = 0; y < self->fbInfo.height; ++y) {
            std::memcpy(out + static_cast<std::size_t>(y) * width,
                        scene.pixels() + static_cast<std::size_t>(y) * scene.pitch(), width * 4);
        }
        return true;
    }

    // An entry of the clipboard's history was chosen: the focused window gets
    // Ctrl+V, as if typed (left Ctrl down, V, both up), and pastes it.
    void pasteIntoFocusedWindow() {
        std::uint64_t target = 0;
        for (std::uint64_t i = 0; i < windowSnapshotCount; ++i) {
            const std::WindowInfo& w = windowSnapshot[i];
            if ((w.state & std::WindowStateFocused) != 0 &&
                (w.state & (std::WindowStateMinimized | std::WindowStateClosed)) == 0) {
                target = w.id;
            }
        }
        if (target == 0) {
            write_str("[graphics.compositor] clipboard: no window to paste into\n");
            return;
        }
        auto key = [&](std::uint16_t code, std::KeyEventAction action, std::uint16_t mods) {
            std::Event event = {};
            event.type = std::EventType::Key;
            event.key.action = action;
            event.key.keycode = code;
            event.key.modifiers = mods;
            std::window_post_event(target, &event);
        };
        key(std::KeyLeftControl, std::KeyEventAction::Press, std::KeyModifierControl);
        key(std::KeyV, std::KeyEventAction::Press, std::KeyModifierControl);
        key(std::KeyV, std::KeyEventAction::Release, std::KeyModifierControl);
        key(std::KeyLeftControl, std::KeyEventAction::Release, 0);
        write_str("[graphics.compositor] clipboard: pasted into window id=");
        write_u64(target);
        write_str("\n");
    }

    void handleKeyPress(const std::Event& event) {
        // Ctrl+Shift+Esc: the Task Manager, as on Windows.
        const std::uint16_t mods = event.key.modifiers;
        if (event.key.keycode == std::KeyEscape && (mods & std::KeyModifierControl) &&
            (mods & std::KeyModifierShift)) {
            if (!launch_task_manager()) {
                write_str("[graphics.compositor] FAIL spawn task manager\n");
            }
            return;
        }
        const bool superPressed = (event.key.modifiers & std::KeyModifierSuper) != 0;
        if (!superPressed) {
            return;
        }

        const std::uint16_t key = event.key.keycode;
        if (key == std::KeyR && (event.key.modifiers & std::KeyModifierAlt)) {
            capture_toggle_recording();   // Win+Alt+R: start or stop recording the screen
            return;
        }
        if (key == std::KeyT) {
            if (!launch_terminal()) {
                write_str("[graphics.compositor] FAIL spawn terminal\n");
            }
        } else if (key == std::KeyF) {
            if (!launch_file_browser()) {
                write_str("[graphics.compositor] FAIL spawn file-browser\n");
            }
        } else if (key == std::KeyB) {
            if (!launch_background_switcher()) {
                write_str("[graphics.compositor] FAIL spawn background-switcher\n");
            }
        } else if (key == std::KeyC) {
            if (!launch_cube()) {
                write_str("[graphics.compositor] FAIL spawn cube\n");
            }
        } else if (key == std::KeyW) {
            if (!launch_browser()) {
                write_str("[graphics.compositor] FAIL spawn netsurf\n");
            }
        }
    }

    void handleRequestMessage(const std::IPCMessage& message, bool* fullSceneDirty) {
        std::services::MessageHeader header = {};
        if (!std::services::decode_message(message, &header)) {
            write_str("[graphics.compositor] invalid request payload\n");
            return;
        }
        // Screen capture (<instantos/capture.h>): answered there, now or once
        // the user has.
        if (capture_handle_request(message, windowSnapshot, windowSnapshotCount)) {
            return;
        }

        if (header.opcode == static_cast<std::uint16_t>(std::services::graphics_compositor::Opcode::Hello)) {
            handleHelloRequest(message);
        } else if (header.opcode == static_cast<std::uint16_t>(std::services::graphics_compositor::Opcode::SetBackground)) {
            handleSetBackgroundRequest(message, fullSceneDirty);
        }
    }

    void handleHelloRequest(const std::IPCMessage& message) {
        std::services::graphics_compositor::HelloReply reply = {};
        if (!build_hello_reply(message, &reply)) {
            write_str("[graphics.compositor] invalid hello payload\n");
            return;
        }

        if (std::queue_reply(queue, message.id, &reply, sizeof(reply)) == fail) {
            write_str("[graphics.compositor] queue_reply failed\n");
        }
    }

    void handleSetBackgroundRequest(const std::IPCMessage& message, bool* fullSceneDirty) {
        std::services::graphics_compositor::SetBackgroundReply reply = {};
        if (!build_background_reply(message, &reply, &background, fbInfo.width, fbInfo.height, fullSceneDirty)) {
            write_str("[graphics.compositor] invalid background payload\n");
            return;
        }

        if (std::queue_reply(queue, message.id, &reply, sizeof(reply)) == fail) {
            write_str("[graphics.compositor] queue_reply failed\n");
        }
    }

    void redrawFullScene() {
        sceneBuffer = &buffers.acquire();
        updateWindowSnapshot();
        if (!backend->drawsScene()) {
            redraw_scene(*sceneBuffer, windowSnapshot, windowSnapshotCount, gSurfaceCache, &background, &taskbar, &windowControls);
            draw_screenshot_overlay(*sceneBuffer, { 0, 0, static_cast<int>(fbInfo.width), static_cast<int>(fbInfo.height) });
        }
        clear_surface_dirty_flags(gSurfaceCache);
        capture_note_damage({ 0, 0, static_cast<int>(fbInfo.width), static_cast<int>(fbInfo.height) });
        backend->presentFull(*sceneBuffer, cursor, cursorImage);
        ++gTiming.frames;
        report_timing_if_needed();
    }

    void redrawDirtyRect(Rect windowDirty) {
        windowDirty = clamp_rect(windowDirty, fbInfo.width, fbInfo.height);
        if (windowDirty.empty()) {
            return;
        }

        if (!backend->drawsScene()) {
            redraw_scene_rect(*sceneBuffer, windowSnapshot, windowSnapshotCount, gSurfaceCache, &background, windowDirty, &taskbar, &windowControls);
            draw_screenshot_overlay(*sceneBuffer, windowDirty);
        }
        capture_note_damage(windowDirty);
        backend->presentRect(*sceneBuffer, windowDirty, cursor, cursorImage);
        ++gTiming.frames;
        report_timing_if_needed();
    }
};

int main(int argc, char** argv) {
    GraphicsCompositor compositor;
    return compositor.run(argc, argv);
}
