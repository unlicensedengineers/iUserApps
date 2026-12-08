// Welcome (/bin/welcome): the first start of a new account (Figma "Screens ·
// Setup & sign-in", 07-09), opened by the greeter after the account it just
// made signs in. Full screen: the wallpaper and a card: Welcome (what to
// know), Light or dark (applied at once: ~/.config/theme.json, as Settings
// writes it), Your privacy (kept in the settings store as user.NAME.privacy.*
// and user.NAME.updates.overnight; nothing reads them yet, and the card says
// so). "Skip setup" leaves everything as it is.
#include <cstdint.hpp>
#include <cstring.hpp>
#include <fcntl.h>
#include <stdlib.h>
#include <instantos/accounts.h>
#include <instantos/paths.h>
#include <instantos/settings.h>
#include <syscall.hpp>
#include <ui/controls.hpp>
#include <ui/graphics.hpp>
#include <ui/shadow.hpp>
#include <ui/theme.hpp>
#include <ui/wallpaper.hpp>
#include <ui/window.hpp>

namespace welcome {

using ui::Color;
using ui::Rect;

constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);

void copy(char* out, std::size_t size, const char* text) {
    std::size_t n = 0;
    for (; text && text[n] && n + 1 < size; ++n) out[n] = text[n];
    out[n] = 0;
}

void append(char* out, std::size_t size, const char* text) {
    std::size_t n = 0;
    while (n < size && out[n]) ++n;
    for (std::size_t i = 0; text && text[i] && n + 1 < size; ++i) out[n++] = text[i];
    if (n < size) out[n] = 0;
}

// ---- icons -----------------------------------------------------------------

struct CachedIcon {
    char name[32];
    Color color;
    int size;
    ui::Image image;
    bool loaded;
};
CachedIcon gIcons[32];
int gIconCount = 0;

const ui::Image* icon(const char* name, Color color, int size) {
    for (int i = 0; i < gIconCount; ++i) {
        CachedIcon& c = gIcons[i];
        if (c.size == size && c.color == color && std::strcmp(c.name, name) == 0) return c.loaded ? &c.image : nullptr;
    }
    if (gIconCount >= 32) return nullptr;
    CachedIcon& c = gIcons[gIconCount++];
    copy(c.name, sizeof(c.name), name);
    c.color = color;
    c.size = size;
    char path[128] = INSTANTOS_ICONS_DIR;
    append(path, sizeof(path), name);
    append(path, sizeof(path), ".svg");
    c.loaded = c.image.load_svg(path, size, size);
    if (c.loaded) c.image.tint(color);
    return c.loaded ? &c.image : nullptr;
}

void draw_icon(ui::Canvas& canvas, const char* name, int x, int y, int size, Color color) {
    if (const ui::Image* image = icon(name, color, size)) canvas.image(*image, ui::Point{ x, y });
}

// ---- the choices -------------------------------------------------------------

const char* home_dir() {
    const char* home = getenv("HOME");
    return home && *home ? home : "/root";
}

// ~/.config/theme.json with the mode, as Settings › Appearance writes it (the
// desktop and every window follow the file).
bool save_mode(bool dark) {
    char path[200];
    copy(path, sizeof(path), home_dir());
    append(path, sizeof(path), "/.config");
    std::mkdir(path);
    append(path, sizeof(path), "/theme.json");
    char text[96] = "{ \"theme\": \"";
    append(text, sizeof(text), ui::theme().name());
    append(text, sizeof(text), dark ? "\", \"mode\": \"dark\" }\n" : "\", \"mode\": \"light\" }\n");
    const std::FileHandle f = std::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f == fail) return false;
    std::write(f, text, std::strlen(text));
    std::close(f);
    return true;
}

// "user.maya.KEY" (the account's own keys, as Settings names them).
void user_key(char* out, std::size_t size, const char* key) {
    ac_account me = {};
    out[0] = 0;
    if (ac_me(&me) == 0 && me.uid != 0) {
        append(out, size, "user.");
        append(out, size, me.name);
        append(out, size, ".");
    }
    append(out, size, key);
}

struct Privacy {
    const char* icon;
    const char* title;
    const char* note;
    const char* key;
};
constexpr Privacy kPrivacy[4] = {
    { "activity", "Send crash reports", "Stack traces only. No files, no names.", "privacy.crash-reports" },
    { "map-pin", "Location for time zone and weather", "Uses Wi-Fi nearby, not GPS", "privacy.location" },
    { "refresh", "Install security updates overnight", "Restarts only if nothing is open", "updates.overnight" },
    { "globe", "Show tips from zandex.org", "Once a week at most", "privacy.tips" },
};

// ---- the window ----------------------------------------------------------------

constexpr int kCardW = 720;

class WelcomeApp : public ui::Window {
protected:
    void on_create() override;
    void on_size(ui::Size) override { layout(); }
    void on_paint(ui::Canvas& canvas, const Rect& dirty) override;
    void on_mouse_down(const ui::MouseEvent& mouse) override;
    void on_mouse_move(const ui::MouseEvent& mouse) override;
    void on_theme_changed() override;

private:
    int card_height() const { return page_ == 0 ? 604 : page_ == 1 ? 507 : 514; }
    int footer_y() const { return card_height() - 66; }
    Rect at(int x, int y, int w, int h) const { return { card_.x + x, card_.y + y, w, h }; }
    void layout();
    void show(int page);
    void finish();
    void paint_head(ui::Canvas& c, const char* title, const char* subtitle);
    void paint_welcome(ui::Canvas& c);
    void paint_look(ui::Canvas& c);
    void paint_privacy(ui::Canvas& c);
    void paint_preview(ui::Canvas& c, const Rect& r, int kind, bool enabled);
    Rect option_rect(int i) const { return at(27 + i * 228, 160, 212, 175); }
    Rect privacy_row(int i) const { return at(48, 160 + i * 59, 624, 59); }

    ui::Font title_;   // Inter Semi Bold 22
    ui::Image wall_;
    int wallW_ = 0, wallH_ = 0;
    bool wallDark_ = false;
    Rect card_ = {};
    int page_ = 0;
    int hover_ = -1;
    bool dark_ = false;
    bool privacy_[4] = {};
    char first_[64] = {};

    ui::Button skip_{ this, "Skip setup" };
    ui::Button back_{ this, "Back" };
    ui::Button next_{ this, "Let\xE2\x80\x99s go" };
};

void WelcomeApp::on_create() {
    title_.load(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 22);
    dark_ = ui::theme().dark;
    ac_account me = {};
    if (ac_me(&me) == 0) {
        // The first word of the name: "Maya".
        const char* name = me.display_name[0] ? me.display_name : me.name;
        std::size_t n = 0;
        while (name[n] && name[n] != ' ' && n + 1 < sizeof(first_)) {
            first_[n] = name[n];
            ++n;
        }
        first_[n] = 0;
    }
    // What was chosen before, if anything (a second run).
    for (int i = 0; i < 4; ++i) {
        char key[96];
        user_key(key, sizeof(key), kPrivacy[i].key);
        char value[8] = {};
        privacy_[i] = is_get(key, value, sizeof(value)) > 0 && value[0] == '1';
    }
    skip_.set_style(ui::Button::Style::Ghost);
    next_.set_style(ui::Button::Style::Primary);
    skip_.on_click = [this] { close(); };
    back_.on_click = [this] { show(page_ - 1); };
    next_.on_click = [this] {
        if (page_ < 2) show(page_ + 1);
        else finish();
    };
    set_fullscreen(true);
    show(0);
}

void WelcomeApp::on_theme_changed() {
    wallW_ = 0;
    for (int i = 0; i < gIconCount; ++i) gIcons[i].image.reset();
    gIconCount = 0;
    show(page_);
}

void WelcomeApp::show(int page) {
    page_ = page < 0 ? 0 : page;
    hover_ = -1;
    const ui::Theme& t = ui::theme();
    skip_.set_visible(page_ == 0);
    back_.set_visible(page_ > 0);
    back_.set_icon(icon("arrow-left", t.text, 16));
    next_.set_text(page_ == 0 ? "Let\xE2\x80\x99s go" : page_ == 1 ? "Continue" : "Finish");
    next_.set_icon(icon(page_ == 2 ? "check" : "arrow-right", t.accentText, 16));
    set_default_button(&next_);
    layout();
}

void WelcomeApp::layout() {
    const ui::Size size = client_size();
    const int h = card_height();
    card_ = { (size.width - kCardW) / 2, (size.height - h) / 2, kCardW, h };
    const ui::Font& f = ui::theme().fontMedium();
    const int fy = footer_y() + 17;
    skip_.set_bounds(at(24, fy, f.width("Skip setup") + 26, 32));
    back_.set_bounds(at(24, fy, f.width("Back") + 52, 32));
    const int nextW = f.width(next_.text()) + 52;
    next_.set_bounds(at(kCardW - 24 - nextW, fy, nextW, 32));
    invalidate();
}

void WelcomeApp::finish() {
    for (int i = 0; i < 4; ++i) {
        char key[96];
        user_key(key, sizeof(key), kPrivacy[i].key);
        is_set_int(key, privacy_[i] ? 1 : 0);
    }
    char key[96];
    user_key(key, sizeof(key), "first-start.done");
    is_set_int(key, 1);
    close();
}

void WelcomeApp::on_mouse_down(const ui::MouseEvent& mouse) {
    if (page_ == 1) {
        for (int i = 0; i < 2; ++i) {   // Match sunset: not yet
            if (option_rect(i).contains(mouse.x, mouse.y) && dark_ != (i == 1)) {
                dark_ = i == 1;
                if (save_mode(dark_)) {
                    char key[96];
                    user_key(key, sizeof(key), "theme.mode");
                    is_set(key, dark_ ? "dark" : "light");
                }
                invalidate();
            }
        }
    } else if (page_ == 2) {
        for (int i = 0; i < 4; ++i) {
            if (privacy_row(i).contains(mouse.x, mouse.y)) {
                privacy_[i] = !privacy_[i];
                invalidate();
            }
        }
    }
}

void WelcomeApp::on_mouse_move(const ui::MouseEvent& mouse) {
    int h = -1;
    for (int i = 0; i < 4; ++i) {
        if (page_ == 1 && i < 2 && option_rect(i).contains(mouse.x, mouse.y)) h = i;
        if (page_ == 2 && privacy_row(i).contains(mouse.x, mouse.y)) h = i;
    }
    if (h != hover_) {
        hover_ = h;
        invalidate();
    }
}

// ---- painting -----------------------------------------------------------------------

void WelcomeApp::on_paint(ui::Canvas& canvas, const Rect&) {
    const ui::Theme& t = ui::theme();
    const ui::Size size = client_size();
    if (wallW_ != size.width || wallH_ != size.height || wallDark_ != t.dark) {
        if (wall_.create(size.width, size.height, t.canvas)) {
            ui::Canvas wc(reinterpret_cast<std::uint32_t*>(wall_.pixels()), size.width, size.height, size.width);
            if (!ui::draw_mark_wallpaper(wc)) wc.clear(t.canvas);
        }
        wallW_ = size.width;
        wallH_ = size.height;
        wallDark_ = t.dark;
    }
    if (wall_.valid()) canvas.copy(wall_, { 0, 0, size.width, size.height }, { 0, 0 });
    else canvas.clear(t.canvas);

    ui::draw_drop_shadow(canvas, card_, 16, 48, 16, t.shadow, t.dark ? 0.5f : 0.14f);
    canvas.fill_rounded(card_, 16, t.window);
    // The footer: the panel colour under a line, the card's bottom corners round.
    const int fy = card_.y + footer_y();
    canvas.fill_rounded({ card_.x + 1, fy, kCardW - 2, card_.bottom() - fy - 1 }, 15, t.panel);
    canvas.fill({ card_.x + 1, fy, kCardW - 2, 20 }, t.panel);
    canvas.fill({ card_.x + 1, fy, kCardW - 2, 1 }, t.divider);
    canvas.frame(card_, t.border, 1, 16);

    // The dots: the page's a pill, those before it filled, those after it pale.
    int x = card_.x + kCardW / 2 - 33;
    for (int i = 0; i < 4; ++i) {
        const bool here = i == page_;
        const int w = here ? 24 : 8;
        canvas.fill_rounded({ x, card_.y + 40, w, 8 }, 4, i <= page_ ? t.accent : t.subtle);
        x += w + 6;
    }
    switch (page_) {
        case 0: paint_welcome(canvas); break;
        case 1: paint_look(canvas); break;
        default: paint_privacy(canvas); break;
    }
}

void WelcomeApp::paint_head(ui::Canvas& c, const char* title, const char* subtitle) {
    const ui::Theme& t = ui::theme();
    c.text(at(0, 66, kCardW, 36), title, title_, t.text, ui::AlignCenter | ui::AlignMiddle, -1.0f);
    c.text(at(0, 120, kCardW, 20), subtitle, t.font(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
}

void WelcomeApp::paint_welcome(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    char title[120] = "Hi";
    if (first_[0]) {
        append(title, sizeof(title), " ");
        append(title, sizeof(title), first_);
    }
    append(title, sizeof(title), ", welcome to Zandex");
    paint_head(c, title, "Three quick choices and you are in. Everything here can be changed later in Settings.");
    // The hero: a piece of the wallpaper, with the mark on it.
    const Rect hero = at(47, 160, 624, 220);
    if (wall_.valid()) {
        int sx = wallW_ / 2 - 80, sy = wallH_ / 2 - 260;
        if (sx + hero.width > wallW_) sx = wallW_ - hero.width;
        if (sy + hero.height > wallH_) sy = wallH_ - hero.height;
        c.copy(wall_, { sx > 0 ? sx : 0, sy > 0 ? sy : 0, hero.width, hero.height }, { hero.x, hero.y });
    } else {
        c.fill(hero, t.canvas);
    }
    // Its corners rounded: the card's colour outside a 12 px radius.
    for (int corner = 0; corner < 4; ++corner) {
        const bool right = corner % 2, bottom = corner / 2;
        const int cx = right ? hero.right() - 12 : hero.x + 12;
        const int cy = bottom ? hero.bottom() - 12 : hero.y + 12;
        for (int dy = 0; dy < 12; ++dy) {
            for (int dx = 0; dx < 12; ++dx) {
                if (dx * dx + dy * dy < 144) continue;
                c.blend_pixel(right ? cx + dx : cx - dx - 1, bottom ? cy + dy : cy - dy - 1, t.window, 255);
            }
        }
    }
    draw_icon(c, "zandex-mark", hero.x + 78, hero.y + 80, 60, t.text);

    static const struct { const char* icon; const char* title; const char* line1; const char* line2; } kCards[3] = {
        { "search", "Press Super", "Then type anything: apps,", "files, settings" },
        { "columns", "Snap windows", "Drag to an edge, or hover the", "maximize button" },
        { "shield-check", "Private by default", "Apps ask before using", "camera, mic or location" },
    };
    for (int i = 0; i < 3; ++i) {
        const Rect r = at(48 + i * 211, 400, 199, 110);
        c.fill_rounded(r, 10, t.subtle);
        draw_icon(c, kCards[i].icon, r.x + 14, r.y + 15, 18, t.accent);
        c.text({ r.x + 14, r.y + 39, r.width - 28, 18 }, kCards[i].title, t.fontTitle(), t.text, ui::AlignLeft | ui::AlignMiddle);
        c.text({ r.x + 14, r.y + 62, r.width - 20, 16 }, kCards[i].line1, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        c.text({ r.x + 14, r.y + 78, r.width - 20, 16 }, kCards[i].line2, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    }
}

// A small picture of the desktop in light (0), dark (1) or both (2).
void WelcomeApp::paint_preview(ui::Canvas& c, const Rect& r, int kind, bool enabled) {
    struct Look { Color wall, arc, window, line, bar, accent; };
    const Look light{ ui::rgb(0xDCE3EE), ui::rgb(0xD1D8E3), ui::rgb(0xFFFFFF), ui::rgb(0xA3ABB8), ui::rgb(0xE9EDF3),
                      ui::rgb(0x2457E6) };
    const Look dark{ ui::rgb(0x050911), ui::rgb(0x0C121D), ui::rgb(0x0F1521), ui::rgb(0x5B6474), ui::rgb(0x0B1019),
                     ui::rgb(0x2D62F0) };
    auto draw = [&](const Look& l, const Rect& clip) {
        c.fill(clip, l.wall);
        // The arc: a big circle's edge behind the window.
        const int cx = r.x + 150, cy = r.y + 90, rad = 70;
        for (int y = clip.y; y < clip.bottom(); ++y) {
            for (int x = clip.x; x < clip.right(); ++x) {
                const int dx = x - cx, dy = y - cy;
                if (dx * dx + dy * dy < rad * rad) c.blend_pixel(x, y, l.arc, 255);
            }
        }
        const Rect win{ r.x + 12, r.y + 12, 110, 68 };
        const Rect w = win.intersect(clip);
        if (!w.empty()) {
            c.fill(w, l.window);
            const Rect bar = Rect{ win.x, win.y, win.width, 10 }.intersect(clip);
            if (!bar.empty()) c.fill(bar, l.bar);
            const Rect line = Rect{ win.x + 8, win.y + 23, 66, 3 }.intersect(clip);
            if (!line.empty()) c.fill(line, l.line);
            const Rect button = Rect{ win.x + 8, win.y + 53, 24, 10 }.intersect(clip);
            if (!button.empty()) c.fill(button, l.accent);
        }
        const Rect task = Rect{ r.x, r.bottom() - 13, r.width, 13 }.intersect(clip);
        if (!task.empty()) c.fill(task, l.bar);
    };
    if (kind == 0) draw(light, r);
    else if (kind == 1) draw(dark, r);
    else {
        draw(light, { r.x, r.y, r.width / 2, r.height });
        draw(dark, { r.x + r.width / 2, r.y, r.width - r.width / 2, r.height });
    }
    if (!enabled) {
        const ui::Theme& t = ui::theme();
        for (int y = r.y; y < r.bottom(); ++y) {
            for (int x = r.x; x < r.right(); ++x) c.blend_pixel(x, y, t.window, 140);
        }
    }
}

void WelcomeApp::paint_look(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    paint_head(c, "Light or dark?", "Pick what feels right. You can change it any time in Settings \xE2\x80\xBA Appearance.");
    static const char* kNames[3] = { "Light", "Dark", "Match sunset" };
    for (int i = 0; i < 3; ++i) {
        const Rect r = option_rect(i);
        const bool enabled = i < 2;
        const bool chosen = enabled && dark_ == (i == 1);
        c.fill_rounded(r, 12, t.window);
        if (chosen) c.frame(r, t.accent, 2, 12);
        else c.frame(r, hover_ == i ? t.borderControl : t.border, 1, 12);
        paint_preview(c, { r.x + 9, r.y + 9, r.width - 18, 124 }, i, enabled);
        const ui::Point dot{ r.x + 21, r.y + 154 };
        if (chosen) {
            c.fill_circle(dot, 9, t.accent);
            c.fill_circle(dot, 3, t.accentText);
        } else {
            c.fill_circle(dot, 9, enabled ? t.borderControl : t.border);
            c.fill_circle(dot, 8, t.window);
        }
        c.text({ r.x + 40, r.y + 144, 160, 20 }, kNames[i], t.font(), enabled ? t.text : t.textDisabled, ui::AlignLeft | ui::AlignMiddle);
        if (!enabled) c.text({ r.x, r.y + 144, r.width - 12, 20 }, "later", t.fontSmall(), t.textDisabled, ui::AlignRight | ui::AlignMiddle);
    }
    // Text size: one scale for now; the others are shown, greyed.
    const ui::Font& f = t.font();
    const int segW[3] = { 70, 63, 67 };
    const int total = segW[0] + segW[1] + segW[2] + 4;
    const int labelW = f.width("Text size") + 12;
    int x = card_.x + (kCardW - labelW - total) / 2;
    c.text({ x, card_.y + 364, labelW, 32 }, "Text size", f, t.text, ui::AlignLeft | ui::AlignMiddle);
    x += labelW;
    const Rect seg{ x, card_.y + 364, total, 32 };
    c.fill_rounded(seg, 8, t.subtle);
    static const char* kSizes[3] = { "Default", "Large", "Larger" };
    int sx = seg.x + 2;
    for (int i = 0; i < 3; ++i) {
        if (i == 0) {
            ui::draw_drop_shadow(c, { sx, seg.y + 2, segW[i], 28 }, 6, 4, 1, t.shadow, 0.12f);
            c.fill_rounded({ sx, seg.y + 2, segW[i], 28 }, 6, t.window);
        }
        c.text({ sx, seg.y, segW[i], 32 }, kSizes[i], i == 0 ? t.fontMedium() : f, i == 0 ? t.text : t.textDisabled,
               ui::AlignCenter | ui::AlignMiddle);
        sx += segW[i];
    }
    c.text(at(0, 404, kCardW, 18), "Bigger text and Match sunset come in a later version.", t.fontSmall(), t.textDim,
           ui::AlignCenter | ui::AlignMiddle);
}

void WelcomeApp::paint_privacy(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    paint_head(c, "Your privacy, your call",
               "Zandex sends nothing unless you say so. These start off; turn on what helps you.");
    const Rect list = at(48, 160, 624, 4 * 59 + 1);
    c.fill_rounded(list, 12, t.window);
    for (int i = 0; i < 4; ++i) {
        const Rect row = privacy_row(i);
        if (hover_ == i) {
            const Rect inner{ row.x + 1, row.y + 1, row.width - 2, row.height - 1 };
            if (i == 0) c.fill_top_rounded(inner, 11, t.controlHover);
            else c.fill(inner, t.controlHover);
        }
        if (i > 0) c.fill({ row.x + 1, row.y, row.width - 2, 1 }, t.divider);
        draw_icon(c, kPrivacy[i].icon, row.x + 17, row.y + 21, 16, t.textDim);
        c.text({ row.x + 45, row.y + 11, 440, 20 }, kPrivacy[i].title, t.font(), t.text, ui::AlignLeft | ui::AlignMiddle);
        c.text({ row.x + 45, row.y + 30, 440, 18 }, kPrivacy[i].note, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        const bool on = privacy_[i];
        c.text({ row.x, row.y, row.width - 64, row.height }, on ? "On" : "Off", t.fontSmall(), t.textDim,
               ui::AlignRight | ui::AlignMiddle);
        const Rect sw{ row.right() - 54, row.y + 19, 36, 20 };
        if (on) {
            c.fill_rounded(sw, 10, t.accent);
            c.fill_circle({ sw.right() - 10, sw.y + 10 }, 7, t.accentText);
        } else {
            c.fill_rounded(sw, 10, t.borderControl);
            c.fill_rounded(sw.inset(1), 9, t.subtle);
            c.fill_circle({ sw.x + 10, sw.y + 10 }, 6, t.text);
        }
    }
    c.frame(list, t.border, 1, 12);
    c.text(at(0, 410, kCardW, 18), "Zandex has none of these services yet: your choice is kept for when it does.",
           t.fontSmall(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
}

}  // namespace welcome

int main(int, char**) {
    return ui::run<welcome::WelcomeApp>({ .width = 720, .height = 604, .title = "Welcome to Zandex" });
}
