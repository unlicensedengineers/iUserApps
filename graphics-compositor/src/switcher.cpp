// The window switcher (Figma "Screens · Shell", 07 Window switcher): Alt+Tab
// opens it on the next window, each Tab more moves on (Shift+Tab back), and
// letting go of Alt brings the chosen one forward; Q closes the chosen one,
// Escape leaves it. A preview a window: its content, scaled.
//
// Not yet: the desktops above it (there are no virtual desktops yet).
#include "common.hpp"

namespace {

constexpr int kMax = 12;
bool gOpen = false;
std::uint64_t gIds[kMax];
int gCount = 0;
int gSelected = 0;

bool listed(const std::WindowInfo& w) {
    return (w.state & std::WindowStateClosed) == 0 && !is_popup(w) && w.title[0] != '\0' && session_owns(w);
}

// The windows, the top one first.
void collect(const std::WindowInfo* windows, std::uint64_t count) {
    gCount = 0;
    for (std::uint64_t i = count; i > 0 && gCount < kMax; --i) {
        if (listed(windows[i - 1])) gIds[gCount++] = windows[i - 1].id;
    }
}

const std::WindowInfo* window_of(std::uint64_t id, const std::WindowInfo* windows, std::uint64_t count) {
    for (std::uint64_t i = 0; i < count; ++i) {
        if (windows[i].id == id) return &windows[i];
    }
    return nullptr;
}

void close_switcher(bool bringForward) {
    if (bringForward && gSelected >= 0 && gSelected < gCount) std::compositor_focus_window(gIds[gSelected]);
    gOpen = false;
    std::compositor_control_window(0, std::WindowControlAction::ReleaseKeyboard);
}

// The card (Figma: items of 248 x 196, 12 apart, 17 in; centred above the
// bar) and item i.
int shown_count(int screenW) {
    const int fit = (screenW - 64 - 34 + 12) / 260;
    return gCount < fit ? gCount : fit;
}
Rect card(int w, int h) {
    const int n = shown_count(w);
    const int width = 2 + 17 + n * 248 + (n - 1) * 12 + 17;
    return { (w - width) / 2, (h - kTaskbarHeight - 234) / 2 - 9, width, 234 };
}
Rect item(const Rect& c, int i) { return { c.x + 1 + 17 + i * 260, c.y + 1 + 16, 248, 196 }; }

// The window's content scaled into `box` (filling it, cut to its shape).
void draw_preview(ui::Canvas& canvas, const Rect& box, const std::WindowInfo& window, SurfaceCacheEntry* cache) {
    const SurfaceCacheEntry* entry = find_surface_cache(cache, window.surfaceID);
    if (!entry || !entry->valid || !entry->info.address) return;
    const auto* src = reinterpret_cast<const std::uint32_t*>(entry->info.address);
    const int sw = static_cast<int>(entry->info.width), sh = static_cast<int>(entry->info.height);
    const int pitch = entry->info.pitch >= 4 ? static_cast<int>(entry->info.pitch / 4) : sw;
    if (sw <= 0 || sh <= 0) return;
    // Cover: the larger scale, the top left kept.
    const int num = box.width * sh > box.height * sw ? box.width : box.height;
    const int den = box.width * sh > box.height * sw ? sw : sh;
    for (int y = 0; y < box.height; ++y) {
        const int sy = y * den / num;
        if (sy >= sh) break;
        for (int x = 0; x < box.width; ++x) {
            const int sx = x * den / num;
            if (sx >= sw) break;
            const std::uint32_t p = src[sy * pitch + sx];
            ui::Color c = ui::Color::from_word(p);
            c.a = 255;
            canvas.blend_pixel(box.x + x, box.y + y, c, 255);
        }
    }
}

}  // namespace

bool switcher_open() { return gOpen; }

bool switcher_key(const std::Event& event, const std::WindowInfo* windows, std::uint64_t count) {
    if (event.type != std::EventType::Key) return false;
    const std::KeyEvent& key = event.key;
    const bool alt = (key.modifiers & std::KeyModifierAlt) != 0;
    const bool shift = (key.modifiers & std::KeyModifierShift) != 0;
    const bool release = key.action == std::KeyEventAction::Release;
    if (!gOpen) {
        if (release || !alt || key.keycode != std::KeyTab) return false;
        collect(windows, count);
        if (gCount == 0) return true;
        gSelected = gCount > 1 ? (shift ? gCount - 1 : 1) : 0;
        gOpen = true;
        std::compositor_control_window(0, std::WindowControlAction::GrabKeyboard);
        return true;
    }
    // Open: every key is its own.
    if (release) {
        if (key.keycode == std::KeyLeftAlt || key.keycode == std::KeyRightAlt) close_switcher(true);
        return true;
    }
    switch (key.keycode) {
    case std::KeyTab:
        gSelected = (gSelected + (shift ? gCount - 1 : 1)) % gCount;
        break;
    case std::KeyRight:
        gSelected = (gSelected + 1) % gCount;
        break;
    case std::KeyLeft:
        gSelected = (gSelected + gCount - 1) % gCount;
        break;
    case std::KeyEnter:
    case std::KeypadEnter:
        close_switcher(true);
        break;
    case std::KeyEscape:
        close_switcher(false);
        break;
    case std::KeyQ: {
        std::compositor_control_window(gIds[gSelected], std::WindowControlAction::Close);
        for (int i = gSelected; i + 1 < gCount; ++i) gIds[i] = gIds[i + 1];
        --gCount;
        if (gCount == 0) close_switcher(false);
        else if (gSelected >= gCount) gSelected = gCount - 1;
        break;
    }
    default:
        break;
    }
    (void)windows;
    (void)count;
    return true;
}

void draw_switcher(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t count, SurfaceCacheEntry* cache,
                   const TaskbarAssets* assets) {
    if (!gOpen) return;
    const ui::Theme& t = ui::theme();
    const int w = canvas.width(), h = canvas.height();
    const ui::Color ink = t.color("text/primary", t.text);
    canvas.fill({ 0, 0, w, h }, ui::rgb(0x0b0f17));
    const Rect c = card(w, h);
    canvas.fill_rounded(c, 16, t.color("overlay/bg", t.window));
    canvas.frame(c, t.color("overlay/border", t.border), 1, 16);
    const int n = shown_count(w);
    // The chosen one is kept in view.
    const int first = gSelected >= n ? gSelected - n + 1 : 0;
    for (int k = 0; k < n; ++k) {
        const int i = first + k;
        const std::WindowInfo* window = window_of(gIds[i], windows, count);
        if (!window) continue;
        const Rect it = item(c, k);
        const bool on = i == gSelected;
        if (on) {
            const Rect frame = { it.x - 2, it.y, it.width + 4, it.height + 4 };
            canvas.fill_rounded(frame, 12, t.selection);
            canvas.frame(frame, t.accent, 2, 12);
        }
        const Rect thumb = { it.x + 8, it.y + 8 + (on ? 2 : 0), 232, 150 };
        canvas.fill_rounded(thumb, 8, t.window);
        // A 14 px strip of the window's chrome, then its content.
        ui::Canvas inside = canvas.clipped({ thumb.x + 1, thumb.y + 1, thumb.width - 2, thumb.height - 2 });
        inside.fill({ thumb.x, thumb.y, thumb.width, 14 }, t.color("bg/chrome", t.canvas));
        draw_preview(inside, { thumb.x + 1, thumb.y + 14, thumb.width - 2, thumb.height - 15 }, *window, cache);
        canvas.frame(thumb, t.border, 1, 8);
        // Its label: the app's icon and the window's title.
        const int icon = title_icon_index(window->title);
        if (assets) {
            const ui::Image& image = assets->apps[icon].normal;
            if (image.valid()) canvas.image(image, ui::Point { thumb.x + 2, thumb.bottom() + 12 });
        }
        canvas.text({ thumb.x + 28, thumb.bottom() + 10, thumb.width - 28, 20 }, window->title,
                    on ? semi13_font() : t.font(), ink, ui::AlignLeft | ui::AlignMiddle);
    }
    // The keys, under the card.
    struct Hint { const char* key; const char* what; };
    static const Hint kHints[] = { { "Alt Tab", "Next window" }, { "Alt Shift Tab", "Previous" }, { "Q", "Close window" } };
    int width = 15;
    for (const Hint& hint : kHints) width += mono_small().width(hint.key) + 14 + 6 + t.fontSmall().width(hint.what) + 16;
    width += 15 - 16;
    const Rect bar = { (w - width) / 2, c.bottom() + 24, width, 38 };
    canvas.fill_rounded(bar, 8, t.color("overlay/bg", t.window));
    canvas.frame(bar, t.color("overlay/border", t.border), 1, 8);
    int x = bar.x + 15;
    const ui::Color strong = t.color("text/strong", t.text);
    for (const Hint& hint : kHints) {
        const int capW = mono_small().width(hint.key) + 14;
        const Rect cap = { x, bar.y + 9, capW, 20 };
        canvas.fill_rounded(cap, 4, t.subtle);
        canvas.frame(cap, t.border, 1, 4);
        canvas.text(cap, hint.key, mono_small(), strong, ui::AlignCenter | ui::AlignMiddle);
        const int tw = t.fontSmall().width(hint.what);
        canvas.text({ cap.right() + 6, cap.y + 2, tw + 4, 16 }, hint.what, t.fontSmall(), strong, ui::AlignLeft | ui::AlignMiddle);
        x = cap.right() + 6 + tw + 16;
    }
}
