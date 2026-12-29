// The compositor's backend here: the desktop is drawn into one layer, what
// lies over the programs' windows into another with its own transparency.
// The compositor draws on opaque pixels only, so the upper layer is drawn
// twice, on black and on white; what differs is what shines through.
#include "common.hpp"
#include "host.hpp"
#include "hosted.hpp"

#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace {

std::atomic<bool> gChanged { false };

struct Scene {
    const std::WindowInfo* windows = nullptr;
    const std::uint64_t* count = nullptr;
    SurfaceCacheEntry* cache = nullptr;
    const DesktopBackground* background = nullptr;
    const TaskbarAssets* taskbar = nullptr;
    const WindowControlAssets* controls = nullptr;
};
Scene gScene;

int highest(int a, int b, int c) { return a > b ? (a > c ? a : c) : (b > c ? b : c); }

// The pixel whose blend over black is `black` and over white is `white`, premultiplied.
std::uint32_t see_through(std::uint32_t black, std::uint32_t white) {
    const int b0 = black & 0xff, g0 = (black >> 8) & 0xff, r0 = (black >> 16) & 0xff;
    const int gap = highest(static_cast<int>(white & 0xff) - b0, static_cast<int>((white >> 8) & 0xff) - g0,
                            static_cast<int>((white >> 16) & 0xff) - r0);
    const int alpha = gap <= 0 ? 255 : 255 - gap;
    const auto capped = [&](int value) { return static_cast<std::uint32_t>(value > alpha ? alpha : value); };
    return (static_cast<std::uint32_t>(alpha) << 24) | (capped(r0) << 16) | (capped(g0) << 8) | capped(b0);
}

bool to_image(const host::Pixels& pixels, int size, ui::Image* out) {
    if (pixels.width <= 0 || pixels.height <= 0) return false;
    ui::Image whole;
    if (!whole.create(pixels.width, pixels.height)) return false;
    static_assert(sizeof(ui::Color) == 4);
    std::memcpy(static_cast<void*>(whole.pixels()), pixels.data.data(), pixels.data.size() * 4);
    return out->scaled_from(whole, size, size);
}

// ---- title bars (frames.cpp has their windows) ----

static_assert(host::kFrameHeight == kTitleBarHeight && host::kFrameSlot == kControlWidth);
static_assert(static_cast<int>(host::kFrameClose) == kControlClose && static_cast<int>(host::kFrameMinimize) == kControlMinimize);

struct DrawnFrame {
    host::FrameLook look;
    std::uint32_t theme = 0;
    bool iconReady = false;
    ui::Image icon;
};

// draw_window_title() for a window of any program: its own icon, only the
// controls it has, and as low as Windows' bar where it is maximized.
void draw_frame(ui::Canvas& canvas, const DrawnFrame& frame) {
    const ui::Theme& t = ui::theme();
    const host::FrameLook& look = frame.look;
    const int radius = look.maximized ? 0 : kWindowCornerRadius, border = look.maximized ? 0 : kBorder;
    const Rect whole = { 0, 0, look.width, look.height + 2 * kWindowCornerRadius };   // its lower end is the window
    canvas.fill_rounded(whole, radius, t.window);
    if (border) canvas.frame(whole, t.windowBorder, border, radius);
    const Rect bar = { border, border, look.width - 2 * border, look.height - border };
    canvas.fill_top_rounded(bar, radius > border ? radius - border : 0, t.color("window/title-bar", t.window));
    canvas.fill({ bar.x, bar.bottom() - 1, bar.width, 1 }, t.color("window/title-line", t.divider));

    int textX = kAppMarkX;
    if (frame.icon.valid()) {
        canvas.image(frame.icon, ui::Point { kAppMarkX, (look.height - kTitleIconSize) / 2 });
        textX = kTitleTextX;
    }
    int controlsLeft = look.width;
    for (int control = kControlClose; control <= kControlMinimize; ++control) {
        const int slot = look.slot(control);
        if (slot < 0) continue;
        controlsLeft = slot;
        const int height = look.height < kControlButtonHeight + 2 ? look.height - 2 : kControlButtonHeight;
        const Rect button = { slot + 4, (look.height - height) / 2, kControlButtonWidth, height };
        int tint = 0;
        if (look.hover == control) {
            tint = control == kControlClose ? 2 : 1;
            canvas.fill_rounded(button, kControlButtonRadius, control == kControlClose ? t.closeHover : t.controlHover);
        }
        const ui::Image& glyph = gScene.controls->glyphs[control == kControlMaximize && look.maximized ? kControlRestore : control][tint];
        if (glyph.valid()) {
            canvas.image(glyph, ui::Point { button.x + (button.width - kControlGlyphSize) / 2, button.y + (button.height - kControlGlyphSize) / 2 });
        }
    }
    canvas.text({ textX, 0, controlsLeft - textX - 8, look.height }, look.title.c_str(), t.fontTitle(),
                look.focused ? t.text : t.textUnfocused, ui::AlignLeft | ui::AlignMiddle);
}

// Those that look different now.
void draw_frames() {
    static std::map<std::uint64_t, DrawnFrame> drawn;
    if (!gScene.controls) return;
    std::set<std::uint64_t> there;
    for (host::FrameLook& look : host::frame_looks()) {
        there.insert(look.id);
        DrawnFrame& frame = drawn[look.id];
        bool changed = !(frame.look == look) || frame.theme != ui::theme_generation();
        if (!frame.iconReady) {
            host::Pixels pixels;
            const std::uint64_t number = host::window_number(look.id);
            frame.iconReady = number && host::window_icon(number, &pixels) && to_image(pixels, kTitleIconSize, &frame.icon);
            changed |= frame.iconReady;
        }
        if (!changed) continue;
        frame.look = std::move(look);
        frame.theme = ui::theme_generation();
        const int width = frame.look.width, height = frame.look.height;
        const std::size_t count = static_cast<std::size_t>(width) * height;
        std::vector<std::uint32_t> black(count, 0xff000000u), white(count, 0xffffffffu);
        for (auto* pixels : { &black, &white }) {
            ui::Canvas canvas(pixels->data(), width, height, width);
            draw_frame(canvas, frame);
        }
        for (std::size_t i = 0; i < count; ++i) {
            black[i] = (black[i] & 0xffffff) == 0 && (white[i] & 0xffffff) == 0xffffff ? 0 : see_through(black[i], white[i]);
        }
        host::frame_drawn(frame.look, std::move(black));
    }
    std::erase_if(drawn, [&](const auto& entry) { return !there.count(entry.first); });
}

class HostedBackend final : public CompositorBackend {
public:
    const char* name() const override { return "windows"; }
    CompositorBackendKind kind() const override { return CompositorBackendKind::Software; }
    bool isAccelerated() const override { return false; }
    bool drawsScene() const override { return true; }
    bool probe() override { return true; }

    bool initialize(const FramebufferView& target) override {
        width_ = static_cast<int>(target.width);
        height_ = static_cast<int>(target.height);
        const std::size_t pixels = static_cast<std::size_t>(width_) * height_;
        desktop_.assign(pixels, 0);
        black_.assign(pixels, 0xff000000u);
        white_.assign(pixels, 0xffffffffu);
        rowLeft_.assign(height_, 0);
        rowRight_.assign(height_, 0);
        motion_set_capture(
            [](const Rect& rect, std::uint32_t* out, void* context) {
                // A closed popup's last picture: fully drawn, its corners cut again.
                const auto* self = static_cast<const HostedBackend*>(context);
                for (int y = 0; y < rect.height; ++y) {
                    for (int x = 0; x < rect.width; ++x) {
                        const int sx = rect.x + x, sy = rect.y + y;
                        const bool inside = sx >= 0 && sy >= 0 && sx < self->width_ && sy < self->height_;
                        out[static_cast<std::size_t>(y) * rect.width + x] =
                            0xff000000u | (inside ? self->black_[static_cast<std::size_t>(sy) * self->width_ + sx] : 0);
                    }
                }
                return true;
            },
            this);
        return host::overlay_start(width_, height_);
    }

    void presentFull(const ui::Canvas&, const CursorState&, const CursorImage&) override { dirty_ = { 0, 0, width_, height_ }; }
    void presentRect(const ui::Canvas&, const Rect& rect, const CursorState&, const CursorImage&) override {
        dirty_ = dirty_.unite(rect);
    }
    void presentCursorMove(const ui::Canvas&, const CursorState&, const CursorState&, const CursorImage&) override {}

    void commit() override {
        const Rect dirty = dirty_.intersect({ 0, 0, width_, height_ });
        dirty_ = {};
        if (dirty.empty() || !gScene.windows) return;
        draw_frames();   // (a new theme reaches them here)
        draw(dirty);
        const bool popups = start_menu_open() || gSoundPopup || notify_center_open() || desktop_menu_open() ||
                            switcher_open() || clipboard_popup_open();
        host::show_layers({ dirty.x, dirty.y, dirty.x + dirty.width, dirty.y + dirty.height }, shown(), popups);
    }

private:
    int width_ = 0, height_ = 0;
    Rect dirty_ = {};
    std::vector<std::uint32_t> desktop_, black_, white_;
    // Per row, where the upper layer has any pixel [left, right).
    std::vector<int> rowLeft_, rowRight_;

    void draw(const Rect& dirty) {
        const auto canvas = [&](std::vector<std::uint32_t>& pixels) {
            return ui::Canvas(pixels.data(), width_, height_, width_).clipped(dirty);
        };
        {
            ui::Canvas under = canvas(desktop_);
            draw_desktop_layer(under, gScene.windows, *gScene.count, gScene.background);
        }
        for (auto* pixels : { &black_, &white_ }) {
            const std::uint32_t clear = pixels == &black_ ? 0xff000000u : 0xffffffffu;
            for (int y = dirty.y; y < dirty.y + dirty.height; ++y) {
                std::uint32_t* row = pixels->data() + static_cast<std::size_t>(y) * width_ + dirty.x;
                for (int x = 0; x < dirty.width; ++x) row[x] = clear;
            }
            ui::Canvas over = canvas(*pixels);
            draw_overlay_layer(over, gScene.windows, *gScene.count, gScene.cache, gScene.background, gScene.taskbar);
        }
        host::lock_pixels();
        std::uint32_t* desktop = host::desktop_pixels();
        std::uint32_t* overlay = host::overlay_pixels();
        for (int y = dirty.y; y < dirty.y + dirty.height; ++y) {
            const std::size_t row = static_cast<std::size_t>(y) * width_;
            std::memcpy(desktop + row + dirty.x, desktop_.data() + row + dirty.x, static_cast<std::size_t>(dirty.width) * 4);
            for (int x = dirty.x; x < dirty.x + dirty.width; ++x) {
                const std::uint32_t b = black_[row + x], w = white_[row + x];
                overlay[row + x] = (b & 0xffffff) == 0 && (w & 0xffffff) == 0xffffff ? 0 : see_through(b, w);
            }
            const std::uint32_t* pixels = overlay + row;
            int left = 0, right = width_;
            while (left < right && pixels[left] == 0) ++left;
            while (right > left && pixels[right - 1] == 0) --right;
            rowLeft_[y] = left;
            rowRight_[y] = right;
        }
        host::unlock_pixels();
    }

    host::Area shown() const {
        host::Area area = { width_, height_, 0, 0 };
        for (int y = 0; y < height_; ++y) {
            if (rowRight_[y] <= rowLeft_[y]) continue;
            if (y < area.top) area.top = y;
            area.bottom = y + 1;
            if (rowLeft_[y] < area.left) area.left = rowLeft_[y];
            if (rowRight_[y] > area.right) area.right = rowRight_[y];
        }
        return area;
    }
};

}  // namespace

namespace host {
void mark_changed() {
    gChanged = true;
    wake();
}
}  // namespace host

CompositorBackend* hosted_backend_start() {
    static HostedBackend backend;
    return &backend;
}

void hosted_backend_set_scene(const std::WindowInfo* windows, const std::uint64_t* count, SurfaceCacheEntry* cache,
                              const DesktopBackground* background, const TaskbarAssets* taskbar,
                              const WindowControlAssets* controls) {
    gScene = { windows, count, cache, background, taskbar, controls };
}

bool hosted_take_changed() {
    draw_frames();
    if (host::take_desktop_folder_changed()) desktop_icons_changed();
    return gChanged.exchange(false);
}

const ui::Image* hosted_window_icon(std::uint64_t windowId) {
    static std::map<std::uint64_t, ui::Image> icons;
    const auto found = icons.find(windowId);
    if (found != icons.end()) return &found->second;
    host::Pixels pixels;
    ui::Image image;
    if (!host::window_icon(windowId, &pixels) || !to_image(pixels, kTileIconSize, &image)) return nullptr;
    if (icons.size() > 256) icons.clear();   // (ids of windows long gone)
    return &(icons[windowId] = std::move(image));
}

const ui::Image* hosted_file_icon(const char* path) {
    static std::map<std::string, ui::Image> icons;
    const auto found = icons.find(path);
    if (found != icons.end()) return &found->second;
    host::Pixels pixels;
    ui::Image image;
    if (!host::file_icon(path, 32, &pixels) || !to_image(pixels, 32, &image)) return nullptr;
    if (icons.size() > 512) icons.clear();
    return &(icons[path] = std::move(image));
}
