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
//   * Lines that scroll off the top are kept (vt::kMaxHistory): the wheel, the
//     bar at the right, Shift+PageUp/PageDown/Home/End look back at them, a
//     selection and the find box reach into them, and typing returns to the
//     prompt. In a full-screen program the wheel sends arrow keys.
//   * A program that asks for the mouse gets it; with Shift held it is the
//     window's (selecting, scrolling), as in xterm.

#include <stdlib.h>
#include <cstdint.hpp>
#include <cstdio.hpp>
#include <cstring.hpp>
#include <fcntl.h>
#include <instantos/paths.h>
#include <syscall.hpp>
#include <zandex/process.h>
#include <zandex/pty.h>
#include <ui/clipboard.hpp>
#include <ui/theme.hpp>
#include <ui/window.hpp>
#include <ui/ui.hpp>

#include "vt.hpp"

namespace {
constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);
constexpr int kCursorBlinkMs = 500;
constexpr int kPaddingX = 16;
constexpr int kPaddingY = 12;
constexpr std::uint32_t kFontPixelHeight = 15;   // (unused: the design's 12 em, 20 px lines)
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

// As ubuntu.app (or with --linux): Ubuntu's bash from the Linux tree first,
// a Linux PATH and Ubuntu's own prompt.
bool gLinux = false;
const char* kLinuxShellCandidates[] = {
    "/Linux/bin/bash",
    "/bin/bash",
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
    static char path[288];
    static const char* env[12];
    int n = 0;
    // ~/.local/bin first: the Store installs an account's own programs there.
    const char* system_path = gLinux ? "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/usr/games"
                                     : "/usr/local/bin:/usr/local/sbin:/usr/bin:/usr/sbin:/bin:/sbin";
    const char* home = getenv("HOME");
    std::size_t p = 0;
    for (const char* c = "PATH="; *c; ++c) path[p++] = *c;
    if (home && home[0] == '/') {
        for (const char* c = home; *c && p + 80 < sizeof(path); ++c) path[p++] = *c;
        for (const char* c = "/.local/bin:"; *c; ++c) path[p++] = *c;
    }
    for (const char* c = system_path; *c && p + 1 < sizeof(path); ++c) path[p++] = *c;
    path[p] = 0;
    env[n++] = path;
    env[n++] = "TERM=xterm-256color";
    env[n++] = "COLORTERM=truecolor";
    // The design's prompt: user@host: in green, the folder in blue, then $;
    // it names the tab after the folder (the title, OSC 0). A ~/.bashrc
    // that sets its own wins.
    if (!gLinux) env[n++] = "PS1=\\[\\e]0;\\w\\a\\]\\[\\e[32m\\]\\u@\\h:\\[\\e[34m\\]\\w\\[\\e[0m\\] \\$ ";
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

// The shell's Process handle, or fail. The slave is its stdin, stdout and
// stderr and moves to it (a candidate that cannot start leaves it here).
std::uint64_t spawn_shell(std::Handle slaveFd) {
    std::uint64_t pid = fail;
    const char** kShellCandidates = gLinux ? kLinuxShellCandidates : ::kShellCandidates;
    for (int i = 0; kShellCandidates[i] != nullptr; ++i) {
        char script[sizeof(gCommand) + 32];
        std::size_t n = 0;
        for (const char* p = gCommand; *p && n + 1 < sizeof(gCommand); ++p) script[n++] = *p;
        for (const char* p = "; exec "; *p; ++p) script[n++] = *p;
        for (const char* p = kShellCandidates[i]; *p && n + 1 < sizeof(script); ++p) script[n++] = *p;
        script[n] = '\0';
        const char* const plain[] = { kShellCandidates[i], nullptr };
        const char* const command[] = { kShellCandidates[i], "-c", script, nullptr };
        const std::int64_t process = zdex_spawn_stdio(kShellCandidates[i], gCommand[0] ? command : plain,
                                                      shell_environment(), slaveFd, slaveFd, slaveFd, nullptr);
        if (process >= 0) {
            pid = static_cast<std::uint64_t>(process);
            break;
        }
    }
    return pid;
}

// ---- the window: tabs of one or two panes (Figma Apps 09) -----------------

constexpr int kStrip = 41;          // the tab strip, its line included
constexpr int kMaxTabs = 8;
constexpr int kTabGap = 4;

// A cell by the line it is on for good (vt::Terminal::pushed + the screen's
// row), so a selection stays on its text while lines scroll by.
struct CellPos { long long row; int col; };

// One shell on its PTY, with its screen and selection, at its place in the
// window.
struct Pane {
    vt::Terminal* t = nullptr;
    std::Handle master = fail;
    std::uint64_t pid = fail;   // the shell's Process handle
    ui::Rect rect = {};
    int paintedCursorRow = 0;
    int paintedView = 0;
    int paintedHistory = 0;     // what the scroll bar showed
    CellPos anchor = {}, end = {};
    bool selecting = false;
    bool hasSelection = false;
    unsigned selectionScrolls = 0;
};

struct Tab {
    Pane* panes[2] = {};
    int count = 0;
    int active = 0;
    int split = 628;                // the left pane's share, per mille (the design's)
};

const ui::Image* line_icon(const char* name, ui::Color color, int size) {
    struct Cached {
        char name[24];
        std::uint32_t color;
        int size;
        std::uint32_t generation;
        ui::Image image;
    };
    static Cached cache[16];
    static int next = 0;
    const std::uint32_t key = static_cast<std::uint32_t>(color.r) << 16 | static_cast<std::uint32_t>(color.g) << 8 | color.b;
    for (Cached& c : cache) {
        if (c.size == size && c.color == key && c.generation == ui::theme_generation() && std::strcmp(c.name, name) == 0) {
            return c.image.valid() ? &c.image : nullptr;
        }
    }
    Cached& c = cache[next];
    next = (next + 1) % 16;
    std::snprintf(c.name, sizeof(c.name), "%s", name);
    c.color = key;
    c.size = size;
    c.generation = ui::theme_generation();
    char path[96];
    std::snprintf(path, sizeof(path), "%s%s.svg", INSTANTOS_ICONS_DIR, name);
    c.image.reset();
    if (c.image.load_svg(path, size, size)) c.image.tint(color);
    return c.image.valid() ? &c.image : nullptr;
}

class TerminalWindow : public ui::Window {
    ui::Font font_;
    int cellW_ = 8;
    int lineH_ = 20;
    int textTop_ = 0;                // the glyphs' top in a line
    Tab tabs_[kMaxTabs];
    int tabCount_ = 0;
    int current_ = 0;
    bool cursorShown_ = true;
    int blinkTimer_ = 0;
    bool dragging_ = false;          // the divider between the panes
    int hoverTab_ = -1;
    ui::TextBox* search_ = nullptr;
    bool searchOpen_ = false;
    bool shift_ = false;             // held: the mouse is the window's, not the program's
    std::uint16_t reported_ = 0;     // the button whose press went to the program
    CellPos reportedAt_ = {};
    int barGrab_ = -1;               // dragging the scroll bar: where in the thumb
    int selectTimer_ = 0;            // selecting past the pane's edge scrolls
    ui::MouseEvent lastMouse_ = {};

    Tab& tab() { return tabs_[current_]; }
    Pane* pane() { return tabCount_ ? tab().panes[tab().active] : nullptr; }
    bool visible(const Pane* p) {
        if (!tabCount_) return false;
        for (int i = 0; i < tab().count; ++i) {
            if (tab().panes[i] == p) return true;
        }
        return false;
    }

    // Light/dark changed: cells keep which colour they have, not its value,
    // so a repaint is all it takes.
    void on_theme_changed() override {
        for (int i = 0; i < tabCount_; ++i) {
            for (int k = 0; k < tabs_[i].count; ++k) tabs_[i].panes[k]->t->touch_all();
        }
        invalidate();
    }

    void on_create() override {
        if (font_.load_em(kFontPath, 12.0f)) {
            cellW_ = font_.width("M");
            textTop_ = (lineH_ - font_.line_height()) / 2;
            if (textTop_ < 0) {
                lineH_ = font_.line_height();
                textTop_ = 0;
            }
        }
        search_ = new ui::TextBox(this);
        search_->set_placeholder("Find");
        search_->set_icon(line_icon("search", ui::theme().textDim, 14));
        search_->set_visible(false);
        search_->on_change = [this](const char*) {
            if (Pane* p = pane()) {
                p->t->touch_all();
                clear_selection(p);
                find_step(p, true);     // from the foot of what is shown
            }
            flush_all();
            invalidate({ 0, 0, client_size().width, kStrip });
        };
        search_->on_key = [this](const ui::KeyEvent& key) -> bool {
            if (key.key == std::KeyEscape) {
                close_search();
                return true;
            }
            if (key.key == std::KeyEnter || key.key == std::KeypadEnter) {
                if (Pane* p = pane()) find_step(p, !key.shift());
                return true;
            }
            return false;
        };
        new_tab();
        blinkTimer_ = set_timer(kCursorBlinkMs);
    }

    // ---- tabs and panes ----------------------------------------------------

    Pane* new_pane() {
        Pane* p = new Pane;
        p->t = new vt::Terminal();
        p->t->init(24, 80);
        if (!open_pty(p)) {
            const char* message = "terminal: could not start a shell\r\n";
            p->t->feed(message, std::strlen(message));
        }
        return p;
    }

    void new_tab() {
        if (tabCount_ >= kMaxTabs) return;
        Tab& t = tabs_[tabCount_];
        t = Tab {};
        t.panes[0] = new_pane();
        t.count = 1;
        current_ = tabCount_++;
        layout();
        invalidate();
    }

    void free_pane(Pane* p) {
        if (p->master != fail) {
            // SIGHUP to the shell, as a closed terminal does.
            if (p->pid != fail) zdex_pty_hang_up(p->master);
            unwatch(p->master);
            std::close(p->master);
        }
        if (p->pid != fail) zdex_handle_close(p->pid);
        delete p->t;
        delete p;
    }

    void close_tab(int index) {
        if (index < 0 || index >= tabCount_) return;
        for (int k = 0; k < tabs_[index].count; ++k) free_pane(tabs_[index].panes[k]);
        for (int i = index; i + 1 < tabCount_; ++i) tabs_[i] = tabs_[i + 1];
        --tabCount_;
        if (tabCount_ == 0) {
            close();
            return;
        }
        if (current_ >= tabCount_) current_ = tabCount_ - 1;
        else if (current_ > index) --current_;
        for (int k = 0; k < tab().count; ++k) tab().panes[k]->t->touch_all();
        layout();
        invalidate();
    }

    void close_pane(int tabIndex, int paneIndex) {
        Tab& t = tabs_[tabIndex];
        if (t.count == 1) {
            close_tab(tabIndex);
            return;
        }
        free_pane(t.panes[paneIndex]);
        if (paneIndex == 0) t.panes[0] = t.panes[1];
        t.panes[1] = nullptr;
        t.count = 1;
        t.active = 0;
        t.panes[0]->t->touch_all();
        layout();
        invalidate();
    }

    // The split button: a second shell to the right, or (split already)
    // closes the other one.
    void split() {
        if (!tabCount_) return;
        Tab& t = tab();
        if (t.count == 2) {
            close_pane(current_, 1 - t.active);
            return;
        }
        t.panes[1] = new_pane();
        t.count = 2;
        t.active = 1;
        t.panes[0]->t->touch_all();
        layout();
        invalidate();
    }

    void select_tab(int index) {
        if (index < 0 || index >= tabCount_ || index == current_) return;
        current_ = index;
        for (int k = 0; k < tab().count; ++k) tab().panes[k]->t->touch_all();
        layout();
        invalidate();
    }

    // Every pane's place, and its grid (the shell is told the new size).
    void layout() {
        const ui::Size size = client_size();
        const int height = size.height - kStrip;
        for (int i = 0; i < tabCount_; ++i) {
            Tab& t = tabs_[i];
            if (t.count == 1) {
                t.panes[0]->rect = { 0, kStrip, size.width, height };
            } else if (t.count == 2) {
                const int left = size.width * t.split / 1000;
                t.panes[0]->rect = { 0, kStrip, left, height };
                t.panes[1]->rect = { left + 1, kStrip, size.width - left - 1, height };
            }
            for (int k = 0; k < t.count; ++k) fit(t.panes[k]);
        }
        if (searchOpen_) search_->set_bounds({ size.width - 84 - 240, 7, 240, 28 });
    }

    void fit(Pane* p) {
        int cols = (p->rect.width - kPaddingX * 2) / cellW_;
        int rows = (p->rect.height - kPaddingY * 2) / lineH_;
        if (cols < 1) cols = 1;
        if (rows < 1) rows = 1;
        if (rows == p->t->rows && cols == p->t->cols) return;
        p->hasSelection = false;
        p->t->resize(rows, cols);
        set_shell_size(p);
        // tools/terminal-check reads this to find the cells on screendumps.
        char line[96];
        std::snprintf(line, sizeof(line), "[terminal] grid %dx%d, cells %dx%d\n", cols, rows, cellW_, lineH_);
        std::serial_write(line, std::strlen(line));
    }

    void on_size(ui::Size) override {
        layout();
        invalidate();
    }

    void on_destroy() override {
        for (int i = 0; i < tabCount_; ++i) {
            for (int k = 0; k < tabs_[i].count; ++k) {
                Pane* p = tabs_[i].panes[k];
                if (p->master != fail) std::close(p->master);
                p->master = fail;
            }
        }
    }

    // ---- the strip ---------------------------------------------------------

    const char* tab_title(int index) const {
        const Tab& t = tabs_[index];
        const Pane* p = t.panes[t.active];
        return p && p->t->title[0] ? p->t->title : "bash";
    }
    // A tab: the terminal icon, its title (at most 180), the close button.
    ui::Rect tab_rect(int index) const {
        int x = 8;
        for (int i = 0; i <= index; ++i) {
            int w = font_.width(tab_title(i));
            if (w > 180) w = 180;
            const int width = 10 + 14 + 8 + w + 12 + 12 + 8;
            if (i == index) return { x, 8, width, 26 };
            x += width + kTabGap;
        }
        return {};
    }
    ui::Rect tab_close(int index) const {
        const ui::Rect r = tab_rect(index);
        return { r.right() - 8 - 16, r.y + 5, 16, 16 };
    }
    ui::Rect plus_rect() const {
        const ui::Rect last = tabCount_ ? tab_rect(tabCount_ - 1) : ui::Rect { 8, 8, 0, 26 };
        return { last.right() + 6, 8, 26, 26 };
    }
    ui::Rect split_rect() const { return { client_size().width - 70, 7, 28, 28 }; }
    ui::Rect find_rect() const { return { client_size().width - 36, 7, 28, 28 }; }

    void paint_strip(ui::Canvas& c) {
        const ui::Theme& th = ui::theme();
        const ui::Size size = client_size();
        const ui::Color strong = th.color("text/strong", th.text);
        c.fill({ 0, 0, size.width, kStrip }, th.color("bg/chrome", th.canvas));
        c.fill({ 0, kStrip - 1, size.width, 1 }, th.divider);
        for (int i = 0; i < tabCount_; ++i) {
            const ui::Rect r = tab_rect(i);
            const bool on = i == current_;
            if (on) {
                c.fill_rounded(r, 6, th.window);
            } else if (i == hoverTab_) {
                c.fill_rounded(r, 6, th.controlHover);
            }
            if (const ui::Image* im = line_icon("terminal", on ? th.color("app/green", th.success) : th.textDim, 14)) {
                c.image(*im, ui::Point { r.x + 10, r.y + 6 });
            }
            c.text({ r.x + 32, r.y, r.width - 32 - 32, r.height }, tab_title(i), font_.valid() ? font_ : th.font(),
                   on ? th.text : th.textDim, ui::AlignLeft | ui::AlignMiddle);
            const ui::Rect x = tab_close(i);
            if (const ui::Image* im = line_icon("x", th.textDim, 12)) c.image(*im, ui::Point { x.x + 2, x.y + 2 });
        }
        const ui::Rect plus = plus_rect();
        if (const ui::Image* im = line_icon("plus", strong, 16)) c.image(*im, ui::Point { plus.x + 5, plus.y + 5 });
        const ui::Rect sp = split_rect();
        if (tabCount_ && tab().count == 2) c.fill_rounded(sp, 6, th.subtle);
        if (const ui::Image* im = line_icon("columns", strong, 16)) c.image(*im, ui::Point { sp.x + 6, sp.y + 6 });
        const ui::Rect fr = find_rect();
        if (searchOpen_) c.fill_rounded(fr, 6, th.subtle);
        if (const ui::Image* im = line_icon("search", strong, 16)) c.image(*im, ui::Point { fr.x + 6, fr.y + 6 });
        if (searchOpen_ && search_->text()[0]) {
            char count[32];
            const int n = matches_in(pane());
            if (n == 0) std::snprintf(count, sizeof(count), "No matches");
            else std::snprintf(count, sizeof(count), n == 1 ? "%d match" : "%d matches", n);
            const ui::Rect box = search_->bounds();
            c.text({ box.x - 112, 0, 104, kStrip - 1 }, count, th.fontSmall(), th.textDim, ui::AlignRight | ui::AlignMiddle);
        }
    }

    // ---- find ------------------------------------------------------------------

    void open_search() {
        searchOpen_ = true;
        search_->set_visible(true);
        layout();
        search_->focus();
        if (Pane* p = pane()) p->t->touch_all();
        flush_all();
        invalidate({ 0, 0, client_size().width, kStrip });
    }
    void close_search() {
        searchOpen_ = false;
        search_->set_visible(false);
        focus(nullptr);
        if (Pane* p = pane()) p->t->touch_all();
        flush_all();
        invalidate({ 0, 0, client_size().width, kStrip });
    }
    static char fold(unsigned ch) {
        if (ch >= 'A' && ch <= 'Z') return static_cast<char>(ch - 'A' + 'a');
        return ch < 0x80 ? static_cast<char>(ch) : '\x01';
    }
    // How many cells a row has to look at (a kept line may be longer than the
    // window is now).
    static int row_width(const Pane* p, int row) {
        const int length = row < 0 ? p->t->kept_length(row) : 0;
        return length > p->t->cols ? length : p->t->cols;
    }
    bool match_at(const Pane* p, int row, int col, const char* q, int n) const {
        for (int k = 0; k < n; ++k) {
            if (fold(p->t->seen(row, col + k).ch) != fold(static_cast<unsigned char>(q[k]))) return false;
        }
        return true;
    }
    // Selects the next match, older (up) or newer, and scrolls to it. Starts
    // at the selection, or at the foot of what is shown.
    void find_step(Pane* p, bool older) {
        const char* q = search_->text();
        const int n = static_cast<int>(std::strlen(q));
        vt::Terminal* t = p->t;
        if (n == 0) return;
        int row = t->rows - t->view, col = 0;
        if (p->hasSelection) {
            CellPos from, to;
            ordered(p, &from, &to);
            row = static_cast<int>(from.row - t->pushed);
            col = from.col;
        }
        const int step = older ? -1 : 1;
        for (col += step; row >= -t->historyCount && row <= t->rows; ) {
            if (row < t->rows) {
                const int last = row_width(p, row) - n;
                if (older && col > last) col = last;
                for (; col >= 0 && col <= last; col += step) {
                    if (!match_at(p, row, col, q, n)) continue;
                    touch_selection(p);
                    p->anchor = { t->pushed + row, col };
                    p->end = { t->pushed + row, col + n - 1 };
                    p->hasSelection = true;
                    p->selectionScrolls = t->scrolls;
                    touch_selection(p);
                    if (row < -t->view || row >= t->rows - t->view) t->look(t->rows / 2 - row - t->view);
                    flush(p);
                    return;
                }
            }
            row += step;
            col = older ? vt::kMaxCols : 0;
        }
    }
    // Marks the cells of a row that are part of a match (ASCII, any case).
    int mark_row(const Pane* p, int row, bool* marks) const {
        const char* q = search_->text();
        const int n = static_cast<int>(std::strlen(q));
        int found = 0;
        const int width = row_width(p, row);
        for (int c = 0; c < width; ++c) marks[c] = false;
        if (n == 0) return 0;
        const int end = row < 0 ? p->t->kept_length(row) : width;   // (nobody looks for trailing blanks)
        for (int c = 0; c + n <= end; ++c) {
            if (match_at(p, row, c, q, n)) {
                for (int j = 0; j < n; ++j) marks[c + j] = true;
                ++found;
                c += n - 1;
            }
        }
        return found;
    }
    int matches_in(const Pane* p) const {
        if (!p) return 0;
        bool marks[vt::kMaxCols];
        int total = 0;
        for (int r = -p->t->historyCount; r < p->t->rows; ++r) total += mark_row(p, r, marks);
        return total;
    }

    // ---- painting ------------------------------------------------------------

    // One character in its cell (two cells for a wide one).
    void draw_character(ui::Canvas& canvas, const ui::Font& font, const vt::Cell& cell, int x, int y, int width,
                        const CellPaint& paint) {
        const unsigned cp = cell.ch;
        const int baseline = y + textTop_ + font.ascent();
        if (cp != vt::kBlank && cp != 0xA0 && !draw_special(canvas, cp, x, y, width, lineH_, paint)) {
            if (cp < 0x7F || font.has(cp)) {
                char text[5];
                encode_utf8(cp, text);
                canvas.text(x, baseline, text, font, paint.fg);
                if (cell.attrs & vt::Bold) {
                    // There is one weight of the font: bold is struck twice.
                    canvas.text(x + 1, baseline, text, font, paint.fg);
                }
            } else {
                // No glyph for it: a small box, so it is seen to be there.
                canvas.frame({ x + 2, y + lineH_ / 4, width - 4, lineH_ / 2 }, paint.fg);
            }
        }
        if (cell.attrs & vt::Underline) {
            const int line = baseline + 2 < y + lineH_ ? baseline + 2 : y + lineH_ - 1;
            canvas.fill({ x, line, width, 1 }, paint.fg);
        }
        if (cell.attrs & vt::Strike) {
            canvas.fill({ x, y + lineH_ / 2, width, 1 }, paint.fg);
        }
    }

    void paint_pane(ui::Canvas& full, Pane* p, const ui::Rect& dirty, bool active) {
        ui::Canvas canvas = full.clipped(p->rect);
        vt::Terminal* t = p->t;
        canvas.fill(dirty, palette().background);
        const ui::Font& font = font_.valid() ? font_ : ui::Font::ui();
        const int ox = p->rect.x + kPaddingX;
        const int oy = p->rect.y + kPaddingY;
        int firstRow = (dirty.y - oy) / lineH_;
        if (firstRow < 0) firstRow = 0;
        const int lastRow = (dirty.bottom() - oy + lineH_ - 1) / lineH_;
        const bool finding = searchOpen_ && active && search_->text()[0];
        const ui::Color found = ui::theme().color("accent/soft", ui::theme().accentSoft);
        bool marks[vt::kMaxCols];

        for (int shown = firstRow; shown < lastRow && shown < t->rows; ++shown) {
            const int r = shown - t->view;      // below 0: a line kept above the screen
            const int y = oy + shown * lineH_;
            if (finding) mark_row(p, r, marks);
            auto background = [&](int c) {
                if (selected(p, t->pushed + r, c)) return palette().selection;
                if (finding && marks[c]) return found;
                return paint_of(t->seen(r, c)).bg;
            };
            // Backgrounds first, in runs of one colour, so a glyph that
            // reaches into the next cell is not painted over.
            int runStart = 0;
            ui::Color runColour = palette().background;
            for (int c = 0; c <= t->cols; ++c) {
                const ui::Color bg = c < t->cols ? background(c) : palette().background;
                if (c == t->cols || !(bg == runColour)) {
                    if (c > runStart && !(runColour == palette().background)) {
                        canvas.fill({ ox + runStart * cellW_, y, (c - runStart) * cellW_, lineH_ }, runColour);
                    }
                    runStart = c;
                    runColour = bg;
                }
            }
            for (int c = 0; c < t->cols; ++c) {
                const vt::Cell& cell = t->seen(r, c);
                if (cell.ch == vt::kWideTail || (cell.ch == vt::kBlank && (cell.attrs & (vt::Underline | vt::Strike)) == 0)) {
                    continue;
                }
                CellPaint paint = paint_of(cell);
                paint.bg = background(c);
                const bool wide = c + 1 < t->cols && t->seen(r, c + 1).ch == vt::kWideTail;
                draw_character(canvas, font, cell, ox + c * cellW_, y, wide ? cellW_ * 2 : cellW_, paint);
            }
        }

        // The cursor, unless the program hid it: a block in the pane that
        // has the keys (blinking), an outline in the other.
        p->paintedCursorRow = t->cursorRow;
        const ui::Rect thumb = bar_thumb(p);
        if (thumb.height > 0) {
            const ui::Theme& th = ui::theme();
            canvas.fill_rounded(thumb, 2, active && barGrab_ >= 0 ? th.thumbHover : th.thumb);
        }
        if (t->cursorVisible && t->cursorRow + t->view < t->rows) {
            const int x = ox + t->cursorCol * cellW_;
            const int y = oy + (t->cursorRow + t->view) * lineH_;
            if (!focused() || !active) {
                canvas.frame({ x, y, cellW_, lineH_ }, palette().cursor);
            } else if (cursorShown_) {
                canvas.fill({ x, y, cellW_, lineH_ }, palette().cursor);
                vt::Cell cell = t->at(t->cursorRow, t->cursorCol);
                if (cell.ch != vt::kWideTail) {
                    cell.attrs &= static_cast<unsigned char>(~(vt::Underline | vt::Strike));
                    draw_character(canvas, font, cell, x, y, cellW_, { palette().background, palette().cursor });
                }
            }
        }
    }

    void on_paint(ui::Canvas& canvas, const ui::Rect& dirty) override {
        if (dirty.y < kStrip) paint_strip(canvas);
        if (!tabCount_) return;
        Tab& t = tab();
        for (int k = 0; k < t.count; ++k) {
            Pane* p = t.panes[k];
            const ui::Rect r = p->rect;
            const int x0 = dirty.x > r.x ? dirty.x : r.x;
            const int y0 = dirty.y > r.y ? dirty.y : r.y;
            const int x1 = dirty.right() < r.right() ? dirty.right() : r.right();
            const int y1 = dirty.bottom() < r.bottom() ? dirty.bottom() : r.bottom();
            if (x1 > x0 && y1 > y0) paint_pane(canvas, p, { x0, y0, x1 - x0, y1 - y0 }, k == t.active);
        }
        if (t.count == 2) {
            // The line between the panes; the one with the keys in the
            // accent's line (Figma).
            const ui::Rect l = t.panes[0]->rect;
            canvas.fill({ l.right(), l.y, 1, l.height }, ui::theme().border);
            canvas.frame(t.panes[t.active]->rect, ui::theme().accent, 1);
        }
    }

    // ---- the lines above the screen --------------------------------------------

    // The scroll bar's thumb, in the pane's right margin; empty without
    // anything to scroll to.
    ui::Rect bar_thumb(const Pane* p) const {
        const vt::Terminal* t = p->t;
        if (t->historyCount == 0 || t->altScreen) return {};
        const int track = p->rect.height - 8;
        int height = static_cast<int>(static_cast<long long>(track) * t->rows / (t->rows + t->historyCount));
        if (height < 24) height = 24;
        const int y = static_cast<int>(static_cast<long long>(track - height) * (t->historyCount - t->view) / t->historyCount);
        return { p->rect.right() - 9, p->rect.y + 4 + y, 5, height };
    }
    void look(Pane* p, int lines) {
        if (p->t->look(lines)) flush(p);
    }
    bool press_bar(Pane* p, const ui::MouseEvent& mouse) {
        const ui::Rect thumb = bar_thumb(p);
        if (thumb.height <= 0 || mouse.x < p->rect.right() - 13) return false;
        if (mouse.y < thumb.y) look(p, p->t->rows - 1);
        else if (mouse.y >= thumb.bottom()) look(p, 1 - p->t->rows);
        else barGrab_ = mouse.y - thumb.y;
        return true;
    }
    void drag_bar(Pane* p, int y) {
        const ui::Rect thumb = bar_thumb(p);
        const int room = p->rect.height - 8 - thumb.height;
        if (thumb.height <= 0 || room <= 0) return;
        int at = y - barGrab_ - p->rect.y - 4;
        at = at < 0 ? 0 : at > room ? room : at;
        const int count = p->t->historyCount;
        look(p, count - static_cast<int>(static_cast<long long>(at) * count / room) - p->t->view);
    }

    void on_wheel(const ui::MouseEvent& mouse, int delta) override {
        Pane* p = pane();
        if (!p || mouse.y < kStrip || delta == 0) return;
        for (int k = 0; k < tab().count; ++k) {
            if (tab().panes[k]->rect.contains(mouse.x, mouse.y)) p = tab().panes[k];
        }
        const int notches = delta < 0 ? -delta : delta;
        if (reports(p)) {
            for (int i = 0; i < notches && i < 10; ++i) report_mouse(p, mouse, delta > 0 ? 64 : 65, false);
        } else if (p->t->altScreen) {
            // less, man, vim: they have no lines above, so the wheel is keys.
            const char* key = delta > 0 ? (p->t->appCursor ? "\x1bOA" : "\x1b[A") : (p->t->appCursor ? "\x1bOB" : "\x1b[B");
            for (int i = 0; i < notches * 3 && i < 30 && p->master != fail; ++i) std::write(p->master, key, 3);
        } else {
            look(p, delta * 3);
        }
    }

    // ---- the mouse for programs (modes 1000, 1002, 1003) -----------------------

    bool reports(const Pane* p) const { return p->t->mouseMode != 0 && !shift_ && p->master != fail; }

    // button: 0 left, 1 middle, 2 right, 3 none, 64 and 65 the wheel; 32 is
    // added for a move.
    void report_mouse(Pane* p, const ui::MouseEvent& mouse, int button, bool release) {
        const CellPos at = cell_at(p, mouse.x, mouse.y);
        const int row = static_cast<int>(at.row - p->t->pushed) + p->t->view + 1;
        const int col = at.col + 1;
        char text[40];
        int n = 0;
        if (p->t->mouseSgr) {
            n = std::snprintf(text, sizeof(text), "\x1b[<%d;%d;%d%c", button, col, row, release ? 'm' : 'M');
        } else {
            if (col > 223 || row > 223) return;     // the old form has a byte for each
            const char old[] = { 0x1B, '[', 'M', static_cast<char>(32 + (release ? 3 : button)), static_cast<char>(32 + col),
                                 static_cast<char>(32 + row) };
            for (char c : old) text[n++] = c;
        }
        std::write(p->master, text, static_cast<std::uint64_t>(n));
        reportedAt_ = at;
    }
    static int button_number(std::uint16_t button) {
        return button == ui::MouseMiddle ? 1 : button == ui::MouseRight ? 2 : 0;
    }

    // ---- keys ----------------------------------------------------------------

    bool on_key_up(const ui::KeyEvent& key) override {
        shift_ = key.shift();
        return false;
    }

    bool on_key_down(const ui::KeyEvent& key) override {
        shift_ = key.shift();
        Pane* p = pane();
        if (!p) return true;
        // Typing in the find box: its keys are its own.
        if (search_ && search_->focused()) return false;
        // The window's own: Ctrl+Shift+T a tab, W closes the pane, D splits,
        // F finds; Ctrl+Tab (with Shift: back) goes through the tabs.
        if (key.ctrl() && key.shift() && !key.alt()) {
            switch (key.key) {
                case std::KeyT: new_tab(); return true;
                case std::KeyW: close_pane(current_, tab().active); return true;
                case std::KeyD: split(); return true;
                case std::KeyF: open_search(); return true;
                default: break;
            }
        }
        if (key.ctrl() && key.key == std::KeyTab && tabCount_ > 1) {
            select_tab((current_ + (key.shift() ? tabCount_ - 1 : 1)) % tabCount_);
            return true;
        }
        // Copy: Ctrl+Shift+C, Ctrl+Insert (Ctrl+C stays the shell's interrupt).
        // Paste: Ctrl+V, Ctrl+Shift+V, Shift+Insert.
        if (key.ctrl() && !key.alt() &&
            ((key.shift() && key.key == std::KeyC) || (!key.shift() && key.key == std::KeyInsert))) {
            copy_selection(p);
            return true;
        }
        if (!key.alt() && ((key.ctrl() && key.key == std::KeyV) || (key.shift() && !key.ctrl() && key.key == std::KeyInsert))) {
            paste(p);
            return true;
        }
        // Back through what scrolled away (a full-screen program gets the keys).
        if (key.shift() && !key.ctrl() && !key.alt() && !p->t->altScreen) {
            const int page = p->t->rows > 1 ? p->t->rows - 1 : 1;
            switch (key.key) {
                case std::KeyPageUp: look(p, page); return true;
                case std::KeyPageDown: look(p, -page); return true;
                case std::KeyHome: look(p, p->t->historyCount); return true;
                case std::KeyEnd: look(p, -p->t->view); return true;
                default: break;
            }
        }
        char seq[8];
        const int n = translate_key(key, p->t->appCursor, seq);
        if (n > 0 && p->master != fail) {
            std::write(p->master, seq, (std::uint64_t)n);
            p->t->look(-p->t->view);    // typing is at the prompt
            restart_blink();
        }
        // Every other key belongs to the shell (Tab included).
        return true;
    }

    // What the screen has to say to the program (it asked where the cursor
    // is, or what the terminal is).
    void send_answers(Pane* p) {
        if (p->t->outLen > 0 && p->master != fail) {
            std::write(p->master, p->t->out, static_cast<std::uint64_t>(p->t->outLen));
        }
        p->t->outLen = 0;
    }

    bool find_pane(std::Handle handle, int* tabIndex, int* paneIndex) {
        for (int i = 0; i < tabCount_; ++i) {
            for (int k = 0; k < tabs_[i].count; ++k) {
                if (tabs_[i].panes[k]->master == handle) {
                    *tabIndex = i;
                    *paneIndex = k;
                    return true;
                }
            }
        }
        return false;
    }

    void on_readable(std::Handle handle) override {
        int ti = 0, pi = 0;
        if (!find_pane(handle, &ti, &pi)) {
            unwatch(handle);
            return;
        }
        Pane* p = tabs_[ti].panes[pi];
        const unsigned titles = p->t->titles;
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
                if (i == 0) {
                    // The shell is gone: its pane closes (the window with
                    // the last one).
                    if (p->pid != fail) zdex_handle_close(p->pid);
                    p->pid = fail;
                    close_pane(ti, pi);
                    return;
                }
                break;
            }
            p->t->feed(buf, n);
            send_answers(p);
        }
        if (p->hasSelection && p->t->scrolls != p->selectionScrolls) {
            clear_selection(p);
        }
        if (p->t->titles != titles) invalidate({ 0, 0, client_size().width, kStrip });
        if (visible(p)) {
            if (p == pane()) restart_blink();
            if (searchOpen_ && p == pane()) invalidate({ 0, 0, client_size().width, kStrip });
            flush(p);
        } else {
            p->t->dirtyTop = p->t->dirtyBottom = 0;
        }
    }

    // ---- the mouse ---------------------------------------------------------

    CellPos cell_at(const Pane* p, int x, int y) const {
        x -= p->rect.x + kPaddingX;
        y -= p->rect.y + kPaddingY;
        int col = x / cellW_;
        int row = y / lineH_;
        if (x < 0) col = 0;
        if (y < 0) row = 0;
        if (col >= p->t->cols) col = p->t->cols - 1;
        if (row >= p->t->rows) row = p->t->rows - 1;
        return { p->t->pushed - p->t->view + (row < 0 ? 0 : row), col < 0 ? 0 : col };
    }
    static void ordered(const Pane* p, CellPos* from, CellPos* to) {
        const bool forward = p->anchor.row < p->end.row || (p->anchor.row == p->end.row && p->anchor.col <= p->end.col);
        *from = forward ? p->anchor : p->end;
        *to = forward ? p->end : p->anchor;
    }
    static bool selected(const Pane* p, long long row, int col) {
        if (!p->hasSelection) return false;
        CellPos from, to;
        ordered(p, &from, &to);
        if (row < from.row || row > to.row) return false;
        if (row == from.row && col < from.col) return false;
        if (row == to.row && col > to.col) return false;
        return true;
    }
    static void touch_selection(Pane* p) {
        if (!p->hasSelection) return;
        CellPos from, to;
        ordered(p, &from, &to);
        const long long low = -p->t->historyCount;
        const long long top = from.row - p->t->pushed, bottom = to.row + 1 - p->t->pushed;
        if (bottom > low) p->t->touch(static_cast<int>(top < low ? low : top), static_cast<int>(bottom));
    }
    void clear_selection(Pane* p) {
        touch_selection(p);
        p->hasSelection = false;
        flush(p);
    }
    static bool is_word(unsigned ch) {
        return ch != ' ' && ch != 0 && ch != '\t' && ch != '"' && ch != '\'' && ch != '(' && ch != ')' &&
               ch != '[' && ch != ']' && ch != '<' && ch != '>' && ch != '|' && ch != ';' && ch != 0x2502;
    }

    bool on_divider(int x) {
        if (!tabCount_ || tab().count != 2) return false;
        const int at = tab().panes[0]->rect.right();
        return x >= at - 3 && x <= at + 4;
    }

    void click_strip(const ui::MouseEvent& mouse) {
        for (int i = 0; i < tabCount_; ++i) {
            if (tab_close(i).contains(mouse.x, mouse.y)) {
                close_tab(i);
                return;
            }
            if (tab_rect(i).contains(mouse.x, mouse.y)) {
                select_tab(i);
                return;
            }
        }
        if (plus_rect().contains(mouse.x, mouse.y)) new_tab();
        else if (split_rect().contains(mouse.x, mouse.y)) split();
        else if (find_rect().contains(mouse.x, mouse.y)) {
            if (searchOpen_) close_search();
            else open_search();
        }
    }

    void on_mouse_down(const ui::MouseEvent& mouse) override {
        if (mouse.y < kStrip) {
            if (mouse.button == ui::MouseLeft) {
                click_strip(mouse);
            } else if (mouse.button == ui::MouseMiddle) {
                for (int i = 0; i < tabCount_; ++i) {
                    if (tab_rect(i).contains(mouse.x, mouse.y)) {
                        close_tab(i);
                        break;
                    }
                }
            }
            return;
        }
        if (!tabCount_) return;
        if (search_->focused()) focus(nullptr);
        if (mouse.button == ui::MouseLeft && on_divider(mouse.x)) {
            dragging_ = true;
            return;
        }
        // The pane under the pointer takes the keys.
        Tab& t = tab();
        for (int k = 0; k < t.count; ++k) {
            if (t.panes[k]->rect.contains(mouse.x, mouse.y) && k != t.active) {
                t.active = k;
                for (int j = 0; j < t.count; ++j) t.panes[j]->t->touch_all();
                invalidate();
                restart_blink();
                break;
            }
        }
        Pane* p = pane();
        if (mouse.button == ui::MouseLeft && press_bar(p, mouse)) return;
        if (reports(p)) {
            if (reported_ == 0) {
                reported_ = mouse.button;
                report_mouse(p, mouse, button_number(mouse.button), false);
            }
            return;
        }
        if (mouse.button == ui::MouseRight) {
            // As Windows Terminal: a selection is copied, else the clipboard pasted.
            if (p->hasSelection) {
                copy_selection(p);
                clear_selection(p);
            } else {
                paste(p);
            }
            return;
        }
        if (mouse.button != ui::MouseLeft || p->t->rows == 0 || p->t->cols == 0) return;
        touch_selection(p);
        const CellPos at = cell_at(p, mouse.x, mouse.y);
        p->anchor = p->end = at;
        p->selectionScrolls = p->t->scrolls;
        p->selecting = false;
        if (mouse.clicks == 2) {
            // A word: the run of word characters around the cell.
            int a = at.col, b = at.col;
            const int row = static_cast<int>(at.row - p->t->pushed);
            if (is_word(p->t->seen(row, at.col).ch)) {
                while (a > 0 && is_word(p->t->seen(row, a - 1).ch)) --a;
                while (b + 1 < p->t->cols && is_word(p->t->seen(row, b + 1).ch)) ++b;
            }
            p->anchor = { at.row, a };
            p->end = { at.row, b };
            p->hasSelection = true;
        } else if (mouse.clicks >= 3) {
            p->anchor = { at.row, 0 };
            p->end = { at.row, p->t->cols - 1 };
            p->hasSelection = true;
        } else {
            p->hasSelection = false;
            p->selecting = true;
        }
        touch_selection(p);
        flush(p);
    }
    void on_mouse_move(const ui::MouseEvent& mouse) override {
        int hover = -1;
        if (mouse.y < kStrip) {
            for (int i = 0; i < tabCount_; ++i) {
                if (tab_rect(i).contains(mouse.x, mouse.y)) hover = i;
            }
        }
        if (hover != hoverTab_) {
            hoverTab_ = hover;
            invalidate({ 0, 0, client_size().width, kStrip });
        }
        if (dragging_ && (mouse.buttons & ui::MouseLeft)) {
            const int w = client_size().width;
            int share = w > 0 ? mouse.x * 1000 / w : 500;
            share = share < 200 ? 200 : share > 800 ? 800 : share;
            if (share != tab().split) {
                tab().split = share;
                layout();
                for (int k = 0; k < tab().count; ++k) tab().panes[k]->t->touch_all();
                invalidate();
            }
            return;
        }
        Pane* p = pane();
        if (!p) return;
        if (barGrab_ >= 0) {
            drag_bar(p, mouse.y);
            return;
        }
        if (p->t->mouseMode >= 1002 && (reported_ != 0 || (p->t->mouseMode == 1003 && reports(p) &&
                                                           p->rect.contains(mouse.x, mouse.y)))) {
            const CellPos cell = cell_at(p, mouse.x, mouse.y);
            if (p->master != fail && (cell.row != reportedAt_.row || cell.col != reportedAt_.col)) {
                report_mouse(p, mouse, 32 + (reported_ ? button_number(reported_) : 3), false);
            }
            return;
        }
        if (!p->selecting || (mouse.buttons & ui::MouseLeft) == 0) return;
        lastMouse_ = mouse;
        const bool outside = mouse.y < p->rect.y || mouse.y >= p->rect.bottom();
        if (outside && !selectTimer_) {
            selectTimer_ = set_timer(40);
        } else if (!outside) {
            stop_select_timer();
        }
        extend_selection(p, mouse);
    }
    void stop_select_timer() {
        if (selectTimer_) kill_timer(selectTimer_);
        selectTimer_ = 0;
    }
    void extend_selection(Pane* p, const ui::MouseEvent& mouse) {
        const CellPos at = cell_at(p, mouse.x, mouse.y);
        if (p->hasSelection && at.row == p->end.row && at.col == p->end.col) return;
        if (!p->hasSelection && at.row == p->anchor.row && at.col == p->anchor.col) return;
        touch_selection(p);
        p->end = at;
        p->hasSelection = true;
        touch_selection(p);
        flush(p);
    }
    void on_mouse_up(const ui::MouseEvent& mouse) override {
        if (reported_ != 0 && mouse.button == reported_) {
            Pane* p = pane();
            if (p && p->t->mouseMode != 0 && p->master != fail) report_mouse(p, mouse, button_number(reported_), true);
            reported_ = 0;
            return;
        }
        if (mouse.button != ui::MouseLeft) return;
        dragging_ = false;
        stop_select_timer();
        if (barGrab_ >= 0) {
            barGrab_ = -1;
            if (Pane* p = pane()) invalidate(p->rect);
        }
        if (Pane* p = pane()) p->selecting = false;
    }

    // The selected text (UTF-8): rows joined by newlines, each without its
    // trailing blanks.
    void copy_selection(Pane* p) {
        if (!p->hasSelection) return;
        CellPos from, to;
        ordered(p, &from, &to);
        const long long oldest = p->t->pushed - p->t->historyCount;     // (the first lines may be gone by now)
        if (to.row < oldest) return;
        if (from.row < oldest) from = { oldest, 0 };
        const std::uint64_t most = static_cast<std::uint64_t>(to.row - from.row + 1) * (vt::kMaxCols * 4 + 1) + 1;
        char* text = new char[most];
        if (!text) return;
        std::uint64_t n = 0;
        for (long long at = from.row; at <= to.row && at < p->t->pushed + p->t->rows; ++at) {
            const int r = static_cast<int>(at - p->t->pushed);
            const int width = row_width(p, r);
            const int first = at == from.row ? from.col : 0;
            const int last = at == to.row ? to.col : width - 1;
            const std::uint64_t start = n;
            for (int c = first; c <= last && c < width; ++c) {
                const unsigned ch = p->t->seen(r, c).ch;
                if (ch == vt::kWideTail) continue;
                n += static_cast<std::uint64_t>(encode_utf8(ch, text + n));
            }
            while (n > start && text[n - 1] == ' ') --n;
            if (at != to.row) text[n++] = '\n';
        }
        ui::clipboard_set(text, n);
        delete[] text;
    }

    // The clipboard's text to the shell, as typed (a newline is Enter); in
    // brackets when the program asked for that.
    void paste(Pane* p) {
        if (p->master == fail) return;
        std::size_t length = 0;
        const char* text = ui::clipboard_text(&length);
        const bool bracketed = p->t->bracketedPaste;
        if (bracketed) std::write(p->master, "\x1b[200~", 6);
        char chunk[256];
        std::uint64_t n = 0;
        for (std::size_t i = 0; i < length; ++i) {
            char ch = text[i];
            if (ch == '\r' && i + 1 < length && text[i + 1] == '\n') continue;
            if (ch == '\n') ch = '\r';
            if (bracketed && ch == 0x1B) continue;   // no end bracket smuggled in
            chunk[n++] = ch;
            if (n == sizeof(chunk)) {
                std::write(p->master, chunk, n);
                n = 0;
            }
        }
        if (n) std::write(p->master, chunk, n);
        if (bracketed) std::write(p->master, "\x1b[201~", 6);
        if (p->hasSelection) clear_selection(p);
        p->t->look(-p->t->view);
        restart_blink();
    }

    void on_timer(int id) override {
        if (id == selectTimer_) {
            Pane* p = pane();
            if (!p || !p->selecting) {
                stop_select_timer();
                return;
            }
            look(p, lastMouse_.y < p->rect.y ? 1 : -1);
            extend_selection(p, lastMouse_);
            return;
        }
        if (id == blinkTimer_) {
            cursorShown_ = !cursorShown_;
            if (Pane* p = pane()) {
                p->t->touch(p->t->cursorRow, p->t->cursorRow + 1);
                flush(p);
            }
        }
    }

    void on_focus(bool) override {
        shift_ = false;
        restart_blink();
    }

    void restart_blink() {
        cursorShown_ = true;
        if (Pane* p = pane()) {
            p->t->touch(p->t->cursorRow, p->t->cursorRow + 1);
            flush(p);
        }
        if (blinkTimer_ != 0) {
            kill_timer(blinkTimer_);
        }
        blinkTimer_ = set_timer(kCursorBlinkMs);
    }

    // Repaints the rows the screen changed, and the cursor's old row.
    void flush(Pane* p) {
        vt::Terminal* t = p->t;
        t->touch(p->paintedCursorRow, p->paintedCursorRow + 1);
        if (t->view != p->paintedView) t->touch_all();
        if (t->view != p->paintedView || t->historyCount != p->paintedHistory) {
            invalidate({ p->rect.right() - 9, p->rect.y, 5, p->rect.height });
        }
        p->paintedView = t->view;
        p->paintedHistory = t->historyCount;
        const int first = t->dirtyTop + t->view > 0 ? t->dirtyTop + t->view : 0;
        const int last = t->dirtyBottom + t->view < t->rows ? t->dirtyBottom + t->view : t->rows;
        if (first < last) {
            const int top = p->rect.y + kPaddingY + first * lineH_;
            const int bottom = p->rect.y + kPaddingY + last * lineH_;
            invalidate({ p->rect.x, top, p->rect.width, bottom - top });
        }
        p->t->dirtyTop = p->t->dirtyBottom = 0;
    }
    void flush_all() {
        if (!tabCount_) return;
        for (int k = 0; k < tab().count; ++k) flush(tab().panes[k]);
    }

    void set_shell_size(Pane* p) {
        if (p->master == fail) {
            return;
        }
        zdex_pty_set_size(p->master, static_cast<std::uint32_t>(p->t->rows), static_cast<std::uint32_t>(p->t->cols));
    }

    bool open_pty(Pane* p) {
        zdex_handle_t master = 0, slave = 0;
        if (zdex_pty_create(&master, &slave) < 0) {
            return false;
        }
        p->master = master;
        set_shell_size(p);

        const std::uint64_t pid = spawn_shell(slave);
        if (pid == fail) {
            std::close(slave);
            return false;
        }
        p->pid = pid;
        // The shell is the terminal's foreground job (each process is its own
        // group here): bash with job control waits until it is.
        zdex_pty_set_foreground(master, pid);
        watch(master);
        // Only the first shell runs the command it was started with.
        gCommand[0] = '\0';
        return true;
    }
};

}  // namespace

int main(int argc, char** argv) {
    if (argc > 0) {
        const char* base = argv[0];
        for (const char* c = argv[0]; *c; ++c) if (*c == '/') base = c + 1;
        gLinux = std::strcmp(base, "ubuntu.app") == 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "--linux") == 0) {
        gLinux = true;
        ++argv;
        --argc;
    }
    if (argc > 2 && std::strcmp(argv[1], "-c") == 0) {
        std::size_t n = 0;
        for (const char* p = argv[2]; *p && n + 1 < sizeof(gCommand); ++p) gCommand[n++] = *p;
        gCommand[n] = '\0';
    }
    return ui::run<TerminalWindow>({ .width = 1238, .height = 766, .title = gLinux ? "Ubuntu" : "Terminal" });
}
