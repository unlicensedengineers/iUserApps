// Snap layouts (Figma "Screens · Shell", 08 Snap layouts): with the pointer
// on a window's maximize button, a card under it offers four layouts
// (halves, two thirds and a third, thirds, quarters); a zone clicked puts
// the window there, in the work area (8 from the edges, above the bar).
#include "common.hpp"

namespace {

std::uint64_t gWindow = 0;   // the window the card is for, 0: none
int gZone = -1;              // layout * 4 + zone under the pointer
Rect gCard = {};

struct Zone { float x, y, w, h; };
const Zone kLayouts[4][4] = {
    { { 0, 0, 0.5f, 1 }, { 0.5f, 0, 0.5f, 1 } },
    { { 0, 0, 2.0f / 3, 1 }, { 2.0f / 3, 0, 1.0f / 3, 1 } },
    { { 0, 0, 1.0f / 3, 1 }, { 1.0f / 3, 0, 1.0f / 3, 1 }, { 2.0f / 3, 0, 1.0f / 3, 1 } },
    { { 0, 0, 0.5f, 0.5f }, { 0.5f, 0, 0.5f, 0.5f }, { 0, 0.5f, 0.5f, 0.5f }, { 0.5f, 0.5f, 0.5f, 0.5f } },
};
const int kZones[4] = { 2, 2, 3, 4 };

Rect card_for(const std::WindowInfo& w) {
    const Rect frame = { w.x, w.y, frame_width(w), frame_height(w) };
    return { frame.right() - 4 - 360, w.y + kTitleBarHeight, 360, 104 };
}
Rect layout_rect(const Rect& c, int l) { return { c.x + 13 + l * 86, c.y + 39, 76, 52 }; }
// A zone inside its layout's 70 x 46 (3 in, 3 apart).
Rect zone_rect(const Rect& c, int l, int z) {
    const Rect r = layout_rect(c, l);
    const Zone& f = kLayouts[l][z];
    const int x0 = r.x + 3 + static_cast<int>(f.x * 73 + 0.5f), x1 = r.x + 3 + static_cast<int>((f.x + f.w) * 73 + 0.5f) - 3;
    const int y0 = r.y + 3 + static_cast<int>(f.y * 49 + 0.5f), y1 = r.y + 3 + static_cast<int>((f.y + f.h) * 49 + 0.5f) - 3;
    return { x0, y0, x1 - x0, y1 - y0 };
}

const std::WindowInfo* window_of(std::uint64_t id, const std::WindowInfo* windows, std::uint64_t count) {
    for (std::uint64_t i = 0; i < count; ++i) {
        if (windows[i].id == id) return &windows[i];
    }
    return nullptr;
}

}  // namespace

bool snap_open() { return gWindow != 0; }

// Follows the pointer: the card opens on a maximize button and stays while
// the pointer is on the button or the card. *dirty grows by what changed.
void snap_hover(const std::WindowInfo* windows, std::uint64_t count, int x, int y, int hoverWindowControl,
                std::uint64_t hoverWindow, Rect* dirty) {
    const Rect before = gCard;
    const int zoneBefore = gZone;
    if (hoverWindowControl == kControlMaximize && hoverWindow != 0) {
        if (const std::WindowInfo* w = window_of(hoverWindow, windows, count)) {
            if ((w->state & std::WindowStateMaximized) == 0) {
                gWindow = hoverWindow;
                gCard = card_for(*w);
            }
        }
    } else if (gWindow != 0 && !gCard.contains(x, y)) {
        gWindow = 0;
        gCard = {};
    }
    gZone = -1;
    if (gWindow != 0) {
        for (int l = 0; l < 4 && gZone < 0; ++l) {
            for (int z = 0; z < kZones[l]; ++z) {
                if (zone_rect(gCard, l, z).contains(x, y)) { gZone = l * 4 + z; break; }
            }
        }
    }
    if (dirty && (before.x != gCard.x || before.y != gCard.y || before.width != gCard.width || zoneBefore != gZone)) {
        *dirty = dirty->unite(before).unite(gCard);
    }
}

// A press: on a zone, the window goes there. True when it took the press.
bool snap_press(const std::WindowInfo* windows, std::uint64_t count, int x, int y, int screenW, int barY, Rect* dirty) {
    if (gWindow == 0 || !gCard.contains(x, y)) return false;
    if (gZone >= 0) {
        const std::WindowInfo* w = window_of(gWindow, windows, count);
        const Zone& f = kLayouts[gZone / 4][gZone % 4];
        // The work area: 8 from the screen's edges and the bar; 2 between.
        const Rect work = { 8, 8, screenW - 16, barY - 16 };
        int x0 = work.x + static_cast<int>(f.x * work.width + 0.5f);
        int x1 = work.x + static_cast<int>((f.x + f.w) * work.width + 0.5f);
        int y0 = work.y + static_cast<int>(f.y * work.height + 0.5f);
        int y1 = work.y + static_cast<int>((f.y + f.h) * work.height + 0.5f);
        if (f.x > 0) x0 += 1;
        if (f.x + f.w < 0.999f) x1 -= 1;
        if (f.y > 0) y0 += 1;
        if (f.y + f.h < 0.999f) y1 -= 1;
        if (w) {
            std::compositor_move_window(w->id, x0, y0);
            std::compositor_resize_window(w->id, (x1 - x0) - 2 * kBorder, (y1 - y0) - kTitleBarHeight - kBorder);
            std::compositor_focus_window(w->id);
        }
        if (dirty) *dirty = { 0, 0, 1 << 15, 1 << 15 };
    }
    gWindow = 0;
    gCard = {};
    gZone = -1;
    return true;
}

void draw_snap(ui::Canvas& canvas) {
    if (gWindow == 0) return;
    const ui::Theme& t = ui::theme();
    const ui::Color ink = t.color("text/primary", t.text);
    draw_drop_shadow(canvas, gCard, 12, 56, 24, t.shadow, 0.14f);
    draw_drop_shadow(canvas, gCard, 12, 6, 2, t.shadow, 0.08f);
    canvas.fill_rounded(gCard, 12, t.color("overlay/bg", t.window));
    canvas.frame(gCard, t.color("overlay/border", t.border), 1, 12);
    canvas.text({ gCard.x + 13, gCard.y + 13, 200, 16 }, "Snap layouts", t.fontSmallMedium(), t.color("text/strong", t.text),
                ui::AlignLeft | ui::AlignMiddle);
    for (int l = 0; l < 4; ++l) {
        canvas.frame(layout_rect(gCard, l), t.border, 1, 6);
        for (int z = 0; z < kZones[l]; ++z) {
            canvas.fill_rounded(zone_rect(gCard, l, z), 3, gZone == l * 4 + z ? t.accent : t.subtle);
        }
    }
}
