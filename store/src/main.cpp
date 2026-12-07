// The Store's window (plans/store.md; Figma "11 · Store"): a nav pane (search,
// Home, Apps, Developer tools, Themes & wallpapers, Drivers, Library) and
// pages of cards. Everything it does is /bin/store's doing: the catalog is
// `store list --machine`, an install is `store install ID --progress`, whose
// `@` lines move the bar. The cards and rows are Settings' (widgets.cpp).
#include "settings.hpp"

#include <instantos/accounts.h>
#include <instantos/paths.h>
#include <stdlib.h>
#include <ui/app.hpp>

namespace store {

using settings::append;
using settings::append_bytes;
using settings::append_u64;
using settings::Card;
using settings::copy;
using settings::fail;
using settings::find_ci;
using settings::icon;
using settings::Row;
using settings::semi13;
using settings::mono11;
using settings::heading18;
using ui::Color;
using ui::Rect;

namespace {

constexpr const char* kStore = "/bin/store";
constexpr int kNavWidth = 221;      // Figma Apps 03: a 220 px sidebar and its line
constexpr int kHeaderHeight = 92;   // a page with a back button or breadcrumb
constexpr int kHeaderPlain = 68;    // a page's title alone (24 down)
constexpr int kNavTop = 60;
constexpr int kNavRow = 36;    // a 34 px row and a 2 px gap (Zandex design)
constexpr int kMaxItems = 128;
constexpr int kMaxReviews = 12;

bool sys_failed(std::uint64_t value) {
    return value == fail || static_cast<std::int64_t>(value) < 0;
}

bool equal(const char* a, const char* b) { return std::strcmp(a, b) == 0; }

bool starts_with(const char* text, const char* prefix) {
    return std::strncmp(text, prefix, std::strlen(prefix)) == 0;
}

long long parse_long(const char*& p) {
    while (*p == ' ') ++p;
    long long value = 0;
    while (*p >= '0' && *p <= '9') value = value * 10 + (*p++ - '0');
    return value;
}

void log(const char* a, const char* b = "", const char* c = "") {
    char line[200] = "[store] ";
    append(line, sizeof(line), a);
    append(line, sizeof(line), b);
    append(line, sizeof(line), c);
    append(line, sizeof(line), "\n");
    std::serial_write(line, std::strlen(line));
}

// The nav pane's pages; an item's page is "item:ID", a search "search".
struct NavEntry {
    const char* id;
    const char* title;
    const char* icon;
    const char* kinds;   // the catalog kinds it lists
};
// The sidebar's (Figma Apps 03); then the pages the categories reach.
constexpr NavEntry kNav[] = {
    { "home", "Discover", "star", "" },
    { "apps", "Apps", "grid", "app" },
    { "games", "Games", "gamepad", "game" },
    { "dev", "Developer tools", "code", "package" },
    { "updates", "Updates", "refresh", "" },
    { "library", "Installed", "package", "" },
    { "themes", "Themes & wallpapers", "palette", "theme,wallpaper" },
    { "drivers", "Drivers", "cpu", "driver" },
};
constexpr int kNavCount = 6;   // shown in the sidebar
constexpr int kPageCount = sizeof(kNav) / sizeof(kNav[0]);

struct Item {
    char id[64];
    char kind[12];
    char name[64];
    char version[32];
    char state[12];              // none, installed, update
    char installedVersion[32];
    std::uint64_t size;          // the download
    std::uint64_t installed;     // on disk
    char category[32];
    char icon[24];
    char tone[12];
    int ratingTenths;
    int ratingCount;
    char publisher[64];
    char summary[128];
    char license[32];
    char depends[160];           // ids, commas
    bool restart;
    bool system;                 // the copy installed is everyone's, not this account's
    char description[480];
};

struct Review {
    int stars;
    char date[12];
    char name[40];
    char version[24];
    char text[320];
};

enum class Job { None, Refresh, List, Install, Remove, Update, Reviews, Rate };

struct Queued {
    Job job;
    char id[64];
    char arg[8];
    char text[320];
};

// A tone's two colours: the tile and the glyph on it.
// Figma Apps 03: every tile the subtle colour, the glyph in its app's colour.
void tone_colors(const char* tone, Color* tile, Color* glyph) {
    const ui::Theme& t = ui::theme();
    *tile = t.subtle;
    if (equal(tone, "green")) *glyph = ui::rgb(0x2f8a52);
    else if (equal(tone, "blue")) *glyph = ui::rgb(0x2f6fc0);
    else if (equal(tone, "amber")) *glyph = ui::rgb(0xb0621c);
    else if (equal(tone, "red")) *glyph = ui::rgb(0xc0473d);
    else if (equal(tone, "violet") || equal(tone, "purple")) *glyph = ui::rgb(0x6a55c9);
    else if (equal(tone, "teal")) *glyph = ui::rgb(0x13848a);
    else if (equal(tone, "grey")) *glyph = t.color("text/strong", t.text);
    else *glyph = t.color("accent/soft-text", t.accent);
}

const char* kind_label(const char* kind) {
    if (equal(kind, "app")) return "App";
    if (equal(kind, "package")) return "Developer tool";
    if (equal(kind, "theme")) return "Theme";
    if (equal(kind, "wallpaper")) return "Wallpaper";
    if (equal(kind, "driver")) return "Driver";
    return kind;
}

void rating_text(const Item& item, char* out, std::size_t size) {
    out[0] = '\0';
    if (item.ratingCount == 0) {
        copy(out, size, "No ratings yet");
        return;
    }
    append_u64(out, size, static_cast<std::uint64_t>(item.ratingTenths / 10));
    append(out, size, ".");
    append_u64(out, size, static_cast<std::uint64_t>(item.ratingTenths % 10));
    append(out, size, " of 5 \xC2\xB7 ");
    append_u64(out, size, static_cast<std::uint64_t>(item.ratingCount));
    append(out, size, item.ratingCount == 1 ? " rating" : " ratings");
}

// Where each line of `text` wrapped to `width` starts and ends; the count.
int wrap(const char* text, const ui::Font& font, int width, int* starts, int* lengths, int capacity) {
    int count = 0;
    const int total = static_cast<int>(std::strlen(text));
    int at = 0;
    while (at < total && count < capacity) {
        int end = at, lastSpace = -1;
        while (end < total) {
            if (text[end] == ' ') lastSpace = end;
            if (font.width(text + at, static_cast<std::size_t>(end - at + 1)) > width) break;
            ++end;
        }
        if (end < total && lastSpace > at) end = lastSpace;
        if (end == at) ++end;
        starts[count] = at;
        lengths[count] = end - at;
        ++count;
        at = end;
        while (at < total && text[at] == ' ') ++at;
    }
    return count;
}

// Text over several lines (a description, a review).
class TextBlock : public ui::Control {
public:
    using ui::Control::Control;
    static constexpr int kLine = 20;
    static int height_for(const char* text, int width) {
        int starts[40], lengths[40];
        return wrap(text, ui::theme().font(), width, starts, lengths, 40) * kLine;
    }
    TextBlock& set_text(const char* text) { copy(text_, sizeof(text_), text); invalidate(); return *this; }
    TextBlock& set_dim(bool dim) { dim_ = dim; return *this; }

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        int starts[40], lengths[40];
        const int n = wrap(text_, t.font(), bounds().width, starts, lengths, 40);
        for (int i = 0; i < n; ++i) {
            char line[200] = {};
            const int length = lengths[i] < 199 ? lengths[i] : 199;
            std::memcpy(line, text_ + starts[i], static_cast<std::size_t>(length));
            canvas.text({ 0, i * kLine, bounds().width, kLine }, line, t.font(), dim_ ? t.textDim : t.text);
        }
    }

private:
    char text_[480] = {};
    bool dim_ = false;
};

// A download's or an install's progress (0-100; -1: working, no figure).
class ProgressBar : public ui::Control {
public:
    using ui::Control::Control;
    void set_percent(int percent) {
        if (percent != percent_) { percent_ = percent; invalidate(); }
    }

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const Rect track = { 0, (bounds().height - 6) / 2, bounds().width, 6 };
        canvas.fill_rounded(track, 3, t.subtle);
        const int percent = percent_ < 0 ? 100 : percent_;
        const int width = track.width * percent / 100;
        if (width >= 6) canvas.fill_rounded({ track.x, track.y, width, 6 }, 3, percent_ < 0 ? t.accentSoft : t.accent);
    }

private:
    int percent_ = -1;
};

// An item as a card in a grid: its tile, name, what it is, its rating; the
// app puts the action button at its bottom right. A click opens its page.
class ItemCard : public Card {
public:
    explicit ItemCard(ui::Control* parent) : Card(parent) {}
    void set_item(const Item* item) { item_ = item; invalidate(); }
    ui::Callback<void()> on_open;

protected:
    void paint(ui::Canvas& canvas) override {
        Card::paint(canvas);
        if (!item_) return;
        const ui::Theme& t = ui::theme();
        const int w = bounds().width;
        if (hovered()) canvas.frame({ 0, 0, w, bounds().height }, t.borderControl, 1, t.cardRadius);
        Color tile, glyph;
        tone_colors(item_->tone, &tile, &glyph);
        canvas.fill_rounded({ 16, 16, 48, 48 }, t.tileRadius, tile);
        if (const ui::Image* image = icon(item_->icon[0] ? item_->icon : "app", glyph, 24)) {
            canvas.image(*image, ui::Point { 28, 28 });
        }
        canvas.text({ 76, 16, w - 92, 22 }, item_->name, t.fontTitle(), t.text);
        canvas.text({ 76, 38, w - 92, 18 }, item_->category[0] ? item_->category : kind_label(item_->kind), t.fontSmall(),
                    t.textDim);
        canvas.text({ 16, 74, w - 32, 20 }, item_->summary, t.font(), t.textDim);
        char rating[64];
        rating_text(*item_, rating, sizeof(rating));
        canvas.text({ 16, bounds().height - 44, w - 140, 32 }, rating, t.fontSmall(), t.textDim);
    }
    void mouse_enter() override { invalidate(); }
    void mouse_leave() override { invalidate(); }
    void mouse_up(const ui::MouseEvent& mouse) override {
        if (mouse.button == ui::MouseLeft && Rect { 0, 0, bounds().width, bounds().height }.contains(mouse.x, mouse.y) && on_open) {
            on_open();
        }
    }
    bool key_down(const ui::KeyEvent& key) override {
        if (key.key == std::KeyEnter || key.key == std::KeypadEnter || key.key == std::KeySpace) {
            if (on_open) on_open();
            return true;
        }
        return false;
    }
    bool focusable() const override { return true; }
    Rect focus_ring(int* radius) const override {
        *radius = ui::theme().cardRadius;
        return { 0, 0, bounds().width, bounds().height };
    }

private:
    const Item* item_ = nullptr;
};

// "4.8" for a rating, "" without one.
void short_rating(const Item& item, char* out, std::size_t size) {
    out[0] = '\0';
    if (item.ratingCount == 0) return;
    append_u64(out, size, static_cast<std::uint64_t>(item.ratingTenths / 10));
    append(out, size, ".");
    append_u64(out, size, static_cast<std::uint64_t>(item.ratingTenths % 10));
}

// The top of an item's page (Figma Apps 04 "Header"): the 96 px tile (r22),
// the name in SemiBold 40, what it is and who made it, the facts (rating,
// download, version, license).
class Hero : public ui::Control {
public:
    explicit Hero(ui::Control* parent) : ui::Control(parent) {}
    void set_item(const Item* item, const ui::Font*) { item_ = item; invalidate(); }
    void set_status(const char*) {}

protected:
    void paint(ui::Canvas& c) override {
        if (!item_) return;
        const ui::Theme& t = ui::theme();
        Color tile, glyph;
        tone_colors(item_->tone, &tile, &glyph);
        c.fill_rounded({ 0, 8, 96, 96 }, 22, tile);
        if (const ui::Image* i = icon(item_->icon[0] ? item_->icon : "app", glyph, 48)) c.image(*i, ui::Point { 24, 32 });
        static ui::Font big;
        static bool tried = false;
        if (!tried) {
            tried = true;
            big.load_em(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 40.0f);
        }
        c.text({ 116, 0, bounds().width - 116 - 240, 48 }, item_->name, big.valid() ? big : t.fontHeading(), t.text,
               ui::AlignLeft | ui::AlignMiddle, -1.2f);
        char line[160] = {};
        copy(line, sizeof(line), item_->category[0] ? item_->category : kind_label(item_->kind));
        if (item_->publisher[0]) {
            append(line, sizeof(line), " \xC2\xB7 by ");
            append(line, sizeof(line), item_->publisher);
        }
        c.text({ 116, 54, bounds().width - 116 - 240, 20 }, line, t.font(), t.color("text/strong", t.text));
        // The facts: a value (JetBrains Mono Medium 13) over what it is.
        static ui::Font mono;
        static bool monoTried = false;
        if (!monoTried) {
            monoTried = true;
            mono.load_em(INSTANTOS_FONTS_DIR "JetBrainsMono-Medium.ttf", 13.0f);
        }
        const ui::Font& value = mono.valid() ? mono : t.fontMono();
        int x = 116;
        auto fact = [&](const char* v, const char* label) {
            c.text({ x, 80, 160, 16 }, v, value, t.text);
            c.text({ x, 96, 160, 16 }, label, t.fontSmall(), t.textDim);
            const int w1 = value.width(v), w2 = t.fontSmall().width(label);
            x += (w1 > w2 ? w1 : w2) + 20;
        };
        char rating[24] = {}, ratings[32] = {};
        if (item_->ratingCount > 0) {
            short_rating(*item_, rating, sizeof(rating));
            append(rating, sizeof(rating), " \xE2\x98\x85");
            append_u64(ratings, sizeof(ratings), static_cast<std::uint64_t>(item_->ratingCount));
            append(ratings, sizeof(ratings), item_->ratingCount == 1 ? " rating" : " ratings");
        } else {
            copy(rating, sizeof(rating), "\xE2\x80\x94");
            copy(ratings, sizeof(ratings), "No ratings yet");
        }
        fact(rating, ratings);
        char size[24] = {};
        append_bytes(size, sizeof(size), item_->size);
        fact(size, "Download");
        fact(item_->version, "Version");
        if (item_->license[0]) fact(item_->license, "License");
    }

private:
    const Item* item_ = nullptr;
};

// Installing (Figma Apps 04 "Install state"): the raised box with a spinner,
// what it is doing and the percentage, the meter, how much of how much.
class InstallState : public ui::Control {
public:
    using ui::Control::Control;
    void set(const char* verb, int percent, std::uint64_t bytes) {
        copy(verb_, sizeof(verb_), verb);
        percent_ = percent;
        bytes_ = bytes;
        invalidate();
    }

protected:
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const Rect box = { 0, 0, bounds().width, 36 };
        c.fill_rounded(box, 8, t.subtle);
        c.frame(box, t.border, 1, 8);
        // The spinner: an arc in the deep accent.
        const ui::Point centre = { 23, 18 };
        c.fill_circle(centre, 7, t.color("accent/soft-text", t.accent));
        c.fill_circle(centre, 5, t.subtle);
        c.fill({ centre.x - 8, centre.y - 8, 8, 16 }, t.subtle);
        c.text({ 39, 0, box.width - 100, 36 }, verb_, t.fontMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
        if (percent_ >= 0) {
            char pct[8] = {};
            append_u64(pct, sizeof(pct), static_cast<std::uint64_t>(percent_));
            append(pct, sizeof(pct), "%");
            c.text({ box.width - 15 - 60, 0, 60, 36 }, pct, settings::mono12(), t.color("text/strong", t.text),
                   ui::AlignRight | ui::AlignMiddle);
        }
        const Rect meter = { 0, 44, bounds().width, 4 };
        c.fill_rounded(meter, 2, t.subtle);
        const int filled = percent_ >= 0 ? meter.width * percent_ / 100 : meter.width / 3;
        if (filled > 0) c.fill_rounded({ 0, 44, filled, 4 }, 2, t.accent);
        if (bytes_ > 0 && percent_ >= 0) {
            char line[64] = {};
            append_bytes(line, sizeof(line), bytes_ * static_cast<std::uint64_t>(percent_) / 100);
            append(line, sizeof(line), " of ");
            append_bytes(line, sizeof(line), bytes_);
            c.text({ 0, 56, bounds().width, 16 }, line, t.fontSmall(), t.textDim);
        }
    }

private:
    char verb_[48] = {};
    int percent_ = -1;
    std::uint64_t bytes_ = 0;
};


// Figma Apps 03 "Featured": the editor's pick on the deep accent (r16), the
// mark's arcs at the right behind a white 120 px tile with the app's icon.
class Featured : public ui::Control {
public:
    Featured(ui::Control* parent, const Item* item) : ui::Control(parent), item_(item) {}

protected:
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const Rect all = { 0, 0, bounds().width, bounds().height };
        const Color deep = t.color("accent/soft-text", t.accent);
        c.fill_rounded(all, 16, deep);
        // Two arcs of the mark in the accent, clipped to the card.
        {
            ui::Canvas clip = c.clipped({ 1, 1, all.width - 2, all.height - 2 });
            const ui::Point centre = { all.width - 154, 46 };
            clip.fill_circle(centre, 150, t.accent);
            clip.fill_circle(centre, 104, deep);
            clip.fill({ centre.x - 160, centre.y - 160, 150, 120 }, deep);
        }
        // Rounded corners again over the arcs.
        for (int dy = 0; dy < 16; ++dy) {
            for (int dx = 0; dx < 16; ++dx) {
                const int xs[2] = { dx, all.width - 1 - dx };
                const int ys[2] = { dy, all.height - 1 - dy };
                for (int x : xs) {
                    for (int y : ys) {
                        if (!ui::in_rounded_rect(all, 16, x, y)) c.fill({ x, y, 1, 1 }, t.window);
                    }
                }
            }
        }
        const Rect tile = { all.width - 28 - 120, (all.height - 120) / 2, 120, 120 };
        c.fill_rounded(tile, 28, ui::rgb(0xffffff));
        if (item_) {
            Color tileColor, glyph;
            tone_colors(item_->tone, &tileColor, &glyph);
            if (const ui::Image* i = icon(item_->icon[0] ? item_->icon : "app", glyph, 60)) {
                c.image(*i, ui::Point { tile.x + 30, tile.y + 30 });
            }
        }
        const Color ink = ui::rgb(0xf7f9ff);
        c.text({ 28, 28, 400, 16 }, "Editor\xE2\x80\x99s pick", t.fontSmallMedium(), ink);
        if (!item_) return;
        static ui::Font title;
        static bool tried = false;
        if (!tried) {
            tried = true;
            title.load_em(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 24.0f);
        }
        char headline[200] = {};
        copy(headline, sizeof(headline), item_->name);
        if (item_->summary[0]) {
            append(headline, sizeof(headline), ": ");
            append(headline, sizeof(headline), item_->summary);
        }
        c.text({ 28, 54, all.width - 220, 32 }, headline, title.valid() ? title : t.fontHeading(), ink,
               ui::AlignLeft | ui::AlignMiddle, -0.5f);
        // The description over two lines at most.
        int starts[4], lengths[4];
        const int n = wrap(item_->description, t.font(), 440, starts, lengths, 2);
        for (int i = 0; i < n; ++i) {
            char line[200] = {};
            const int len = lengths[i] < 199 ? lengths[i] : 199;
            std::memcpy(line, item_->description + starts[i], static_cast<std::size_t>(len));
            c.text({ 28, 96 + i * 20, 460, 20 }, line, t.font(), ink);
        }
    }

private:
    const Item* item_;
};

// Figma Apps 03 "App · …": a 48 px tile, the name, its category, the rating;
// the page adds the button at the bottom right. A click opens its page.
class AppCard : public Card {
public:
    AppCard(ui::Control* parent, const Item* item) : Card(parent), item_(item) {}
    ui::Callback<void()> on_open;

protected:
    void paint(ui::Canvas& c) override {
        Card::paint(c);
        const ui::Theme& t = ui::theme();
        if (hovered()) c.frame({ 0, 0, bounds().width, bounds().height }, t.borderControl, 1, t.cardRadius);
        Color tile, glyph;
        tone_colors(item_->tone, &tile, &glyph);
        c.fill_rounded({ 17, 17, 48, 48 }, 12, tile);
        if (const ui::Image* i = icon(item_->icon[0] ? item_->icon : "app", glyph, 24)) c.image(*i, ui::Point { 29, 29 });
        c.text({ 17, 77, bounds().width - 34, 20 }, item_->name, semi13(), t.text);
        c.text({ 17, 99, bounds().width - 34, 16 }, item_->category[0] ? item_->category : kind_label(item_->kind),
               t.fontSmall(), t.textDim);
        char rating[8];
        short_rating(*item_, rating, sizeof(rating));
        if (rating[0]) {
            if (const ui::Image* star = icon("star", t.warning, 12)) c.image(*star, ui::Point { 17, 135 });
            c.text({ 33, 133, 60, 16 }, rating, mono11(), t.color("text/strong", t.text));
        }
    }
    void mouse_enter() override { invalidate(); }
    void mouse_leave() override { invalidate(); }
    void mouse_up(const ui::MouseEvent& m) override {
        if (m.button == ui::MouseLeft && on_open) on_open();
    }

private:
    const Item* item_;
};

// A category's pill (Figma Apps 03 "Category · …"): r18, an icon, Medium 13.
class Chip : public ui::Control {
public:
    Chip(ui::Control* parent, const char* iconName, const char* text) : ui::Control(parent), icon_(iconName) {
        copy(text_, sizeof(text_), text);
    }
    static int width_for(const char* text) { return 14 + 16 + 8 + ui::theme().fontMedium().width(text) + 14; }
    ui::Callback<void()> on_click;

protected:
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        c.fill_rounded({ 0, 0, bounds().width, bounds().height }, 18, hovered() ? t.controlHover : t.subtle);
        if (const ui::Image* i = icon(icon_, t.color("text/strong", t.text), 16)) c.image(*i, ui::Point { 14, 10 });
        c.text({ 38, 0, bounds().width - 50, bounds().height }, text_, t.fontMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
    }
    void mouse_enter() override { invalidate(); }
    void mouse_leave() override { invalidate(); }
    void mouse_up(const ui::MouseEvent& m) override {
        if (m.button == ui::MouseLeft && on_click) on_click();
    }

private:
    const char* icon_;
    char text_[48] = {};
};

char gStartPage[80] = {};

}  // namespace

class NavList;

class StoreApp : public ui::Window {
public:
    StoreApp();
    ~StoreApp() override { clear_page(); }

    void navigate(const char* id, bool remember = true);
    void back();
    void rebuild();
    const char* page() const { return page_; }
    int update_count() const;
    const char* nav_status() const { return navStatus_; }

protected:
    void on_create() override;
    void on_size(ui::Size size) override;
    void on_paint(ui::Canvas& canvas, const Rect& dirty) override;
    bool on_key_down(const ui::KeyEvent& key) override;
    void on_timer(int id) override;
    void on_readable(std::Handle handle) override;
    void on_theme_changed() override;

private:
    friend class NavList;

    // ---- the engine: /bin/store ----
    void enqueue(Job job, const char* id = "", const char* arg = "", const char* text = "");
    void start_next();
    bool run_store(const char* const* argv);
    void line(const char* text);
    void finished(int status);
    void parse_item(const char* text);
    Item* find(const char* id);
    bool busy(const char* id) const;
    void open_item(const Item& item);

    // ---- pages ----
    void clear_page();
    template <class T> T* own(T* control) {
        if (ownedCount_ < kMaxOwned) owned_[ownedCount_++] = control;
        return control;
    }
    ui::Control* content() { return view_.content(); }
    void heading(const char* text, const char* more = nullptr);
    void build_updates();
    void build_category(const char* name);
    void note(const char* text);
    void banner(const char* text, const char* iconName, Color fill, Color edge, Color ink);
    Card* begin_card();
    Row* row(const char* iconName, const char* title, const char* description = nullptr);
    void end_card();
    void place_right(Row* r, ui::Control* control, int width, int height);
    ui::Button* row_button(Row* r, const char* text, ui::Button::Style style);
    // The button an item gets where it is listed: Get, Update, Open, or what it is doing.
    ui::Button* action_button(ui::Control* parent, const Item& item, const Rect& where);
    void grid(const Item* const* items, int count);
    void item_rows(const Item* const* items, int count, bool library);
    int collect(const char* kinds, const Item** out) const;
    void common_banners();
    void build_home();
    void build_kind(const NavEntry& entry);
    void build_library();
    void build_item(const char* id);
    void build_search();
    void build_empty(const char* iconName, const char* headline, const char* detail);
    void layout_shell();
    void update_header(const char* title, const char* crumb);
    void update_live();

    static constexpr int kMaxOwned = 400;

    ui::Font titleFont_;
    ui::TextBox search_;
    NavList* nav_ = nullptr;
    ui::Button backButton_;
    ui::Button crumb_;
    ui::Label title_;
    ui::ScrollView view_;
    ui::MessageSheet sheet_;    // last member: drawn over the rest

    char page_[80] = "";
    char crumbTarget_[80] = "";
    char history_[24][80] = {};
    int historyCount_ = 0;
    char pending_[80] = "";
    bool pendingRemember_ = true;
    bool pendingRebuild_ = false;
    int pendingTimer_ = 0;
    int headerHeight_ = kHeaderPlain;
    ui::Control* owned_[kMaxOwned] = {};
    int ownedCount_ = 0;
    Card* card_ = nullptr;
    int cardY_ = 0;
    int cardRows_ = 0;
    int y_ = 0;
    int columnX_ = 0;
    int columnWidth_ = 0;
    int rightEdge_ = 0;

    // The catalog.
    Item items_[kMaxItems] = {};
    int itemCount_ = 0;
    Item incoming_[kMaxItems] = {};
    int incomingCount_ = 0;
    bool loaded_ = false;        // a list arrived
    bool offline_ = false;       // the last refresh did not reach the store
    bool live_ = false;          // the live image: nothing can be installed
    Review reviews_[kMaxReviews] = {};
    int reviewCount_ = 0;
    char reviewsFor_[64] = "";
    int reviewTotals_[5] = {};

    // The job running and those waiting.
    Queued queue_[16] = {};
    int queueCount_ = 0;
    Job job_ = Job::None;
    char jobId_[64] = "";        // what was asked for
    char jobItem_[64] = "";      // what it is working on now (a dependency first)
    char jobItemName_[64] = "";
    char jobStep_[24] = "";
    int jobPercent_ = -1;
    int planCount_ = 0;
    int planDone_ = 0;
    char error_[200] = "";
    char errorFor_[64] = "";
    char notice_[200] = "";
    char navStatus_[96] = "";
    std::uint64_t pid_ = 0;
    std::Handle out_ = 0;
    char lineBuffer_[1600] = {};
    std::size_t lineLength_ = 0;
    char removing_[64] = "";

    // The current page's live parts.
    ProgressBar* bar_ = nullptr;
    Hero* hero_ = nullptr;
    InstallState* state_ = nullptr;
    ui::Button* stateButton_ = nullptr;
    const Item* stateItem_ = nullptr;
    ui::TextBox* reviewBox_ = nullptr;
};

// ---- the nav pane ------------------------------------------------------------------

class NavList : public ui::Control {
public:
    NavList(ui::Window* window, StoreApp* app) : ui::Control(window), app_(app) {}

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        canvas.fill({ 0, 0, bounds().width, bounds().height }, t.panel);
        canvas.fill({ bounds().width - 1, 0, 1, bounds().height }, t.divider);
        for (int i = 0; i < kNavCount; ++i) {
            // Zandex: the chosen row on the accent's soft colour, its icon in
            // the deep accent and its name in SemiBold.
            const Rect r = { 12, kNavTop + i * kNavRow, 195, kNavRow - 2 };
            const bool on = equal(app_->page(), kNav[i].id);
            const ui::Color rest = t.color("text/strong", t.text);
            if (on) {
                canvas.fill_rounded(r, 8, t.accentSoft);
            } else if (i == hot_) {
                canvas.fill_rounded(r, 8, t.controlHover);
            }
            if (const ui::Image* image = icon(kNav[i].icon, on ? t.color("accent/soft-text", t.accent) : rest, 16)) {
                canvas.image(*image, ui::Point { r.x + 8, r.y + 9 });
            }
            canvas.text({ r.x + 34, r.y, r.width - 70, r.height }, kNav[i].title, on ? semi13() : t.font(), on ? t.text : rest);
            if (equal(kNav[i].id, "updates") && app_->update_count() > 0) {
                char count[8] = {};
                append_u64(count, sizeof(count), static_cast<std::uint64_t>(app_->update_count()));
                const int bw = mono11().width(count) + 12 < 19 ? 19 : mono11().width(count) + 12;
                const Rect badge = { r.right() - 8 - bw, r.y + 8, bw, 18 };
                canvas.fill_rounded(badge, 9, t.accent);
                canvas.text(badge, count, mono11(), t.accentText, ui::AlignCenter | ui::AlignMiddle);
            }
            if (focused() && i == cursor_ && showCursor_) canvas.frame(r.inset(-2), t.focus, 2, 10);
        }
        if (app_->nav_status()[0]) {
            canvas.text({ 25, bounds().height - 44, bounds().width - 40, 32 }, app_->nav_status(), t.fontSmall(), t.textDim);
        }
    }

    bool key_down(const ui::KeyEvent& key) override {
        if (key.ctrl() || key.alt()) return false;
        int at = cursor_;
        if (key.key == std::KeyUp && at > 0) --at;
        else if (key.key == std::KeyDown && at < kNavCount - 1) ++at;
        else if (key.key == std::KeyHome) at = 0;
        else if (key.key == std::KeyEnd) at = kNavCount - 1;
        else return false;
        cursor_ = at;
        showCursor_ = true;
        app_->navigate(kNav[at].id);
        invalidate();
        return true;
    }
    void mouse_move(const ui::MouseEvent& mouse) override {
        const int hot = hit(mouse.x, mouse.y);
        if (hot != hot_) { hot_ = hot; invalidate(); }
    }
    void mouse_leave() override { hot_ = -1; invalidate(); }
    void mouse_up(const ui::MouseEvent& mouse) override {
        const int at = hit(mouse.x, mouse.y);
        if (mouse.button != ui::MouseLeft || at < 0) return;
        cursor_ = at;
        showCursor_ = false;
        app_->navigate(kNav[at].id);
    }
    bool focusable() const override { return true; }
    void focus_changed(bool) override { invalidate(); }

private:
    int hit(int x, int y) const {
        if (x < 12 || x >= 207 || y < kNavTop) return -1;
        const int i = (y - kNavTop) / kNavRow;
        return i < kNavCount && (y - kNavTop) % kNavRow < kNavRow - 2 ? i : -1;
    }

    StoreApp* app_;
    int hot_ = -1;
    int cursor_ = 0;
    bool showCursor_ = false;
};

// ---- the shell ---------------------------------------------------------------------

StoreApp::StoreApp() : search_(this), backButton_(this), crumb_(this), title_(this), view_(this), sheet_(this) {}

void StoreApp::on_create() {
    const ui::Theme& t = ui::theme();
    titleFont_.load(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 28);
    nav_ = new NavList(this, this);
    search_.bring_to_front();
    search_.set_placeholder("Search the Store");
    search_.set_icon(icon("search", t.textDim, 16));
    search_.on_change = [this](const char* text) {
        if (text[0]) navigate("search", !equal(page_, "search"));
        else if (equal(page_, "search")) back();
    };
    backButton_.set_style(ui::Button::Style::Ghost);
    backButton_.set_icon(icon("back", t.text, 16));
    backButton_.on_click = [this] { back(); };
    crumb_.set_style(ui::Button::Style::Ghost);
    crumb_.on_click = [this] {
        if (crumbTarget_[0]) navigate(crumbTarget_);
    };
    title_.set_font(titleFont_.valid() ? &titleFont_ : &t.fontHeading());
    sheet_.bring_to_front();
    sheet_.on_choice = [this](int choice) {
        if (choice == 0 && removing_[0]) enqueue(Job::Remove, removing_);
        removing_[0] = '\0';
    };
    ac_status_info status = {};
    live_ = ac_status(&status) == 0 && (status.flags & AC_LIVE);
    layout_shell();
    copy(navStatus_, sizeof(navStatus_), "Getting the catalog\xE2\x80\xA6");
    enqueue(Job::Refresh);
    enqueue(Job::List);
    navigate(gStartPage[0] ? gStartPage : "home", false);
}

void StoreApp::on_size(ui::Size) {
    layout_shell();
    if (page_[0]) rebuild();
}

void StoreApp::layout_shell() {
    const ui::Size size = client_size();
    if (nav_) nav_->set_bounds({ 0, 0, kNavWidth, size.height });
    search_.set_bounds({ 12, 16, 195, 32 });
    const int viewWidth = size.width - kNavWidth;
    columnWidth_ = viewWidth - 64 < 880 ? viewWidth - 64 : 880;
    if (columnWidth_ < 200) columnWidth_ = viewWidth - 16;
    columnX_ = (viewWidth - columnWidth_) / 2;
    view_.set_bounds({ kNavWidth, headerHeight_, viewWidth, size.height - headerHeight_ });
}

void StoreApp::update_header(const char* title, const char* crumb) {
    const int left = kNavWidth + columnX_;
    // Discover has no title (the editor's pick is first, 24 down); a page
    // its title; an item's page its way back.
    const bool bare = equal(page_, "home") || starts_with(page_, "item:");
    const int wanted = bare ? 16 : (crumb && crumb[0]) ? kHeaderHeight : kHeaderPlain;
    title_.set_visible(!bare);
    if (wanted != headerHeight_) {
        headerHeight_ = wanted;
        layout_shell();
    }
    const bool hasBack = false;   // the item page has its own way back
    backButton_.set_visible(hasBack);
    backButton_.set_bounds({ left - 4, 18, 32, 28 });
    if (crumb && crumb[0]) {
        crumb_.set_text(crumb);
        const int w = ui::theme().font().width(crumb) + 24;
        crumb_.set_bounds({ hasBack ? left + 36 : left - 8, 18, w, 28 });
        crumb_.set_visible(true);
        title_.set_bounds({ left, 46, columnWidth_, 40 });
    } else {
        crumb_.set_visible(false);
        title_.set_bounds({ left, hasBack ? 46 : 24, columnWidth_, 32 });
    }
    title_.set_text(title);
    invalidate({ kNavWidth, 0, client_size().width - kNavWidth, kHeaderHeight });
}

void StoreApp::on_theme_changed() {
    const ui::Theme& t = ui::theme();
    search_.set_icon(icon("search", t.textDim, 16));
    backButton_.set_icon(icon("back", t.text, 16));
    rebuild();
}

void StoreApp::on_paint(ui::Canvas& canvas, const Rect& dirty) {
    // Zandex: the page on the window colour, the nav pane on the sidebar
    // colour with a quiet line on its right.
    const ui::Theme& t = ui::theme();
    const int height = client_size().height;
    canvas.fill(dirty, t.window);
    canvas.fill({ 0, 0, kNavWidth - 1, height }, t.canvas);
    canvas.fill({ kNavWidth - 1, 0, 1, height }, t.divider);
}

int StoreApp::update_count() const {
    int n = 0;
    for (int i = 0; i < itemCount_; ++i) n += equal(items_[i].state, "update");
    return n;
}

// ---- navigation --------------------------------------------------------------------

void StoreApp::navigate(const char* id, bool remember) {
    copy(pending_, sizeof(pending_), id);
    pendingRemember_ = remember;
    pendingRebuild_ = false;
    if (pendingTimer_) kill_timer(pendingTimer_);
    pendingTimer_ = set_timer(1, false);   // after the event that asked (its control may go)
}

void StoreApp::rebuild() {
    if (pending_[0]) return;
    pendingRebuild_ = true;
    if (pendingTimer_) kill_timer(pendingTimer_);
    pendingTimer_ = set_timer(1, false);
}

void StoreApp::back() {
    if (historyCount_ == 0) return;
    char to[80];
    copy(to, sizeof(to), history_[--historyCount_]);
    if (!equal(to, "search") && search_.text()[0]) search_.set_text("");
    navigate(to, false);
}

void StoreApp::clear_page() {
    for (int i = ownedCount_ - 1; i >= 0; --i) delete owned_[i];
    ownedCount_ = 0;
    card_ = nullptr;
    bar_ = nullptr;
    hero_ = nullptr;
    state_ = nullptr;
    stateButton_ = nullptr;
    stateItem_ = nullptr;
    reviewBox_ = nullptr;
}

void StoreApp::on_timer(int id) {
    if (id != pendingTimer_) return;
    pendingTimer_ = 0;
    const bool rebuildOnly = pendingRebuild_ && !pending_[0];
    const int scroll = view_.scroll();
    if (!rebuildOnly) {
        if (!equal(pending_, page_)) {
            if (pendingRemember_ && page_[0] && historyCount_ < 24) copy(history_[historyCount_++], 80, page_);
            if (starts_with(pending_, "item:") && !equal(reviewsFor_, pending_ + 5)) {
                reviewCount_ = 0;
                copy(reviewsFor_, sizeof(reviewsFor_), pending_ + 5);
                enqueue(Job::Reviews, pending_ + 5);
            }
        }
        copy(page_, sizeof(page_), pending_);
        pending_[0] = '\0';
    }
    pendingRebuild_ = false;
    clear_page();
    y_ = 8;
    crumbTarget_[0] = '\0';
    if (!loaded_ && !offline_) {
        update_header("Store", nullptr);
        build_empty("download", "Getting the catalog\xE2\x80\xA6", "This takes a moment the first time.");
    } else if (!loaded_) {
        update_header("Store", nullptr);
        build_empty("network-off", "The Store can't be reached", error_[0] ? error_ : "Check the network, then press F5.");
    } else if (equal(page_, "library")) {
        update_header("Installed", nullptr);
        build_library();
    } else if (equal(page_, "updates")) {
        update_header("Updates", nullptr);
        build_updates();
    } else if (starts_with(page_, "cat:")) {
        update_header(page_ + 4, nullptr);
        build_category(page_ + 4);
    } else if (equal(page_, "search")) {
        update_header("Search", nullptr);
        build_search();
    } else if (starts_with(page_, "item:")) {
        build_item(page_ + 5);
    } else {
        const NavEntry* entry = &kNav[0];
        for (const NavEntry& e : kNav) {
            if (equal(e.id, page_)) entry = &e;
        }
        (void)kPageCount;
        if (entry == &kNav[0] && !equal(page_, "home")) {
            // An item's id given to `store.app`.
            if (find(page_)) {
                char to[80] = "item:";
                append(to, sizeof(to), page_);
                copy(page_, sizeof(page_), "home");
                navigate(to, false);
                return;
            }
            copy(page_, sizeof(page_), "home");
        }
        update_header(entry->title, nullptr);
        if (entry == &kNav[0]) build_home();
        else build_kind(*entry);
    }
    view_.set_content_height(y_ + 24);
    view_.scroll_to(rebuildOnly ? scroll : 0);
    view_.layout();
    update_live();
    if (nav_) nav_->invalidate();
    invalidate();
    log("page ", page_, rebuildOnly ? " (rebuilt)" : "");
}

bool StoreApp::on_key_down(const ui::KeyEvent& key) {
    const bool inText = focused_control() == &search_ || (reviewBox_ && focused_control() == reviewBox_);
    if (focused_control() == &search_ && key.key == std::KeyEscape && search_.text()[0]) {
        search_.set_text("");
        return true;
    }
    if ((key.ctrl() && key.key == std::KeyF) || key.key == std::KeyF3) {
        search_.focus();
        search_.select_all();
        return true;
    }
    if (key.ctrl() && key.key == std::KeyW) {
        close();
        return true;
    }
    if ((key.alt() && key.key == std::KeyLeft) || (key.key == std::KeyBackspace && !inText)) {
        back();
        return true;
    }
    if (key.key == std::KeyF5) {
        if (job_ == Job::None) {
            enqueue(Job::Refresh);
            enqueue(Job::List);
        }
        return true;
    }
    return false;
}

// ---- the engine --------------------------------------------------------------------

Item* StoreApp::find(const char* id) {
    for (int i = 0; i < itemCount_; ++i) {
        if (equal(items_[i].id, id)) return &items_[i];
    }
    return nullptr;
}

bool StoreApp::busy(const char* id) const {
    if (job_ == Job::Update && !jobId_[0]) {
        for (int i = 0; i < itemCount_; ++i) {
            if (equal(items_[i].id, id)) return equal(items_[i].state, "update");
        }
    }
    if ((job_ == Job::Install || job_ == Job::Remove || job_ == Job::Update) && (equal(jobId_, id) || equal(jobItem_, id))) {
        return true;
    }
    for (int i = 0; i < queueCount_; ++i) {
        const Job j = queue_[i].job;
        if ((j == Job::Install || j == Job::Remove || j == Job::Update) && equal(queue_[i].id, id)) return true;
    }
    return false;
}

void StoreApp::enqueue(Job job, const char* id, const char* arg, const char* text) {
    if (queueCount_ >= 16) return;
    Queued& q = queue_[queueCount_++];
    q.job = job;
    copy(q.id, sizeof(q.id), id);
    copy(q.arg, sizeof(q.arg), arg);
    copy(q.text, sizeof(q.text), text);
    if (job == Job::Install || job == Job::Remove || job == Job::Update) {
        if (equal(errorFor_, id)) error_[0] = errorFor_[0] = '\0';
        rebuild();
    }
    if (job_ == Job::None) start_next();
}

void StoreApp::start_next() {
    while (job_ == Job::None && queueCount_ > 0) {
        const Queued q = queue_[0];
        for (int i = 1; i < queueCount_; ++i) queue_[i - 1] = queue_[i];
        --queueCount_;
        const char* argv[8] = { kStore };
        int n = 1;
        switch (q.job) {
        case Job::Refresh: argv[n++] = "refresh"; argv[n++] = "--progress"; break;
        case Job::List: argv[n++] = "list"; argv[n++] = "--machine"; incomingCount_ = 0; break;
        case Job::Install: argv[n++] = "install"; argv[n++] = q.id; argv[n++] = "--progress"; break;
        case Job::Remove: argv[n++] = "remove"; argv[n++] = q.id; argv[n++] = "--progress"; break;
        case Job::Update:
            argv[n++] = "update";
            if (q.id[0]) argv[n++] = q.id;
            argv[n++] = "--progress";
            break;
        case Job::Reviews: argv[n++] = "reviews"; argv[n++] = q.id; break;
        case Job::Rate:
            argv[n++] = "rate"; argv[n++] = q.id; argv[n++] = q.arg;
            if (q.text[0]) argv[n++] = q.text;
            argv[n++] = "--progress";
            break;
        case Job::None: continue;
        }
        argv[n] = nullptr;
        copy(jobId_, sizeof(jobId_), q.id);
        jobItem_[0] = jobItemName_[0] = jobStep_[0] = '\0';
        jobPercent_ = -1;
        planCount_ = planDone_ = 0;
        if (q.job == Job::Reviews) {
            reviewCount_ = 0;
            for (int& total : reviewTotals_) total = 0;
        }
        job_ = q.job;
        if (q.job != Job::List && q.job != Job::Reviews && q.job != Job::Refresh) {   // (a line at start would cut the compositor's window line)
            char what[96] = {};
            append(what, sizeof(what), argv[1]);
            if (q.id[0]) {
                append(what, sizeof(what), " ");
                append(what, sizeof(what), q.id);
            }
            log("job ", what);
        }
        if (!run_store(argv)) {
            job_ = Job::None;
            copy(error_, sizeof(error_), "The store command (/bin/store) could not be started");
            offline_ = true;
            log("cannot start /bin/store");
            rebuild();
        }
    }
    update_live();
}

bool StoreApp::run_store(const char* const* argv) {
    std::Handle pipe[2] = {};
    if (sys_failed(std::pipe(pipe))) return false;
    constexpr std::uint64_t kFile = 1ULL << 48;
    const std::Handle savedOut = std::dup(kFile | 1);
    const std::Handle savedErr = std::dup(kFile | 2);
    std::dup2(pipe[1], kFile | 1);
    std::dup2(pipe[1], kFile | 2);
    // The account's environment, and the tests' store.
    static char vars[7][200];
    static const char* env[8];
    int n = 0;
    const char* const names[] = { "HOME", "USER", "LOGNAME", "STORE_URL", "STORE_CA", "STORE_KEY" };
    copy(vars[n], sizeof(vars[n]), "PATH=/usr/bin:/bin");
    env[n] = vars[n];
    ++n;
    for (const char* name : names) {
        const char* value = getenv(name);
        if (!value || !value[0]) {
            if (!equal(name, "HOME")) continue;
            value = "/root";
        }
        copy(vars[n], sizeof(vars[n]), name);
        append(vars[n], sizeof(vars[n]), "=");
        append(vars[n], sizeof(vars[n]), value);
        env[n] = vars[n];
        ++n;
    }
    env[n] = nullptr;
    const std::uint64_t pid = std::spawn(argv[0], argv, env);
    if (!sys_failed(savedOut)) { std::dup2(savedOut, kFile | 1); std::close(savedOut); } else { std::close(kFile | 1); }
    if (!sys_failed(savedErr)) { std::dup2(savedErr, kFile | 2); std::close(savedErr); } else { std::close(kFile | 2); }
    std::close(pipe[1]);
    if (sys_failed(pid)) {
        std::close(pipe[0]);
        return false;
    }
    pid_ = pid;
    out_ = pipe[0];
    lineLength_ = 0;
    watch(out_);
    return true;
}

void StoreApp::on_readable(std::Handle handle) {
    if (handle != out_) return;
    char buffer[2048];
    const std::uint64_t n = std::read(out_, buffer, sizeof(buffer));
    if (n == 0 || sys_failed(n)) {
        unwatch(out_);
        std::close(out_);
        out_ = 0;
        if (lineLength_) {
            lineBuffer_[lineLength_] = 0;
            line(lineBuffer_);
            lineLength_ = 0;
        }
        int status = -1;
        std::wait(pid_, &status, 0);
        pid_ = 0;
        finished(status);
        return;
    }
    for (std::uint64_t i = 0; i < n; ++i) {
        const char c = buffer[i];
        if (c == '\n' || lineLength_ + 1 >= sizeof(lineBuffer_)) {
            lineBuffer_[lineLength_] = 0;
            line(lineBuffer_);
            lineLength_ = 0;
            if (c == '\n') continue;
        }
        lineBuffer_[lineLength_++] = c;
    }
}

void StoreApp::parse_item(const char* text) {
    if (incomingCount_ >= kMaxItems) return;
    const char* field[20] = {};
    std::size_t length[20] = {};
    int count = 0;
    const char* start = text;
    for (const char* p = text;; ++p) {
        if (*p == '\t' || *p == '\0') {
            if (count < 20) {
                field[count] = start;
                length[count] = static_cast<std::size_t>(p - start);
                ++count;
            }
            if (*p == '\0') break;
            start = p + 1;
        }
    }
    if (count < 15) return;
    Item& item = incoming_[incomingCount_++];
    item = {};
    const auto take = [&](int i, char* out, std::size_t size) {
        if (i >= count) return;
        const std::size_t n = length[i] < size - 1 ? length[i] : size - 1;
        std::memcpy(out, field[i], n);
        out[n] = '\0';
    };
    const auto number = [&](int i) -> std::uint64_t {
        if (i >= count) return 0;
        const char* p = field[i];
        return static_cast<std::uint64_t>(parse_long(p));
    };
    take(0, item.id, sizeof(item.id));
    take(1, item.kind, sizeof(item.kind));
    take(2, item.name, sizeof(item.name));
    take(3, item.version, sizeof(item.version));
    take(4, item.state, sizeof(item.state));
    take(5, item.installedVersion, sizeof(item.installedVersion));
    item.size = number(6);
    item.installed = number(7);
    take(8, item.category, sizeof(item.category));
    take(9, item.icon, sizeof(item.icon));
    take(10, item.tone, sizeof(item.tone));
    item.ratingTenths = static_cast<int>(number(11));
    item.ratingCount = static_cast<int>(number(12));
    take(13, item.publisher, sizeof(item.publisher));
    take(14, item.summary, sizeof(item.summary));
    take(15, item.license, sizeof(item.license));
    take(16, item.depends, sizeof(item.depends));
    item.restart = number(17) != 0;
    item.system = number(18) != 0;
    take(19, item.description, sizeof(item.description));
}

// One line of /bin/store's output.
void StoreApp::line(const char* text) {
    if (job_ == Job::List) {
        if (text[0] != '@' && !starts_with(text, "store:")) parse_item(text);
        return;
    }
    if (job_ == Job::Reviews) {
        if (starts_with(text, "summary ")) {
            const char* p = text + 8;
            parse_long(p);
            parse_long(p);
            for (int& total : reviewTotals_) total = static_cast<int>(parse_long(p));
        } else if (text[0] >= '1' && text[0] <= '5' && text[1] == '\t' && reviewCount_ < kMaxReviews) {
            Review& review = reviews_[reviewCount_++];
            review = {};
            review.stars = text[0] - '0';
            char* const out[] = { review.date, review.name, review.version, review.text };
            const std::size_t sizes[] = { sizeof(review.date), sizeof(review.name), sizeof(review.version), sizeof(review.text) };
            const char* p = text + 2;
            for (int f = 0; f < 4; ++f) {
                std::size_t n = 0;
                while (*p && (*p != '\t' || f == 3)) {
                    if (n + 1 < sizes[f]) out[f][n++] = *p;
                    ++p;
                }
                if (*p == '\t') ++p;
            }
        }
        return;
    }
    if (starts_with(text, "@error ")) {
        copy(error_, sizeof(error_), text + 7);
        copy(errorFor_, sizeof(errorFor_), jobId_);
        log("error: ", error_);
    } else if (starts_with(text, "@plan ")) {
        const char* p = text + 6;
        planCount_ = static_cast<int>(parse_long(p));
    } else if (starts_with(text, "@item ")) {
        const char* p = text + 6;
        std::size_t n = 0;
        while (*p && *p != ' ' && n + 1 < sizeof(jobItem_)) jobItem_[n++] = *p++;
        jobItem_[n] = '\0';
        copy(jobItemName_, sizeof(jobItemName_), *p == ' ' ? p + 1 : jobItem_);
        jobPercent_ = -1;
        rebuild();
    } else if (starts_with(text, "@step ")) {
        const char* p = text + 6;
        std::size_t n = 0;
        while (*p && *p != ' ' && n + 1 < sizeof(jobStep_)) jobStep_[n++] = *p++;
        jobStep_[n] = '\0';
        jobPercent_ = equal(jobStep_, "download") ? 0 : -1;
    } else if (starts_with(text, "@progress ")) {
        const char* p = text + 10;
        jobPercent_ = static_cast<int>(parse_long(p));
    } else if (starts_with(text, "@installed ")) {
        ++planDone_;
        log("installed ", text + 11);
    } else if (starts_with(text, "@removed ")) {
        log("removed ", text + 9);
    } else if (starts_with(text, "@restart ")) {
        copy(notice_, sizeof(notice_), "The driver works after a restart.");
    } else if (starts_with(text, "@rated")) {
        copy(notice_, sizeof(notice_), "Thanks, your rating was sent.");
        log("rated ", jobId_);
    }
    update_live();
}

void StoreApp::finished(int status) {
    const Job job = job_;
    job_ = Job::None;
    const bool ok = status == 0;
    switch (job) {
    case Job::Refresh:
        offline_ = !ok;
        if (ok) error_[0] = errorFor_[0] = '\0';
        break;
    case Job::List:
        if (ok || incomingCount_ > 0) {
            for (int i = 0; i < incomingCount_; ++i) items_[i] = incoming_[i];
            itemCount_ = incomingCount_;
            loaded_ = true;
            char count[16] = {};
            append_u64(count, sizeof(count), static_cast<std::uint64_t>(itemCount_));
            log("catalog: ", count, offline_ ? " items (offline)" : " items");
        }
        navStatus_[0] = '\0';
        if (offline_) {
            copy(navStatus_, sizeof(navStatus_), loaded_ ? "Offline \xC2\xB7 showing the last catalog" : "Offline");
        } else if (loaded_) {
            append_u64(navStatus_, sizeof(navStatus_), static_cast<std::uint64_t>(itemCount_));
            append(navStatus_, sizeof(navStatus_), " items \xC2\xB7 catalog up to date");
        }
        rebuild();
        break;
    case Job::Install:
    case Job::Remove:
    case Job::Update:
    case Job::Rate:
        if (!ok && !error_[0]) {
            copy(error_, sizeof(error_), "That didn't work. Try again.");
            copy(errorFor_, sizeof(errorFor_), jobId_);
        }
        log(ok ? "done" : "failed");
        if (job == Job::Rate && ok) enqueue(Job::Reviews, jobId_);
        enqueue(Job::List);
        break;
    case Job::Reviews:
        if (starts_with(page_, "item:")) rebuild();
        break;
    case Job::None:
        break;
    }
    jobItem_[0] = '\0';
    start_next();
}

// What the running job shows on the current page and in the nav pane.
void StoreApp::update_live() {
    const bool working = job_ == Job::Install || job_ == Job::Remove || job_ == Job::Update;
    char status[160] = {};
    if (working) {
        const char* verb = job_ == Job::Remove ? "Removing " : equal(jobStep_, "download") ? "Downloading "
                         : equal(jobStep_, "verify") ? "Checking " : equal(jobStep_, "install") ? "Installing " : "Preparing ";
        append(status, sizeof(status), verb);
        append(status, sizeof(status), jobItemName_[0] ? jobItemName_ : jobId_);
        if (jobPercent_ >= 0 && equal(jobStep_, "download")) {
            append(status, sizeof(status), " \xC2\xB7 ");
            append_u64(status, sizeof(status), static_cast<std::uint64_t>(jobPercent_));
            append(status, sizeof(status), "%");
        }
        if (planCount_ > 1) {
            append(status, sizeof(status), " \xC2\xB7 ");
            append_u64(status, sizeof(status), static_cast<std::uint64_t>(planDone_ + 1 > planCount_ ? planCount_ : planDone_ + 1));
            append(status, sizeof(status), " of ");
            append_u64(status, sizeof(status), static_cast<std::uint64_t>(planCount_));
        }
        if (!equal(navStatus_, status)) {
            copy(navStatus_, sizeof(navStatus_), status);
            if (nav_) nav_->invalidate();
        }
    }
    if (bar_) {
        bar_->set_visible(working);
        bar_->set_percent(equal(jobStep_, "download") ? jobPercent_ : -1);
    }
    if (hero_) hero_->set_status(working ? status : "");
    if (state_ && stateItem_) {
        const bool mine = working && (equal(jobId_, stateItem_->id) || equal(jobItem_, stateItem_->id));
        state_->set_visible(mine);
        if (stateButton_) stateButton_->set_visible(!mine);
        if (mine) {
            const char* verb = job_ == Job::Remove ? "Removing" : equal(jobStep_, "download") ? "Downloading"
                             : equal(jobStep_, "verify") ? "Checking" : "Installing";
            state_->set(verb, equal(jobStep_, "download") ? jobPercent_ : -1, stateItem_->size);
        }
    }
}

void StoreApp::open_item(const Item& item) {
    ui::AppManifest app;
    if (ui::find_app(item.name, app) && app.launch[0]) {
        const char* const argv[] = { app.launch, nullptr };
        std::spawn(app.launch, argv);
        log("opened ", item.name);
    } else {
        copy(error_, sizeof(error_), "The app's bundle was not found in /Apps or your Apps folder");
        copy(errorFor_, sizeof(errorFor_), item.id);
        rebuild();
    }
}

// ---- the page builder --------------------------------------------------------------

// A section's heading (Figma Apps 03: SemiBold 18), with "See all ›" to
// `more` when given.
void StoreApp::heading(const char* text, const char* more) {
    y_ += 24;
    ui::Label* label = own(new ui::Label(content(), text));
    label->set_font(&heading18());
    label->set_bounds({ columnX_, y_ + 2, columnWidth_ - 160, 24 });
    if (more) {
        const ui::Theme& t = ui::theme();
        ui::Button* all = own(new ui::Button(content(), "See all"));
        all->set_style(ui::Button::Style::Link);
        const int w = t.fontMedium().width("See all") + 20;
        all->set_bounds({ columnX_ + columnWidth_ - w, y_, w, 28 });
        all->on_click = [this, more] { navigate(more); };
        ui::ImageView* chevron = own(new ui::ImageView(content()));
        chevron->set_image(icon("chevron-right", t.color("accent/soft-text", t.accent), 14));
        chevron->set_bounds({ columnX_ + columnWidth_ - 14, y_ + 7, 14, 14 });
        all->set_bounds({ columnX_ + columnWidth_ - w, y_, w - 18, 28 });
    }
    y_ += 28 + 24;
}

void StoreApp::note(const char* text) {
    ui::Label* label = own(new ui::Label(content(), text));
    label->set_font(&ui::theme().fontSmall());
    label->set_color(&ui::Theme::textDim);
    label->set_bounds({ columnX_ + 4, y_, columnWidth_ - 8, 20 });
    y_ += 28;
}

void StoreApp::banner(const char* text, const char* iconName, Color fill, Color edge, Color ink) {
    Card* card = own(new Card(content()));
    card->set_fill(fill).set_edge(edge);
    card->set_bounds({ columnX_, y_, columnWidth_, 44 });
    ui::ImageView* image = own(new ui::ImageView(card));
    image->set_image(icon(iconName, ink, 18));
    image->set_bounds({ 14, 13, 18, 18 });
    ui::Label* label = own(new ui::Label(card, text));
    label->set_color(ink);
    label->set_bounds({ 44, 0, columnWidth_ - 60, 44 });
    y_ += 44 + 12;
}

void StoreApp::common_banners() {
    const ui::Theme& t = ui::theme();
    if (live_) {
        banner("This is the live image: install Zandex to a disk to get things from the Store.", "info", t.infoSoft,
               t.infoSoft, t.info);
    } else if (offline_) {
        banner("The Store can't be reached. This is the catalog from last time; F5 tries again.", "network-off",
               t.warningSoft, t.warningSoft, t.warning);
    }
    if (error_[0] && !errorFor_[0]) banner(error_, "alert", t.dangerSoft, t.dangerSoft, t.danger);
}

Card* StoreApp::begin_card() {
    card_ = own(new Card(content()));
    card_->set_bounds({ columnX_, y_, columnWidth_, 0 });
    cardY_ = 0;
    cardRows_ = 0;
    return card_;
}

Row* StoreApp::row(const char* iconName, const char* title, const char* description) {
    if (!card_) begin_card();
    Row* r = own(new Row(card_));
    r->set_icon(iconName).set_title(title);
    if (description) r->set_description(description);
    r->set_divider(cardRows_ > 0);
    const int h = description ? 64 : 52;
    r->set_bounds({ 0, cardY_, columnWidth_, h });
    cardY_ += h;
    ++cardRows_;
    rightEdge_ = 0;
    return r;
}

void StoreApp::end_card() {
    if (!card_) return;
    Rect b = card_->bounds();
    b.height = cardY_;
    card_->set_bounds(b);
    y_ += cardY_ + 8;
    card_ = nullptr;
}

void StoreApp::place_right(Row* r, ui::Control* control, int width, int height) {
    const Rect rb = r->bounds();
    const int right = rightEdge_ ? rightEdge_ - 8 : rb.width - 16;
    control->set_bounds({ right - width, (rb.height - height) / 2, width, height });
    rightEdge_ = right - width;
    r->set_value_right(rightEdge_ - 4);
}

ui::Button* StoreApp::row_button(Row* r, const char* text, ui::Button::Style style) {
    ui::Button* b = own(new ui::Button(r, text));
    b->set_style(style);
    int width = ui::theme().fontMedium().width(text) + 32;
    if (width < 84) width = 84;
    place_right(r, b, width, 32);
    return b;
}

ui::Button* StoreApp::action_button(ui::Control* parent, const Item& item, const Rect& where) {
    ui::Button* b = own(new ui::Button(parent, ""));
    b->set_bounds(where);
    const char* id = item.id;   // items_ stays where it is
    if (busy(id)) {
        const bool current = equal(jobId_, id) || equal(jobItem_, id);
        b->set_text(!current ? "Waiting\xE2\x80\xA6" : job_ == Job::Remove ? "Removing\xE2\x80\xA6" : "Installing\xE2\x80\xA6");
        b->set_enabled(false);
    } else if (equal(item.state, "none")) {
        b->set_text("Install");
        b->set_style(ui::Button::Style::Standard);
        b->set_enabled(!live_);
        b->on_click = [this, id] { enqueue(Job::Install, id); };
    } else if (equal(item.state, "update")) {
        b->set_text("Update");
        b->set_style(ui::Button::Style::Standard);
        b->set_enabled(!live_ && !item.system);
        b->on_click = [this, id] { enqueue(Job::Update, id); };
    } else if (equal(item.kind, "app")) {
        b->set_text("Open");
        b->set_style(ui::Button::Style::Standard);
        b->on_click = [this, id] {
            if (const Item* found = find(id)) open_item(*found);
        };
    } else {
        b->set_text("Installed");
        b->set_enabled(false);
    }
    return b;
}

int StoreApp::collect(const char* kinds, const Item** out) const {
    int n = 0;
    for (int i = 0; i < itemCount_; ++i) {
        if (!kinds[0] || find_ci(kinds, items_[i].kind) >= 0) out[n++] = &items_[i];
    }
    return n;
}

void StoreApp::grid(const Item* const* items, int count) {
    const int columns = columnWidth_ >= 780 ? 3 : columnWidth_ >= 500 ? 2 : 1;
    const int gap = 16;
    const int width = (columnWidth_ - gap * (columns - 1)) / columns;
    const int height = 148;
    for (int i = 0; i < count; ++i) {
        ItemCard* card = own(new ItemCard(content()));
        card->set_item(items[i]);
        card->set_bounds({ columnX_ + (i % columns) * (width + gap), y_ + (i / columns) * (height + gap), width, height });
        const char* id = items[i]->id;
        card->on_open = [this, id] {
            char to[80] = "item:";
            append(to, sizeof(to), id);
            navigate(to);
        };
        action_button(card, *items[i], { width - 16 - 104, height - 16 - 32, 104, 32 });
    }
    if (count > 0) y_ += ((count + columns - 1) / columns) * (height + gap);
}

void StoreApp::item_rows(const Item* const* items, int count, bool library) {
    for (int i = 0; i < count; ++i) {
        const Item& item = *items[i];
        char title[120] = {};
        append(title, sizeof(title), item.name);
        append(title, sizeof(title), "  \xC2\xB7  ");
        append(title, sizeof(title), library && item.installedVersion[0] ? item.installedVersion : item.version);
        char detail[200] = {};
        if (library && equal(item.state, "update")) {
            append(detail, sizeof(detail), "Version ");
            append(detail, sizeof(detail), item.version);
            append(detail, sizeof(detail), " is available \xC2\xB7 ");
            append_bytes(detail, sizeof(detail), item.size);
        } else if (library) {
            append(detail, sizeof(detail), kind_label(item.kind));
            append(detail, sizeof(detail), " \xC2\xB7 ");
            append_bytes(detail, sizeof(detail), item.installed);
            append(detail, sizeof(detail), item.system ? " \xC2\xB7 installed for everyone" : "");
        } else {
            append(detail, sizeof(detail), item.summary);
        }
        Row* r = row(item.icon[0] ? item.icon : "app", title, detail);
        const char* id = item.id;
        r->set_link(true);
        r->on_click = [this, id] {
            char to[80] = "item:";
            append(to, sizeof(to), id);
            navigate(to);
        };
        // The chevron's place is the button's: the row still opens the page.
        r->set_link(false);
        ui::Button* open = own(new ui::Button(r, ""));
        open->set_style(ui::Button::Style::Ghost);
        open->set_icon(icon("chevron", ui::theme().textDim, 16));
        open->on_click = [this, id] {
            char to[80] = "item:";
            append(to, sizeof(to), id);
            navigate(to);
        };
        place_right(r, open, 32, 32);
        ui::Button* action = action_button(r, item, {});
        place_right(r, action, 104, 32);
        if (!library) {
            char size[32] = {};
            append_bytes(size, sizeof(size), item.size);
            r->set_value(size);
        }
    }
}

void StoreApp::build_empty(const char* iconName, const char* headline, const char* detail) {
    const ui::Theme& t = ui::theme();
    y_ += 80;
    ui::ImageView* image = own(new ui::ImageView(content()));
    image->set_image(icon(iconName, t.textDim, 48));
    image->set_bounds({ columnX_ + (columnWidth_ - 48) / 2, y_, 48, 48 });
    y_ += 64;
    ui::Label* title = own(new ui::Label(content(), headline));
    title->set_font(&t.fontHeading());
    title->set_align(ui::AlignCenter | ui::AlignMiddle);
    title->set_bounds({ columnX_, y_, columnWidth_, 32 });
    y_ += 36;
    ui::Label* text = own(new ui::Label(content(), detail));
    text->set_color(&ui::Theme::textDim);
    text->set_align(ui::AlignCenter | ui::AlignMiddle);
    text->set_bounds({ columnX_, y_, columnWidth_, 24 });
    y_ += 40;
}

// Discover (Figma Apps 03): the editor's pick, popular apps, categories,
// what's new.
void StoreApp::build_home() {
    const ui::Theme& t = ui::theme();
    common_banners();
    const Item* all[kMaxItems];
    const int count = collect("", all);
    if (count == 0) {
        build_empty("layers", "The catalog is empty", "Nothing has been published yet.");
        return;
    }
    // The pick: the best-rated app.
    const Item* apps[kMaxItems];
    const int appCount = collect("app", apps);
    const Item* pick = appCount ? apps[0] : all[0];
    for (int i = 0; i < appCount; ++i) {
        if (apps[i]->ratingTenths > pick->ratingTenths) pick = apps[i];
    }
    Featured* hero = own(new Featured(content(), pick));
    hero->set_bounds({ columnX_, y_, columnWidth_, 212 });
    {
        ui::Button* install = action_button(hero, *pick, { 28, 152, 0, 32 });
        install->set_style(ui::Button::Style::OnAccent);
        const int w = t.fontMedium().width(install->text()) + 24;
        install->set_bounds({ 28, 152, w, 32 });
        ui::Button* details = own(new ui::Button(hero, "Details"));
        details->set_style(ui::Button::Style::GhostOnAccent);
        details->set_bounds({ 28 + w + 8, 152, t.fontMedium().width("Details") + 26, 32 });
        const char* id = pick->id;
        details->on_click = [this, id] {
            char to[80] = "item:";
            append(to, sizeof(to), id);
            navigate(to);
        };
    }
    y_ += 212;

    // Popular this week: the best-rated four.
    heading("Popular this week", "apps");
    const Item* top[4] = {};
    int topCount = 0;
    for (int k = 0; k < 4; ++k) {
        const Item* best = nullptr;
        for (int i = 0; i < count; ++i) {
            bool taken = false;
            for (int j = 0; j < topCount; ++j) taken = taken || top[j] == all[i];
            if (!taken && (!best || all[i]->ratingTenths * 1000 + all[i]->ratingCount > best->ratingTenths * 1000 + best->ratingCount)) best = all[i];
        }
        if (best) top[topCount++] = best;
    }
    const int gap = 12;
    const int cw = (columnWidth_ - 3 * gap) / 4;
    for (int i = 0; i < topCount; ++i) {
        AppCard* card = own(new AppCard(content(), top[i]));
        card->set_bounds({ columnX_ + i * (cw + gap), y_, i == 3 ? columnWidth_ - 3 * (cw + gap) : cw, 172 });
        const char* id = top[i]->id;
        card->on_open = [this, id] {
            char to[80] = "item:";
            append(to, sizeof(to), id);
            navigate(to);
        };
        ui::Button* b = action_button(card, *top[i], {});
        const int bw = t.fontMedium().width(b->text()) + 26;
        b->set_bounds({ card->bounds().width - 17 - bw, 127, bw, 28 });
    }
    y_ += 172;

    // Categories: the catalog's, as pills.
    heading("Categories");
    {
        static const struct { const char* name; const char* icon; } kCategories[] = {
            { "Photo & video", "image" }, { "Music", "music" }, { "Developer tools", "code" }, { "Games", "gamepad" },
            { "Writing", "file-text" }, { "System tools", "activity" }, { "Internet", "globe" }, { "Office", "calculator" },
            { "Themes", "palette" }, { "Drivers", "cpu" },
        };
        int x = 0, rowY = y_;
        for (const auto& cat : kCategories) {
            const int w = Chip::width_for(cat.name);
            if (x + w > columnWidth_) {
                x = 0;
                rowY += 36 + 8;
            }
            Chip* chip = own(new Chip(content(), cat.icon, cat.name));
            chip->set_bounds({ columnX_ + x, rowY, w, 36 });
            const char* name = cat.name;
            chip->on_click = [this, name] {
                if (equal(name, "Developer tools")) navigate("dev");
                else if (equal(name, "Games")) navigate("games");
                else if (equal(name, "Themes")) navigate("themes");
                else if (equal(name, "Drivers")) navigate("drivers");
                else {
                    static char to[80];
                    copy(to, sizeof(to), "cat:");
                    append(to, sizeof(to), name);
                    navigate(to);
                }
            };
            x += w + 8;
        }
        y_ = rowY + 36;
    }

    // New and updated: what has an update first, then the rest.
    heading("New and updated", "apps");
    const Item* recent[kMaxItems];
    int recentCount = 0;
    for (int i = 0; i < count; ++i) {
        if (equal(all[i]->state, "update")) recent[recentCount++] = all[i];
    }
    for (int i = 0; i < count && recentCount < 6; ++i) {
        if (!equal(all[i]->state, "update")) recent[recentCount++] = all[i];
    }
    begin_card();
    for (int i = 0; i < recentCount && i < 6; ++i) {
        const Item& item = *recent[i];
        char detail[160] = {};
        copy(detail, sizeof(detail), item.category[0] ? item.category : kind_label(item.kind));
        append(detail, sizeof(detail), " \xC2\xB7 version ");
        append(detail, sizeof(detail), item.version);
        Row* r = row(nullptr, item.name, detail);
        Color tileColor, glyph;
        tone_colors(item.tone, &tileColor, &glyph);
        r->set_tile(item.icon[0] ? item.icon : "app", glyph);
        const char* id = item.id;
        r->set_link(true);
        r->on_click = [this, id] {
            char to[80] = "item:";
            append(to, sizeof(to), id);
            navigate(to);
        };
        r->set_link(false);
        ui::Button* b = action_button(r, item, {});
        place_right(r, b, t.fontMedium().width(b->text()) + 26, 28);
        char rating[8];
        short_rating(item, rating, sizeof(rating));
        if (rating[0]) {
            ui::Label* value = own(new ui::Label(r, rating));
            value->set_font(&mono11());
            value->set_color(t.color("text/strong", t.text));
            place_right(r, value, mono11().width(rating), 16);
            ui::ImageView* star = own(new ui::ImageView(r));
            star->set_image(icon("star", t.color("text/strong", t.text), 12));
            place_right(r, star, 12, 12);
        }
    }
    end_card();
}

// Updates: what has a newer version.
void StoreApp::build_updates() {
    common_banners();
    const Item* list[kMaxItems];
    int n = 0;
    for (int i = 0; i < itemCount_; ++i) {
        if (equal(items_[i].state, "update")) list[n++] = &items_[i];
    }
    if (n == 0) {
        build_empty("refresh", "Everything is up to date", "Apps you installed from the Store have no updates.");
        return;
    }
    begin_card();
    item_rows(list, n, true);
    end_card();
}

// A category's apps (the catalog's "category" field).
void StoreApp::build_category(const char* name) {
    common_banners();
    const Item* list[kMaxItems];
    int n = 0;
    // "Photo & video" matches "Photo", "Video" ...: its first word.
    char word[32] = {};
    for (int i = 0; name[i] && name[i] != ' ' && i < 31; ++i) word[i] = name[i];
    for (int i = 0; i < itemCount_; ++i) {
        if (find_ci(items_[i].category, word) >= 0 || find_ci(items_[i].category, name) >= 0) list[n++] = &items_[i];
    }
    if (n == 0) {
        build_empty("layers", "Nothing in this category yet", "The catalog has no apps of this kind.");
        return;
    }
    grid(list, n);
}

void StoreApp::build_kind(const NavEntry& entry) {
    common_banners();
    const Item* list[kMaxItems];
    const int count = collect(entry.kinds, list);
    if (count == 0) {
        build_empty(entry.icon, "Nothing here yet", "The catalog has no items of this kind.");
        return;
    }
    if (equal(entry.id, "drivers")) {
        note("Drivers are installed for the whole PC, so only root can get them.");
    }
    if (equal(entry.id, "apps") || equal(entry.id, "themes")) {
        grid(list, count);
    } else {
        begin_card();
        item_rows(list, count, false);
        end_card();
    }
}

void StoreApp::build_library() {
    common_banners();
    const Item* updates[kMaxItems];
    const Item* installed[kMaxItems];
    int updateCount = 0, installedCount = 0;
    for (int i = 0; i < itemCount_; ++i) {
        if (equal(items_[i].state, "update")) updates[updateCount++] = &items_[i];
        else if (equal(items_[i].state, "installed")) installed[installedCount++] = &items_[i];
    }
    if (updateCount == 0 && installedCount == 0) {
        build_empty("layers", "Nothing installed from the Store yet", "What you get shows up here, with its updates.");
        return;
    }
    if (updateCount > 0) {
        heading("Updates");
        ui::Button* all = own(new ui::Button(content(), "Update all"));
        all->set_style(ui::Button::Style::Primary);
        all->set_bounds({ columnX_ + columnWidth_ - 112, y_ - 36, 112, 32 });
        all->set_enabled(!live_ && job_ == Job::None);
        all->on_click = [this] { enqueue(Job::Update); };
        begin_card();
        item_rows(updates, updateCount, true);
        end_card();
    } else {
        note("Everything is up to date.");
    }
    if (installedCount > 0) {
        heading("Installed");
        begin_card();
        item_rows(installed, installedCount, true);
        end_card();
    }
}

void StoreApp::build_search() {
    const char* query = search_.text();
    const Item* found[kMaxItems];
    int count = 0;
    char lowered[80] = {};
    for (std::size_t i = 0; query[i] && i + 1 < sizeof(lowered); ++i) lowered[i] = settings::lower(query[i]);
    for (int i = 0; i < itemCount_ && lowered[0]; ++i) {
        const Item& item = items_[i];
        if (find_ci(item.name, lowered) >= 0 || find_ci(item.id, lowered) >= 0 || find_ci(item.summary, lowered) >= 0 ||
            find_ci(item.category, lowered) >= 0 || find_ci(item.publisher, lowered) >= 0) {
            found[count++] = &item;
        }
    }
    char line[120] = {};
    append_u64(line, sizeof(line), static_cast<std::uint64_t>(count));
    append(line, sizeof(line), count == 1 ? " result for \xE2\x80\x9C" : " results for \xE2\x80\x9C");
    append(line, sizeof(line), query);
    append(line, sizeof(line), "\xE2\x80\x9D");
    if (count == 0) {
        build_empty("search", "Nothing found", line);
        return;
    }
    note(line);
    begin_card();
    item_rows(found, count, false);
    end_card();
}

void StoreApp::build_item(const char* id) {
    const ui::Theme& t = ui::theme();
    const Item* item = find(id);
    if (!item) {
        update_header("Store", nullptr);
        build_empty("search", "That item isn't in the catalog", id);
        return;
    }
    // The breadcrumb: the kind's page.
    const NavEntry* parent = &kNav[1];
    for (const NavEntry& e : kNav) {
        if (e.kinds[0] && find_ci(e.kinds, item->kind) >= 0) parent = &e;
    }
    copy(crumbTarget_, sizeof(crumbTarget_), parent->id);
    update_header("", nullptr);
    common_banners();
    if (equal(errorFor_, id) && error_[0]) {
        char text[240] = "Couldn't finish: ";
        append(text, sizeof(text), error_);
        banner(text, "alert", t.dangerSoft, t.dangerSoft, t.danger);
    }
    if (notice_[0]) {
        banner(notice_, "check", t.successSoft, t.successSoft, t.success);
        notice_[0] = '\0';
    }

    // Back to where it is listed (Figma Apps 04: "‹ Apps").
    {
        ui::Button* backLink = own(new ui::Button(content(), parent->title));
        backLink->set_style(ui::Button::Style::Ghost);
        backLink->set_icon(icon("chevron-left", t.color("text/strong", t.text), 16));
        backLink->set_bounds({ columnX_ - 6, y_, t.fontMedium().width(parent->title) + 40, 24 });
        backLink->on_click = [this] { back(); };
        y_ += 24 + 24;
    }
    hero_ = own(new Hero(content()));
    hero_->set_item(item, nullptr);
    hero_->set_bounds({ columnX_, y_, columnWidth_, 112 });
    const bool installed = !equal(item->state, "none");
    // The action (220 wide at the right), or what it is doing.
    stateItem_ = item;
    state_ = own(new InstallState(hero_));
    state_->set_bounds({ columnWidth_ - 220, 20, 220, 72 });
    state_->set_visible(false);
    stateButton_ = action_button(hero_, *item, { columnWidth_ - 220, 20, 220, 36 });
    if (equal(item->state, "none") || equal(item->state, "update")) stateButton_->set_style(ui::Button::Style::Primary);
    if (installed && !item->system && !busy(id)) {
        ui::Button* remove = own(new ui::Button(hero_, "Uninstall"));
        remove->set_style(ui::Button::Style::Ghost);
        remove->set_bounds({ columnWidth_ - 220, 62, 220, 28 });
        remove->set_enabled(!live_);
        const char* itemId = item->id;
        const char* name = item->name;
        remove->on_click = [this, itemId, name] {
            copy(removing_, sizeof(removing_), itemId);
            char title[96] = "Uninstall ";
            append(title, sizeof(title), name);
            append(title, sizeof(title), "?");
            sheet_.show(title, "Its files are removed from this PC. What you made with it stays.", "Uninstall", "Cancel");
        };
    }
    y_ += 112 + 24;

    if (equal(item->kind, "driver") && !installed) note("A driver is installed for the whole PC: sign in as root to get it.");
    if (item->system) note("Installed for everyone on this PC by root; only root updates or removes it.");

    // About at the left, the details card at the right (Figma "Columns").
    {
        const int aboutWidth = columnWidth_ - 360 - 24;
        const char* text = item->description[0] ? item->description : item->summary;
        ui::Label* about = own(new ui::Label(content(), "About"));
        about->set_font(&heading18());
        about->set_bounds({ columnX_, y_, 200, 24 });
        const int height = TextBlock::height_for(text, aboutWidth > 520 ? 520 : aboutWidth);
        TextBlock* block = own(new TextBlock(content()));
        block->set_text(text);
        block->set_bounds({ columnX_, y_ + 34, aboutWidth > 520 ? 520 : aboutWidth, height });
        // The details, as the design's "This app can" card.
        Card* facts = own(new Card(content()));
        const int rows = 4 + (item->license[0] ? 1 : 0);
        facts->set_bounds({ columnX_ + columnWidth_ - 360, y_, 360, 44 + rows * 44 });
        ui::Label* head = own(new ui::Label(facts, "Details"));
        head->set_font(&t.fontTitle());
        head->set_bounds({ 17, 12, 300, 20 });
        int ry = 44;
        auto fact = [&](const char* iconName, const char* name, const char* value) {
            Row* r = own(new Row(facts));
            r->set_icon(iconName).set_title(name).set_value(value).set_divider(true);
            r->set_bounds({ 1, ry, 358, 44 });
            ry += 44;
        };
        char v[200] = {};
        copy(v, sizeof(v), item->version);
        if (equal(item->state, "update")) {
            append(v, sizeof(v), " (you have ");
            append(v, sizeof(v), item->installedVersion);
            append(v, sizeof(v), ")");
        }
        fact("info", "Version", v);
        v[0] = '\0';
        append_bytes(v, sizeof(v), item->installed);
        append(v, sizeof(v), " installed");
        fact("hard-drive", "Size", v);
        fact("user", "Publisher", item->publisher);
        fact("layers", "Kind", kind_label(item->kind));
        if (item->license[0]) fact("shield", "License", item->license);
        const int used = 34 + height > 44 + rows * 44 ? 34 + height : 44 + rows * 44;
        y_ += used + 8;
    }

    if (item->depends[0]) {
        heading("Needs");
        note("These are installed first, by themselves.");
        begin_card();
        const char* p = item->depends;
        while (*p) {
            char dep[64] = {};
            std::size_t n = 0;
            while (*p && *p != ',' && n + 1 < sizeof(dep)) dep[n++] = *p++;
            if (*p == ',') ++p;
            const Item* other = find(dep);
            Row* r = row(other && other->icon[0] ? other->icon : "app", other ? other->name : dep,
                         other ? other->summary : "Not in the catalog");
            if (other) {
                r->set_value(equal(other->state, "none") ? "Will be installed" : "Installed");
                r->set_link(true);
                const char* otherId = other->id;
                r->on_click = [this, otherId] {
                    char to[80] = "item:";
                    append(to, sizeof(to), otherId);
                    navigate(to);
                };
            }
        }
        end_card();
    }

    heading("Ratings and reviews");
    begin_card();
    {
        char rating[64];
        rating_text(*item, rating, sizeof(rating));
        Row* r = row("sparkles", rating, installed ? "Rate it: 1 is poor, 5 is great. A few words are welcome."
                                                    : "Get it to rate it.");
        if (installed) {
            const char* itemId = item->id;
            for (int stars = 5; stars >= 1; --stars) {
                const char text[2] = { static_cast<char>('0' + stars), '\0' };
                ui::Button* b = own(new ui::Button(r, text));
                b->on_click = [this, itemId, stars] {
                    const char arg[2] = { static_cast<char>('0' + stars), '\0' };
                    enqueue(Job::Rate, itemId, arg, reviewBox_ ? reviewBox_->text() : "");
                };
                place_right(r, b, 36, 32);
            }
            Row* words = row(nullptr, "Your review");
            reviewBox_ = own(new ui::TextBox(words));
            reviewBox_->set_placeholder("Optional: what you think of it");
            place_right(words, reviewBox_, columnWidth_ - 160, 36);
        }
    }
    end_card();
    if (equal(reviewsFor_, id) && reviewCount_ > 0) {
        for (int i = 0; i < reviewCount_; ++i) {
            const Review& review = reviews_[i];
            const int height = TextBlock::height_for(review.text, columnWidth_ - 48);
            Card* card = own(new Card(content()));
            card->set_bounds({ columnX_, y_, columnWidth_, height + 60 });
            char head[120] = {};
            append_u64(head, sizeof(head), static_cast<std::uint64_t>(review.stars));
            append(head, sizeof(head), " of 5 \xC2\xB7 ");
            append(head, sizeof(head), review.name[0] ? review.name : "Someone");
            append(head, sizeof(head), " \xC2\xB7 ");
            append(head, sizeof(head), review.date);
            if (review.version[0]) {
                append(head, sizeof(head), " \xC2\xB7 version ");
                append(head, sizeof(head), review.version);
            }
            ui::Label* label = own(new ui::Label(card, head));
            label->set_font(&t.fontSmallMedium());
            label->set_color(&ui::Theme::textDim);
            label->set_bounds({ 24, 14, columnWidth_ - 48, 20 });
            TextBlock* block = own(new TextBlock(card));
            block->set_text(review.text);
            block->set_bounds({ 24, 38, columnWidth_ - 48, height });
            y_ += height + 60 + 8;
        }
    }
}

}  // namespace store

int main(int argc, char** argv) {
    if (argc > 1 && argv[1]) store::copy(store::gStartPage, sizeof(store::gStartPage), argv[1]);
    return ui::run<store::StoreApp>({ .width = 1238, .height = 766, .title = "Store" });
}
