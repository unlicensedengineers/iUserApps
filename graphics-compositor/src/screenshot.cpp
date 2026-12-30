// Screenshots. PrintScreen saves the whole screen (without the pointer);
// Shift+PrintScreen freezes it, dims it and saves the area dragged with the
// left button (Escape, a right click or PrintScreen again cancel; Enter saves
// the whole frozen screen). Files go to ~/Pictures as
// screenshot_YYYY-MM-DD_HH-MM-SS.png, with _2, _3 ... when one of that second
// is already there. Encoding and writing run on a thread of their own (a PNG
// of the screen takes a while, and the PC's disk tens of ms per write).

#include "common.hpp"

#ifdef INSTANTOS_MLIBC
#include <errno.h>
#include <instantos/accounts.h>
#include <instantos/clipboard.h>
#include <ui/notify.hpp>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#define STBI_WRITE_NO_STDIO
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#include <stb_image_write.h>
#pragma clang diagnostic pop
#endif

namespace {

std::uint32_t gWidth = 0;
std::uint32_t gHeight = 0;
bool gSelecting = false;
bool gDragging = false;
int gAnchorX = 0;
int gAnchorY = 0;
int gPointX = 0;
int gPointY = 0;
std::uint32_t* gFrozen = nullptr;   // the screen when the selection began (BGRA)
std::uint32_t gFrozenGeneration = 0;
std::Time::DateTime gFrozenTime = {};

constexpr int kHintHeight = 32;
constexpr int kHintTop = 24;
const char* const kHintText = "Drag to select an area.   Enter: the whole screen.   Esc: cancel.";

Rect normalized(int x0, int y0, int x1, int y1) {
    const int left = x0 < x1 ? x0 : x1;
    const int top = y0 < y1 ? y0 : y1;
    const int right = x0 < x1 ? x1 : x0;
    const int bottom = y0 < y1 ? y1 : y0;
    return Rect{left, top, right - left + 1, bottom - top + 1}.intersect(
        {0, 0, static_cast<int>(gWidth), static_cast<int>(gHeight)});
}

void drop_frozen() {
    delete[] gFrozen;
    gFrozen = nullptr;
}

void end_selection(bool* fullRedraw) {
    drop_frozen();
    gSelecting = false;
    gDragging = false;
    std::compositor_control_window(0, std::WindowControlAction::ReleaseKeyboard);
    *fullRedraw = true;
}

#ifdef INSTANTOS_MLIBC
struct SaveJob {
    std::uint32_t* pixels;   // BGRA, width x height, made RGBA in place
    int width;
    int height;
    std::Time::DateTime time;
};

void two(char* out, unsigned value) {
    out[0] = static_cast<char>('0' + value / 10 % 10);
    out[1] = static_cast<char>('0' + value % 10);
}

// The folder, made if it is missing: the signed-in account's ~/Pictures,
// else ~ itself. The compositor runs as root, so what it makes there is
// given to the account (*owner, -1 without one).
void pictures_dir(char* out, std::size_t capacity, int* uid, int* gid) {
    *uid = *gid = -1;
    const char* home = nullptr;
    if (const ac_account* account = session_account(); account && account->home[0] == '/') {
        home = account->home;
        *uid = static_cast<int>(account->uid);
        *gid = static_cast<int>(account->gid);
    }
    if (!home) home = getenv("HOME");
    if (!home || !*home) {
        home = "/root";
    }
    mkdir(home, 0700);   // root's home is not on every disk yet
    out[0] = '\0';
    append_text(out, capacity, home);
    append_text(out, capacity, "/Pictures");
    struct stat st = {};
    if (mkdir(out, 0755) == 0) {
        if (*uid >= 0) chown(out, static_cast<uid_t>(*uid), static_cast<gid_t>(*gid));
    } else if (errno != EEXIST) {
        out[0] = '\0';
        append_text(out, capacity, home);
    } else if (stat(out, &st) != 0 || !S_ISDIR(st.st_mode)) {
        out[0] = '\0';
        append_text(out, capacity, home);
    }
}

// The PNG is made in memory: it goes on the clipboard and into the file.
struct PngBuffer {
    unsigned char* bytes = nullptr;
    std::size_t size = 0;
    std::size_t capacity = 0;
    bool failed = false;
};

void append_png(void* context, void* data, int size) {
    auto* png = static_cast<PngBuffer*>(context);
    if (png->failed || size <= 0) return;
    const std::size_t need = png->size + static_cast<std::size_t>(size);
    if (need > png->capacity) {
        std::size_t capacity = png->capacity ? png->capacity * 2 : 256 * 1024;
        while (capacity < need) capacity *= 2;
        auto* grown = static_cast<unsigned char*>(realloc(png->bytes, capacity));
        if (!grown) {
            png->failed = true;
            return;
        }
        png->bytes = grown;
        png->capacity = capacity;
    }
    __builtin_memcpy(png->bytes + png->size, data, static_cast<std::size_t>(size));
    png->size = need;
}

void write_all(void* context, void* data, int size) {
    const int fd = *static_cast<int*>(context);
    const auto* bytes = static_cast<const char*>(data);
    while (size > 0 && fd >= 0) {
        const ssize_t n = write(fd, bytes, static_cast<std::size_t>(size));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            *static_cast<int*>(context) = -2;   // remembered as a failed write
            return;
        }
        bytes += n;
        size -= static_cast<int>(n);
    }
}

void* save_thread(void* arg) {
    SaveJob* job = static_cast<SaveJob*>(arg);
    // BGRA (the scene's bytes) to RGBA, opaque.
    const std::size_t count = static_cast<std::size_t>(job->width) * job->height;
    auto* bytes = reinterpret_cast<std::uint8_t*>(job->pixels);
    for (std::size_t i = 0; i < count; ++i) {
        std::uint8_t* p = bytes + i * 4;
        const std::uint8_t b = p[0];
        p[0] = p[2];
        p[2] = b;
        p[3] = 255;
    }

    PngBuffer png;
    if (!stbi_write_png_to_func(append_png, &png, job->width, job->height, 4, job->pixels, job->width * 4) ||
        png.failed) {
        write_str("[graphics.compositor] screenshot: out of memory for the PNG\n");
        free(png.bytes);
        delete[] job->pixels;
        delete job;
        return nullptr;
    }
    // On the clipboard first (Ctrl+V pastes it; a page gets image.png), then
    // the file: the clipboard has it even when the file cannot be written.
    ic_format format;
    format.mime = "image/png";
    format.data = png.bytes;
    format.size = png.size;
    if (ic_set(&format, 1) >= 0) {
        write_str("[graphics.compositor] screenshot copied to the clipboard\n");
    } else {
        write_str("[graphics.compositor] screenshot: the clipboard refused it\n");
    }

    char dir[192];
    int uid = -1, gid = -1;
    pictures_dir(dir, sizeof dir, &uid, &gid);
    char stamp[32] = "screenshot_0000-00-00_00-00-00";
    const unsigned year = job->time.year;
    stamp[11] = static_cast<char>('0' + year / 1000 % 10);
    stamp[12] = static_cast<char>('0' + year / 100 % 10);
    two(stamp + 13, year % 100);
    two(stamp + 16, job->time.month);
    two(stamp + 19, job->time.day);
    two(stamp + 22, job->time.hour);
    two(stamp + 25, job->time.minute);
    two(stamp + 28, job->time.second);

    char path[256] = {};
    int fd = -1;
    for (int n = 1; n < 1000 && fd < 0; ++n) {
        path[0] = '\0';
        append_text(path, sizeof path, dir);
        append_text(path, sizeof path, "/");
        append_text(path, sizeof path, stamp);
        if (n > 1) {
            char suffix[8] = {'_'};
            int k = 1;
            if (n >= 100) suffix[k++] = static_cast<char>('0' + n / 100);
            if (n >= 10) suffix[k++] = static_cast<char>('0' + n / 10 % 10);
            suffix[k++] = static_cast<char>('0' + n % 10);
            suffix[k] = '\0';
            append_text(path, sizeof path, suffix);
        }
        append_text(path, sizeof path, ".png");
        fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd >= 0 && uid >= 0) fchown(fd, static_cast<uid_t>(uid), static_cast<gid_t>(gid));
        if (fd < 0 && errno != EEXIST) {
            break;
        }
    }
    if (fd < 0) {
        write_str("[graphics.compositor] screenshot: cannot create a file in ");
        write_str(dir);
        write_str("\n");
    } else {
        int sink = fd;
        write_all(&sink, png.bytes, static_cast<int>(png.size));
        close(fd);
        if (sink != fd) {
            unlink(path);
            write_str("[graphics.compositor] screenshot: writing failed: ");
        } else {
            write_str("[graphics.compositor] screenshot saved: ");
            // In the notification centre: the file's name.
            const char* name = path;
            for (const char* p = path; *p; ++p) {
                if (*p == '/') name = p + 1;
            }
            ui::Notification note;
            note.app = "Screenshots";
            note.icon = "image";
            note.title = "Screenshot saved";
            note.body = name;
            ui::notify(note, session_user()[0] ? session_user() : nullptr);
        }
        write_str(path);
        write_str("\n");
    }
    free(png.bytes);
    delete[] job->pixels;
    delete job;
    return nullptr;
}
#endif

// Hands `pixels` (width x height BGRA, new[]) to the saving thread.
void save(std::uint32_t* pixels, int width, int height, const std::Time::DateTime& time) {
#ifdef INSTANTOS_MLIBC
    SaveJob* job = new (std::nothrow) SaveJob{pixels, width, height, time};
    pthread_t thread;
    if (!job || pthread_create(&thread, nullptr, save_thread, job) != 0) {
        write_str("[graphics.compositor] screenshot: no thread to save it\n");
        delete[] pixels;
        delete job;
        return;
    }
    pthread_detach(thread);
#else
    (void)width;
    (void)height;
    (void)time;
    delete[] pixels;
    write_str("[graphics.compositor] screenshot: only the mlibc compositor saves them\n");
#endif
}

// A copy of `area` of the frozen screen, saved.
void save_frozen(const Rect& area) {
    if (area.width <= 0 || area.height <= 0) {
        return;
    }
    auto* pixels = new (std::nothrow) std::uint32_t[static_cast<std::size_t>(area.width) * area.height];
    if (!pixels) {
        write_str("[graphics.compositor] screenshot: out of memory\n");
        return;
    }
    for (int y = 0; y < area.height; ++y) {
        std::memcpy(pixels + static_cast<std::size_t>(y) * area.width,
                    gFrozen + static_cast<std::size_t>(area.y + y) * gWidth + area.x,
                    static_cast<std::size_t>(area.width) * 4);
    }
    save(pixels, area.width, area.height, gFrozenTime);
}

Rect selection_damage() {
    const Rect sel = screenshot_selection();
    if (sel.empty()) {
        return sel;
    }
    return Rect{sel.x - 2, sel.y - 2, sel.width + 4, sel.height + 4};
}

}  // namespace

void screenshot_init(std::uint32_t width, std::uint32_t height) {
    gWidth = width;
    gHeight = height;
}

bool screenshot_selecting() { return gSelecting; }
const std::uint32_t* screenshot_frozen() { return gFrozen; }
std::uint32_t screenshot_frozen_generation() { return gFrozenGeneration; }

Rect screenshot_selection() {
    if (!gSelecting || !gDragging) {
        return {0, 0, 0, 0};
    }
    return normalized(gAnchorX, gAnchorY, gPointX, gPointY);
}

Rect screenshot_hint_rect() {
    const int width = ui::theme().fontMedium().width(kHintText) + 32;
    return {(static_cast<int>(gWidth) - width) / 2, kHintTop, width, kHintHeight};
}

bool screenshot_key(const std::Event& event, ScreenCapture capture, void* context, bool* fullRedraw) {
    if (event.type != std::EventType::Key) {
        return false;
    }
    const bool press = event.key.action == std::KeyEventAction::Press;
    const std::uint16_t key = event.key.keycode;
    if (gSelecting) {
        // Every key is the selection's while it is up (the kernel holds them
        // back from the focused window: the grab).
        if (press && (key == std::KeyEscape || key == std::KeyPrintScreen)) {
            end_selection(fullRedraw);
        } else if (press && (key == std::KeyEnter || key == std::KeypadEnter)) {
            save_frozen({0, 0, static_cast<int>(gWidth), static_cast<int>(gHeight)});
            end_selection(fullRedraw);
        }
        return true;
    }
    if (key != std::KeyPrintScreen) {
        return false;
    }
    if (!press) {
        return true;   // a repeat or the release
    }
    const std::size_t count = static_cast<std::size_t>(gWidth) * gHeight;
    const std::Time::DateTime now = std::Time::now();
    if ((event.key.modifiers & std::KeyModifierShift) != 0) {
        if (!gFrozen) {
            gFrozen = new (std::nothrow) std::uint32_t[count];
        }
        if (!gFrozen || !capture(gFrozen, context)) {
            drop_frozen();
            write_str("[graphics.compositor] screenshot: the screen could not be read\n");
            return true;
        }
        ++gFrozenGeneration;
        gFrozenTime = now;
        gSelecting = true;
        gDragging = false;
        std::compositor_control_window(0, std::WindowControlAction::GrabKeyboard);
        *fullRedraw = true;
        return true;
    }
    auto* pixels = new (std::nothrow) std::uint32_t[count];
    if (!pixels || !capture(pixels, context)) {
        delete[] pixels;
        write_str("[graphics.compositor] screenshot: the screen could not be read\n");
        return true;
    }
    save(pixels, static_cast<int>(gWidth), static_cast<int>(gHeight), now);
    return true;
}

bool screenshot_pointer(const std::Event& event, std::uint16_t previousButtons, Rect* dirty, bool* fullRedraw) {
    if (!gSelecting || event.type != std::EventType::Pointer) {
        return false;
    }
    const int x = event.pointer.x < 0 ? 0 : (event.pointer.x >= static_cast<int>(gWidth) ? static_cast<int>(gWidth) - 1 : event.pointer.x);
    const int y = event.pointer.y < 0 ? 0 : (event.pointer.y >= static_cast<int>(gHeight) ? static_cast<int>(gHeight) - 1 : event.pointer.y);
    const std::uint16_t buttons = event.pointer.buttons;
    const bool leftWas = (previousButtons & 0x1u) != 0;
    const bool leftIs = (buttons & 0x1u) != 0;
    const bool rightPressed = (buttons & 0x2u) != 0 && (previousButtons & 0x2u) == 0;
    if (rightPressed) {
        end_selection(fullRedraw);
        return true;
    }
    if (!leftWas && leftIs) {
        *dirty = dirty->unite(selection_damage());
        gDragging = true;
        gAnchorX = gPointX = x;
        gAnchorY = gPointY = y;
        *dirty = dirty->unite(selection_damage());
    } else if (gDragging && leftIs) {
        const Rect before = selection_damage();
        gPointX = x;
        gPointY = y;
        *dirty = dirty->unite(before).unite(selection_damage());
    } else if (gDragging && leftWas && !leftIs) {
        gPointX = x;
        gPointY = y;
        const Rect area = screenshot_selection();
        if (area.width >= 3 && area.height >= 3) {
            save_frozen(area);
            end_selection(fullRedraw);
        } else {
            *dirty = dirty->unite(selection_damage());
            gDragging = false;   // a click: keep selecting
        }
    }
    return true;
}

void draw_screenshot_hint(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    const Rect hint = screenshot_hint_rect();
    canvas.fill_rounded(hint, 8, t.tooltip);
    canvas.frame(hint, t.border, 1, 8);
    canvas.text(hint, kHintText, t.fontMedium(), t.text, ui::AlignCenter | ui::AlignMiddle);
}

void draw_screenshot_overlay(ui::Canvas& canvas, const Rect& area) {
    if (!gSelecting || !gFrozen) {
        return;
    }
    const Rect clip = area.intersect({0, 0, static_cast<int>(gWidth), static_cast<int>(gHeight)})
                          .intersect({0, 0, canvas.width(), canvas.height()});
    const Rect sel = screenshot_selection();
    std::uint32_t* out = canvas.pixels();
    const int pitch = canvas.pitch();
    for (int y = clip.y; y < clip.bottom(); ++y) {
        const std::uint32_t* src = gFrozen + static_cast<std::size_t>(y) * gWidth;
        std::uint32_t* dst = out + static_cast<std::size_t>(y) * pitch;
        const bool rowIn = y >= sel.y && y < sel.bottom();
        for (int x = clip.x; x < clip.right(); ++x) {
            const std::uint32_t p = src[x];
            if (rowIn && x >= sel.x && x < sel.right()) {
                dst[x] = p;
            } else {
                // About 45 % brighter than black: the scrim over what is not taken.
                dst[x] = 0xff000000u | ((((p & 0x00ff00ffu) * 115) >> 8) & 0x00ff00ffu) |
                         ((((p & 0x0000ff00u) * 115) >> 8) & 0x0000ff00u);
            }
        }
    }
    ui::Canvas clipped = canvas.clipped(clip);
    if (!sel.empty()) {
        clipped.frame({sel.x - 1, sel.y - 1, sel.width + 2, sel.height + 2}, ui::theme().accent, 1);
    }
    if (!screenshot_hint_rect().intersect(clip).empty()) {
        draw_screenshot_hint(clipped);
    }
}
