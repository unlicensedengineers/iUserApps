#include "common.hpp"
#include <timezone.hpp>
#include "capture.hpp"
#include "hosted.hpp"

int gTaskbarHover = -1;
TrayHover gTrayHover = TrayHover::None;

bool battery_present() { return false; }

// ---- motion in the software backends ------------------------------------------
// A moving thing is drawn into a scratch copy of the frame's area and
// blended back at its opacity, at its offset (the scale is left out).

namespace {

std::uint32_t* gScratch = nullptr;
int gScratchWidth = 0;
int gScratchHeight = 0;

// A canvas like `canvas` (the scene: origin 0) over the scratch pixels.
bool scratch_for(const ui::Canvas& canvas, ui::Canvas* out) {
    const int w = canvas.width(), h = canvas.height();
    if (!gScratch || gScratchWidth != w || gScratchHeight != h) {
        delete[] gScratch;
        gScratch = new (std::nothrow) std::uint32_t[static_cast<std::size_t>(w) * h];
        gScratchWidth = gScratch ? w : 0;
        gScratchHeight = gScratch ? h : 0;
        if (!gScratch) return false;
    }
    *out = ui::Canvas(gScratch, w, h, w);
    return true;
}

inline std::uint32_t mix(std::uint32_t dst, std::uint32_t src, std::uint32_t a) {
    const std::uint32_t na = 256 - a;
    const std::uint32_t rb = (((dst & 0xff00ffu) * na + (src & 0xff00ffu) * a) >> 8) & 0xff00ffu;
    const std::uint32_t g = (((dst & 0x00ff00u) * na + (src & 0x00ff00u) * a) >> 8) & 0x00ff00u;
    return 0xff000000u | rb | g;
}

std::uint32_t alpha_of(float opacity) {
    const float a = opacity < 0.0f ? 0.0f : opacity > 1.0f ? 1.0f : opacity;
    return static_cast<std::uint32_t>(a * 256.0f + 0.5f);
}

int round_px(float v) {
    return static_cast<int>(v < 0.0f ? v - 0.5f : v + 0.5f);
}

// Inside the rounded rectangle (only the corners need the test).
inline bool inside_rounded(const Rect& r, int radius, int x, int y) {
    if (radius <= 0) return true;
    const bool cornerX = x < r.x + radius || x >= r.right() - radius;
    const bool cornerY = y < r.y + radius || y >= r.bottom() - radius;
    return !(cornerX && cornerY) || ui::in_rounded_rect(r, radius, x, y);
}

// `scratch`'s `area` over the canvas's at `opacity`.
void blend_back(ui::Canvas& canvas, const ui::Canvas& scratch, const Rect& area, std::uint32_t a) {
    for (int y = area.y; y < area.bottom(); ++y) {
        std::uint32_t* dst = canvas.pixels() + static_cast<std::size_t>(y) * canvas.pitch();
        const std::uint32_t* src = scratch.pixels() + static_cast<std::size_t>(y) * scratch.pitch();
        for (int x = area.x; x < area.right(); ++x) {
            dst[x] = mix(dst[x], src[x], a);
        }
    }
}

void copy_to_scratch(const ui::Canvas& canvas, ui::Canvas& scratch, const Rect& area) {
    for (int y = area.y; y < area.bottom(); ++y) {
        const std::uint32_t* src = canvas.pixels() + static_cast<std::size_t>(y) * canvas.pitch();
        std::uint32_t* dst = scratch.pixels() + static_cast<std::size_t>(y) * scratch.pitch();
        std::memcpy(dst + area.x, src + area.x, static_cast<std::size_t>(area.width) * 4);
    }
}

void draw_moving_window(ui::Canvas& canvas, const std::WindowInfo& window, const SurfaceCacheEntry* entry,
                        const WindowControlAssets* controls, const Motion& m) {
    const std::uint32_t a = alpha_of(m.opacity);
    if (a == 0) return;
    std::WindowInfo moved = window;
    moved.x += round_px(m.dx);
    moved.y += round_px(m.dy);
    moved.state &= ~static_cast<std::uint32_t>(std::WindowStateMinimized);
    const Rect area = window_damage_rect(moved).intersect(canvas.clip());
    ui::Canvas scratch;
    if (area.empty() || !scratch_for(canvas, &scratch)) return;
    copy_to_scratch(canvas, scratch, area);
    ui::Canvas clipped = scratch.clipped(area);
    draw_window_frame(clipped, moved, controls);
    blit_window_surface(clipped, moved, entry);
    blend_back(canvas, scratch, area, a);
}

// A picture (`pixels`, rect-sized) at its offset and opacity, cut round.
void draw_ghost_picture(ui::Canvas& canvas, const Rect& rect, int radius, const std::uint32_t* pixels, const Motion& m) {
    const std::uint32_t a = alpha_of(m.opacity);
    if (a == 0 || !pixels) return;
    const Rect at = rect.offset(round_px(m.dx), round_px(m.dy));
    const Rect area = at.intersect(canvas.clip());
    for (int y = area.y; y < area.bottom(); ++y) {
        std::uint32_t* dst = canvas.pixels() + static_cast<std::size_t>(y) * canvas.pitch();
        const std::uint32_t* src = pixels + static_cast<std::size_t>(y - at.y) * rect.width - at.x;
        for (int x = area.x; x < area.right(); ++x) {
            if (inside_rounded(at, radius, x, y)) dst[x] = mix(dst[x], src[x], a);
        }
    }
}

// A popup drawn by `draw` (at its place, into the scratch) shown at its
// motion: its card's pixels at the offset and opacity.
template <class Draw>
void draw_moving_popup(ui::Canvas& canvas, const Rect& card, int radius, const Motion& m, Draw draw) {
    ui::Canvas scratch;
    const Rect source = card.intersect({ 0, 0, canvas.width(), canvas.height() });
    if (source.empty() || !scratch_for(canvas, &scratch)) return;
    copy_to_scratch(canvas, scratch, source);
    ui::Canvas clipped = scratch.clipped(source);
    draw(clipped);
    const std::uint32_t a = alpha_of(m.opacity);
    if (a == 0) return;
    const int dx = round_px(m.dx), dy = round_px(m.dy);
    const Rect at = card.offset(dx, dy);
    const Rect area = at.intersect(canvas.clip()).intersect(source.offset(dx, dy));
    for (int y = area.y; y < area.bottom(); ++y) {
        std::uint32_t* dst = canvas.pixels() + static_cast<std::size_t>(y) * canvas.pitch();
        const std::uint32_t* src = scratch.pixels() + static_cast<std::size_t>(y - dy) * scratch.pitch() - dx;
        for (int x = area.x; x < area.right(); ++x) {
            if (inside_rounded(at, radius, x, y)) dst[x] = mix(dst[x], src[x], a);
        }
    }
}

}  // namespace

Rect taskbar_bar_rect(std::uint32_t screenWidth, std::uint32_t screenHeight) {
    return { kTaskbarMargin, static_cast<int>(screenHeight) - kTaskbarMargin - kTaskbarHeight,
             static_cast<int>(screenWidth) - 2 * kTaskbarMargin, kTaskbarHeight };
}

int work_area_bottom(std::uint32_t screenHeight) {
    return static_cast<int>(screenHeight) - kTaskbarMargin - kTaskbarHeight - kWorkAreaGap;
}

std::uint64_t maximize_window(std::uint64_t id, std::uint32_t screenWidth, std::uint32_t screenHeight) {
    const int frameX = 8;
    const int frameY = 8;
    const int frameWidth = static_cast<int>(screenWidth) - 16;
    const int frameHeight = work_area_bottom(screenHeight) - frameY;
    return std::compositor_control_window(id, std::WindowControlAction::Maximize, frameX, frameY,
                                          frameWidth - 2 * kBorder, frameHeight - kTitleBarHeight - kBorder);
}

namespace {

int pinned_slot_of(const char* title) {
    for (int slot = 0; slot < kPinnedCount; ++slot) {
        if (title_is_slot(title, slot)) {
            return slot;
        }
    }
    return -1;
}

bool is_open(const std::WindowInfo& window) {
    return (window.state & std::WindowStateClosed) == 0 && !is_popup(window) && session_owns(window);
}

bool is_active(const std::WindowInfo& window) {
    return (window.state & std::WindowStateFocused) != 0 && (window.state & std::WindowStateMinimized) == 0;
}

// The window a tile stands for: an unpinned tile's own, a pinned app's
// focused window or else its newest. Null when the app has none open.
const std::WindowInfo* tile_window(const TaskbarTile& tile, const std::WindowInfo* windows, std::uint64_t windowCount) {
    if (tile.slot < 0) {
        const std::WindowInfo* window = window_by_id(windows, windowCount, tile.windowId);
        return window && is_open(*window) ? window : nullptr;
    }
    const std::WindowInfo* best = nullptr;
    for (std::uint64_t i = 0; i < windowCount; ++i) {
        const std::WindowInfo& window = windows[i];
        if (!is_open(window) || pinned_slot_of(window.title) != tile.slot) {
            continue;
        }
        if (!best || is_active(window) || (!is_active(*best) && window.id > best->id)) {
            best = &window;
        }
    }
    return best;
}

const char* tile_label(const TaskbarTile& tile, const std::WindowInfo* window) {
    if (window && window->title[0] != '\0') {
        return window->title;
    }
    return tile.slot >= 0 ? taskbar_slot_label(tile.slot) : "Window";
}

// "Fri 27 Nov".
void format_date(const std::Time::DateTime& now, char* out, std::size_t size) {
    static const char* const kMonths[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                             "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    static const char* const kDays[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    const char* month = now.month >= 1 && now.month <= 12 ? kMonths[now.month - 1] : "";
    // The weekday (Sakamoto's method).
    static const int kOffsets[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    int year = now.year;
    if (now.month < 3) {
        --year;
    }
    const int monthIndex = now.month >= 1 && now.month <= 12 ? now.month - 1 : 0;
    const int weekday = (year + year / 4 - year / 100 + year / 400 + kOffsets[monthIndex] + now.day) % 7;
    char buffer[24] = {};
    std::size_t n = 0;
    for (std::size_t i = 0; kDays[weekday][i] != '\0'; ++i) {
        buffer[n++] = kDays[weekday][i];
    }
    buffer[n++] = ' ';
    if (now.day >= 10) {
        buffer[n++] = static_cast<char>('0' + now.day / 10);
    }
    buffer[n++] = static_cast<char>('0' + now.day % 10);
    buffer[n++] = ' ';
    for (std::size_t i = 0; month[i] != '\0'; ++i) {
        buffer[n++] = month[i];
    }
    buffer[n] = '\0';
    std::strncpy(out, buffer, size - 1);
    out[size - 1] = '\0';
}

// The blurred wallpaper under the bar, cut to its rounded corners.
void draw_bar_backdrop(ui::Canvas& canvas, const Rect& bar, const DesktopBackground* background) {
    if (!background || !background->barBlur || background->barBlurRect.x != bar.x ||
        background->barBlurRect.y != bar.y || background->barBlurRect.width != bar.width ||
        background->barBlurRect.height != bar.height) {
        return;
    }
    const Rect area = bar.intersect(canvas.clip());
    for (int y = area.y; y < area.bottom(); ++y) {
        int left = area.x;
        while (left < area.right() && !ui::in_rounded_rect(bar, kTaskbarRadius, left, y)) {
            ++left;
        }
        int right = area.right();
        while (right > left && !ui::in_rounded_rect(bar, kTaskbarRadius, right - 1, y)) {
            --right;
        }
        if (right > left) {
            canvas.copy(background->barBlur, bar.width, { left - bar.x, y - bar.y, right - left, 1 }, { left, y });
        }
    }
}

}  // namespace

TaskbarLayout taskbar_layout(std::uint32_t screenWidth, std::uint32_t screenHeight,
                             const std::WindowInfo* windows, std::uint64_t windowCount) {
    TaskbarLayout layout = {};
    if (fullscreen_on_top(windows, windowCount)) {
        return layout;   // hidden under a fullscreen window: nothing to draw or hit
    }
    layout.bar = taskbar_bar_rect(screenWidth, screenHeight);
    // The launcher button and the search field (Figma "Screens · Shell",
    // 02 Desktop: 40x36 at 6, the 220x32 field 4 right of it).
    layout.start = { layout.bar.x + 6, layout.bar.y + (kTaskbarHeight - kStartSize) / 2, kStartWidth, kStartSize };
    layout.search = { layout.start.right() + 4, layout.bar.y + (kTaskbarHeight - kSearchHeight) / 2, kSearchWidth,
                      kSearchHeight };
    if (layout.search.right() > layout.bar.x + layout.bar.width / 3) {
        layout.search = {};   // a narrow screen: the button alone
    }
    // The tray (Figma 02 Desktop): the bell 6 from the right, the clock
    // (86 wide) 4 left of it, the status button (an icon a 26 px step:
    // network, volume, battery when there is one) 4 left of that; all 36
    // tall, 7 below the bar's top.
    const int trayY = layout.bar.y + 7;
    layout.bell = { layout.bar.right() - 6 - 36, trayY, 36, 36 };
    layout.clock = { layout.bell.x - 4 - 86, trayY, 86, 36 };
    const int statusIcons = 2 + (battery_present() ? 1 : 0);
    const int statusW = 10 + statusIcons * 16 + (statusIcons - 1) * 10 + 10;
    layout.network = { layout.clock.x - 4 - statusW, trayY, statusW, 36 };
    layout.sound = layout.network;

    for (int slot = 0; slot < kPinnedCount; ++slot) {
        if (taskbar_slot_present(slot)) {
            layout.tiles[layout.tileCount++] = { {}, slot, 0 };
        }
    }
    const int pinnedTiles = layout.tileCount;
    // Windows of other apps, oldest first (window ids only grow).
    for (std::uint64_t i = 0; i < windowCount; ++i) {
        if (!is_open(windows[i]) || pinned_slot_of(windows[i].title) >= 0) {
            continue;
        }
        if (layout.tileCount == kMaxTiles && windows[i].id > layout.tiles[kMaxTiles - 1].windowId) {
            continue;
        }
        int at = layout.tileCount < kMaxTiles ? layout.tileCount++ : kMaxTiles - 1;
        while (at > pinnedTiles && layout.tiles[at - 1].windowId > windows[i].id) {
            layout.tiles[at] = layout.tiles[at - 1];
            --at;
        }
        layout.tiles[at] = { {}, -1, windows[i].id };
    }

    const int total = layout.tileCount * kTileSize + (layout.tileCount - 1) * kTileGap;
    const int x0 = layout.bar.x + (layout.bar.width - total) / 2;
    for (int i = 0; i < layout.tileCount; ++i) {
        layout.tiles[i].rect = { x0 + i * (kTileSize + kTileGap), layout.bar.y + (kTaskbarHeight - kTileHeight) / 2,
                                 kTileSize, kTileHeight };
    }
    return layout;
}

TaskbarHit taskbar_hit(const TaskbarLayout& layout, int x, int y) {
    if (!layout.bar.contains(x, y)) {
        return { TaskbarHitKind::None, -1 };
    }
    if (layout.start.contains(x, y) || layout.search.contains(x, y)) {
        return { TaskbarHitKind::Start, -1 };
    }
    if (layout.network.contains(x, y)) {
        return { TaskbarHitKind::Sound, -1 };
    }
    if (layout.clock.contains(x, y)) {
        return { TaskbarHitKind::Clock, -1 };
    }
    if (layout.bell.contains(x, y)) {
        return { TaskbarHitKind::Bell, -1 };
    }
    for (int i = 0; i < layout.tileCount; ++i) {
        if (layout.tiles[i].rect.contains(x, y)) {
            return { TaskbarHitKind::Tile, i };
        }
    }
    return { TaskbarHitKind::Bar, -1 };
}

Rect taskbar_tooltip_rect(const TaskbarLayout& layout, int tile, const std::WindowInfo* windows,
                          std::uint64_t windowCount) {
    if (tile < 0 || tile >= layout.tileCount) {
        return { 0, 0, 0, 0 };
    }
    const TaskbarTile& t = layout.tiles[tile];
    const ui::Font& font = ui::theme().fontSmallMedium();
    const int width = font.width(tile_label(t, tile_window(t, windows, windowCount))) + 20;
    int x = t.rect.x + t.rect.width / 2 - width / 2;
    if (x < layout.bar.x) {
        x = layout.bar.x;
    }
    if (x + width > layout.bar.right()) {
        x = layout.bar.right() - width;
    }
    return { x, layout.bar.y - 8 - kTooltipHeight, width, kTooltipHeight };
}

bool taskbar_click(const TaskbarLayout& layout, int tile, const std::WindowInfo* windows, std::uint64_t windowCount) {
    if (tile < 0 || tile >= layout.tileCount) {
        return false;
    }
    const TaskbarTile& t = layout.tiles[tile];
    const std::WindowInfo* window = tile_window(t, windows, windowCount);
    if (!window) {
        if (t.slot >= 0 && !launch_taskbar_slot(t.slot)) {
            write_str("[graphics.compositor] FAIL spawn taskbar slot\n");
        }
        return false;
    }
    if (is_active(*window)) {
        std::compositor_control_window(window->id, std::WindowControlAction::Minimize);
    } else {
        std::compositor_focus_window(window->id);   // also brings a minimized one back
    }
    return true;
}

void draw_taskbar(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t windowCount,
                  const TaskbarAssets* assets, const DesktopBackground* background) {
    const ui::Theme& t = ui::theme();
    const TaskbarLayout layout = taskbar_layout(static_cast<std::uint32_t>(canvas.width()),
                                                static_cast<std::uint32_t>(canvas.height()), windows, windowCount);
    const Rect& bar = layout.bar;
    if (bar.empty()) {
        return;   // a fullscreen window is on top
    }

    draw_bar_backdrop(canvas, bar, background);
    canvas.fill_rounded(bar, kTaskbarRadius, t.taskbar);
    canvas.fill({ bar.x, bar.y, bar.width, 1 }, t.taskbarBorder);   // the hairline along its top

    // The launcher button (the Zandex mark; in the accent on a soft accent
    // tile while the launcher is open) and the search field that opens it.
    const bool launcherOpen = start_menu_open();
    if (launcherOpen) {
        canvas.fill_rounded(layout.start, kStartRadius, t.startButton);
    }
    if (assets) {
        const ui::Image& mark = launcherOpen ? assets->startMarkOpen : assets->startMark;
        if (mark.valid()) {
            canvas.image(mark, ui::Point { layout.start.x + (layout.start.width - kStartMarkSize) / 2,
                                           layout.start.y + (layout.start.height - kStartMarkSize) / 2 });
        }
    }
    // An update waits for the restart: a dot on the button, as on the bell.
    if (update_ready()) {
        canvas.fill_circle({ layout.start.x + layout.start.width - 7, layout.start.y + 7 }, 4, t.accent);
    }
    if (!layout.search.empty()) {
        canvas.fill_rounded(layout.search, t.radius, t.color("taskbar/search", t.subtle));
        if (assets && assets->search.valid()) {
            canvas.image(assets->search, ui::Point { layout.search.x + 12, layout.search.y + (kSearchHeight - 14) / 2 });
        }
        canvas.text({ layout.search.x + 34, layout.search.y, layout.search.width - 40, kSearchHeight },
                    "Search apps and files", t.font(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    }

    // App tiles, each icon in its app's colour: a running app has a short
    // bar under it; the focused one a raised tile and a 16x3 accent bar.
    for (int i = 0; i < layout.tileCount; ++i) {
        const TaskbarTile& tile = layout.tiles[i];
        const std::WindowInfo* window = tile_window(tile, windows, windowCount);
        const bool active = window && is_active(*window);
        if (active) {
            canvas.fill_rounded(tile.rect, kTileRadius, t.tileActive);
        } else if (i == gTaskbarHover) {
            canvas.fill_rounded(tile.rect, kTileRadius, t.tileHover);
        }
        const ui::Image* image = nullptr;
        if (assets) {
            const int icon = tile.slot >= 0 ? tile.slot : title_icon_index(window ? window->title : "");
            image = tile.slot >= 0 && assets->pinnedValid[tile.slot] ? &assets->pinned[tile.slot].pick(active)
                                                                      : &assets->apps[icon].pick(active);
        }
#ifdef ZANDEX_HOSTED
        if (tile.slot < 0 && window) {
            if (const ui::Image* own = hosted_window_icon(window->id)) image = own;
        }
#endif
        if (image && image->valid()) {
            canvas.image(*image, ui::Point { tile.rect.x + (tile.rect.width - kTileIconSize) / 2,
                                             tile.rect.y + 8 });
        }
        if (active) {
            canvas.fill_rounded({ tile.rect.x + (tile.rect.width - 16) / 2, tile.rect.bottom() - 3, 16, 3 }, 1,
                                t.accent);
        } else if (window) {
            canvas.fill_rounded({ tile.rect.x + (tile.rect.width - 6) / 2, tile.rect.bottom() - 3, 6, 3 }, 1,
                                t.running);
        }
    }

    // Tray: the status button (its icons 26 apart; it opens the tray popup
    // and is marked while that is open), the clock, the bell.
    const Rect& status = layout.network;
    if (gSoundPopup) {
        canvas.fill_rounded(status, t.radius, t.tileActive);
    } else if (gTrayHover == TrayHover::Status) {
        canvas.fill_rounded(status, t.radius, t.tileHover);
    }
    if (assets) {
        draw_capture_tray(canvas, layout);
        int x = status.x + 10;
        auto icon = [&](const ui::Image& image) {
            if (image.valid()) canvas.image(image, ui::Point { x, status.y + 10 });
            x += 26;
        };
        icon((gNetworkOnline ? assets->network : assets->networkOff).pick(gSoundPopup));
        if (const IconPair* sound = sound_tray_icon(assets, sound_state())) icon(sound->pick(gSoundPopup));
        if (battery_present()) icon(assets->battery.pick(gSoundPopup));
    }
    // Local time (the zone and clock style in Settings › Date & time).
    const std::int64_t local = std::tz::local_now();
    const std::Time::DateTime now = std::Time::from_unix(static_cast<std::uint64_t>(local));
    struct { char value[16]; } timeText = {};
    std::tz::clock_text(timeText.value, sizeof(timeText.value), local, false);
    char dateText[24] = {};
    format_date(now, dateText, sizeof(dateText));
    // The clock in the figures' face: the time (JetBrains Mono Medium 13)
    // over the date (Regular 11), right-aligned 10 inside its box.
    const Rect& clock = layout.clock;
    const bool centre = notify_center_open();
    if (centre) canvas.fill_rounded(clock, t.radius, t.selection);
    else if (gTrayHover == TrayHover::Clock) canvas.fill_rounded(clock, t.radius, t.tileHover);
    canvas.text({ clock.x, clock.y + 2, clock.width - 10, 16 }, timeText.value, mono_medium(), t.text,
                ui::AlignRight | ui::AlignMiddle);
    canvas.text({ clock.x, clock.y + 18, clock.width - 10, 16 }, dateText, mono_small(), t.textDim,
                ui::AlignRight | ui::AlignMiddle);
    // The bell (in the deep accent on the selection while the centre is
    // open) and its badge while something is unread.
    if (centre) canvas.fill_rounded(layout.bell, t.radius, t.selection);
    else if (gTrayHover == TrayHover::Bell) canvas.fill_rounded(layout.bell, t.radius, t.tileHover);
    if (assets) {
        const ui::Image& bell = centre ? assets->bellOn : assets->bell;
        if (bell.valid()) canvas.image(bell, ui::Point { layout.bell.x + 10, layout.bell.y + 10 });
    }
    if (notify_unread() > 0) {
        canvas.fill_circle({ layout.bell.x + 26, layout.bell.y + 12 }, 4, t.accent);
    }

    // The hovered tile's tooltip.
    if (gTaskbarHover >= 0 && gTaskbarHover < layout.tileCount) {
        const TaskbarTile& tile = layout.tiles[gTaskbarHover];
        const Rect tip = taskbar_tooltip_rect(layout, gTaskbarHover, windows, windowCount);
        canvas.fill_rounded(tip, t.radius, t.tooltip);
        canvas.text(tip, tile_label(tile, tile_window(tile, windows, windowCount)), t.fontSmallMedium(), t.tooltipText,
                    ui::AlignCenter | ui::AlignMiddle);
    }
    if (gSoundPopup) {
        Motion m;
        if (motion_popup(MotionPopup::Sound, &m)) {
            draw_moving_popup(canvas, sound_popup_layout(layout).card, t.cardRadius, m,
                              [&](ui::Canvas& c) { draw_sound_popup(c, layout, assets); });
        } else {
            draw_sound_popup(canvas, layout, assets);
        }
    }
    draw_notify_center(canvas, layout);
    draw_capture_popup(canvas, layout);
}

// What lies over the windows: the menus, the taskbar, the popups.
static void draw_over_windows(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t windowCount,
                              SurfaceCacheEntry* cache, const DesktopBackground* background, const TaskbarAssets* taskbar) {
    draw_snap(canvas);
    draw_desktop_menus(canvas);
    draw_switcher(canvas, windows, windowCount, cache, taskbar);   // under the bar, over the windows
    draw_taskbar(canvas, windows, windowCount, taskbar, background);
    const std::uint32_t w = static_cast<std::uint32_t>(canvas.width()), h = static_cast<std::uint32_t>(canvas.height());
    if (start_menu_open()) {
        const TaskbarLayout layout = taskbar_layout(w, h, windows, windowCount);
        Motion m;
        if (motion_popup(MotionPopup::Start, &m)) {
            draw_moving_popup(canvas, start_menu_rect(layout, w, h), ui::theme().windowRadius, m,
                              [&](ui::Canvas& c) { draw_start_menu(c, layout, w, h); });
        } else {
            draw_start_menu(canvas, layout, w, h);
        }
    }
    if (clipboard_popup_open()) {
        const TaskbarLayout layout = taskbar_layout(w, h, windows, windowCount);
        Motion m;
        if (motion_popup(MotionPopup::Clipboard, &m)) {
            draw_moving_popup(canvas, clipboard_popup_rect(layout, w, h), ui::theme().cardRadius, m,
                              [&](ui::Canvas& c) { draw_clipboard_popup(c, layout, w, h); });
        } else {
            draw_clipboard_popup(canvas, layout, w, h);
        }
    }
    // Closed popups fading out, over everything.
    MotionGhost ghost;
    for (int g = 0; g < motion_ghost_count(); ++g) {
        if (motion_ghost(g, &ghost) && !ghost.window) {
            draw_ghost_picture(canvas, ghost.rect, ghost.radius, ghost.pixels, ghost.motion);
        }
    }
    // "Allow X to see your screen?", over everything.
    draw_capture_recording_bar(canvas);
    {
        const TaskbarLayout bar = taskbar_layout(w, h, windows, windowCount);
        draw_overlays(canvas, bar.bar.height > 0 ? bar.bar.y : static_cast<int>(h));
    }
    draw_power_dialog(canvas, w, h);
    draw_capture_prompt(canvas, w, h);
    // Accessibility › Flash the screen for alerts: a moment of white.
    if (gFlashUntil) canvas.fill({ 0, 0, static_cast<int>(w), static_cast<int>(h) }, ui::Color { 255, 255, 255, 140 });
}

#ifdef ZANDEX_HOSTED
void draw_desktop_layer(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t windowCount,
                        const DesktopBackground* background) {
    draw_background(canvas, background);
    const TaskbarLayout bar = taskbar_layout(static_cast<std::uint32_t>(canvas.width()),
                                             static_cast<std::uint32_t>(canvas.height()), windows, windowCount);
    draw_desktop_icons(canvas, bar.bar.height > 0 ? bar.bar.y : canvas.height());
}

void draw_overlay_layer(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t windowCount,
                        SurfaceCacheEntry* cache, const DesktopBackground* background, const TaskbarAssets* taskbar) {
    draw_over_windows(canvas, windows, windowCount, cache, background, taskbar);
}
#endif

// Everything the canvas's clip covers: wallpaper, the windows that reach
// into it (bottom to top), the taskbar.
static void draw_scene(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t windowCount,
                       SurfaceCacheEntry* cache, const DesktopBackground* background,
                       const TaskbarAssets* taskbar, const WindowControlAssets* controls) {
    if (greeter_active()) {
        draw_greeter(canvas, background);   // the sign-in or lock screen, over nothing else
        MotionGhost boot;                   // (the boot screen fading out over it)
        for (int g = 0; g < motion_ghost_count(); ++g) {
            if (motion_ghost(g, &boot) && !boot.window && boot.popup == MotionPopup::Boot) {
                draw_ghost_picture(canvas, boot.rect, boot.radius, boot.pixels, boot.motion);
            }
        }
        return;
    }
    const std::uint64_t redrawStart = std::gettime();
    std::uint64_t phaseStart = std::gettime();
    draw_background(canvas, background);
    {
        const TaskbarLayout bar = taskbar_layout(static_cast<std::uint32_t>(canvas.width()),
                                                 static_cast<std::uint32_t>(canvas.height()), windows, windowCount);
        draw_desktop_icons(canvas, bar.bar.height > 0 ? bar.bar.y : canvas.height());
    }
    add_elapsed(phaseStart, &gTiming.backgroundMs);

    const Rect clip = canvas.clip();
    for (std::uint64_t i = 0; i < windowCount; ++i) {
        // (a minimized one still moving goes over the others, below)
        if (!is_window_visible(windows[i]) || motion_hides(windows[i])) {
            continue;
        }
        Motion motion;
        if (motion_window(windows[i], &motion)) {
            draw_moving_window(canvas, windows[i], find_surface_cache(cache, windows[i].surfaceID), controls, motion);
            continue;
        }

        const Rect frame = window_damage_rect(windows[i]);
        if (frame.intersect(clip).empty()) {
            continue;
        }
        phaseStart = std::gettime();
        draw_window_frame(canvas, windows[i], controls);
        add_elapsed(phaseStart, &gTiming.windowFrameMs);
        phaseStart = std::gettime();
        blit_window_surface(canvas, windows[i], find_surface_cache(cache, windows[i].surfaceID));
        add_elapsed(phaseStart, &gTiming.surfaceBlitMs);
    }

    // Windows on their way to the taskbar and closed ones fading out, over
    // the others.
    for (std::uint64_t i = 0; i < windowCount; ++i) {
        Motion motion;
        if (motion_draws_hidden(windows[i]) && motion_window(windows[i], &motion)) {
            draw_moving_window(canvas, windows[i], find_surface_cache(cache, windows[i].surfaceID), controls, motion);
        }
    }
    MotionGhost ghost;
    for (int g = 0; g < motion_ghost_count(); ++g) {
        if (motion_ghost(g, &ghost) && ghost.window) {
            draw_ghost_picture(canvas, ghost.rect, ghost.radius, ghost.pixels, ghost.motion);
        }
    }

    draw_over_windows(canvas, windows, windowCount, cache, background, taskbar);
    add_elapsed(redrawStart, &gTiming.sceneRedrawMs);
}

void redraw_scene(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t windowCount,
                  SurfaceCacheEntry* cache, const DesktopBackground* background,
                  const TaskbarAssets* taskbar, const WindowControlAssets* controls) {
    draw_scene(canvas, windows, windowCount, cache, background, taskbar, controls);
    apply_display_filter(canvas);
}

void redraw_scene_rect(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t windowCount,
                       SurfaceCacheEntry* cache, const DesktopBackground* background,
                       const Rect& dirty, const TaskbarAssets* taskbar, const WindowControlAssets* controls) {
    ui::Canvas clipped = canvas.clipped(dirty);
    if (clipped.clip().empty()) {
        return;
    }
    draw_scene(clipped, windows, windowCount, cache, background, taskbar, controls);
    apply_display_filter(clipped);
}
