// Overlays (Figma "Screens · Shell", 11 Volume overlay & low battery): the
// volume pill over the bar after the volume keys or the wheel, and the
// banner a new notification shows at the top right (unless Do not disturb
// is on or the centre is open). Both go away by themselves.
#include "common.hpp"

#include <ui/notify.hpp>

namespace {

std::uint64_t gVolumeUntil = 0;
std::uint64_t gBannerUntil = 0;
std::int32_t gSeenSeq = -1;
char gLastId[24] = {};
bool gPrimed = false;
struct Banner {
    char id[24], app[64], icon[48], title[96], body[184], status[48], action[48], run[64];
} gBanner = {};

std::uint64_t now() { return std::Time::uptime_milliseconds(); }

void key(char* out, std::size_t size, const char* rest) {
    ui::notify_key(out, static_cast<unsigned>(size), rest, session_user()[0] ? session_user() : nullptr);
}
void field(const char* name, char* out, std::size_t size) {
    char rest[64] = {};
    append_text(rest, sizeof(rest), gBanner.id);
    append_text(rest, sizeof(rest), ".");
    append_text(rest, sizeof(rest), name);
    char k[128];
    key(k, sizeof(k), rest);
    if (is_get(k, out, static_cast<std::uint32_t>(size)) <= 0) out[0] = 0;
}
bool plain(const char* text, bool spaces) {
    int n = 0;
    for (const char* p = text; *p; ++p, ++n) {
        const char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || (spaces && ((c >= 'A' && c <= 'Z') || c == ' '))) ||
            n >= 32) {
            return false;
        }
    }
    return n > 0;
}

int wrap_lines(const char* text, const ui::Font& font, int width, const char** starts, int maxLines) {
    int lines = 0;
    const char* p = text;
    while (*p && lines < maxLines) {
        starts[lines++] = p;
        const char* end = p;
        const char* scan = p;
        while (*scan) {
            const char* w = scan;
            while (*w && *w != ' ') ++w;
            if (end != p && font.width(p, static_cast<std::size_t>(w - p)) > width) break;
            end = w;
            scan = *w ? w + 1 : w;
        }
        p = end;
        while (*p == ' ') ++p;
    }
    starts[lines] = p;
    return lines;
}

Rect banner_rect(int w) {
    const char* starts[5];
    const int lines = gBanner.body[0] ? wrap_lines(gBanner.body, ui::theme().font(), 306, starts, 4) : 0;
    const int h = 14 + 22 + (lines ? 4 + lines * 20 : 0) + 8 + 28 + 14;
    return { w - 16 - 378, 16, 378, h };
}
Rect primary_button(const Rect& b) {
    if (!gBanner.action[0]) return {};
    return { b.x + 58, b.bottom() - 14 - 28, ui::theme().fontMedium().width(gBanner.action) + 24, 28 };
}
Rect dismiss_button(const Rect& b) {
    const Rect p = primary_button(b);
    const int x = p.width ? p.right() + 8 : b.x + 58;
    return { x, b.bottom() - 14 - 28, ui::theme().fontMedium().width("Dismiss") + 26, 28 };
}

}  // namespace

void volume_overlay_show() { gVolumeUntil = now() + 1500; }

bool overlays_ticking() { return gVolumeUntil > now() || gBannerUntil > now(); }

// Each pass: a new notification starts the banner; ones past their time go.
void overlays_update(bool* dirty) {
    const std::uint64_t t = now();
    if (gVolumeUntil && t >= gVolumeUntil) {
        gVolumeUntil = 0;
        *dirty = true;
    }
    if (gBannerUntil && t >= gBannerUntil) {
        gBannerUntil = 0;
        *dirty = true;
    }
    if (gFlashUntil && t >= gFlashUntil) {
        gFlashUntil = 0;
        *dirty = true;
    }
    if (greeter_active()) return;
    const std::int32_t seq = is_sequence();
    if (seq == gSeenSeq) return;
    gSeenSeq = seq;
    // Night light and brightness as Settings or Quick settings left them.
    const bool nightBefore = gNightLight;
    const int brightnessBefore = gBrightness;
    load_display_settings();
    if (gNightLight != nightBefore || gBrightness != brightnessBefore) *dirty = true;
    char k[128];
    key(k, sizeof(k), "ids.0");
    char id[24] = {};
    if (is_get(k, id, sizeof(id)) <= 0) id[0] = 0;
    if (!gPrimed) {   // what was there before signing in is not new
        gPrimed = true;
        std::memcpy(gLastId, id, sizeof(gLastId));
        return;
    }
    if (!id[0] || std::strcmp(id, gLastId) == 0) return;
    std::memcpy(gLastId, id, sizeof(gLastId));
    char dndKey[96];
    user_key(dndKey, sizeof(dndKey), "notifications.dnd");
    if (is_get_int(dndKey, 0) != 0 || notify_center_open()) return;
    // Privacy & security › Notifications: off, no banners (the centre keeps them).
    char bannersKey[96];
    user_key(bannersKey, sizeof(bannersKey), "notifications.banners");
    if (is_get_int(bannersKey, 1) == 0) return;
    gBanner = {};
    std::memcpy(gBanner.id, id, sizeof(gBanner.id));
    field("app", gBanner.app, sizeof(gBanner.app));
    field("icon", gBanner.icon, sizeof(gBanner.icon));
    field("title", gBanner.title, sizeof(gBanner.title));
    field("body", gBanner.body, sizeof(gBanner.body));
    field("status", gBanner.status, sizeof(gBanner.status));
    field("action", gBanner.action, sizeof(gBanner.action));
    field("run", gBanner.run, sizeof(gBanner.run));
    if (!plain(gBanner.icon, false)) gBanner.icon[0] = 0;
    if (!plain(gBanner.run, true)) gBanner.run[0] = 0;
    if (!gBanner.run[0]) gBanner.action[0] = 0;
    gBannerUntil = t + 6000;
    {
        char flashKey[96];
        user_key(flashKey, sizeof(flashKey), "accessibility.flash");
        if (is_get_int(flashKey, 0) != 0) gFlashUntil = t + 180;
    }
    *dirty = true;
}

// A press on the banner: its button, Dismiss, or anywhere on it to keep it.
bool overlays_press(int x, int y, int screenW) {
    if (!gBannerUntil) return false;
    const Rect b = banner_rect(screenW);
    if (!b.contains(x, y)) return false;
    if (primary_button(b).contains(x, y) && gBanner.run[0]) launch_app_bundle(gBanner.run);
    gBannerUntil = 0;
    return true;
}

void draw_overlays(ui::Canvas& canvas, int barY) {
    const ui::Theme& t = ui::theme();
    const ui::Color ink = t.color("text/primary", t.text);
    const ui::Color strong = t.color("text/strong", t.text);
    const int w = canvas.width();
    if (gVolumeUntil) {
        const SoundState s = sound_state();
        const Rect pill = { (w - 338) / 2, barY - 25 - 48, 338, 48 };
        draw_drop_shadow(canvas, pill, 12, 24, 8, t.shadow, 0.12f);
        canvas.fill_rounded(pill, 12, t.color("overlay/bg", t.window));
        canvas.frame(pill, t.color("overlay/border", t.border), 1, 12);
        const int which = !s.available || s.muted || s.volume == 0 ? 0 : s.volume < 50 ? 1 : 2;
        static const char* const kIcons[3] = { "volume-x", "volume-1", "volume" };
        const ui::Image& icon = named_line_icon(kIcons[which], 18, ink);
        if (icon.valid()) canvas.image(icon, ui::Point { pill.x + 18, pill.y + 15 });
        const Rect track = { pill.x + 52, pill.y + 22, 230, 4 };
        canvas.fill_rounded(track, 2, t.subtle);
        const int v = s.available && !s.muted ? static_cast<int>(s.volume) : 0;
        if (v > 0) canvas.fill_rounded({ track.x, track.y, track.width * v / 100, 4 }, 2, t.accent);
        char text[6] = {};
        int n = 0;
        if (v >= 100) text[n++] = '1';
        if (v >= 10) text[n++] = static_cast<char>('0' + (v / 10) % 10);
        text[n++] = static_cast<char>('0' + v % 10);
        text[n++] = '%';
        canvas.text({ pill.right() - 18 - 40, pill.y + 16, 40, 16 }, text, mono_medium(), ink, ui::AlignRight | ui::AlignMiddle);
    }
    if (gBannerUntil) {
        const Rect b = banner_rect(w);
        draw_drop_shadow(canvas, b, 12, 24, 8, t.shadow, 0.12f);
        canvas.fill_rounded(b, 12, t.color("overlay/bg", t.window));
        canvas.frame(b, t.color("overlay/border", t.border), 1, 12);
        const bool warn = gBanner.status[0] != 0;
        const Rect tile = { b.x + 14, b.y + 14, 32, 32 };
        canvas.fill_rounded(tile, 8, warn ? t.dangerSoft : t.subtle);
        const ui::Image& icon = named_line_icon(gBanner.icon[0] ? gBanner.icon : "bell", 16, warn ? t.danger : strong);
        if (icon.valid()) canvas.image(icon, ui::Point { tile.x + 8, tile.y + 8 });
        int titleW = 306;
        if (warn) {
            const int cw = 22 + t.fontSmallMedium().width(gBanner.status) + 8;
            const Rect chip = { b.right() - 14 - cw, b.y + 14, cw, 22 };
            canvas.fill_rounded(chip, 4, t.dangerSoft);
            const ui::Image& alert = named_line_icon("alert", 14, t.danger);
            if (alert.valid()) canvas.image(alert, ui::Point { chip.x + 6, chip.y + 4 });
            canvas.text({ chip.x + 22, chip.y + 3, cw - 24, 16 }, gBanner.status, t.fontSmallMedium(), t.danger,
                        ui::AlignLeft | ui::AlignMiddle);
            titleW = chip.x - 8 - (b.x + 58);
        }
        canvas.text({ b.x + 58, b.y + 15, titleW, 20 }, gBanner.title, semi13_font(), ink, ui::AlignLeft | ui::AlignMiddle);
        const char* starts[5];
        const int lines = gBanner.body[0] ? wrap_lines(gBanner.body, t.font(), 306, starts, 4) : 0;
        for (int i = 0; i < lines; ++i) {
            char line[184] = {};
            const std::size_t len = static_cast<std::size_t>(starts[i + 1] - starts[i]);
            for (std::size_t k = 0; k < len && k + 1 < sizeof(line); ++k) line[k] = starts[i][k];
            canvas.text({ b.x + 58, b.y + 40 + i * 20, 306, 20 }, line, t.font(), strong, ui::AlignLeft | ui::AlignMiddle);
        }
        const Rect p = primary_button(b);
        if (p.width) {
            canvas.fill_rounded(p, t.radius, t.accent);
            canvas.text(p, gBanner.action, t.fontMedium(), t.accentText, ui::AlignCenter | ui::AlignMiddle);
        }
        const Rect d = dismiss_button(b);
        canvas.fill_rounded(d, t.radius, t.subtle);
        canvas.frame(d, t.border, 1, t.radius);
        canvas.text(d, "Dismiss", t.fontMedium(), ink, ui::AlignCenter | ui::AlignMiddle);
    }
}
