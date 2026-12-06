// InstantOS Terminal — a PTY-backed xterm (TERM=xterm-256color).
//
// Architecture:
//   * Opens /dev/ptmx to obtain a PTY master, reads the slave index via
//     TIOCGPTN, and binds the slave (/dev/pts/N) to fds 0/1/2 before spawning
//     a shell so the child gets a real controlling terminal.
//   * The window loop watches the master: whatever the shell writes goes to
//     the screen emulator (vt.hpp, which has nothing of the window in it and
//     is tested on the build machine), and the rows it changed are repainted.
//     What programs ask the terminal (cursor position, attributes) is answered
//     on the master.
//   * Forwards keystrokes (translating special keys to escape sequences) to the
//     master fd, where the kernel line discipline cooks them for the shell.
//   * A resize recomputes the grid and tells the shell (TIOCSWINSZ).

#include <stdlib.h>
#include <cstdint.hpp>
#include <cstdio.hpp>
#include <cstring.hpp>
#include <fcntl.h>
#include <instantos/paths.h>
#include <syscall.hpp>
#include <ui/clipboard.hpp>
#include <ui/theme.hpp>
#include <ui/window.hpp>

#include "vt.hpp"

namespace {
constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);
constexpr int kCursorBlinkMs = 500;
constexpr int kPaddingX = 12;
constexpr int kPaddingY = 12;
constexpr std::uint32_t kFontPixelHeight = 15;
constexpr char kFontPath[] = INSTANTOS_FONTS_DIR "JetBrainsMono-Regular.ttf";

// The terminal's colours are the theme's ("terminal/bg", "terminal/fg",
// "terminal/cursor", "terminal/0".."terminal/15": the 8 ANSI colours and
// their bright variants), so a light theme gets a light terminal.
struct TermColors {
    ui::Color background;
    ui::Color foreground;
    ui::Color cursor;
    ui::Color selection;   // behind selected cells
    ui::Color ansi[16];
};

TermColors make_palette() {
    {
        const ui::Theme& t = ui::theme();
        TermColors c = {};
        c.background = t.color("terminal/bg", t.window);
        c.foreground = t.color("terminal/fg", t.text);
        c.cursor = t.color("terminal/cursor", t.accent);
        c.selection = t.color("terminal/selection", t.selection);
        static const ui::Color kFallback[16] = {
            ui::rgb(0x101010), ui::rgb(0xcc5555), ui::rgb(0x66bb66), ui::rgb(0xcccc66),
            ui::rgb(0x5588cc), ui::rgb(0xbb66bb), ui::rgb(0x66bbbb), ui::rgb(0xd7f2e6),
            ui::rgb(0x505050), ui::rgb(0xef798a), ui::rgb(0x85d39a), ui::rgb(0xf2c14e),
            ui::rgb(0x3ba4d8), ui::rgb(0xc98ad8), ui::rgb(0x66cccc), ui::rgb(0xffffff),
        };
        for (int i = 0; i < 16; ++i) {
            char name[16] = "terminal/";
            int n = 9;
            if (i >= 10) {
                name[n++] = '1';
            }
            name[n++] = static_cast<char>('0' + i % 10);
            name[n] = '\0';
            c.ansi[i] = t.color(name, kFallback[i]);
        }
        return c;
    }
}

TermColors gPalette = {};
std::uint32_t gPaletteGeneration = 0;   // the theme's, when gPalette was made

const TermColors& palette() {
    if (gPaletteGeneration != ui::theme_generation()) {
        gPaletteGeneration = ui::theme_generation();
        gPalette = make_palette();
    }
    return gPalette;
}

// Encoded kernel File handle for a stdio slot: (HandleType::File << 48) | slot.
// HandleType::File == 1 in the kernel handle enum.
constexpr std::uint64_t kFileHandleType = 1ULL << 48;
constexpr std::uint64_t stdio_handle(int slot) {
    return kFileHandleType | static_cast<std::uint64_t>(slot);
}

// A colour of the 256: the theme's 16, the 6x6x6 cube, the greys.
ui::Color indexed_colour(unsigned index) {
    if (index < 16) {
        return palette().ansi[index];
    }
    if (index < 232) {
        const unsigned i = index - 16;
        const auto level = [](unsigned v) -> std::uint32_t { return v ? 55 + 40 * v : 0; };
        return ui::rgb(level(i / 36) << 16 | level(i / 6 % 6) << 8 | level(i % 6));
    }
    const std::uint32_t grey = 8 + 10 * (index - 232);
    return ui::rgb(grey << 16 | grey << 8 | grey);
}

ui::Color colour_of(const vt::Colour& c, ui::Color normal) {
    if (c.kind == vt::Colour::Indexed) {
        return indexed_colour(c.r);
    }
    if (c.kind == vt::Colour::Rgb) {
        return ui::rgb(static_cast<std::uint32_t>(c.r) << 16 | static_cast<std::uint32_t>(c.g) << 8 | c.b);
    }
    return normal;
}

// What a cell is painted with: the theme's colours now (so light/dark
// switches what is on screen), reverse, dim and hidden applied.
struct CellPaint {
    ui::Color fg;
    ui::Color bg;
};

CellPaint paint_of(const vt::Cell& cell) {
    CellPaint paint = { colour_of(cell.fg, palette().foreground), colour_of(cell.bg, palette().background) };
    if (cell.attrs & vt::Reverse) {
        const ui::Color fg = paint.fg;
        paint.fg = paint.bg;
        paint.bg = fg;
    }
    if (cell.attrs & vt::Dim) {
        paint.fg = ui::blend(paint.bg, paint.fg, 150);
    }
    if (cell.attrs & vt::Hidden) {
        paint.fg = paint.bg;
    }
    return paint;
}

// The screen (two of 120 x 300 cells, so not on the stack).
vt::Terminal gTerminal = {};

// ---- characters the terminal draws itself ---------------------------------
// Lines and blocks must meet their neighbours exactly, whatever the font's
// metrics, so they are rectangles in the cell.

enum : unsigned { ArmLeft = 1, ArmRight = 2, ArmUp = 4, ArmDown = 8 };

// Which ways a box-drawing character (U+2500..U+257F) reaches from the cell's
// centre; heavy, double and rounded ones are drawn as the light ones.
unsigned box_arms(unsigned cp) {
    constexpr unsigned H = ArmLeft | ArmRight, V = ArmUp | ArmDown;
    if (cp < 0x2500 || cp > 0x257F) return 0;
    if (cp <= 0x250B) return (cp & 2) ? V : H;
    if (cp <= 0x250F) return ArmRight | ArmDown;
    if (cp <= 0x2513) return ArmLeft | ArmDown;
    if (cp <= 0x2517) return ArmRight | ArmUp;
    if (cp <= 0x251B) return ArmLeft | ArmUp;
    if (cp <= 0x2523) return V | ArmRight;
    if (cp <= 0x252B) return V | ArmLeft;
    if (cp <= 0x2533) return H | ArmDown;
    if (cp <= 0x253B) return H | ArmUp;
    if (cp <= 0x254B) return H | V;
    if (cp <= 0x254F) return (cp & 2) ? V : H;
    if (cp == 0x2550) return H;
    if (cp == 0x2551) return V;
    if (cp <= 0x2554) return ArmRight | ArmDown;
    if (cp <= 0x2557) return ArmLeft | ArmDown;
    if (cp <= 0x255A) return ArmRight | ArmUp;
    if (cp <= 0x255D) return ArmLeft | ArmUp;
    if (cp <= 0x2560) return V | ArmRight;
    if (cp <= 0x2563) return V | ArmLeft;
    if (cp <= 0x2566) return H | ArmDown;
    if (cp <= 0x2569) return H | ArmUp;
    if (cp <= 0x256C) return H | V;
    switch (cp) {
        case 0x256D: return ArmRight | ArmDown;
        case 0x256E: return ArmLeft | ArmDown;
        case 0x256F: return ArmLeft | ArmUp;
        case 0x2570: return ArmRight | ArmUp;
        case 0x2574: case 0x2578: return ArmLeft;
        case 0x2575: case 0x2579: return ArmUp;
        case 0x2576: case 0x257A: return ArmRight;
        case 0x2577: case 0x257B: return ArmDown;
        case 0x257C: case 0x257E: return H;
        case 0x257D: case 0x257F: return V;
        default: return 0;   // the diagonals
    }
}

// Draws `cp` in the cell at (x, y) if it is one of the terminal's own: box
// drawing, block elements, the scan lines and the diamond of the DEC set.
bool draw_special(ui::Canvas& canvas, unsigned cp, int x, int y, int w, int h, const CellPaint& paint) {
    const int t = w >= 16 ? 2 : 1;          // line thickness
    const int cx = x + (w - t) / 2;
    const int cy = y + (h - t) / 2;
    if (const unsigned arms = box_arms(cp)) {
        if (arms & ArmLeft) canvas.fill({ x, cy, cx - x + t, t }, paint.fg);
        if (arms & ArmRight) canvas.fill({ cx, cy, x + w - cx, t }, paint.fg);
        if (arms & ArmUp) canvas.fill({ cx, y, t, cy - y + t }, paint.fg);
        if (arms & ArmDown) canvas.fill({ cx, cy, t, y + h - cy }, paint.fg);
        return true;
    }
    if (cp >= 0x2580 && cp <= 0x2595) {
        if (cp == 0x2580) {
            canvas.fill({ x, y, w, h / 2 }, paint.fg);
        } else if (cp <= 0x2588) {
            const int part = h * static_cast<int>(cp - 0x2580) / 8;
            canvas.fill({ x, y + h - part, w, part }, paint.fg);
        } else if (cp <= 0x258F) {
            canvas.fill({ x, y, w * static_cast<int>(0x2590 - cp) / 8, h }, paint.fg);
        } else if (cp == 0x2590) {
            canvas.fill({ x + w / 2, y, w - w / 2, h }, paint.fg);
        } else if (cp <= 0x2593) {
            canvas.fill({ x, y, w, h }, ui::blend(paint.bg, paint.fg, static_cast<std::uint8_t>(64 * (cp - 0x2590))));
        } else if (cp == 0x2594) {
            canvas.fill({ x, y, w, h / 8 > 0 ? h / 8 : 1 }, paint.fg);
        } else {
            const int part = w / 8 > 0 ? w / 8 : 1;
            canvas.fill({ x + w - part, y, part, h }, paint.fg);
        }
        return true;
    }
    if (cp >= 0x23BA && cp <= 0x23BD) {
        const int at[4] = { 0, h / 4, h * 3 / 4, h - t };
        canvas.fill({ x, y + at[cp - 0x23BA], w, t }, paint.fg);
        return true;
    }
    if (cp == 0x25C6) {
        const int r = (w < h ? w : h) / 2 - 1;
        for (int dy = -r; dy <= r; ++dy) {
            const int half = r - (dy < 0 ? -dy : dy);
            canvas.fill({ x + w / 2 - half, y + h / 2 + dy, half * 2 + 1, 1 }, paint.fg);
        }
        return true;
    }
    return false;
}

// UTF-8 of a code point, with its terminating zero; returns the length.
int encode_utf8(unsigned cp, char* out) {
    int n = 0;
    if (cp < 0x80) {
        out[n++] = static_cast<char>(cp);
    } else if (cp < 0x800) {
        out[n++] = static_cast<char>(0xC0 | (cp >> 6));
        out[n++] = static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out[n++] = static_cast<char>(0xE0 | (cp >> 12));
        out[n++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out[n++] = static_cast<char>(0xF0 | (cp >> 18));
        out[n++] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out[n++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = static_cast<char>(0x80 | (cp & 0x3F));
    }
    out[n] = '\0';
    return n;
}

// ---- input ----------------------------------------------------------------

// The xterm sequence a key sends, or nullptr for keys that are not one.
// `application` is DECCKM (curses' keypad mode sets it): the cursor keys,
// Home and End then send ESC O in place of ESC [.
const char* key_sequence(std::uint16_t code, bool application) {
    if (application) {
        switch (code) {
            case std::KeyUp: return "\x1bOA";
            case std::KeyDown: return "\x1bOB";
            case std::KeyRight: return "\x1bOC";
            case std::KeyLeft: return "\x1bOD";
            case std::KeyHome: return "\x1bOH";
            case std::KeyEnd: return "\x1bOF";
            default: break;
        }
    }
    switch (code) {
        case std::KeyUp: return "\x1b[A";
        case std::KeyDown: return "\x1b[B";
        case std::KeyRight: return "\x1b[C";
        case std::KeyLeft: return "\x1b[D";
        case std::KeyHome: return "\x1b[H";
        case std::KeyEnd: return "\x1b[F";
        case std::KeyInsert: return "\x1b[2~";
        case std::KeyDelete: return "\x1b[3~";
        case std::KeyPageUp: return "\x1b[5~";
        case std::KeyPageDown: return "\x1b[6~";
        case std::KeyF1: return "\x1bOP";
        case std::KeyF2: return "\x1bOQ";
        case std::KeyF3: return "\x1bOR";
        case std::KeyF4: return "\x1bOS";
        case std::KeyF5: return "\x1b[15~";
        case std::KeyF6: return "\x1b[17~";
        case std::KeyF7: return "\x1b[18~";
        case std::KeyF8: return "\x1b[19~";
        case std::KeyF9: return "\x1b[20~";
        case std::KeyF10: return "\x1b[21~";
        case std::KeyF11: return "\x1b[23~";
        case std::KeyF12: return "\x1b[24~";
        default: return nullptr;
    }
}

// Translate a key press into bytes to write to the PTY master. Returns the
// number of bytes written into out (up to 8), or 0 if the key is ignored.
int translate_key(const ui::KeyEvent& key, bool applicationCursor, char* out) {
    const std::uint16_t code = key.key;
    const bool ctrl = key.ctrl();
    const bool alt = key.alt();

    // With a modifier the sequence is the same in both cursor key modes.
    const bool modified = key.shift() || alt || ctrl;
    if (const char* sequence = key_sequence(code, applicationCursor && !modified)) {
        int n = 0;
        while (sequence[n] != '\0') { out[n] = sequence[n]; ++n; }
        // Modifiers go in as xterm's parameter, 1 + Shift 1, Alt 2, Ctrl 4:
        // ESC [ A becomes ESC [ 1 ; 5 A, ESC O P ESC [ 1 ; 5 P, ESC [ 3 ~
        // ESC [ 3 ; 5 ~ (the kernel's console does the same).
        const char param = (char)('1' + (key.shift() ? 1 : 0) + (alt ? 2 : 0) + (ctrl ? 4 : 0));
        if (modified) {
            const char final = out[n - 1];
            n = (final == '~') ? n - 1 : 2;
            out[1] = '[';
            if (final != '~') { out[n++] = '1'; }
            out[n++] = ';';
            out[n++] = param;
            out[n++] = final;
        }
        return n;
    }

    // Alt sends ESC before the key, as xterm's metaSendsEscape.
    int n = 0;
    if (alt) { out[n++] = 0x1B; }

    switch (code) {
        // Enter is CR, as every terminal sends it (the line discipline makes
        // it a newline for programs that read lines; curses and readline,
        // which turn that off, expect the CR).
        case std::KeyEnter: case std::KeypadEnter: out[n++] = '\r'; return n;
        case std::KeyBackspace: out[n++] = 0x7F; return n;   // DEL, as xterm
        case std::KeyTab: out[n++] = '\t'; return n;
        case std::KeyEscape: out[n++] = 0x1B; return n;
        default: break;
    }

    const char ch = key.text[0];
    if (ctrl) {
        // Ctrl-A..Ctrl-Z -> 1..26, plus the other C0 controls on their keys.
        if (code >= std::KeyA && code <= std::KeyZ) { out[n++] = (char)(code - std::KeyA + 1); return n; }
        switch (code) {
            case std::KeySpace: case std::Key2: out[n++] = 0x00; return n;     // Ctrl-@
            case std::KeyLeftBracket: out[n++] = 0x1B; return n;               // Ctrl-[
            case std::KeyBackslash: out[n++] = 0x1C; return n;                 // Ctrl-backslash
            case std::KeyRightBracket: out[n++] = 0x1D; return n;              // Ctrl-]
            case std::Key6: out[n++] = 0x1E; return n;                         // Ctrl-^
            case std::KeyMinus: case std::KeySlash: out[n++] = 0x1F; return n; // Ctrl-_
            default: break;
        }
    }
    if (ch == '\0') {
        return 0;
    }
    out[n++] = ch;
    return n;
}

// ---- shell spawning --------------------------------------------------------

const char* kShellCandidates[] = {
    "/bin/bash",
    "/bin/sh",
    "/bin/dash",
    nullptr,
};

// The shell's environment. Without a PATH in it bash makes its own but does not
// export it, and programs that look themselves up in it fail: gcc could not
// find its cc1 and cc1plus.
// It also carries the account's HOME, USER, LOGNAME, SHELL and LANG (runas
// sets them when the desktop starts the terminal for someone), and what the
// terminal is: an xterm with 256 and direct colours.
const char* const* shell_environment() {
    static char vars[5][192];
    static const char* env[10];
    int n = 0;
    env[n++] = "PATH=/usr/local/bin:/usr/local/sbin:/usr/bin:/usr/sbin:/bin:/sbin";
    env[n++] = "TERM=xterm-256color";
    env[n++] = "COLORTERM=truecolor";
    const char* const names[] = { "HOME", "USER", "LOGNAME", "SHELL", "LANG" };
    for (int i = 0; i < 5; ++i) {
        const char* value = getenv(names[i]);
        // Without a language the locale is still UTF-8, as the terminal is.
        if ((!value || !value[0]) && i == 4) value = "en_US.UTF-8";
        if (!value || !value[0]) continue;
        std::size_t k = 0;
        for (const char* c = names[i]; *c && k + 2 < sizeof(vars[i]); ++c) vars[i][k++] = *c;
        vars[i][k++] = '=';
        for (const char* c = value; *c && k + 1 < sizeof(vars[i]); ++c) vars[i][k++] = *c;
        vars[i][k] = 0;
        env[n++] = vars[i];
    }
    env[n] = nullptr;
    return env;
}

// terminal.app -c COMMAND (the start menu's "> command"): the shell runs it,
// then stays for more.
char gCommand[1024] = {};

std::uint64_t spawn_shell(std::Handle slaveFd) {
    // Bind the slave to stdio slots so the spawned child inherits them. The
    // slave is a full 64-bit encoded handle; it must not be truncated to int.
    std::dup2(slaveFd, stdio_handle(0));
    std::dup2(slaveFd, stdio_handle(1));
    std::dup2(slaveFd, stdio_handle(2));

    std::uint64_t pid = fail;
    for (int i = 0; kShellCandidates[i] != nullptr; ++i) {
        char script[sizeof(gCommand) + 32];
        std::size_t n = 0;
        for (const char* p = gCommand; *p && n + 1 < sizeof(gCommand); ++p) script[n++] = *p;
        for (const char* p = "; exec "; *p; ++p) script[n++] = *p;
        for (const char* p = kShellCandidates[i]; *p && n + 1 < sizeof(script); ++p) script[n++] = *p;
        script[n] = '\0';
        const char* const plain[] = { kShellCandidates[i], nullptr };
        const char* const command[] = { kShellCandidates[i], "-c", script, nullptr };
        pid = std::spawn(kShellCandidates[i], gCommand[0] ? command : plain, shell_environment());
        if (pid != fail) {
            break;
        }
    }
    return pid;
}

void build_pts_path(char* out, std::uint32_t n) {
    const char* prefix = "/dev/pts/";
    int i = 0;
    while (prefix[i]) { out[i] = prefix[i]; i++; }
    char digits[12];
    int d = 0;
    if (n == 0) { digits[d++] = '0'; }
    while (n > 0) { digits[d++] = (char)('0' + (n % 10)); n /= 10; }
    while (d > 0) { out[i++] = digits[--d]; }
    out[i] = '\0';
}

class TerminalWindow : public ui::Window {
    vt::Terminal* t_ = &gTerminal;
    ui::Font font_;
    int cellW_ = 8;
    int lineH_ = 16;
    std::Handle master_ = fail;
    bool cursorShown_ = true;
    int blinkTimer_ = 0;
    // Where the cursor was last painted, so moving it repaints the old row.
    int paintedCursorRow_ = 0;
    // The selection, in cells: from the anchor (where the press was) to the
    // end, either way round. A scroll of the screen ends it.
    struct CellPos { int row, col; };
    CellPos anchor_ = {}, end_ = {};
    bool selecting_ = false;     // the left button is held
    bool hasSelection_ = false;
    unsigned selectionScrolls_ = 0;

    // Light/dark changed: cells keep which colour they have, not its value,
    // so a repaint is all it takes.
    void on_theme_changed() override {
        t_->touch_all();
    }

    void on_create() override {
        if (font_.load(kFontPath, kFontPixelHeight)) {
            cellW_ = font_.width("M");
            lineH_ = font_.line_height();
        }
        int rows, cols;
        grid_for(client_size(), &rows, &cols);
        t_->init(rows, cols);
        log_grid();

        if (!open_pty()) {
            const char* message = "terminal: could not start a shell\r\n";
            t_->feed(message, std::strlen(message));
        }
        blinkTimer_ = set_timer(kCursorBlinkMs);
        flush();
    }

    // Rows and columns that fit `size`.
    void grid_for(ui::Size size, int* rows, int* cols) const {
        *cols = (size.width - kPaddingX * 2) / cellW_;
        *rows = (size.height - kPaddingY * 2) / lineH_;
        if (*cols < 1) *cols = 1;
        if (*rows < 1) *rows = 1;
    }

    void log_grid() const {
        char line[96];
        std::snprintf(line, sizeof(line), "[terminal] grid %dx%d, cells %dx%d\n", t_->cols, t_->rows, cellW_, lineH_);
        std::serial_write(line, std::strlen(line));
    }

    void on_size(ui::Size size) override {
        int rows, cols;
        grid_for(size, &rows, &cols);
        if (rows == t_->rows && cols == t_->cols) {
            return;
        }
        hasSelection_ = false;
        t_->resize(rows, cols);
        log_grid();
        set_shell_size();
    }

    void on_destroy() override {
        if (master_ != fail) {
            std::close(master_);
            master_ = fail;
        }
    }

    // One character in its cell (two cells for a wide one).
    void draw_character(ui::Canvas& canvas, const ui::Font& font, const vt::Cell& cell, int x, int y, int width,
                        const CellPaint& paint) {
        const unsigned cp = cell.ch;
        if (cp != vt::kBlank && cp != 0xA0 && !draw_special(canvas, cp, x, y, width, lineH_, paint)) {
            if (cp < 0x7F || font.has(cp)) {
                char text[5];
                encode_utf8(cp, text);
                canvas.text(x, y + font.ascent(), text, font, paint.fg);
                if (cell.attrs & vt::Bold) {
                    // There is one weight of the font: bold is struck twice.
                    canvas.text(x + 1, y + font.ascent(), text, font, paint.fg);
                }
            } else {
                // No glyph for it: a small box, so it is seen to be there.
                canvas.frame({ x + 2, y + lineH_ / 4, width - 4, lineH_ / 2 }, paint.fg);
            }
        }
        if (cell.attrs & vt::Underline) {
            const int line = y + font.ascent() + 2 < y + lineH_ ? y + font.ascent() + 2 : y + lineH_ - 1;
            canvas.fill({ x, line, width, 1 }, paint.fg);
        }
        if (cell.attrs & vt::Strike) {
            canvas.fill({ x, y + lineH_ / 2, width, 1 }, paint.fg);
        }
    }

    void on_paint(ui::Canvas& canvas, const ui::Rect& dirty) override {
        canvas.fill(dirty, palette().background);
        const ui::Font& font = font_.valid() ? font_ : ui::Font::ui();
        int firstRow = (dirty.y - kPaddingY) / lineH_;
        if (firstRow < 0) firstRow = 0;
        const int lastRow = (dirty.bottom() - kPaddingY + lineH_ - 1) / lineH_;

        for (int r = firstRow; r < lastRow && r < t_->rows; ++r) {
            const int y = kPaddingY + r * lineH_;
            // Backgrounds first, in runs of one colour, so a glyph that
            // reaches into the next cell is not painted over.
            int runStart = 0;
            ui::Color runColour = palette().background;
            for (int c = 0; c <= t_->cols; ++c) {
                ui::Color bg = palette().background;
                if (c < t_->cols) {
                    bg = selected(r, c) ? palette().selection : paint_of(t_->at(r, c)).bg;
                }
                if (c == t_->cols || !(bg == runColour)) {
                    if (c > runStart && !(runColour == palette().background)) {
                        canvas.fill({ kPaddingX + runStart * cellW_, y, (c - runStart) * cellW_, lineH_ }, runColour);
                    }
                    runStart = c;
                    runColour = bg;
                }
            }
            for (int c = 0; c < t_->cols; ++c) {
                const vt::Cell& cell = t_->at(r, c);
                if (cell.ch == vt::kWideTail || (cell.ch == vt::kBlank && (cell.attrs & (vt::Underline | vt::Strike)) == 0)) {
                    continue;
                }
                CellPaint paint = paint_of(cell);
                if (selected(r, c)) paint.bg = palette().selection;
                const bool wide = c + 1 < t_->cols && t_->at(r, c + 1).ch == vt::kWideTail;
                draw_character(canvas, font, cell, kPaddingX + c * cellW_, y, wide ? cellW_ * 2 : cellW_, paint);
            }
        }

        // The cursor, unless the program hid it: a block while the window has
        // the focus (blinking), an outline while it does not.
        paintedCursorRow_ = t_->cursorRow;
        if (!t_->cursorVisible) {
            return;
        }
        const int x = kPaddingX + t_->cursorCol * cellW_;
        const int y = kPaddingY + t_->cursorRow * lineH_;
        if (!focused()) {
            canvas.frame({ x, y, cellW_, lineH_ }, palette().cursor);
        } else if (cursorShown_) {
            canvas.fill({ x, y, cellW_, lineH_ }, palette().cursor);
            vt::Cell cell = t_->at(t_->cursorRow, t_->cursorCol);
            if (cell.ch != vt::kWideTail) {
                cell.attrs &= static_cast<unsigned char>(~(vt::Underline | vt::Strike));
                draw_character(canvas, font, cell, x, y, cellW_, { palette().background, palette().cursor });
            }
        }
    }

    bool on_key_down(const ui::KeyEvent& key) override {
        // Copy: Ctrl+Shift+C, Ctrl+Insert (Ctrl+C stays the shell's interrupt).
        // Paste: Ctrl+V, Ctrl+Shift+V, Shift+Insert (Super+V's history pastes
        // with Ctrl+V too).
        if (key.ctrl() && !key.alt() &&
            ((key.shift() && key.key == std::KeyC) || (!key.shift() && key.key == std::KeyInsert))) {
            copy_selection();
            return true;
        }
        if (!key.alt() && ((key.ctrl() && key.key == std::KeyV) || (key.shift() && !key.ctrl() && key.key == std::KeyInsert))) {
            paste();
            return true;
        }
        char seq[8];
        const int n = translate_key(key, t_->appCursor, seq);
        if (n > 0 && master_ != fail) {
            std::write(master_, seq, (std::uint64_t)n);
            restart_blink();
        }
        // Every key belongs to the shell (Tab included).
        return true;
    }

    // What the screen has to say to the program (it asked where the cursor
    // is, or what the terminal is).
    void send_answers() {
        if (t_->outLen > 0 && master_ != fail) {
            std::write(master_, t_->out, static_cast<std::uint64_t>(t_->outLen));
        }
        t_->outLen = 0;
    }

    void on_readable(std::Handle handle) override {
        char buf[4096];
        // A few reads at most, so a shell that prints without pause still
        // lets the window repaint and take keys.
        for (int i = 0; i < 16; ++i) {
            std::PollFD pfd = { (std::int64_t)handle, 0x0001, 0 };
            if (i > 0 && (std::poll(&pfd, 1, 0) == fail || (pfd.revents & 0x0001) == 0)) {
                break;
            }
            const std::uint64_t n = std::read(handle, buf, sizeof(buf));
            if (n == fail || n == 0) {
                // The shell is gone: say so, and stop watching a master
                // that will now always read as ready.
                if (i == 0) {
                    unwatch(handle);
                    const char* message = "\x1b[?1049l\x1b[m\x1b[?25h\r\n[shell exited]";
                    t_->feed(message, std::strlen(message));
                }
                break;
            }
            t_->feed(buf, n);
            send_answers();
        }
        if (hasSelection_ && t_->scrolls != selectionScrolls_) {
            clear_selection();
        }
        restart_blink();
        flush();
    }

    // ---- selection, copy and paste ---------------------------------------
    CellPos cell_at(int x, int y) const {
        int col = (x - kPaddingX) / cellW_;
        int row = (y - kPaddingY) / lineH_;
        if (x < kPaddingX) col = 0;
        if (y < kPaddingY) row = 0;
        if (col >= t_->cols) col = t_->cols - 1;
        if (row >= t_->rows) row = t_->rows - 1;
        return { row < 0 ? 0 : row, col < 0 ? 0 : col };
    }
    void ordered(CellPos* from, CellPos* to) const {
        const bool forward = anchor_.row < end_.row || (anchor_.row == end_.row && anchor_.col <= end_.col);
        *from = forward ? anchor_ : end_;
        *to = forward ? end_ : anchor_;
    }
    bool selected(int row, int col) const {
        if (!hasSelection_) return false;
        CellPos from, to;
        ordered(&from, &to);
        if (row < from.row || row > to.row) return false;
        if (row == from.row && col < from.col) return false;
        if (row == to.row && col > to.col) return false;
        return true;
    }
    void touch_selection() {
        if (!hasSelection_) return;
        CellPos from, to;
        ordered(&from, &to);
        t_->touch(from.row, to.row + 1);
    }
    void clear_selection() {
        touch_selection();
        hasSelection_ = false;
        flush();
    }
    static bool is_word(unsigned ch) {
        return ch != ' ' && ch != 0 && ch != '\t' && ch != '"' && ch != '\'' && ch != '(' && ch != ')' &&
               ch != '[' && ch != ']' && ch != '<' && ch != '>' && ch != '|' && ch != ';' && ch != 0x2502;
    }

    void on_mouse_down(const ui::MouseEvent& mouse) override {
        if (mouse.button == ui::MouseRight) {
            // As Windows Terminal: a selection is copied, else the clipboard pasted.
            if (hasSelection_) {
                copy_selection();
                clear_selection();
            } else {
                paste();
            }
            return;
        }
        if (mouse.button != ui::MouseLeft || t_->rows == 0 || t_->cols == 0) return;
        touch_selection();
        const CellPos at = cell_at(mouse.x, mouse.y);
        anchor_ = end_ = at;
        selectionScrolls_ = t_->scrolls;
        selecting_ = false;
        if (mouse.clicks == 2) {
            // A word: the run of word characters around the cell.
            int a = at.col, b = at.col;
            if (is_word(t_->at(at.row, at.col).ch)) {
                while (a > 0 && is_word(t_->at(at.row, a - 1).ch)) --a;
                while (b + 1 < t_->cols && is_word(t_->at(at.row, b + 1).ch)) ++b;
            }
            anchor_ = { at.row, a };
            end_ = { at.row, b };
            hasSelection_ = true;
        } else if (mouse.clicks >= 3) {
            anchor_ = { at.row, 0 };
            end_ = { at.row, t_->cols - 1 };
            hasSelection_ = true;
        } else {
            hasSelection_ = false;
            selecting_ = true;
        }
        touch_selection();
        flush();
    }
    void on_mouse_move(const ui::MouseEvent& mouse) override {
        if (!selecting_ || (mouse.buttons & ui::MouseLeft) == 0) return;
        const CellPos at = cell_at(mouse.x, mouse.y);
        if (hasSelection_ && at.row == end_.row && at.col == end_.col) return;
        if (!hasSelection_ && at.row == anchor_.row && at.col == anchor_.col) return;
        touch_selection();
        end_ = at;
        hasSelection_ = true;
        touch_selection();
        flush();
    }
    void on_mouse_up(const ui::MouseEvent& mouse) override {
        if (mouse.button == ui::MouseLeft) selecting_ = false;
    }

    // The selected text (UTF-8): rows joined by newlines, each without its
    // trailing blanks.
    void copy_selection() {
        if (!hasSelection_) return;
        CellPos from, to;
        ordered(&from, &to);
        static char text[vt::kMaxRows * (vt::kMaxCols * 4 + 1) + 1];
        std::uint64_t n = 0;
        for (int r = from.row; r <= to.row && r < t_->rows; ++r) {
            const int first = r == from.row ? from.col : 0;
            const int last = r == to.row ? to.col : t_->cols - 1;
            const std::uint64_t start = n;
            for (int c = first; c <= last && c < t_->cols; ++c) {
                const unsigned ch = t_->at(r, c).ch;
                if (ch == vt::kWideTail) continue;
                n += static_cast<std::uint64_t>(encode_utf8(ch, text + n));
            }
            while (n > start && text[n - 1] == ' ') --n;
            if (r != to.row) text[n++] = '\n';
        }
        ui::clipboard_set(text, n);
    }

    // The clipboard's text to the shell, as typed (a newline is Enter); in
    // brackets when the program asked for that (it then takes the text as
    // text, newlines and all, and runs nothing).
    void paste() {
        if (master_ == fail) return;
        std::size_t length = 0;
        const char* text = ui::clipboard_text(&length);
        const bool bracketed = t_->bracketedPaste;
        if (bracketed) std::write(master_, "\x1b[200~", 6);
        char chunk[256];
        std::uint64_t n = 0;
        for (std::size_t i = 0; i < length; ++i) {
            char ch = text[i];
            if (ch == '\r' && i + 1 < length && text[i + 1] == '\n') continue;
            if (ch == '\n') ch = '\r';
            if (bracketed && ch == 0x1B) continue;   // no end bracket smuggled in
            chunk[n++] = ch;
            if (n == sizeof(chunk)) {
                std::write(master_, chunk, n);
                n = 0;
            }
        }
        if (n) std::write(master_, chunk, n);
        if (bracketed) std::write(master_, "\x1b[201~", 6);
        if (hasSelection_) clear_selection();
        restart_blink();
        flush();
    }

    void on_timer(int id) override {
        if (id == blinkTimer_) {
            cursorShown_ = !cursorShown_;
            t_->touch(t_->cursorRow, t_->cursorRow + 1);
            flush();
        }
    }

    void on_focus(bool) override {
        restart_blink();
        flush();
    }

    void restart_blink() {
        cursorShown_ = true;
        t_->touch(t_->cursorRow, t_->cursorRow + 1);
        if (blinkTimer_ != 0) {
            kill_timer(blinkTimer_);
        }
        blinkTimer_ = set_timer(kCursorBlinkMs);
    }

    // Repaints the rows the screen changed, and the cursor's old row.
    void flush() {
        t_->touch(paintedCursorRow_, paintedCursorRow_ + 1);
        if (t_->dirtyTop < t_->dirtyBottom) {
            const int top = kPaddingY + t_->dirtyTop * lineH_;
            const int bottom = kPaddingY + t_->dirtyBottom * lineH_;
            invalidate({ 0, top, client_size().width, bottom - top });
        }
        t_->dirtyTop = t_->dirtyBottom = 0;
    }

    void set_shell_size() {
        if (master_ == fail) {
            return;
        }
        std::Winsize ws = {};
        ws.ws_row = (std::uint16_t)t_->rows;
        ws.ws_col = (std::uint16_t)t_->cols;
        std::ioctl(master_, std::TIOCSWINSZ, reinterpret_cast<std::uint64_t>(&ws));
    }

    bool open_pty() {
        std::Handle master = std::open("/dev/ptmx", O_RDWR);
        if (master == fail) {
            return false;
        }
        master_ = master;
        // Set the window size so the shell knows the terminal geometry.
        set_shell_size();

        // Resolve the slave index and open /dev/pts/N.
        std::uint32_t ptn = 0;
        if (std::ioctl(master, std::TIOCGPTN, reinterpret_cast<std::uint64_t>(&ptn)) == fail) {
            return false;
        }
        char slavePath[32];
        build_pts_path(slavePath, ptn);
        std::Handle slave = std::open(slavePath, O_RDWR);
        if (slave == fail) {
            return false;
        }

        const std::uint64_t pid = spawn_shell(slave);
        std::close(slave);
        if (pid == fail) {
            return false;
        }
        // The shell is the terminal's foreground job (each process is its own
        // group here): bash with job control waits until it is.
        std::uint32_t pgrp = static_cast<std::uint32_t>(pid);
        std::ioctl(master, std::TIOCSPGRP, reinterpret_cast<std::uint64_t>(&pgrp));
        watch(master);
        return true;
    }
};

}  // namespace

int main(int argc, char** argv) {
    if (argc > 2 && std::strcmp(argv[1], "-c") == 0) {
        std::size_t n = 0;
        for (const char* p = argv[2]; *p && n + 1 < sizeof(gCommand); ++p) gCommand[n++] = *p;
        gCommand[n] = '\0';
    }
    return ui::run<TerminalWindow>({ .width = 920, .height = 560, .title = "Terminal" });
}
