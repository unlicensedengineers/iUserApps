// message-box: the system's message box as a program of its own, for
// programs that are not on the UI library (Electron, ports). It shows one
// window and prints the answer on its standard output, then exits 0:
//
//   N            the index of the button pressed (or of the cancel button
//                when the window is closed or Escape is pressed)
//   checked      a second line, when the check box was ticked
//
//   message-box [--type none|info|warning|error|question] [--title TEXT]
//               [--message TEXT] [--detail TEXT] [--button TEXT]...
//               [--default N] [--cancel N] [--checkbox TEXT] [--checked]
//
// Without --button there is one, "OK". Without --cancel the cancel button is
// one named Cancel or No, else the last (a single button is both).
#include <cstdint.hpp>
#include <cstring.hpp>
#include <instantos/paths.h>
#include <stdlib.h>
#include <syscall.hpp>
#include <ui/clipboard.hpp>
#include <ui/ui.hpp>
#include <zandex/abi.h>

// A posix program: its caller hands it a pipe as descriptor 1.
ZDEX_POSIX_NOTE;

namespace {

constexpr int kMaxButtons = 8;
constexpr int kPad = 24;
constexpr int kIcon = 40;
constexpr int kFooter = 64;

enum class Kind { None, Info, Warning, Error, Question };

struct Options {
    Kind kind = Kind::None;
    const char* title = nullptr;
    const char* message = "";
    const char* detail = "";
    const char* buttons[kMaxButtons] = {};
    int count = 0;
    int defaultId = 0;
    int cancelId = -1;
    const char* checkbox = nullptr;
    bool checked = false;
} gOptions;

int gWidth = 460;
int gTextHeight = 0;

void append_text(char* out, std::size_t size, const char* text) {
    std::size_t n = std::strlen(out);
    while (*text && n + 1 < size) out[n++] = *text++;
    out[n] = '\0';
}

// Breaks `text` into lines no wider than `width` (at spaces, or anywhere in
// a word longer than a line; '\n' always) and calls `line` for each.
template <typename F>
int wrap(const char* text, const ui::Font& font, int width, F line) {
    int lines = 0;
    const char* p = text;
    while (*p) {
        const char* end = p;
        const char* lastSpace = nullptr;
        while (*end && *end != '\n') {
            const char* next = end + 1;
            while ((*next & 0xC0) == 0x80) ++next;   // a whole UTF-8 character
            if (font.width(p, static_cast<std::size_t>(next - p)) > width) break;
            if (*end == ' ') lastSpace = end;
            end = next;
        }
        const char* cut = end;
        if (*end && *end != '\n' && lastSpace && lastSpace > p) cut = lastSpace;
        if (cut == p) {   // not even one character fits
            cut = p + 1;
            while ((*cut & 0xC0) == 0x80) ++cut;
        }
        line(p, static_cast<std::size_t>(cut - p), lines++);
        p = cut;
        if (*p == ' ' || *p == '\n') ++p;
    }
    return lines;
}

// A block of wrapped text.
class WrapText : public ui::Control {
public:
    WrapText(ui::Window* window, const ui::Font* font, ui::ThemeColor color)
        : Control(window), font_(font), color_(color) {}
    void set_text(const char* text) { text_ = text; invalidate(); }
    static int measure(const char* text, const ui::Font& font, int width) {
        if (!text || !text[0]) return 0;
        return wrap(text, font, width, [](const char*, std::size_t, int) {}) * font.line_height();
    }

protected:
    void paint(ui::Canvas& canvas) override {
        if (!text_) return;
        const ui::Font& font = *font_;
        const int lh = font.line_height();
        const ui::Color color = ui::theme().*color_;
        wrap(text_, font, bounds().width, [&](const char* s, std::size_t n, int i) {
            char line[512] = {};
            std::memcpy(line, s, n < sizeof(line) - 1 ? n : sizeof(line) - 1);
            canvas.text({ 0, i * lh, bounds().width, lh }, line, font, color, ui::AlignLeft | ui::AlignMiddle);
        });
    }

private:
    const char* text_ = nullptr;
    const ui::Font* font_;
    ui::ThemeColor color_;
};

int text_x() { return gOptions.kind == Kind::None ? kPad : kPad + kIcon + 16; }

int button_width(const char* text) {
    const int w = ui::theme().fontMedium().width(text) + 32;
    return w < 88 ? 88 : w;
}

class MessageBox : public ui::Window {
protected:
    void on_create() override {
        const ui::Theme& t = ui::theme();
        load_icon();
        message_.set_text(gOptions.message);
        detail_.set_text(gOptions.detail);
        const int x = text_x();
        const int w = gWidth - x - kPad;
        const int mh = WrapText::measure(gOptions.message, t.fontTitle(), w);
        const int dh = WrapText::measure(gOptions.detail, t.font(), w);
        int y = kPad;
        message_.set_bounds({ x, y, w, mh });
        y += mh + (mh && dh ? 8 : 0);
        detail_.set_bounds({ x, y, w, dh });
        y += dh;
        if (gOptions.checkbox) {
            check_.set_text(gOptions.checkbox);
            check_.set_checked(gOptions.checked);
            check_.set_bounds({ x, y + 16, w, 24 });
        } else {
            check_.set_visible(false);
        }

        // Left to right in the order given, right-aligned, as GTK shows
        // them (Electron's Linux apps order their buttons for that).
        int total = 0;
        for (int i = 0; i < gOptions.count; ++i) total += button_width(gOptions.buttons[i]) + (i ? t.spacing : 0);
        int bx = gWidth - kPad - total;
        const int by = client_size().height - kFooter + (kFooter - t.controlHeight) / 2;
        for (int i = 0; i < kMaxButtons; ++i) {
            ui::Button& b = buttons_[i];
            if (i >= gOptions.count) {
                b.set_visible(false);
                continue;
            }
            const int bw = button_width(gOptions.buttons[i]);
            b.set_text(gOptions.buttons[i]);
            b.set_bounds({ bx, by, bw, t.controlHeight });
            bx += bw + t.spacing;
            if (i == gOptions.defaultId) b.set_style(ui::Button::Style::Primary);
            b.on_click = [i] { answer(i); };
        }
        if (gOptions.defaultId >= 0 && gOptions.defaultId < gOptions.count) {
            set_default_button(&buttons_[gOptions.defaultId]);
            focus(&buttons_[gOptions.defaultId]);
        }
        if (gOptions.cancelId >= 0 && gOptions.cancelId < gOptions.count) {
            set_cancel_button(&buttons_[gOptions.cancelId]);
        }
        (void)gTextHeight;
    }

    void on_paint(ui::Canvas& canvas, const ui::Rect& dirty) override {
        ui::Window::on_paint(canvas, dirty);
        const ui::Theme& t = ui::theme();
        const int h = client_size().height;
        canvas.fill({ 0, h - kFooter, client_size().width, kFooter }, t.canvas);
        canvas.fill({ 0, h - kFooter, client_size().width, 1 }, t.divider);
        if (gOptions.kind != Kind::None) {
            canvas.fill_rounded({ kPad, kPad, kIcon, kIcon }, 10, tile_);
            if (icon_.valid()) canvas.image(icon_, ui::Point { kPad + (kIcon - 24) / 2, kPad + (kIcon - 24) / 2 });
        }
    }

    void on_theme_changed() override {
        load_icon();
        invalidate();
    }

    bool on_key_down(const ui::KeyEvent& key) override {
        // Arrows move between the buttons, as in any dialog.
        if (key.key == std::KeyLeft || key.key == std::KeyRight) {
            for (int i = 0; i < gOptions.count; ++i) {
                if (focused_control() == &buttons_[i]) {
                    const int next = key.key == std::KeyRight ? i + 1 : i - 1;
                    if (next >= 0 && next < gOptions.count) focus(&buttons_[next]);
                    return true;
                }
            }
        }
        // Ctrl+C copies the text, as Windows' message boxes do.
        if (key.ctrl() && key.key == std::KeyC) {
            static char text[4096];
            text[0] = '\0';
            if (gOptions.title) {
                append_text(text, sizeof(text), gOptions.title);
                append_text(text, sizeof(text), "\n\n");
            }
            append_text(text, sizeof(text), gOptions.message);
            if (gOptions.detail[0]) {
                append_text(text, sizeof(text), "\n\n");
                append_text(text, sizeof(text), gOptions.detail);
            }
            ui::clipboard_set(text, std::strlen(text));
            return true;
        }
        return false;
    }

    bool on_close() override {
        answer(gOptions.cancelId >= 0 ? gOptions.cancelId : 0);
        return true;
    }

private:
    void load_icon() {
        const ui::Theme& t = ui::theme();
        const char* name = "info";
        ui::Color colour = t.info;
        tile_ = t.infoSoft;
        switch (gOptions.kind) {
        case Kind::Warning: name = "alert"; colour = t.warning; tile_ = t.warningSoft; break;
        case Kind::Error: name = "x-circle"; colour = t.danger; tile_ = t.dangerSoft; break;
        case Kind::Question: name = "info"; colour = t.accent; tile_ = t.accentSoft; break;
        default: break;
        }
        char path[128] = INSTANTOS_ICONS_DIR;
        append_text(path, sizeof(path), name);
        append_text(path, sizeof(path), ".svg");
        if (icon_.load_svg(path, 24, 24)) icon_.tint(colour);
    }

    static void answer(int index) {
        char out[32] = {};
        int n = 0;
        char digits[12];
        int d = 0;
        int v = index < 0 ? 0 : index;
        do {
            digits[d++] = static_cast<char>('0' + v % 10);
            v /= 10;
        } while (v);
        while (d) out[n++] = digits[--d];
        out[n++] = '\n';
        out[n] = '\0';
        if (gInstance && gOptions.checkbox && gInstance->check_.checked()) append_text(out, sizeof(out), "checked\n");
        std::write(1, out, std::strlen(out));
        std::exit(0);
    }

public:
    MessageBox() { gInstance = this; }
    static MessageBox* gInstance;

private:
    WrapText message_{ this, &ui::theme().fontTitle(), &ui::Theme::text };
    WrapText detail_{ this, &ui::theme().font(), &ui::Theme::textDim };
    ui::CheckBox check_{ this };
    ui::Button buttons_[kMaxButtons] = { ui::Button(this), ui::Button(this), ui::Button(this), ui::Button(this),
                                         ui::Button(this), ui::Button(this), ui::Button(this), ui::Button(this) };
    ui::Image icon_;
    ui::Color tile_ = {};
};

MessageBox* MessageBox::gInstance = nullptr;

int usage() {
    const char* text = "usage: message-box [--type none|info|warning|error|question] [--title TEXT]\n"
                       "       [--message TEXT] [--detail TEXT] [--button TEXT]... [--default N]\n"
                       "       [--cancel N] [--checkbox TEXT] [--checked]\n";
    std::write(2, text, std::strlen(text));
    return 2;
}

// "_Save" and "&Save" (GTK's and Windows' mnemonics) -> "Save"; "__" and
// "&&" stay as one character. In place: the result is never longer.
char* strip_mnemonic(char* text) {
    char* out = text;
    for (const char* p = text; *p; ++p) {
        if ((*p == '_' || *p == '&') && p[1]) {
            ++p;   // the marker goes; a doubled one leaves itself
        }
        *out++ = *p;
    }
    *out = '\0';
    return text;
}

bool is_cancel_word(const char* text) {
    char word[16] = {};
    std::size_t n = 0;
    for (const char* p = text; *p && n + 1 < sizeof(word); ++p) {
        if (*p == '&') continue;   // Windows-style mnemonics
        word[n++] = *p >= 'A' && *p <= 'Z' ? static_cast<char>(*p - 'A' + 'a') : *p;
    }
    return std::strcmp(word, "cancel") == 0 || std::strcmp(word, "no") == 0;
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        const bool value = i + 1 < argc;
        if (std::strcmp(a, "--type") == 0 && value) {
            const char* k = argv[++i];
            gOptions.kind = std::strcmp(k, "info") == 0      ? Kind::Info
                          : std::strcmp(k, "warning") == 0   ? Kind::Warning
                          : std::strcmp(k, "error") == 0     ? Kind::Error
                          : std::strcmp(k, "question") == 0  ? Kind::Question
                                                             : Kind::None;
        } else if (std::strcmp(a, "--title") == 0 && value) gOptions.title = argv[++i];
        else if (std::strcmp(a, "--message") == 0 && value) gOptions.message = argv[++i];
        else if (std::strcmp(a, "--detail") == 0 && value) gOptions.detail = argv[++i];
        else if (std::strcmp(a, "--button") == 0 && value) {
            ++i;
            if (gOptions.count < kMaxButtons) gOptions.buttons[gOptions.count++] = strip_mnemonic(argv[i]);
        } else if (std::strcmp(a, "--default") == 0 && value) gOptions.defaultId = atoi(argv[++i]);
        else if (std::strcmp(a, "--cancel") == 0 && value) gOptions.cancelId = atoi(argv[++i]);
        else if (std::strcmp(a, "--checkbox") == 0 && value) gOptions.checkbox = argv[++i];
        else if (std::strcmp(a, "--checked") == 0) gOptions.checked = true;
        else return usage();
    }
    if (gOptions.count == 0) gOptions.buttons[gOptions.count++] = "OK";
    if (gOptions.cancelId < 0 || gOptions.cancelId >= gOptions.count) {
        gOptions.cancelId = gOptions.count - 1;
        for (int i = 0; i < gOptions.count; ++i) {
            if (is_cancel_word(gOptions.buttons[i])) {
                gOptions.cancelId = i;
                break;
            }
        }
    }

    // The size from the text: wider for long words and many buttons.
    const ui::Theme& t = ui::theme();
    int buttons = 2 * kPad;
    for (int i = 0; i < gOptions.count; ++i) buttons += button_width(gOptions.buttons[i]) + t.spacing;
    if (buttons > gWidth) gWidth = buttons > 900 ? 900 : buttons;
    if (std::strlen(gOptions.message) + std::strlen(gOptions.detail) > 400 && gWidth < 560) gWidth = 560;
    const int w = gWidth - text_x() - kPad;
    const int mh = WrapText::measure(gOptions.message, t.fontTitle(), w);
    const int dh = WrapText::measure(gOptions.detail, t.font(), w);
    int body = mh + (mh && dh ? 8 : 0) + dh + (gOptions.checkbox ? 40 : 0);
    if (gOptions.kind != Kind::None && body < kIcon) body = kIcon;
    int height = kPad + body + kPad + kFooter;
    if (height > 640) height = 640;
    const char* title = gOptions.title && gOptions.title[0] ? gOptions.title
                      : gOptions.kind == Kind::Error   ? "Error"
                      : gOptions.kind == Kind::Warning ? "Warning"
                      : gOptions.kind == Kind::Question ? "Question" : "Message";
    ui::run<MessageBox>({ .width = gWidth, .height = height, .title = title });
    return 0;
}
