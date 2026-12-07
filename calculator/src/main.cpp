// Calculator (Figma Apps 12 "Calculator & Clock"): the four sums, percent and
// sign, a line with what is being worked out over the number. Numbers are
// written as the design does: a space between thousands, a decimal comma.
#include <cstdint.hpp>
#include <cstdio.hpp>
#include <cstring.hpp>
#include <instantos/paths.h>
#include <ui/app.hpp>
#include <ui/clipboard.hpp>
#include <ui/ui.hpp>

namespace {

using ui::Color;
using ui::Rect;

constexpr int kMaxDigits = 15;
constexpr int kKeyW = 74, kKeyH = 56, kGap = 6, kLeft = 12, kTop = 108;

const ui::Font& em(const char* file, float size, ui::Font& f, bool& tried, const ui::Font& fallback) {
    if (!tried) {
        tried = true;
        char path[128];
        std::snprintf(path, sizeof(path), "%s%s", INSTANTOS_FONTS_DIR, file);
        f.load_em(path, size);
    }
    return f.valid() ? f : fallback;
}
const ui::Font& mono40() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Medium.ttf", 40, f, t, ui::theme().fontHeading()); }
const ui::Font& mono28() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Medium.ttf", 28, f, t, ui::theme().fontHeading()); }
const ui::Font& mono20() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Medium.ttf", 20, f, t, ui::theme().fontTitle()); }
const ui::Font& mono12() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Regular.ttf", 12, f, t, ui::theme().fontMono()); }
const ui::Font& key15() { static ui::Font f; static bool t = false; return em("Inter-Medium.ttf", 15, f, t, ui::theme().fontMedium()); }

const ui::Image* icon(const char* name, Color color) {
    static ui::Image image;
    static std::uint32_t key = 0xFFFFFFFF, generation = 0;
    const std::uint32_t k = static_cast<std::uint32_t>(color.r) << 16 | static_cast<std::uint32_t>(color.g) << 8 | color.b;
    if (k != key || generation != ui::theme_generation()) {
        key = k;
        generation = ui::theme_generation();
        char path[96];
        std::snprintf(path, sizeof(path), "%s%s.svg", INSTANTOS_ICONS_DIR, name);
        image.reset();
        if (image.load_svg(path, 18, 18)) image.tint(color);
    }
    return image.valid() ? &image : nullptr;
}

double pow10(int n) {
    double v = 1;
    for (int i = 0; i < n; ++i) v *= 10;
    return v;
}

// "1 284,5", "-0,25", "1,2e+20"; up to 12 significant digits.
void format_number(double v, char* out, std::size_t size) {
    if (v != v || v > 1e300 || v < -1e300) {
        std::snprintf(out, size, "Error");
        return;
    }
    char text[64];
    int n = 0;
    if (v < 0) {
        text[n++] = '-';
        v = -v;
    }
    if (v != 0 && (v >= 1e15 || v < 1e-9)) {
        // Scientific: d,ddde±x.
        int exp = 0;
        while (v >= 10) v /= 10, ++exp;
        while (v < 1) v *= 10, --exp;
        long long m = static_cast<long long>(v * 1e9 + 0.5);
        if (m >= 10000000000LL) m /= 10, ++exp;
        char digits[16];
        std::snprintf(digits, sizeof(digits), "%lld", m);
        text[n++] = digits[0];
        int last = 9;
        while (last > 0 && digits[last] == '0') --last;
        if (last > 0) {
            text[n++] = ',';
            for (int i = 1; i <= last; ++i) text[n++] = digits[i];
        }
        n += std::snprintf(text + n, sizeof(text) - static_cast<std::size_t>(n), "e%c%d", exp < 0 ? '-' : '+', exp < 0 ? -exp : exp);
        text[n] = '\0';
        std::snprintf(out, size, "%s", text);
        return;
    }
    int intDigits = 1;
    for (double x = v; x >= 10; x /= 10) ++intDigits;
    int frac = 12 - intDigits;
    if (frac < 0) frac = 0;
    if (frac > 10) frac = 10;
    const double scale = pow10(frac);
    const unsigned long long whole = static_cast<unsigned long long>(v * scale + 0.5);
    const unsigned long long s = static_cast<unsigned long long>(scale);
    unsigned long long ip = whole / s, fp = whole % s;
    char ints[32];
    int k = 0;
    do {
        ints[k++] = static_cast<char>('0' + ip % 10);
        ip /= 10;
    } while (ip);
    for (int i = k - 1; i >= 0; --i) {
        text[n++] = ints[i];
        if (i > 0 && i % 3 == 0) text[n++] = ' ';
    }
    if (fp) {
        char fd[16];
        for (int i = frac - 1; i >= 0; --i) {
            fd[i] = static_cast<char>('0' + fp % 10);
            fp /= 10;
        }
        int last = frac - 1;
        while (last >= 0 && fd[last] == '0') --last;
        if (last >= 0) {
            text[n++] = ',';
            for (int i = 0; i <= last; ++i) text[n++] = fd[i];
        }
    }
    text[n] = '\0';
    std::snprintf(out, size, "%s", text);
}

// What was typed ("1027,60") as shown: grouped, the typed zeros kept.
void format_entry(const char* entry, char* out, std::size_t size) {
    char text[64];
    int n = 0;
    const char* p = entry;
    if (*p == '-') text[n++] = *p++;
    int ints = 0;
    while (p[ints] && p[ints] != ',') ++ints;
    for (int i = 0; i < ints; ++i) {
        text[n++] = p[i];
        const int left = ints - 1 - i;
        if (left > 0 && left % 3 == 0) text[n++] = ' ';
    }
    for (const char* q = p + ints; *q && n < 60; ++q) text[n++] = *q;
    text[n] = '\0';
    std::snprintf(out, size, "%s", text);
}

double parse_entry(const char* entry) {
    double v = 0, scale = 0;
    bool negative = false;
    for (const char* p = entry; *p; ++p) {
        if (*p == '-') negative = true;
        else if (*p == ',') scale = 1;
        else if (*p >= '0' && *p <= '9') {
            if (scale > 0) {
                scale /= 10;
                v += (*p - '0') * scale;
            } else {
                v = v * 10 + (*p - '0');
            }
        }
    }
    return negative ? -v : v;
}

const char* op_symbol(char op) {
    switch (op) {
        case '+': return "+";
        case '-': return "\xE2\x88\x92";
        case '*': return "\xC3\x97";
        case '/': return "\xC3\xB7";
        default: return "";
    }
}

// The keys, row by row (Figma): kind 0 a number, 1 a function, 2 an
// operator, 3 equals.
struct Key {
    const char* label;
    char code;
    int kind;
};
const Key kKeys[20] = {
    { "C", 'C', 1 },  { "\xC2\xB1", 'n', 1 }, { "%", '%', 1 }, { "\xC3\xB7", '/', 2 },
    { "7", '7', 0 },  { "8", '8', 0 },        { "9", '9', 0 }, { "\xC3\x97", '*', 2 },
    { "4", '4', 0 },  { "5", '5', 0 },        { "6", '6', 0 }, { "\xE2\x88\x92", '-', 2 },
    { "1", '1', 0 },  { "2", '2', 0 },        { "3", '3', 0 }, { "+", '+', 2 },
    { "0", '0', 0 },  { ",", ',', 0 },        { "", 'b', 1 },  { "=", '=', 3 },
};

}  // namespace

class Calculator : public ui::Window {
protected:
    void on_paint(ui::Canvas& c, const Rect& dirty) override;
    void on_mouse_down(const ui::MouseEvent& m) override;
    void on_mouse_up(const ui::MouseEvent& m) override;
    void on_mouse_move(const ui::MouseEvent& m) override;
    bool on_key_down(const ui::KeyEvent& key) override;
    bool on_char(const char* text, const ui::KeyEvent& key) override;

private:
    Rect key_rect(int i) const {
        const int col = i % 4, row = i / 4;
        return { kLeft + col * (kKeyW + kGap), kTop + row * (kKeyH + kGap), kKeyW, kKeyH };
    }
    int key_at(int x, int y) const {
        for (int i = 0; i < 20; ++i) {
            if (key_rect(i).contains(x, y)) return i;
        }
        return -1;
    }
    double compute(double a, char op, double b) {
        switch (op) {
            case '+': return a + b;
            case '-': return a - b;
            case '*': return a * b;
            case '/':
                if (b == 0) {
                    error_ = true;
                    return a;
                }
                return a / b;
            default: return b;
        }
    }
    void shown_text(char* out, std::size_t size) const {
        if (entering_ && !done_) format_entry(entry_, out, size);
        else format_number(acc_, out, size);
    }
    void press(char code);

    double acc_ = 0;          // what has been worked out
    char op_ = 0;             // the operator waiting for its second number
    char entry_[32] = "0";    // the number being typed
    bool entering_ = false;
    bool done_ = false;       // = was pressed last
    char lastOp_ = 0;         // for = again
    double lastOperand_ = 0;
    char line_[96] = "";      // the line over the number
    char left_[48] = "";      // the left number as the line shows it (typed zeros kept)
    bool error_ = false;
    int hover_ = -1;
    int pressed_ = -1;
};

void Calculator::press(char code) {
    if (error_ && code != 'C') {
        // After "Cannot divide by zero" any key starts over.
        error_ = false;
        acc_ = 0;
        op_ = lastOp_ = 0;
        line_[0] = '\0';
        std::snprintf(entry_, sizeof(entry_), "0");
        entering_ = done_ = false;
    }
    char a[48], b[48];
    if ((code >= '0' && code <= '9') || code == ',') {
        if (!entering_ || done_) {
            std::snprintf(entry_, sizeof(entry_), "0");
            entering_ = true;
            if (done_) {
                op_ = 0;
                line_[0] = '\0';
                done_ = false;
            }
        }
        int digits = 0;
        bool comma = false;
        for (const char* p = entry_; *p; ++p) {
            if (*p >= '0' && *p <= '9') ++digits;
            if (*p == ',') comma = true;
        }
        const std::size_t len = std::strlen(entry_);
        if (code == ',') {
            if (!comma && len + 1 < sizeof(entry_)) std::snprintf(entry_ + len, sizeof(entry_) - len, ",");
        } else if (digits < kMaxDigits) {
            if (std::strcmp(entry_, "0") == 0) entry_[0] = code;
            else if (std::strcmp(entry_, "-0") == 0) entry_[1] = code;
            else if (len + 1 < sizeof(entry_)) std::snprintf(entry_ + len, sizeof(entry_) - len, "%c", code);
        }
    } else if (code == '+' || code == '-' || code == '*' || code == '/') {
        const bool fresh = entering_ && !done_ && !op_;
        if (entering_ && !done_) acc_ = op_ ? compute(acc_, op_, parse_entry(entry_)) : parse_entry(entry_);
        if (fresh) format_entry(entry_, left_, sizeof(left_));
        else format_number(acc_, left_, sizeof(left_));
        done_ = false;
        entering_ = false;
        op_ = code;
        if (!error_) std::snprintf(line_, sizeof(line_), "%s %s", left_, op_symbol(op_));
    } else if (code == '=') {
        if (op_ && !done_) {
            // "1 027,60 × 1,25 =": the right number as it was typed.
            const double left = acc_;
            const double right = entering_ ? parse_entry(entry_) : acc_;
            if (entering_) format_entry(entry_, b, sizeof(b));
            else format_number(right, b, sizeof(b));
            std::snprintf(line_, sizeof(line_), "%s %s %s =", left_, op_symbol(op_), b);
            lastOp_ = op_;
            lastOperand_ = right;
            acc_ = compute(left, op_, right);
            done_ = true;
            entering_ = false;
        } else if (done_ && lastOp_) {
            // = again: the same sum on the result.
            format_number(acc_, a, sizeof(a));
            format_number(lastOperand_, b, sizeof(b));
            std::snprintf(line_, sizeof(line_), "%s %s %s =", a, op_symbol(lastOp_), b);
            acc_ = compute(acc_, lastOp_, lastOperand_);
        }
    } else if (code == 'C') {
        acc_ = 0;
        op_ = lastOp_ = 0;
        line_[0] = '\0';
        std::snprintf(entry_, sizeof(entry_), "0");
        entering_ = done_ = error_ = false;
    } else if (code == 'n') {
        // ±: the number shown changes sign.
        if (entering_ && !done_) {
            const std::size_t len = std::strlen(entry_);
            if (entry_[0] == '-') {
                std::memmove(entry_, entry_ + 1, len);
            } else if (len + 1 < sizeof(entry_)) {
                std::memmove(entry_ + 1, entry_, len + 1);
                entry_[0] = '-';
            }
        } else {
            acc_ = -acc_;
        }
    } else if (code == '%') {
        // After + or −: that percent of the first number; else a hundredth.
        const double v = entering_ && !done_ ? parse_entry(entry_) : acc_;
        const double r = (op_ == '+' || op_ == '-') && !done_ ? acc_ * v / 100 : v / 100;
        format_number(r, a, sizeof(a));
        bool scientific = false;
        for (const char* p = a; *p; ++p) scientific = scientific || *p == 'e';
        if (scientific) {
            acc_ = r;
            entering_ = false;
        } else {
            int n = 0;
            for (const char* p = a; *p && n < 30; ++p) {
                if (*p != ' ') entry_[n++] = *p;
            }
            entry_[n] = '\0';
            entering_ = true;
            done_ = false;
        }
    } else if (code == 'b') {
        if (entering_ && !done_) {
            std::size_t len = std::strlen(entry_);
            if (len > 0) entry_[--len] = '\0';
            if (len == 0 || std::strcmp(entry_, "-") == 0) std::snprintf(entry_, sizeof(entry_), "0");
        }
    }
    invalidate();
}

void Calculator::on_paint(ui::Canvas& c, const Rect& dirty) {
    (void)dirty;
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    c.fill({ 0, 0, s.width, s.height }, t.window);
    // The line and the number, at the right.
    const int room = s.width - 2 * kLeft - 10;
    c.text({ kLeft, 18, room, 18 }, line_, mono12(), t.textDim, ui::AlignRight | ui::AlignMiddle);
    char shown[64];
    if (error_) std::snprintf(shown, sizeof(shown), "Cannot divide by zero");
    else shown_text(shown, sizeof(shown));
    const ui::Font* font = &mono40();
    if (font->width(shown) > room) font = &mono28();
    if (font->width(shown) > room) font = &mono20();
    c.text({ kLeft, 40, room, 48 }, shown, *font, t.text, ui::AlignRight | ui::AlignMiddle);

    // The keys.
    const Color numberFill = ui::blend(t.window, t.subtle, 110);
    for (int i = 0; i < 20; ++i) {
        const Key& k = kKeys[i];
        const Rect r = key_rect(i);
        Color fill = numberFill, ink = t.text;
        if (k.kind == 1) fill = t.subtle;
        if (k.kind == 2) {
            fill = t.accentSoft;
            ink = t.color("accent/soft-text", t.accent);
        }
        if (k.kind == 3) {
            fill = t.accent;
            ink = t.accentText;
        }
        if (i == pressed_) fill = ui::blend(fill, t.text, k.kind == 3 ? 40 : 22);
        else if (i == hover_) fill = ui::blend(fill, t.text, k.kind == 3 ? 20 : 10);
        c.fill_rounded(r, 8, fill);
        if (k.kind != 3) c.frame(r, ui::blend(fill, t.border, 140), 1, 8);
        if (k.code == 'b') {
            if (const ui::Image* im = icon("delete", ink)) c.image(*im, ui::Point { r.x + (r.width - 18) / 2, r.y + (r.height - 18) / 2 });
        } else {
            c.text(r, k.label, key15(), ink, ui::AlignCenter | ui::AlignMiddle);
        }
    }
}

void Calculator::on_mouse_down(const ui::MouseEvent& m) {
    if (m.button != ui::MouseLeft) return;
    pressed_ = key_at(m.x, m.y);
    invalidate();
}

void Calculator::on_mouse_up(const ui::MouseEvent& m) {
    if (m.button != ui::MouseLeft) return;
    const int k = key_at(m.x, m.y);
    if (k >= 0 && k == pressed_) press(kKeys[k].code);
    pressed_ = -1;
    invalidate();
}

void Calculator::on_mouse_move(const ui::MouseEvent& m) {
    const int k = key_at(m.x, m.y);
    if (k != hover_) {
        hover_ = k;
        invalidate();
    }
}

bool Calculator::on_key_down(const ui::KeyEvent& key) {
    if (key.ctrl() && key.key == std::KeyC) {
        // Copy the number.
        char shown[64];
        shown_text(shown, sizeof(shown));
        ui::clipboard_set(shown, std::strlen(shown));
        return true;
    }
    switch (key.key) {
        case std::KeyEnter: case std::KeypadEnter: press('='); return true;
        case std::KeyBackspace: press('b'); return true;
        case std::KeyEscape: case std::KeyDelete: press('C'); return true;
        default: return false;
    }
}

bool Calculator::on_char(const char* text, const ui::KeyEvent& key) {
    (void)key;
    const char ch = text[0];
    if (ch >= '0' && ch <= '9') press(ch);
    else if (ch == ',' || ch == '.') press(',');
    else if (ch == '+' || ch == '-' || ch == '*' || ch == '/') press(ch);
    else if (ch == 'x' || ch == 'X') press('*');
    else if (ch == '%') press('%');
    else if (ch == '=') press('=');
    else return false;
    return true;
}

int main(int, char**) {
    return ui::run<Calculator>({ .width = 338, .height = 422, .title = "Calculator" });
}
