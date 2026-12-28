#pragma once
// The terminal's screen: what xterm does with the bytes a program writes,
// with nothing of the window in it (test/vt_test.cpp runs it on the build
// machine, test/compare.sh against tmux). It is what TERM=xterm-256color
// promises: UTF-8, the cursor and erase sequences, insert and delete of
// characters and lines, scroll regions, the alternate screen, tab stops, the
// DEC line-drawing set, character attributes with 16, 256 and direct colours,
// the modes programs set (application cursor keys, autowrap, origin, insert,
// cursor visibility, bracketed paste) and the answers they ask for (cursor
// position, device attributes), the window title (OSC 0 and 2), the lines that
// scrolled off the top (the last kMaxHistory) and which mouse events the program wants. Other
// strings (device control, the rest of OSC) are read to their end and dropped.
//
// A cell holds a code point, two colours and attributes; colours stay
// symbolic (default, one of 256, or red/green/blue), so the window can paint
// them from whatever the theme is now.

namespace vt {

constexpr int kMaxRows = 120;
constexpr int kMaxCols = 300;
constexpr int kMaxHistory = 5000;       // lines kept above the screen
constexpr unsigned kBlank = ' ';
constexpr unsigned kWideTail = 0;       // the second cell of a double-width character
constexpr unsigned kReplacement = 0xFFFD;

struct Colour {
    enum Kind : unsigned char { Default, Indexed, Rgb };
    unsigned char kind;
    unsigned char r;                    // Indexed: the index
    unsigned char g;
    unsigned char b;

    bool operator==(const Colour& o) const { return kind == o.kind && r == o.r && g == o.g && b == o.b; }
};

enum Attr : unsigned char {
    Bold = 1, Dim = 2, Italic = 4, Underline = 8, Reverse = 16, Hidden = 32, Strike = 64,
};

struct Cell {
    unsigned ch;
    Colour fg;
    Colour bg;
    unsigned char attrs;
};

struct Pen {
    Colour fg;
    Colour bg;
    unsigned char attrs;
};

// What DECSC keeps.
struct SavedCursor {
    int row;
    int col;
    Pen pen;
    unsigned char charset[2];
    unsigned char shift;
    bool origin;
    bool wrapNext;
};

// A line that scrolled off the top, without its trailing blanks.
struct HistoryLine {
    Cell* cells;
    int length;
};

struct Screen {
    Cell store[kMaxRows][kMaxCols];
    unsigned char line[kMaxRows];       // row -> its line in store (scrolling moves these)
    SavedCursor saved;
};

namespace tables {
#include "vt_width.inc"
}  // namespace tables

template <int N>
inline bool in_ranges(const unsigned (&ranges)[N][2], unsigned cp) {
    int low = 0;
    int high = N - 1;
    while (low <= high) {
        const int mid = (low + high) / 2;
        if (ranges[mid][1] < cp) {
            low = mid + 1;
        } else if (ranges[mid][0] > cp) {
            high = mid - 1;
        } else {
            return true;
        }
    }
    return false;
}

// 0 for characters that take no cell of their own (combining marks, joiners),
// 2 for the wide ones of East Asian text and emoji, else 1: what wcwidth
// answers in the programs that draw here (the tables are made from the same
// data, tools/unicode/gen-tables.py).
inline int width_of(unsigned cp) {
    if (cp < 0x300) return 1;
    if (in_ranges(tables::kZeroWidth, cp)) return 0;
    return in_ranges(tables::kWideWidth, cp) ? 2 : 1;
}

// The DEC special graphics set ('0'): what 0x60-0x7E show.
inline unsigned line_drawing(unsigned ch) {
    static const unsigned short kTable[31] = {
        0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0, 0x00B1, 0x2424, 0x240B, 0x2518, 0x2510, 0x250C,
        0x2514, 0x253C, 0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534, 0x252C, 0x2502, 0x2264,
        0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7,
    };
    return ch >= 0x60 && ch <= 0x7E ? kTable[ch - 0x60] : ch;
}

struct Terminal {
    // ---- what the window reads ---------------------------------------------
    int rows;
    int cols;
    int cursorRow;
    int cursorCol;
    bool cursorVisible;
    bool appCursor;             // DECCKM: the arrow keys send ESC O A ...
    bool appKeypad;
    bool bracketedPaste;
    bool altScreen;
    int mouseMode;              // 0, or 1000 (presses), 1002 (drags too), 1003 (every move)
    bool mouseSgr;              // 1006: ESC [ < button ; column ; row M or m
    int view;                   // how many lines back the window looks (0: the screen)
    int historyCount = 0;       // lines kept above the screen
    long long pushed;           // lines that ever went there: row r is line pushed + r for good
    int dirtyTop;               // rows [dirtyTop, dirtyBottom) changed since the window looked
    int dirtyBottom;
    unsigned scrolls;           // counts scrolls that lose lines or shift them (a selection no longer points at its text)
    char out[128];              // answers for the program (the window writes them to it)
    int outLen;
    char title[128];            // the window title the program set (OSC 0 or 2), UTF-8
    unsigned titles;            // counts title changes

    const Cell& at(int row, int col) const { return screen().store[screen().line[row]][col]; }

    Terminal() = default;
    Terminal(const Terminal&) = delete;
    Terminal& operator=(const Terminal&) = delete;
    ~Terminal() { forget_history(); }

    // A cell by its row on the screen, or above it: row -1 is the line that
    // scrolled off last, -historyCount the oldest.
    const Cell& seen(int row, int col) const {
        static const Cell kEmpty = { kBlank, {}, {}, 0 };
        if (row >= 0) return at(row, col);
        const HistoryLine& l = history_[(historyFirst_ + historyCount + row) % kMaxHistory];
        return col < l.length ? l.cells[col] : kEmpty;
    }

    int kept_length(int row) const { return history_[(historyFirst_ + historyCount + row) % kMaxHistory].length; }

    // Looks `lines` further back (negative: forward); false at the end already.
    bool look(int lines) {
        int to = view + lines;
        if (to > historyCount) to = historyCount;
        if (to < 0) to = 0;
        if (to == view) return false;
        view = to;
        touch_all();
        return true;
    }

    void touch(int top, int bottom) {
        if (top < -view) top = -view;
        if (bottom > rows) bottom = rows;
        if (top >= bottom) return;
        if (dirtyTop >= dirtyBottom) {
            dirtyTop = top;
            dirtyBottom = bottom;
            return;
        }
        if (top < dirtyTop) dirtyTop = top;
        if (bottom > dirtyBottom) dirtyBottom = bottom;
    }
    void touch_all() { touch(-view, rows); }

    // Everything as at power-on, for a screen of rows x cols.
    void init(int newRows, int newCols) {
        rows = cols = 0;
        for (int s = 0; s < 2; ++s) {
            for (int r = 0; r < kMaxRows; ++r) screens_[s].line[r] = static_cast<unsigned char>(r);
        }
        dirtyTop = dirtyBottom = 0;
        scrolls = 0;
        forget_history();
        pushed = 0;
        outLen = 0;
        reset_state();
        resize(newRows, newCols);
    }

    // Another size: what is on screen stays at the top left; when the cursor
    // would be cut off, the lines above it scroll away instead.
    void resize(int newRows, int newCols) {
        newRows = newRows < 1 ? 1 : newRows > kMaxRows ? kMaxRows : newRows;
        newCols = newCols < 1 ? 1 : newCols > kMaxCols ? kMaxCols : newCols;
        if (cursorRow >= newRows) {
            const int lost = cursorRow - newRows + 1;
            scroll_up(0, rows, lost, true);
            cursorRow -= lost;
        }
        // Cells that come into view start blank (after the scroll: a line it
        // brought up may hold text beyond the old width from a wider time).
        const Cell blank = { kBlank, {}, {}, 0 };
        for (int s = 0; s < 2; ++s) {
            Screen& screen = screens_[s];
            for (int r = 0; r < newRows; ++r) {
                Cell* line = screen.store[screen.line[r]];
                for (int c = r < rows ? cols : 0; c < newCols; ++c) line[c] = blank;
            }
        }
        rows = newRows;
        cols = newCols;
        top_ = 0;
        bottom_ = rows;
        if (cursorCol >= cols) cursorCol = cols - 1;
        wrapNext_ = false;
        for (int s = 0; s < 2; ++s) {
            SavedCursor& saved = screens_[s].saved;
            if (saved.row >= rows) saved.row = rows - 1;
            if (saved.col >= cols) saved.col = cols - 1;
        }
        dirtyTop = dirtyBottom = 0;
        touch_all();
    }

    void feed(const char* data, unsigned long long length) {
        for (unsigned long long i = 0; i < length; ++i) byte(static_cast<unsigned char>(data[i]));
    }

    // ---- the rest is the emulator's own ------------------------------------
private:
    enum class State : unsigned char { Ground, Escape, EscapeIntermediate, Csi, Osc, String, StringEscape };

    Screen screens_[2];
    HistoryLine history_[kMaxHistory];  // a ring
    int historyFirst_ = 0;
    Pen pen_;
    int top_;                   // the scroll region: rows [top_, bottom_)
    int bottom_;
    bool wrapNext_;             // the cursor is past the last column: the next character wraps first
    bool autoWrap_;
    bool origin_;
    bool insert_;
    bool newLine_;              // LNM: a line feed also returns the carriage
    unsigned char charset_[2];  // G0 and G1: 'B' or '0'
    unsigned char shift_;       // which of them is in use
    unsigned lastChar_;         // for REP
    bool tabs_[kMaxCols];

    State state_;
    State stringReturn_;        // the string state ESC was met in
    int params_[16];
    int paramCount_;
    unsigned char marker_;      // '?', '>', '=', '<' after CSI, or 0
    unsigned char intermediate_;
    unsigned utf8_;             // the code point being read
    int utf8Left_;

    Screen& screen() { return screens_[altScreen ? 1 : 0]; }
    const Screen& screen() const { return screens_[altScreen ? 1 : 0]; }
    Cell* line(int row) { return screen().store[screen().line[row]]; }

    void reset_state() {
        cursorRow = cursorCol = 0;
        cursorVisible = true;
        appCursor = appKeypad = bracketedPaste = altScreen = mouseSgr = false;
        mouseMode = 0;
        pen_ = {};
        top_ = 0;
        bottom_ = rows;
        wrapNext_ = false;
        autoWrap_ = true;
        origin_ = insert_ = newLine_ = false;
        charset_[0] = charset_[1] = 'B';
        shift_ = 0;
        lastChar_ = 0;
        for (int c = 0; c < kMaxCols; ++c) tabs_[c] = c % 8 == 0;
        state_ = State::Ground;
        paramCount_ = 0;
        marker_ = intermediate_ = 0;
        utf8_ = 0;
        utf8Left_ = 0;
        for (int s = 0; s < 2; ++s) {
            screens_[s].saved = {};
            screens_[s].saved.charset[0] = screens_[s].saved.charset[1] = 'B';
        }
    }

    Cell blank() const { return { kBlank, {}, pen_.bg, 0 }; }

    // Blanks [from, to) of a row, in the current background.
    void erase(int row, int from, int to) {
        if (from < 0) from = 0;
        if (to > cols) to = cols;
        Cell* cells = line(row);
        const Cell fill = blank();
        for (int c = from; c < to; ++c) cells[c] = fill;
        touch(row, row + 1);
    }

    void forget_history() {
        for (int i = 0; i < historyCount; ++i) delete[] history_[(historyFirst_ + i) % kMaxHistory].cells;
        historyCount = historyFirst_ = 0;
        view = 0;
    }

    // Keeps the screen's top line, about to scroll away. Who looks back
    // stays at the same text.
    void keep_line(const Cell* cells) {
        const auto empty = [](const Cell& c) {
            return c.ch == kBlank && c.attrs == 0 && c.bg.kind == Colour::Default;
        };
        int length = cols;
        while (length > 0 && empty(cells[length - 1])) --length;
        HistoryLine kept = { length ? new Cell[length] : nullptr, length };
        if (!kept.cells) kept.length = 0;
        for (int c = 0; c < kept.length; ++c) kept.cells[c] = cells[c];
        if (historyCount == kMaxHistory) {
            delete[] history_[historyFirst_].cells;
            history_[historyFirst_] = kept;
            historyFirst_ = (historyFirst_ + 1) % kMaxHistory;
        } else {
            history_[(historyFirst_ + historyCount++) % kMaxHistory] = kept;
        }
        ++pushed;
        if (view > 0 && view < historyCount) ++view;
    }

    // `keep`: the lines leaving at the top of the main screen go to the
    // history (text that ran off it, not lines a program deletes).
    void scroll_up(int top, int bottom, int count, bool keep = false) {
        if (count <= 0 || top >= bottom) return;
        if (count > bottom - top) count = bottom - top;
        Screen& s = screen();
        const int savedCols = cols;
        keep = keep && top == 0 && !altScreen;
        for (int n = 0; n < count; ++n) {
            const unsigned char first = s.line[top];
            if (keep) keep_line(s.store[first]);
            for (int r = top; r + 1 < bottom; ++r) s.line[r] = s.line[r + 1];
            s.line[bottom - 1] = first;
            Cell* cells = s.store[first];
            const Cell fill = blank();
            for (int c = 0; c < savedCols; ++c) cells[c] = fill;
        }
        if (!keep || bottom < rows) ++scrolls;
        touch(top, bottom);
    }

    void scroll_down(int top, int bottom, int count) {
        if (count <= 0 || top >= bottom) return;
        if (count > bottom - top) count = bottom - top;
        Screen& s = screen();
        for (int n = 0; n < count; ++n) {
            const unsigned char last = s.line[bottom - 1];
            for (int r = bottom - 1; r > top; --r) s.line[r] = s.line[r - 1];
            s.line[top] = last;
            Cell* cells = s.store[last];
            const Cell fill = blank();
            for (int c = 0; c < cols; ++c) cells[c] = fill;
        }
        ++scrolls;
        touch(top, bottom);
    }

    // Down a line, scrolling the region when at its foot.
    void index() {
        if (cursorRow == bottom_ - 1) {
            scroll_up(top_, bottom_, 1, true);
        } else if (cursorRow < rows - 1) {
            ++cursorRow;
        }
    }

    void reverse_index() {
        if (cursorRow == top_) {
            scroll_down(top_, bottom_, 1);
        } else if (cursorRow > 0) {
            --cursorRow;
        }
    }

    void move_to(int row, int col) {
        const int low = origin_ ? top_ : 0;
        const int high = origin_ ? bottom_ - 1 : rows - 1;
        if (origin_) row += top_;
        cursorRow = row < low ? low : row > high ? high : row;
        cursorCol = col < 0 ? 0 : col >= cols ? cols - 1 : col;
        wrapNext_ = false;
    }

    void move_up(int count) {
        const int stop = cursorRow >= top_ ? top_ : 0;
        cursorRow = cursorRow - count < stop ? stop : cursorRow - count;
        wrapNext_ = false;
    }

    void move_down(int count) {
        const int stop = cursorRow < bottom_ ? bottom_ - 1 : rows - 1;
        cursorRow = cursorRow + count > stop ? stop : cursorRow + count;
        wrapNext_ = false;
    }

    void move_column(int col) {
        cursorCol = col < 0 ? 0 : col >= cols ? cols - 1 : col;
        wrapNext_ = false;
    }

    void tab_forward(int count) {
        while (count-- > 0 && cursorCol < cols - 1) {
            ++cursorCol;
            while (cursorCol < cols - 1 && !tabs_[cursorCol]) ++cursorCol;
        }
    }

    void tab_back(int count) {
        while (count-- > 0 && cursorCol > 0) {
            --cursorCol;
            while (cursorCol > 0 && !tabs_[cursorCol]) --cursorCol;
        }
        wrapNext_ = false;
    }

    // A cell that is half of a wide character loses its other half.
    void break_wide(Cell* cells, int col) {
        if (cells[col].ch == kWideTail && col > 0) cells[col - 1].ch = kBlank;
        if (col + 1 < cols && cells[col + 1].ch == kWideTail && cells[col].ch != kWideTail) cells[col + 1].ch = kBlank;
    }

    void insert_blanks(int count) {
        if (count > cols - cursorCol) count = cols - cursorCol;
        if (count <= 0) return;
        Cell* cells = line(cursorRow);
        for (int c = cols - 1; c >= cursorCol + count; --c) cells[c] = cells[c - count];
        const Cell fill = blank();
        for (int c = cursorCol; c < cursorCol + count; ++c) cells[c] = fill;
        touch(cursorRow, cursorRow + 1);
    }

    void delete_cells(int count) {
        if (count > cols - cursorCol) count = cols - cursorCol;
        if (count <= 0) return;
        Cell* cells = line(cursorRow);
        for (int c = cursorCol; c + count < cols; ++c) cells[c] = cells[c + count];
        const Cell fill = blank();
        for (int c = cols - count; c < cols; ++c) cells[c] = fill;
        touch(cursorRow, cursorRow + 1);
    }

    void put(unsigned cp) {
        if (charset_[shift_] == '0') cp = line_drawing(cp);
        const int width = width_of(cp);
        if (width == 0) return;
        if (wrapNext_ && autoWrap_) {
            cursorCol = 0;
            index();
        }
        wrapNext_ = false;
        if (width == 2 && cursorCol == cols - 1) {
            if (!autoWrap_ || cols < 2) return;
            erase(cursorRow, cursorCol, cols);
            cursorCol = 0;
            index();
        }
        if (insert_) insert_blanks(width);
        Cell* cells = line(cursorRow);
        break_wide(cells, cursorCol);
        cells[cursorCol] = { cp, pen_.fg, pen_.bg, pen_.attrs };
        if (width == 2) {
            break_wide(cells, cursorCol + 1);
            cells[cursorCol + 1] = { kWideTail, pen_.fg, pen_.bg, pen_.attrs };
        }
        touch(cursorRow, cursorRow + 1);
        lastChar_ = cp;
        if (cursorCol + width >= cols) {
            cursorCol = cols - 1;
            wrapNext_ = autoWrap_;
        } else {
            cursorCol += width;
        }
    }

    void save_cursor() {
        screen().saved = { cursorRow, cursorCol, pen_, { charset_[0], charset_[1] }, shift_, origin_, wrapNext_ };
    }

    void restore_cursor() {
        const SavedCursor& saved = screen().saved;
        cursorRow = saved.row < rows ? saved.row : rows - 1;
        cursorCol = saved.col < cols ? saved.col : cols - 1;
        pen_ = saved.pen;
        charset_[0] = saved.charset[0];
        charset_[1] = saved.charset[1];
        shift_ = saved.shift;
        origin_ = saved.origin;
        wrapNext_ = saved.wrapNext;
    }

    void use_screen(bool alternate, bool clear) {
        if (altScreen == alternate) return;
        altScreen = alternate;
        view = 0;
        if (alternate && clear) {
            for (int r = 0; r < rows; ++r) erase(r, 0, cols);
        }
        wrapNext_ = false;
        ++scrolls;
        touch_all();
    }

    void reply(const char* text) {
        while (*text && outLen + 1 < static_cast<int>(sizeof(out))) out[outLen++] = *text++;
    }

    void reply_number(int value) {
        char digits[12];
        int count = 0;
        if (value < 0) value = 0;
        do { digits[count++] = static_cast<char>('0' + value % 10); value /= 10; } while (value);
        while (count && outLen + 1 < static_cast<int>(sizeof(out))) out[outLen++] = digits[--count];
    }

    // ---- the parser -----------------------------------------------------------

    char osc_[160];
    int oscLen_ = 0;
    // An OSC string ended: "0;text" and "2;text" set the title.
    void osc_end() {
        if (oscLen_ >= 2 && (osc_[0] == '0' || osc_[0] == '2') && osc_[1] == ';') {
            int n = 0;
            for (int i = 2; i < oscLen_ && n + 1 < static_cast<int>(sizeof(title)); ++i) {
                if (static_cast<unsigned char>(osc_[i]) >= 0x20) title[n++] = osc_[i];
            }
            title[n] = 0;
            ++titles;
        }
        oscLen_ = 0;
    }

    void byte(unsigned char ch) {
        // A string runs to its terminator whatever is in it.
        if (state_ == State::Osc || state_ == State::String) {
            if (ch == 0x1B) {
                stringReturn_ = state_;
                state_ = State::StringEscape;
            } else if (ch == 0x07 || ch == 0x18 || ch == 0x1A) {
                if (state_ == State::Osc && ch == 0x07) osc_end();
                state_ = State::Ground;
            } else if (state_ == State::Osc && oscLen_ + 1 < static_cast<int>(sizeof(osc_))) {
                osc_[oscLen_++] = static_cast<char>(ch);
            }
            return;
        }
        if (state_ == State::StringEscape) {
            state_ = State::Ground;
            if (ch == '\\') {
                if (stringReturn_ == State::Osc) osc_end();
                return;
            }
            state_ = State::Escape;     // not a terminator: a new sequence
        }

        if (ch < 0x20 || ch == 0x7F) {
            control(ch);
            return;
        }
        switch (state_) {
        case State::Ground: text(ch); break;
        case State::Escape: escape(ch); break;
        case State::EscapeIntermediate: escape_intermediate(ch); break;
        case State::Csi: csi(ch); break;
        default: break;
        }
    }

    // UTF-8 into code points; a byte that cannot be right is U+FFFD.
    void text(unsigned char ch) {
        if (utf8Left_ > 0) {
            if ((ch & 0xC0) == 0x80) {
                utf8_ = (utf8_ << 6) | (ch & 0x3F);
                if (--utf8Left_ == 0) {
                    put(utf8_ >= 0x110000 || (utf8_ >= 0xD800 && utf8_ <= 0xDFFF) ? kReplacement : utf8_);
                }
                return;
            }
            utf8Left_ = 0;
            put(kReplacement);
        }
        if (ch < 0x80) {
            put(ch);
        } else if (ch >= 0xC2 && ch <= 0xDF) {
            utf8_ = ch & 0x1F;
            utf8Left_ = 1;
        } else if (ch >= 0xE0 && ch <= 0xEF) {
            utf8_ = ch & 0x0F;
            utf8Left_ = 2;
        } else if (ch >= 0xF0 && ch <= 0xF4) {
            utf8_ = ch & 0x07;
            utf8Left_ = 3;
        } else {
            put(kReplacement);
        }
    }

    void control(unsigned char ch) {
        switch (ch) {
        case 0x08:
            if (cursorCol > 0) --cursorCol;
            wrapNext_ = false;
            break;
        case 0x09: tab_forward(1); break;
        case 0x0A: case 0x0B: case 0x0C:
            index();
            if (newLine_) cursorCol = 0;
            wrapNext_ = false;
            break;
        case 0x0D:
            cursorCol = 0;
            wrapNext_ = false;
            break;
        case 0x0E: shift_ = 1; break;
        case 0x0F: shift_ = 0; break;
        case 0x18: case 0x1A: state_ = State::Ground; break;
        case 0x1B:
            state_ = State::Escape;
            utf8Left_ = 0;
            break;
        default: break;
        }
    }

    void escape(unsigned char ch) {
        state_ = State::Ground;
        switch (ch) {
        case '[':
            state_ = State::Csi;
            paramCount_ = 0;
            marker_ = intermediate_ = 0;
            for (int i = 0; i < 16; ++i) params_[i] = -1;
            break;
        case ']': state_ = State::Osc; oscLen_ = 0; break;
        case 'P': case 'X': case '^': case '_': state_ = State::String; break;
        case '(': case ')': case '*': case '+': case '#': case ' ': case '%':
            intermediate_ = ch;
            state_ = State::EscapeIntermediate;
            break;
        case '7': save_cursor(); break;
        case '8': restore_cursor(); break;
        case 'D': index(); wrapNext_ = false; break;
        case 'E': cursorCol = 0; index(); wrapNext_ = false; break;
        case 'M': reverse_index(); wrapNext_ = false; break;
        case 'H': tabs_[cursorCol] = true; break;
        case '=': appKeypad = true; break;
        case '>': appKeypad = false; break;
        case 'c': {
            const bool wasAlternate = altScreen;
            altScreen = false;
            forget_history();
            reset_state();
            for (int s = 0; s < 2; ++s) {
                altScreen = s == 1;
                for (int r = 0; r < rows; ++r) erase(r, 0, cols);
            }
            altScreen = false;
            if (wasAlternate) ++scrolls;
            touch_all();
            break;
        }
        default: break;
        }
    }

    void escape_intermediate(unsigned char ch) {
        state_ = State::Ground;
        if (intermediate_ == '(') {
            charset_[0] = ch == '0' ? '0' : 'B';
        } else if (intermediate_ == ')') {
            charset_[1] = ch == '0' ? '0' : 'B';
        } else if (intermediate_ == '#' && ch == '8') {
            // DECALN: the screen full of E.
            for (int r = 0; r < rows; ++r) {
                Cell* cells = line(r);
                for (int c = 0; c < cols; ++c) cells[c] = { 'E', {}, {}, 0 };
            }
            touch_all();
        }
    }

    int param(int index, int fallback) const {
        return index < paramCount_ && params_[index] >= 0 ? params_[index] : fallback;
    }
    // A count: missing or 0 is 1.
    int count(int index) const {
        const int value = param(index, 1);
        return value < 1 ? 1 : value;
    }

    void csi(unsigned char ch) {
        if (ch >= '0' && ch <= '9') {
            if (paramCount_ == 0) paramCount_ = 1;
            int& value = params_[paramCount_ - 1];
            if (value < 0) value = 0;
            if (value < 100000) value = value * 10 + (ch - '0');
            return;
        }
        if (ch == ';' || ch == ':') {
            if (paramCount_ == 0) paramCount_ = 1;
            if (paramCount_ < 16) ++paramCount_;
            return;
        }
        if (ch >= 0x3C && ch <= 0x3F) {
            marker_ = ch;
            return;
        }
        if (ch >= 0x20 && ch <= 0x2F) {
            intermediate_ = ch;
            return;
        }
        state_ = State::Ground;
        if (ch < 0x40 || ch > 0x7E) return;
        if (marker_ == '?') {
            if (ch == 'h' || ch == 'l') {
                for (int i = 0; i < paramCount_; ++i) private_mode(param(i, 0), ch == 'h');
            }
            return;
        }
        if (marker_ == '>') {
            if (ch == 'c') reply("\x1b[>0;136;0c");
            return;
        }
        if (marker_ != 0) return;
        if (intermediate_ != 0) {
            if (intermediate_ == '!' && ch == 'p') {
                // DECSTR: the modes and the pen, not the screen.
                const int r = cursorRow, c = cursorCol;
                const bool alternate = altScreen;
                reset_state();
                altScreen = alternate;
                cursorRow = r;
                cursorCol = c;
            }
            return;
        }

        switch (ch) {
        case '@': insert_blanks(count(0)); break;
        case 'A': move_up(count(0)); break;
        case 'B': case 'e': move_down(count(0)); break;
        case 'C': case 'a': move_column(cursorCol + count(0)); break;
        case 'D': move_column(cursorCol - count(0)); break;
        case 'E': move_down(count(0)); cursorCol = 0; break;
        case 'F': move_up(count(0)); cursorCol = 0; break;
        case 'G': case '`': move_column(count(0) - 1); break;
        case 'H': case 'f': move_to(count(0) - 1, count(1) - 1); break;
        case 'I': tab_forward(count(0)); break;
        case 'J': erase_display(param(0, 0)); break;
        case 'K': erase_line(param(0, 0)); break;
        case 'L':
            if (cursorRow >= top_ && cursorRow < bottom_) {
                scroll_down(cursorRow, bottom_, count(0));
                cursorCol = 0;
                wrapNext_ = false;
            }
            break;
        case 'M':
            if (cursorRow >= top_ && cursorRow < bottom_) {
                scroll_up(cursorRow, bottom_, count(0));
                cursorCol = 0;
                wrapNext_ = false;
            }
            break;
        case 'P': delete_cells(count(0)); break;
        case 'S': scroll_up(top_, bottom_, count(0), true); break;
        case 'T':
            if (paramCount_ <= 1) scroll_down(top_, bottom_, count(0));
            break;
        case 'X': erase(cursorRow, cursorCol, cursorCol + count(0)); break;
        case 'Z': tab_back(count(0)); break;
        case 'b':
            if (lastChar_ != 0) {
                const unsigned repeat = lastChar_;
                const unsigned char charset = charset_[shift_];
                charset_[shift_] = 'B';     // it is the character shown, already mapped
                for (int n = count(0) > kMaxCols * 4 ? kMaxCols * 4 : count(0); n > 0; --n) put(repeat);
                charset_[shift_] = charset;
            }
            break;
        case 'c':
            if (param(0, 0) == 0) reply("\x1b[?1;2c");
            break;
        case 'd': move_to(count(0) - 1, cursorCol); break;
        case 'g':
            if (param(0, 0) == 0) {
                tabs_[cursorCol] = false;
            } else if (param(0, 0) == 3) {
                for (int c = 0; c < kMaxCols; ++c) tabs_[c] = false;
            }
            break;
        case 'h': case 'l':
            for (int i = 0; i < paramCount_; ++i) {
                if (param(i, 0) == 4) insert_ = ch == 'h';
                if (param(i, 0) == 20) newLine_ = ch == 'h';
            }
            break;
        case 'm': sgr(); break;
        case 'n':
            if (param(0, 0) == 5) {
                reply("\x1b[0n");
            } else if (param(0, 0) == 6) {
                reply("\x1b[");
                reply_number(cursorRow - (origin_ ? top_ : 0) + 1);
                reply(";");
                reply_number(cursorCol + 1);
                reply("R");
            }
            break;
        case 'r': {
            const int top = count(0) - 1;
            const int bottom = param(1, rows) < 1 || param(1, rows) > rows ? rows : param(1, rows);
            if (top < bottom - 1) {
                top_ = top;
                bottom_ = bottom;
                move_to(0, 0);
            }
            break;
        }
        case 's': save_cursor(); break;
        case 't':
            if (param(0, 0) == 18) {
                reply("\x1b[8;");
                reply_number(rows);
                reply(";");
                reply_number(cols);
                reply("t");
            }
            break;
        case 'u': restore_cursor(); break;
        default: break;
        }
    }

    void erase_display(int what) {
        if (what == 0) {
            erase(cursorRow, cursorCol, cols);
            for (int r = cursorRow + 1; r < rows; ++r) erase(r, 0, cols);
        } else if (what == 1) {
            for (int r = 0; r < cursorRow; ++r) erase(r, 0, cols);
            erase(cursorRow, 0, cursorCol + 1);
        } else if (what == 2) {
            for (int r = 0; r < rows; ++r) erase(r, 0, cols);
        } else if (what == 3 && !altScreen) {
            forget_history();       // what "clear" sends besides
            ++scrolls;
            touch_all();
        }
    }

    void erase_line(int what) {
        if (what == 0) {
            erase(cursorRow, cursorCol, cols);
        } else if (what == 1) {
            erase(cursorRow, 0, cursorCol + 1);
        } else if (what == 2) {
            erase(cursorRow, 0, cols);
        }
    }

    void private_mode(int mode, bool on) {
        switch (mode) {
        case 1: appCursor = on; break;
        case 6: origin_ = on; move_to(0, 0); break;
        case 7: autoWrap_ = on; if (!on) wrapNext_ = false; break;
        case 25: cursorVisible = on; touch(cursorRow, cursorRow + 1); break;
        case 47: use_screen(on, false); break;
        case 1047: use_screen(on, on); break;
        case 1048:
            if (on) save_cursor(); else restore_cursor();
            break;
        case 1049:
            if (on) {
                save_cursor();
                use_screen(true, true);
            } else {
                use_screen(false, false);
                restore_cursor();
            }
            break;
        case 1000: case 1002: case 1003: mouseMode = on ? mode : 0; break;
        case 1006: mouseSgr = on; break;
        case 2004: bracketedPaste = on; break;
        default: break;
        }
    }

    // The colour after 38 or 48: "5;N" or "2;R;G;B". Returns the last
    // parameter it used.
    int extended_colour(int i, Colour* colour) {
        const int kind = param(i + 1, -1);
        if (kind == 5) {
            const int index = param(i + 2, 0);
            *colour = { Colour::Indexed, static_cast<unsigned char>(index & 0xFF), 0, 0 };
            return i + 2;
        }
        if (kind == 2) {
            *colour = { Colour::Rgb, static_cast<unsigned char>(param(i + 2, 0) & 0xFF),
                        static_cast<unsigned char>(param(i + 3, 0) & 0xFF), static_cast<unsigned char>(param(i + 4, 0) & 0xFF) };
            return i + 4;
        }
        return paramCount_;
    }

    void sgr() {
        if (paramCount_ == 0) {
            pen_ = {};
            return;
        }
        for (int i = 0; i < paramCount_; ++i) {
            const int code = param(i, 0);
            if (code == 0) {
                pen_ = {};
            } else if (code == 1) {
                pen_.attrs |= Bold;
            } else if (code == 2) {
                pen_.attrs |= Dim;
            } else if (code == 3) {
                pen_.attrs |= Italic;
            } else if (code == 4 || code == 21) {
                pen_.attrs |= Underline;
            } else if (code == 7) {
                pen_.attrs |= Reverse;
            } else if (code == 8) {
                pen_.attrs |= Hidden;
            } else if (code == 9) {
                pen_.attrs |= Strike;
            } else if (code == 22) {
                pen_.attrs &= static_cast<unsigned char>(~(Bold | Dim));
            } else if (code == 23) {
                pen_.attrs &= static_cast<unsigned char>(~Italic);
            } else if (code == 24) {
                pen_.attrs &= static_cast<unsigned char>(~Underline);
            } else if (code == 27) {
                pen_.attrs &= static_cast<unsigned char>(~Reverse);
            } else if (code == 28) {
                pen_.attrs &= static_cast<unsigned char>(~Hidden);
            } else if (code == 29) {
                pen_.attrs &= static_cast<unsigned char>(~Strike);
            } else if (code >= 30 && code <= 37) {
                pen_.fg = { Colour::Indexed, static_cast<unsigned char>(code - 30), 0, 0 };
            } else if (code == 38) {
                i = extended_colour(i, &pen_.fg);
            } else if (code == 39) {
                pen_.fg = {};
            } else if (code >= 40 && code <= 47) {
                pen_.bg = { Colour::Indexed, static_cast<unsigned char>(code - 40), 0, 0 };
            } else if (code == 48) {
                i = extended_colour(i, &pen_.bg);
            } else if (code == 49) {
                pen_.bg = {};
            } else if (code >= 90 && code <= 97) {
                pen_.fg = { Colour::Indexed, static_cast<unsigned char>(code - 90 + 8), 0, 0 };
            } else if (code >= 100 && code <= 107) {
                pen_.bg = { Colour::Indexed, static_cast<unsigned char>(code - 100 + 8), 0, 0 };
            }
        }
    }
};

}  // namespace vt
