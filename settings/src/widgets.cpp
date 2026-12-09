// Settings' building blocks (plans/settings-app.md §3): cards, rows, the
// status card, picture thumbnails; and small text and file helpers.
#include "settings.hpp"

#include <fcntl.h>
#include <instantos/accounts.h>
#include <instantos/paths.h>

namespace settings {

// ---- text ------------------------------------------------------------------------

void copy(char* out, std::size_t size, const char* text) {
    std::size_t n = 0;
    for (; text && text[n] && n + 1 < size; ++n) out[n] = text[n];
    out[n] = '\0';
}

void append(char* out, std::size_t size, const char* text) {
    std::size_t n = std::strlen(out);
    for (; text && *text && n + 1 < size; ++text) out[n++] = *text;
    out[n] = '\0';
}

void append_u64(char* out, std::size_t size, std::uint64_t value) {
    char digits[24];
    int n = 0;
    do {
        digits[n++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value && n < 23);
    char text[24];
    for (int i = 0; i < n; ++i) text[i] = digits[n - 1 - i];
    text[n] = '\0';
    append(out, size, text);
}

void append_bytes(char* out, std::size_t size, std::uint64_t bytes) {
    const char* const units[] = { "bytes", "KB", "MB", "GB", "TB" };
    int unit = 0;
    std::uint64_t tenths = bytes * 10;
    while (unit < 4 && bytes >= 1000) {
        tenths = bytes * 10 / 1024;
        bytes /= 1024;
        ++unit;
    }
    append_u64(out, size, tenths / 10);
    if (unit > 0 && tenths < 1000 && tenths % 10) {
        append(out, size, ".");
        append_u64(out, size, tenths % 10);
    }
    append(out, size, " ");
    append(out, size, units[unit]);
}

void append_ip(char* out, std::size_t size, std::uint32_t address) {
    for (int i = 0; i < 4; ++i) {
        if (i) append(out, size, ".");
        append_u64(out, size, (address >> (8 * i)) & 0xFF);
    }
}

bool parse_ip(const char* text, std::uint32_t* address) {
    std::uint32_t value = 0;
    for (int part = 0; part < 4; ++part) {
        if (part > 0) {
            if (*text != '.') return false;
            ++text;
        }
        if (*text < '0' || *text > '9') return false;
        if (text[0] == '0' && text[1] >= '0' && text[1] <= '9') return false;   // no leading zeros (§8)
        std::uint32_t octet = 0;
        int digits = 0;
        while (*text >= '0' && *text <= '9' && digits < 4) {
            octet = octet * 10 + static_cast<std::uint32_t>(*text++ - '0');
            ++digits;
        }
        if (octet > 255 || digits > 3) return false;
        value |= octet << (8 * part);
    }
    if (*text != '\0') return false;
    *address = value;
    return true;
}

int prefix_length(std::uint32_t netmask) {
    int bits = 0;
    for (int i = 0; i < 32; ++i) {
        if (netmask & (1u << i)) ++bits;
    }
    return bits;
}

std::uint32_t netmask_of(int prefix) {
    // Network byte order: the first octet is the low byte.
    const std::uint32_t host = prefix <= 0 ? 0 : prefix >= 32 ? 0xFFFFFFFFu : ~((1u << (32 - prefix)) - 1);
    return ((host >> 24) & 0xFF) | ((host >> 8) & 0xFF00) | ((host << 8) & 0xFF0000) | ((host << 24) & 0xFF000000u);
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

int find_ci(const char* hay, const char* needle) {
    const std::size_t n = std::strlen(needle);
    if (n == 0) return 0;
    for (int i = 0; hay[i]; ++i) {
        std::size_t k = 0;
        while (k < n && hay[i + k] && lower(hay[i + k]) == needle[k]) ++k;
        if (k == n) return i;
    }
    return -1;
}

// ---- files ------------------------------------------------------------------------

long read_file(const char* path, char* buffer, std::size_t capacity) {
    const std::FileHandle file = std::open(path, O_RDONLY);
    if (file == fail) {
        buffer[0] = '\0';
        return -1;
    }
    std::size_t total = 0;
    while (total + 1 < capacity) {
        const std::uint64_t got = std::read(file, buffer + total, capacity - 1 - total);
        if (got == fail || got == 0) break;
        total += got;
    }
    buffer[total] = '\0';
    std::close(file);
    return static_cast<long>(total);
}

bool write_file(const char* path, const char* text) {
    const std::FileHandle file = std::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file == fail) return false;
    const std::size_t length = std::strlen(text);
    const bool ok = std::write(file, text, length) == length;
    std::close(file);
    return ok;
}

// ---- icons ------------------------------------------------------------------------

namespace {
struct CachedIcon {
    char name[160];
    Color color;
    int size;
    ui::Image image;
    bool loaded;
};
CachedIcon gIcons[96];
int gIconCount = 0;
}  // namespace

const ui::Image* icon(const char* name, Color color, int size) {
    if (!name) return nullptr;
    for (int i = 0; i < gIconCount; ++i) {
        CachedIcon& c = gIcons[i];
        if (c.size == size && c.color.r == color.r && c.color.g == color.g && c.color.b == color.b &&
            std::strcmp(c.name, name) == 0) {
            return c.loaded ? &c.image : nullptr;
        }
    }
    if (gIconCount >= 96) return nullptr;
    CachedIcon& c = gIcons[gIconCount++];
    copy(c.name, sizeof(c.name), name);
    c.color = color;
    c.size = size;
    char path[256] = {};
    if (name[0] == '/') {
        copy(path, sizeof(path), name);
    } else {
        copy(path, sizeof(path), INSTANTOS_ICONS_DIR);
        append(path, sizeof(path), name);
        append(path, sizeof(path), ".svg");
    }
    c.loaded = c.image.load_svg(path, size, size);
    if (c.loaded) c.image.tint(color);
    return c.loaded ? &c.image : nullptr;
}

// ---- Card -------------------------------------------------------------------------

void Card::paint(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    const Rect all = { 0, 0, bounds().width, bounds().height };
    canvas.fill_rounded(all, t.cardRadius, hasFill_ ? fill_ : t.window);
    canvas.frame(all, hasEdge_ ? edge_ : t.border, 1, t.cardRadius);
}

// ---- Row --------------------------------------------------------------------------

Row::Row(ui::Control* card) : ui::Control(card) {}

Row& Row::set_title(const char* text) {
    copy(title_, sizeof(title_), text);
    invalidate();
    return *this;
}

Row& Row::set_description(const char* text) {
    copy(description_, sizeof(description_), text);
    invalidate();
    return *this;
}

Row& Row::set_value(const char* text) {
    copy(value_, sizeof(value_), text);
    invalidate();
    return *this;
}

void Row::paint(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    const int w = bounds().width;
    const int h = bounds().height;
    if (highlight_) {
        canvas.fill_rounded({ 4, 4, w - 8, h - 8 }, t.rowRadius, t.accentSoft);
    } else if (link_ && hovered()) {
        canvas.fill_rounded({ 4, 4, w - 8, h - 8 }, t.rowRadius, t.subtle);
    }
    if (divider_) {
        canvas.fill({ indent_ ? 52 : 0, 0, indent_ ? w - 52 : w, 1 }, t.divider);
    }
    // The design's row: a 16 px icon at 16, the text at 44.
    int x = 16;
    const Color strong = t.color("text/strong", t.text);
    if (radio_ >= 0) {
        const ui::Point c = { 16 + 9, h / 2 };
        if (radio_ > 0) {
            canvas.fill_circle(c, 9, unavailable_ ? t.textDisabled : t.accent);
            canvas.fill_circle(c, 3, t.accentText);
        } else {
            canvas.fill_circle(c, 9, hovered() && !unavailable_ ? t.textDim : t.borderControl);
            canvas.fill_circle(c, 8, t.window);
        }
        x = 46;
    } else if (avatar_[0]) {
        const ui::Point c = { 16 + 18, h / 2 };
        canvas.fill_circle(c, 18, t.accentSoft);
        canvas.text({ 16, h / 2 - 8, 36, 16 }, avatar_, t.fontSmallMedium(), t.color("accent/soft-text", t.accent),
                    ui::AlignCenter | ui::AlignMiddle);
        x = 64;
    } else if (tile_) {
        canvas.fill_rounded({ 16, (h - 28) / 2, 28, 28 }, 6, t.subtle);
        if (const ui::Image* image = icon(tile_, tileColor_, 14)) {
            canvas.image(*image, ui::Point { 23, (h - 14) / 2 });
        }
        x = 56;
    } else if (icon_) {
        if (const ui::Image* image = icon(icon_, unavailable_ ? t.textDisabled : strong, 16)) {
            canvas.image(*image, ui::Point { 16, (h - 16) / 2 });
        }
        x = 44;
    } else if (indent_) {
        x = 44;
    }
    int right = valueRight_ > 0 ? valueRight_ : (link_ ? w - 44 : w - 16);
    if (chip_[0]) {
        const int cw = chip_width(chipIcon_, chip_);
        draw_chip(canvas, right - cw, (h - 22) / 2, chipIcon_, chip_, chipFill_, chipInk_);
        right -= cw + 12;
    }
    int valueWidth = 0;
    if (value_[0]) {
        valueWidth = t.font().width(value_) + 12;
        if (valueWidth > (right - x) / 2) valueWidth = (right - x) / 2;
        canvas.text({ right - valueWidth, 0, valueWidth, h }, value_, t.font(),
                    unavailable_ ? t.textDisabled : t.textDim, ui::AlignRight | ui::AlignMiddle);
    }
    const int textWidth = right - valueWidth - x - 8;
    const Color titleColor = unavailable_ ? t.textDisabled : t.text;
    if (description_[0]) {
        canvas.text({ x, (h - 38) / 2, textWidth, 20 }, title_, t.font(), titleColor);
        canvas.text({ x, (h - 38) / 2 + 22, textWidth, 16 }, description_, t.fontSmall(),
                    unavailable_ ? t.textDisabled : t.textDim);
    } else {
        canvas.text({ x, 0, textWidth, h }, title_, t.font(), titleColor);
    }
    if (link_) {
        if (const ui::Image* chevron = icon("chevron-right", hovered() ? t.text : t.textDim, 16)) {
            canvas.image(*chevron, ui::Point { w - 32, (h - 16) / 2 });
        }
    }
}

Rect Row::focus_ring(int* radius) const {
    *radius = ui::theme().rowRadius;
    return { 2, 2, bounds().width - 4, bounds().height - 4 };
}

bool Row::key_down(const ui::KeyEvent& key) {
    if ((link_ || radio_ >= 0) && (key.key == std::KeyEnter || key.key == std::KeypadEnter || key.key == std::KeySpace)) {
        if (on_click) on_click();
        return true;
    }
    return false;
}

void Row::mouse_up(const ui::MouseEvent& mouse) {
    if ((link_ || radio_ >= 0) && mouse.button == ui::MouseLeft && Rect { 0, 0, bounds().width, bounds().height }.contains(mouse.x, mouse.y)) {
        if (on_click) on_click();
    }
}

// ---- StatusCard --------------------------------------------------------------------

StatusCard& StatusCard::set_icon(const char* name, Color tile, Color glyph) {
    icon_ = name;
    tile_ = tile;
    glyph_ = glyph;
    invalidate();
    return *this;
}

StatusCard& StatusCard::set_headline(const char* text) {
    copy(headline_, sizeof(headline_), text);
    invalidate();
    return *this;
}

StatusCard& StatusCard::set_detail(const char* text) {
    copy(detail_, sizeof(detail_), text);
    invalidate();
    return *this;
}

// The design's top card (Figma Settings 04 "Connected"): a 40 px tile (r10)
// at 17, the name in SemiBold 18 with its chip, a detail line under it.
void StatusCard::paint(ui::Canvas& canvas) {
    Card::paint(canvas);
    const ui::Theme& t = ui::theme();
    const int h = bounds().height;
    int x = 17;
    const bool atTop = bar_ >= 0 || alignTop_;
    if (icon_) {
        const Rect tile = { 17, atTop ? 19 : (h - 40) / 2, 40, 40 };
        canvas.fill_rounded(tile, 10, tile_);
        if (const ui::Image* image = icon(icon_, glyph_, 20)) {
            canvas.image(*image, ui::Point { tile.x + 10, tile.y + 10 });
        }
        x = 73;
    }
    const int right = textRight_ > 0 ? textRight_ : bounds().width - 17;
    const ui::Font& font = headlineFont_ ? *headlineFont_ : heading18();
    const int top = atTop ? 17 : (h - 44) / 2;
    canvas.text({ x, top, right - x, 24 }, headline_, font, t.text, ui::AlignLeft | ui::AlignMiddle, -0.27f);
    if (chipText_) {
        const int cx = x + font.width(headline_) + 8;
        if (cx + chip_width(chipIcon_, chipText_) <= right) draw_chip(canvas, cx, top + 1, chipIcon_, chipText_, chipFill_, chipInk_);
    }
    canvas.text({ x, top + 28, right - x, 16 }, detail_, detailMono_ ? mono11() : t.fontSmall(), t.textDim);
    if (bar_ >= 0) {
        const Rect track = { x, top + 56, right - x, 6 };
        canvas.fill_rounded(track, 3, t.subtle);
        const int used = track.width * (bar_ > 1000 ? 1000 : bar_) / 1000;
        if (used > 0) {
            canvas.fill_rounded({ track.x, track.y, used < 6 ? 6 : used, track.height }, 3,
                                bar_ > 900 ? t.danger : t.accent);
        }
    }
}

int chip_width(const char* iconName, const char* text) {
    return (iconName ? 6 + 14 + 4 : 8) + ui::theme().fontSmallMedium().width(text) + 8;
}

void draw_chip(ui::Canvas& canvas, int x, int y, const char* iconName, const char* text, Color fill, Color ink) {
    const ui::Theme& t = ui::theme();
    const int w = chip_width(iconName, text);
    canvas.fill_rounded({ x, y, w, 22 }, 4, fill);
    int tx = x + 8;
    if (iconName) {
        if (const ui::Image* i = icon(iconName, ink, 14)) canvas.image(*i, ui::Point { x + 6, y + 4 });
        tx = x + 24;
    }
    canvas.text({ tx, y + 3, w - (tx - x), 16 }, text, t.fontSmallMedium(), ink);
}

// ---- Thumb -------------------------------------------------------------------------

Thumb& Thumb::set_label(const char* text) {
    copy(label_, sizeof(label_), text);
    invalidate();
    return *this;
}

void Thumb::paint(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    const int w = bounds().width;
    const int h = bounds().height - 24;
    const Rect picture = { 0, 0, w, h };
    if (image_ && image_->valid()) {
        canvas.image(*image_, picture);
    } else {
        canvas.gradient(picture, t.accentSoft, t.accent, true);
    }
    // Rounded corners: the card's colour cut into the picture's corners.
    canvas.frame(picture, t.window, 3, t.radius + 2);
    canvas.frame(picture, selected_ ? t.accent : hovered() ? t.borderControl : t.border, selected_ ? 3 : 1, t.radius);
    canvas.text({ 0, h + 4, w, 20 }, label_, selected_ ? t.fontMedium() : t.fontSmall(), selected_ ? t.text : t.textDim,
                ui::AlignCenter | ui::AlignMiddle);
}

Rect Thumb::focus_ring(int* radius) const {
    *radius = ui::theme().radius + 4;
    return { -4, -4, bounds().width + 8, bounds().height - 24 + 8 };
}

bool Thumb::key_down(const ui::KeyEvent& key) {
    if (key.key == std::KeyEnter || key.key == std::KeypadEnter || key.key == std::KeySpace) {
        if (on_click) on_click();
        return true;
    }
    return false;
}

void Thumb::mouse_up(const ui::MouseEvent& mouse) {
    if (mouse.button == ui::MouseLeft && Rect { 0, 0, bounds().width, bounds().height }.contains(mouse.x, mouse.y)) {
        if (on_click) on_click();
    }
}

// ---- Swatches ---------------------------------------------------------------------

Swatches& Swatches::add(Color color) {
    if (count_ < 16) colors_[count_++] = color;
    invalidate();
    return *this;
}

Rect Swatches::swatch(int index) const {
    return { 4 + index * (kSize + kGap), (bounds().height - kSize) / 2, kSize, kSize };
}

int Swatches::at(int x, int y) const {
    for (int i = 0; i < count_; ++i) {
        const Rect r = swatch(i);
        if (Rect { r.x - kGap / 2, r.y - 4, r.width + kGap, r.height + 8 }.contains(x, y)) return i;
    }
    return -1;
}

void Swatches::paint(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    for (int i = 0; i < count_; ++i) {
        const Rect r = swatch(i);
        canvas.fill_circle({ r.x + kSize / 2, r.y + kSize / 2 }, kSize / 2, colors_[i]);
        // An edge so each reads against the card; the chosen one ringed in
        // the text colour, the one under the pointer in the control edge.
        canvas.frame(r, t.border, 1, kSize / 2);
        if (i == selected_) {
            canvas.frame({ r.x - 4, r.y - 4, r.width + 8, r.height + 8 }, t.text, 2, kSize / 2 + 4);
        } else if (i == hover_) {
            canvas.frame({ r.x - 4, r.y - 4, r.width + 8, r.height + 8 }, t.borderControl, 1, kSize / 2 + 4);
        }
    }
}

Rect Swatches::focus_ring(int* radius) const {
    const Rect r = swatch(selected_ >= 0 ? selected_ : 0);
    *radius = kSize / 2 + 8;
    return { r.x - 8, r.y - 8, r.width + 16, r.height + 16 };
}

void Swatches::choose(int index) {
    if (index < 0 || index >= count_ || index == selected_) return;
    selected_ = index;
    invalidate();
    if (on_choose) on_choose(index);
}

bool Swatches::key_down(const ui::KeyEvent& key) {
    switch (key.key) {
        case std::KeyLeft: case std::KeyUp: choose(selected_ > 0 ? selected_ - 1 : 0); return true;
        case std::KeyRight: case std::KeyDown: choose(selected_ + 1 < count_ ? selected_ + 1 : count_ - 1); return true;
        case std::KeyHome: choose(0); return true;
        case std::KeyEnd: choose(count_ - 1); return true;
        default: return false;
    }
}

void Swatches::mouse_move(const ui::MouseEvent& mouse) {
    const int index = at(mouse.x, mouse.y);
    if (index != hover_) {
        hover_ = index;
        invalidate();
    }
}

void Swatches::mouse_up(const ui::MouseEvent& mouse) {
    if (mouse.button == ui::MouseLeft) choose(at(mouse.x, mouse.y));
}

}  // namespace settings

namespace settings {

namespace {
const ui::Font& em_font(ui::Font& font, bool& tried, const char* file, float size, const ui::Font& fallback) {
    if (!tried) {
        tried = true;
        char path[160] = INSTANTOS_FONTS_DIR;
        append(path, sizeof(path), file);
        font.load_em(path, size);
    }
    return font.valid() ? font : fallback;
}
}  // namespace

const ui::Font& semi13() {
    static ui::Font f;
    static bool tried = false;
    return em_font(f, tried, "Inter-SemiBold.ttf", 13.0f, ui::theme().fontTitle());
}
const ui::Font& heading18() {
    static ui::Font f;
    static bool tried = false;
    return em_font(f, tried, "Inter-SemiBold.ttf", 18.0f, ui::theme().fontHeading());
}
const ui::Font& heading48() {
    static ui::Font f;
    static bool tried = false;
    return em_font(f, tried, "Inter-SemiBold.ttf", 48.0f, ui::theme().fontHeading());
}
const ui::Font& mono_clock() {
    static ui::Font f;
    static bool tried = false;
    return em_font(f, tried, "JetBrainsMono-Medium.ttf", 40.0f, ui::theme().fontHeading());
}
const ui::Font& mono11() {
    static ui::Font f;
    static bool tried = false;
    return em_font(f, tried, "JetBrainsMono-Regular.ttf", 11.0f, ui::theme().fontMono());
}
const ui::Font& mono12() {
    static ui::Font f;
    static bool tried = false;
    return em_font(f, tried, "JetBrainsMono-Regular.ttf", 12.0f, ui::theme().fontMono());
}

void user_setting_key(char* out, std::size_t size, const char* key) {
    out[0] = '\0';
    ac_account me = {};
    if (ac_me(&me) == 0 && me.uid != 0) {
        append(out, size, "user.");
        append(out, size, me.name);
        append(out, size, ".");
    }
    append(out, size, key);
}

}  // namespace settings
