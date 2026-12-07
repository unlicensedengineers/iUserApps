#pragma once
// Settings (plans/settings-app.md; Aster, the Figma page "Settings app"): a
// nav pane of categories on the left, pages of cards of setting rows on the
// right. Changes apply at once. v1 has the pages whose backing exists today
// (● in the spec); the others show "isn't available yet" (§3.12).
#include <cstdint.hpp>
#include <cstring.hpp>
#include <syscall.hpp>
#include <ui/controls.hpp>
#include <ui/dialogs.hpp>
#include <ui/graphics.hpp>
#include <ui/theme.hpp>
#include <ui/window.hpp>

namespace settings {

using ui::Color;
using ui::Rect;

constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);

// ---- text ------------------------------------------------------------------------

void copy(char* out, std::size_t size, const char* text);
void append(char* out, std::size_t size, const char* text);
void append_u64(char* out, std::size_t size, std::uint64_t value);
// "12.3 GB", "640 MB"
void append_bytes(char* out, std::size_t size, std::uint64_t bytes);
// An IPv4 address in network byte order.
void append_ip(char* out, std::size_t size, std::uint32_t address);
bool parse_ip(const char* text, std::uint32_t* address);
int prefix_length(std::uint32_t netmask);
std::uint32_t netmask_of(int prefix);
char lower(char c);
// Where `needle` (lower case) starts in `hay`, ignoring case; -1 if nowhere.
int find_ci(const char* hay, const char* needle);

// ---- files ------------------------------------------------------------------------

long read_file(const char* path, char* buffer, std::size_t capacity);
bool write_file(const char* path, const char* text);

// ---- icons ------------------------------------------------------------------------

// A line icon from /System/Assets/icons (or an absolute path: an app's) in
// one colour, loaded once.
const ui::Image* icon(const char* name, Color color, int size = 20);
// The design's faces at its sizes (by em, as Figma sizes them).
const ui::Font& semi13();      // Inter SemiBold 13
const ui::Font& heading18();   // Inter SemiBold 18
const ui::Font& mono11();      // JetBrains Mono 11
const ui::Font& mono12();      // JetBrains Mono 12
const ui::Font& heading48();   // Inter SemiBold 48 (Identify's number)
const ui::Font& mono_clock();  // JetBrains Mono Medium 40 (Date & time's clock)
// The account's key for a setting the desktop reads: "user.NAME.KEY".
void user_setting_key(char* out, std::size_t size, const char* key);

// ---- widgets ----------------------------------------------------------------------

// A white card (radius 12, a 1 px border) holding rows.
class Card : public ui::Control {
public:
    using ui::Control::Control;
    Card& set_fill(Color color) { fill_ = color; hasFill_ = true; invalidate(); return *this; }
    Card& set_edge(Color color) { edge_ = color; hasEdge_ = true; invalidate(); return *this; }

protected:
    void paint(ui::Canvas& canvas) override;

private:
    Color fill_ = {};
    Color edge_ = {};
    bool hasFill_ = false;
    bool hasEdge_ = false;
};

// One setting in a card: an icon, a title, a description (or why it is not
// available), a value at the right, and the control the page puts there.
class Row : public ui::Control {
public:
    explicit Row(ui::Control* card);
    Row& set_icon(const char* name) { icon_ = name; invalidate(); return *this; }
    Row& set_title(const char* text);
    Row& set_description(const char* text);
    Row& set_value(const char* text);
    // Opens something: the whole row is clickable, with a chevron.
    Row& set_link(bool link) { link_ = link; invalidate(); return *this; }
    // Not available: greyed, the description says why.
    Row& set_unavailable(bool unavailable) { unavailable_ = unavailable; invalidate(); return *this; }
    Row& set_divider(bool divider) { divider_ = divider; return *this; }
    Row& set_indent(bool indent) { indent_ = indent; return *this; }
    // The value text ends at x (left of the control placed there).
    Row& set_value_right(int x) { valueRight_ = x; return *this; }
    // A deep link or search landed here: tinted for a moment.
    Row& set_highlight(bool on) { highlight_ = on; invalidate(); return *this; }
    // A choice among the card's rows: a radio at the left (0 off, 1 on);
    // the row is clickable.
    Row& set_radio(int state) { radio_ = state; invalidate(); return *this; }
    // An app's icon tile (28, its own colour) instead of the line icon.
    Row& set_tile(const char* iconName, Color glyph) { tile_ = iconName; tileColor_ = glyph; invalidate(); return *this; }
    // A person's initials in a 36 px circle instead of the icon.
    Row& set_avatar(const char* initials) { copy(avatar_, sizeof(avatar_), initials); invalidate(); return *this; }
    // A status chip at the right ("Signed in").
    Row& set_chip(const char* iconName, const char* text, Color fill, Color ink) {
        chipIcon_ = iconName;
        copy(chip_, sizeof(chip_), text);
        chipFill_ = fill;
        chipInk_ = ink;
        invalidate();
        return *this;
    }
    const char* title() const { return title_; }

    ui::Callback<void()> on_click;

protected:
    void paint(ui::Canvas& canvas) override;
    bool key_down(const ui::KeyEvent& key) override;
    void mouse_up(const ui::MouseEvent& mouse) override;
    void mouse_enter() override { invalidate(); }
    void mouse_leave() override { invalidate(); }
    void focus_changed(bool) override { invalidate(); }
    bool focusable() const override { return link_ || radio_ >= 0; }
    Rect focus_ring(int* radius) const override;

private:
    const char* icon_ = nullptr;
    char title_[96] = {};
    char description_[160] = {};
    char value_[96] = {};
    bool link_ = false;
    bool unavailable_ = false;
    bool divider_ = false;
    bool indent_ = false;
    bool highlight_ = false;
    int valueRight_ = 0;
    int radio_ = -1;
    const char* tile_ = nullptr;
    Color tileColor_ = {};
    char avatar_[4] = {};
    const char* chipIcon_ = nullptr;
    char chip_[32] = {};
    Color chipFill_ = {};
    Color chipInk_ = {};
};

// The top of a page: an icon tile, a headline, a detail line; buttons and
// sliders the page adds sit at its right.
class StatusCard : public Card {
public:
    using Card::Card;
    StatusCard& set_icon(const char* name, Color tile, Color glyph);
    StatusCard& set_headline(const char* text);
    StatusCard& set_detail(const char* text);
    StatusCard& set_headline_font(const ui::Font* font) { headlineFont_ = font; invalidate(); return *this; }
    // A used/free bar under the text (0..1000 per mille, -1: none).
    StatusCard& set_bar(int permille) { bar_ = permille; invalidate(); return *this; }
    StatusCard& set_text_right(int x) { textRight_ = x; return *this; }
    // Tile and text at the top (controls go under the text).
    StatusCard& set_align_top(bool top) { alignTop_ = top; invalidate(); return *this; }
    // A status chip after the headline ("Connected").
    StatusCard& set_chip(const char* iconName, const char* text, Color fill, Color ink) {
        chipIcon_ = iconName;
        chipText_ = text;
        chipFill_ = fill;
        chipInk_ = ink;
        invalidate();
        return *this;
    }
    // The detail line in JetBrains Mono 11 (link speeds, addresses).
    StatusCard& set_detail_mono(bool mono) { detailMono_ = mono; invalidate(); return *this; }

protected:
    void paint(ui::Canvas& canvas) override;

private:
    const char* icon_ = nullptr;
    Color tile_ = {};
    Color glyph_ = {};
    char headline_[96] = {};
    char detail_[160] = {};
    const ui::Font* headlineFont_ = nullptr;
    int bar_ = -1;
    int textRight_ = 0;
    bool alignTop_ = false;
    const char* chipIcon_ = nullptr;
    const char* chipText_ = nullptr;
    Color chipFill_ = {};
    Color chipInk_ = {};
    bool detailMono_ = false;
};

// A status chip (Figma "Status · …"): 22 tall, r4, a 14 px icon and Medium 12.
// Returns its width.
int chip_width(const char* iconName, const char* text);
void draw_chip(ui::Canvas& canvas, int x, int y, const char* iconName, const char* text, Color fill, Color ink);

// A picture to choose (Personalization › Background).
class Thumb : public ui::Control {
public:
    using ui::Control::Control;
    Thumb& set_image(const ui::Image* image) { image_ = image; invalidate(); return *this; }
    Thumb& set_selected(bool selected) { selected_ = selected; invalidate(); return *this; }
    Thumb& set_label(const char* text);

    ui::Callback<void()> on_click;

protected:
    void paint(ui::Canvas& canvas) override;
    bool key_down(const ui::KeyEvent& key) override;
    void mouse_up(const ui::MouseEvent& mouse) override;
    void mouse_enter() override { invalidate(); }
    void mouse_leave() override { invalidate(); }
    bool focusable() const override { return true; }
    Rect focus_ring(int* radius) const override;

private:
    const ui::Image* image_ = nullptr;
    char label_[48] = {};
    bool selected_ = false;
};

// Colours to pick one of (Personalization › Colors › Accent colour): circles
// in a row, the chosen one ringed. Left/Right (or Home/End) choose as they
// move, as a radio group; a click chooses.
class Swatches : public ui::Control {
public:
    static constexpr int kSize = 28;
    static constexpr int kGap = 12;
    using ui::Control::Control;
    Swatches& add(Color color);
    Swatches& set_selected(int index) { selected_ = index; invalidate(); return *this; }
    int selected() const { return selected_; }
    int count() const { return count_; }
    // The width `count` swatches take.
    static int width_for(int count) { return count > 0 ? count * kSize + (count - 1) * kGap + 8 : 0; }

    ui::Callback<void(int)> on_choose;

protected:
    void paint(ui::Canvas& canvas) override;
    bool key_down(const ui::KeyEvent& key) override;
    void mouse_move(const ui::MouseEvent& mouse) override;
    void mouse_up(const ui::MouseEvent& mouse) override;
    void mouse_leave() override { hover_ = -1; invalidate(); }
    void focus_changed(bool) override { invalidate(); }
    bool focusable() const override { return count_ > 0; }
    Rect focus_ring(int* radius) const override;

private:
    Rect swatch(int index) const;
    int at(int x, int y) const;
    void choose(int index);

    Color colors_[16] = {};
    int count_ = 0;
    int selected_ = -1;
    int hover_ = -1;
};

// ---- the app ----------------------------------------------------------------------

class SettingsApp;
using BuildFn = void (SettingsApp::*)();

struct PageInfo {
    const char* id;
    const char* title;
    const char* parent;        // the category's id; nullptr for a category
    const char* icon;
    const char* description;   // on the category page's link row
    BuildFn build;             // nullptr: not available yet
    const char* unavailable;   // why (one sentence), for those
};

const PageInfo* find_page(const char* id);
const PageInfo* pages(int* count);

// A search entry: a setting, the page it is on, words that find it too.
struct SearchEntry {
    const char* title;
    const char* page;
    const char* words;
    const char* icon;
    const char* path;   // "Settings > Apps > Defaults" (the launcher's results)
};
const SearchEntry* search_entries(int* count);

}  // namespace settings
