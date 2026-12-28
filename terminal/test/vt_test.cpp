// The terminal's screen emulator on the build machine:
//     c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined test/vt_test.cpp -o /tmp/vt-test && /tmp/vt-test
// Without arguments it runs the cases below. "vt-test dump ROWS COLS" reads
// what a program wrote from stdin and prints the screen it leaves (each row
// without its trailing blanks, then the cursor), which test/compare.sh sets
// against tmux's for recordings of real programs. "vt-test fuzz ROWS COLS"
// reads the same but in pieces at several sizes, for the sanitizers.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../src/vt.hpp"

static vt::Terminal term;
static int passed = 0;
static int failed = 0;

static void put_utf8(std::string& out, unsigned cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

static std::string row_text(int row) {
    std::string text;
    for (int c = 0; c < term.cols; ++c) {
        const unsigned ch = term.seen(row, c).ch;
        if (ch != vt::kWideTail) put_utf8(text, ch);
    }
    while (!text.empty() && text.back() == ' ') text.pop_back();
    return text;
}

// The screen as rows joined by '|', trailing empty rows left out.
static std::string screen_text() {
    int last = term.rows - 1;
    while (last >= 0 && row_text(last).empty()) --last;
    std::string text;
    for (int r = 0; r <= last; ++r) {
        if (r) text += '|';
        text += row_text(r);
    }
    return text;
}

static void start(int rows, int cols) { term.init(rows, cols); }
static void feed(const std::string& bytes) { term.feed(bytes.data(), bytes.size()); }

static void check(bool ok, const char* what) {
    if (ok) {
        ++passed;
    } else {
        ++failed;
        std::printf("FAIL %s\n     screen \"%s\" cursor %d,%d\n", what, screen_text().c_str(), term.cursorRow, term.cursorCol);
    }
}

static bool screen_is(const char* want) { return screen_text() == want; }
static bool cursor_is(int row, int col) { return term.cursorRow == row && term.cursorCol == col; }
static std::string answer() {
    std::string text(term.out, term.outLen);
    term.outLen = 0;
    return text;
}

#define E "\x1b"

static void cases() {
    start(4, 10);
    feed("ab\r\ncd");
    check(screen_is("ab|cd") && cursor_is(1, 2), "text, CR and LF");
    feed("\b\bX\tY");
    check(screen_is("ab|Xd      Y") && cursor_is(1, 9), "backspace and tab");

    // The last column: the cursor waits there, the next character wraps.
    start(3, 5);
    feed("12345");
    check(screen_is("12345") && cursor_is(0, 4), "the cursor waits at the last column");
    feed("6");
    check(screen_is("12345|6") && cursor_is(1, 1), "and wraps with the next character");
    start(3, 5);
    feed("12345\r\nab");
    check(screen_is("12345|ab"), "a full line then CR LF leaves no empty line");
    start(3, 5);
    feed("12345\bX");
    check(screen_is("123X5") && cursor_is(0, 4), "backspace from the waiting cursor");
    start(3, 5);
    feed(E "[?7l" "1234567");
    check(screen_is("12347") && cursor_is(0, 4), "without autowrap the last column is overwritten");
    feed(E "[?7h");

    // Scrolling.
    start(3, 5);
    feed("a\r\nb\r\nc\r\nd");
    check(screen_is("b|c|d") && cursor_is(2, 1), "the screen scrolls at its foot");
    feed(E "[H" E "M");
    check(screen_is("|b|c") && cursor_is(0, 0), "reverse index at the top scrolls down");
    feed(E "[2;3r" E "[3;1H" "\n" "x");
    check(screen_is("|c|x"), "a line feed at the foot of a region scrolls only the region");
    feed(E "[2;1H" E "M" "y");
    check(screen_is("|y|c"), "reverse index at the top of a region");
    feed(E "[r" E "[3;1H" E "[2S");
    check(screen_is("c"), "scroll up by two");
    feed(E "[T");
    check(screen_is("|c"), "scroll down");

    // The cursor.
    start(5, 10);
    feed(E "[3;4H");
    check(cursor_is(2, 3), "cursor position");
    feed(E "[A" E "[2C" E "[B" E "[3D");
    check(cursor_is(2, 2), "up, forward, down, back");
    feed(E "[99B" E "[99C");
    check(cursor_is(4, 9), "moves stop at the edges");
    feed(E "[99A" E "[99D");
    check(cursor_is(0, 0), "both ways");
    feed(E "[4G" E "[3d");
    check(cursor_is(2, 3), "column and row alone");
    feed(E "[2E");
    check(cursor_is(4, 0), "next line");
    feed(E "[5C" E "[F");
    check(cursor_is(3, 0), "previous line");
    feed(E "[2;4r" E "[3;1H" E "[9A");
    check(cursor_is(1, 0), "up stops at the region's top");
    feed(E "[9B");
    check(cursor_is(3, 0), "down at its foot");
    feed(E "[?6h" E "[1;1H");
    check(cursor_is(1, 0), "origin mode counts from the region");
    feed(E "[9;1H");
    check(cursor_is(3, 0), "and stays inside it");
    feed(E "[6n");
    check(answer() == E "[3;1R", "which the position report follows");
    feed(E "[?6l" E "[r");

    // Erasing.
    start(3, 6);
    feed("abcdef\r\nghijkl\r\nmnopqr" E "[2;3H" E "[K");
    check(screen_is("abcdef|gh|mnopqr"), "erase to the end of the line");
    feed(E "[1K");
    check(screen_is("abcdef||mnopqr"), "erase to the start of the line");
    feed(E "[3;3H" E "[1J");
    check(screen_is("||   pqr"), "erase to the start of the screen");
    feed(E "[H" "xyz" E "[2;1H" "uvw" E "[1;2H" E "[J");
    check(screen_is("x"), "erase to the end of the screen");
    feed("AB" E "[2J");
    check(screen_is("") && cursor_is(0, 3), "erasing everything leaves the cursor");
    start(1, 8);
    feed("abcdefgh" E "[1;3H" E "[3X");
    check(screen_is("ab   fgh") && cursor_is(0, 2), "erase characters");

    // Insert and delete.
    start(2, 8);
    feed("abcdefgh" E "[1;3H" E "[2@");
    check(screen_is("ab  cdef"), "insert characters");
    feed(E "[3P");
    check(screen_is("abdef"), "delete characters");
    feed(E "[4h" "XY" E "[4l" "Z");
    check(screen_is("abXYZef"), "insert mode");
    start(4, 4);
    feed("a\r\nb\r\nc\r\nd" E "[2;2H" E "[L");
    check(screen_is("a||b|c") && cursor_is(1, 0), "insert a line");
    feed(E "[2M");
    check(screen_is("a|c"), "delete lines");
    start(4, 4);
    feed("a\r\nb\r\nc\r\nd" E "[1;3r" E "[1;1H" E "[L");
    check(screen_is("|a|b|d"), "insert a line inside a region");
    feed(E "[4;1H" E "[M");
    check(screen_is("|a|b|d"), "outside it nothing is deleted");

    // Repeat, tabs.
    start(2, 12);
    feed("ab" E "[3b");
    check(screen_is("abbbb"), "repeat the last character");
    start(1, 30);
    feed("\tA\tB" E "[Z" "C");
    check(screen_is("        A       C"), "tab stops every 8, and back");
    feed("\r" E "[3g" E "[5G" E "H" "\r\tD");
    check(screen_is("    D   A       C"), "a tab stop set by hand");
    start(1, 30);
    feed(E "[2I" "x");
    check(cursor_is(0, 17), "forward by two tab stops");

    // Save and restore, the alternate screen.
    start(3, 8);
    feed("main" E "7" E "[3;5H" E "[31m" "x" E "8" "!");
    check(screen_is("main!||    x"), "save and restore the cursor");
    feed(E "[?1049h");
    check(screen_is("") && term.altScreen, "the alternate screen starts empty");
    feed(E "[2;2H" "alt");
    check(screen_is("| alt"), "and is written by itself");
    feed(E "[?1049l");
    check(screen_is("main!||    x") && cursor_is(0, 5) && !term.altScreen, "leaving it brings the screen and cursor back");
    feed(E "[?1049h");
    check(screen_is(""), "and it is empty again the next time");
    feed(E "[?1049l");

    // Character sets and UTF-8.
    start(2, 12);
    feed(E "(0" "lqk" E "(B" "lqk");
    check(screen_is("\xE2\x94\x8C\xE2\x94\x80\xE2\x94\x90lqk"), "the line-drawing set");
    feed("\r\n" "\x0E" "x" "\x0F" "x" E ")0" "\x0E" "x" "\x0F");
    check(row_text(1) == "xx\xE2\x94\x82", "shift out to G1");
    start(1, 12);
    feed("caf\xC3\xA9 \xE2\x9C\x93 \xF0\x9F\x99\x82!");
    check(screen_is("caf\xC3\xA9 \xE2\x9C\x93 \xF0\x9F\x99\x82!") && cursor_is(0, 10), "UTF-8, a wide character takes two cells");
    start(1, 12);
    feed("a\xCC\x81" "b");
    check(screen_is("ab") && cursor_is(0, 2), "a combining mark takes none");
    start(1, 12);
    feed("\xC3" "x" "\xFF" "\xE2\x82");
    feed("\xAC");
    check(screen_is("\xEF\xBF\xBDx\xEF\xBF\xBD\xE2\x82\xAC"), "bad bytes are U+FFFD, a character may come in pieces");
    start(1, 4);
    feed("abc\xE4\xB8\xAD");
    check(cursor_is(0, 2) && row_text(0) == "\xE4\xB8\xAD", "a wide character that does not fit wraps whole");
    start(1, 6);
    feed("\xE4\xB8\xAD\xE4\xB8\xAD" E "[1;2H" "x");
    check(screen_is(" x\xE4\xB8\xAD"), "writing on half of a wide character clears the other half");

    // Attributes and colours.
    start(1, 20);
    feed(E "[1;4;31;44m" "a" E "[22;24m" "b" E "[38;5;200;48;2;1;2;3m" "c" E "[39;49;7m" "d" E "[m" "e" E "[92;103m" "f");
    {
        const vt::Cell& a = term.at(0, 0);
        const vt::Cell& b = term.at(0, 1);
        const vt::Cell& c = term.at(0, 2);
        const vt::Cell& d = term.at(0, 3);
        const vt::Cell& e = term.at(0, 4);
        const vt::Cell& f = term.at(0, 5);
        check(a.attrs == (vt::Bold | vt::Underline) && a.fg.kind == vt::Colour::Indexed && a.fg.r == 1 && a.bg.r == 4,
              "bold, underline, the 8 colours");
        check(b.attrs == 0 && b.fg.r == 1, "attributes off one by one");
        check(c.fg.kind == vt::Colour::Indexed && c.fg.r == 200 && c.bg.kind == vt::Colour::Rgb && c.bg.r == 1 &&
              c.bg.g == 2 && c.bg.b == 3, "256 colours and direct colour");
        check(d.attrs == vt::Reverse && d.fg.kind == vt::Colour::Default && d.bg.kind == vt::Colour::Default,
              "default colours, reverse");
        check(e.attrs == 0 && e.fg.kind == vt::Colour::Default, "reset");
        check(f.fg.r == 10 && f.bg.r == 11, "the bright colours");
    }
    start(2, 6);
    feed(E "[41m" E "[K" E "[2;1H" "x" E "[m");
    check(term.at(0, 5).bg.kind == vt::Colour::Indexed && term.at(0, 5).bg.r == 1 && term.at(1, 3).bg.kind == vt::Colour::Default,
          "erasing uses the current background");
    start(1, 6);
    feed(E "[>4;2m" "a");
    check(term.at(0, 0).attrs == 0 && term.at(0, 0).fg.kind == vt::Colour::Default, "a private sequence ending in m is no colour");

    // Modes and answers.
    start(3, 10);
    feed(E "[?1h" E "=" E "[?25l" E "[?2004h");
    check(term.appCursor && term.appKeypad && !term.cursorVisible && term.bracketedPaste, "modes on");
    feed(E "[?1l" E ">" E "[?25h" E "[?2004l");
    check(!term.appCursor && !term.appKeypad && term.cursorVisible && !term.bracketedPaste, "modes off");
    feed(E "[?1;25l");
    check(!term.cursorVisible, "several modes in one sequence");
    feed(E "[?25h" E "[2;5H" E "[6n" E "[5n" E "[c" E "[>c" E "[18t");
    check(answer() == E "[2;5R" E "[0n" E "[?1;2c" E "[>0;136;0c" E "[8;3;10t", "position, status, attributes and size reports");

    // Strings are dropped whole.
    start(1, 20);
    feed(E "]0;a title\x07" "a" E "]2;another" E "\\" "b" E "P+q544e" E "\\" "c" E "_x" E "\\" "d");
    check(screen_is("abcd"), "titles and device strings leave no trace");
    feed(E "[1;1H" E "]0;[2J" "\x07" "e");
    check(screen_is("ebcd"), "a string holds everything up to its end");
    feed(E "]0;cut" E "[2J" "f");
    check(screen_is(" f"), "but ESC without its backslash starts a new sequence");
    start(1, 20);
    feed("a" E "[12;3" "\x18" "b" E "[" "\r" "1Cc");
    check(screen_is("ac"), "CAN ends a sequence, a control inside one still acts");

    // Reset and DECALN.
    start(2, 3);
    feed(E "#8");
    check(screen_is("EEE|EEE"), "the alignment pattern");
    feed(E "[31m" E "[?1049h" "x" E "c");
    check(screen_is("") && !term.altScreen && cursor_is(0, 0) && term.at(0, 0).fg.kind == vt::Colour::Default, "full reset");

    // Sizes.
    start(3, 6);
    feed("one\r\ntwo\r\nthree");
    term.resize(2, 4);
    check(screen_is("two|thre") && cursor_is(1, 3), "smaller: the lines above the cursor go");
    term.resize(4, 8);
    check(screen_is("two|thre"), "bigger: new cells are blank");
    feed(E "[4;8H" "z");
    check(row_text(3) == "       z", "and can be written");
    start(4, 8);
    feed(E "[4;1H" "12345678");
    term.resize(4, 4);
    term.resize(2, 8);
    check(screen_is("|1234") && cursor_is(1, 3), "narrower, then wider and shorter: what was cut off stays gone");
    start(1, 1);
    feed("abc\r\nd" E "[5;5H" E "[2J" E "[L" E "[M" E "[@" E "[P" "\xE4\xB8\xAD");
    check(term.rows == 1 && term.cols == 1, "a 1x1 screen survives");
    term.init(1000, 1000);
    check(term.rows == vt::kMaxRows && term.cols == vt::kMaxCols, "sizes are kept in range");
    feed(E "[999;999H" "x");
    check(cursor_is(vt::kMaxRows - 1, vt::kMaxCols - 1), "the far corner");

    // What changed is reported.
    start(5, 5);
    term.dirtyTop = term.dirtyBottom = 0;
    feed(E "[3;1H" "x");
    check(term.dirtyTop == 2 && term.dirtyBottom == 3, "one row touched");
    const unsigned before = term.scrolls;
    feed(E "[5;1H" "\n");
    check(term.dirtyTop == 0 && term.dirtyBottom == 5 && term.scrolls == before && term.pushed == 1,
          "a scroll touches the screen and keeps the line");
}

static std::string read_all(FILE* file) {
    std::string data;
    char buffer[65536];
    size_t n;
    while ((n = std::fread(buffer, 1, sizeof(buffer), file)) > 0) data.append(buffer, n);
    return data;
}

// Lines that scrolled off the top, and looking back at them.
static void history_cases() {
    start(3, 10);
    feed("one\r\ntwo\r\nthree");
    check(term.historyCount == 0, "nothing is kept until something scrolls away");
    feed("\r\nfour\r\n" E "[41mfive");
    check(screen_is("three|four|five") && term.historyCount == 2 && row_text(-1) == "two" && row_text(-2) == "one",
          "lines that scroll away are kept, the newest nearest");
    check(term.kept_length(-1) == 3 && term.seen(-1, 9).ch == vt::kBlank, "without their trailing blanks");
    unsigned scrolls = term.scrolls;
    check(term.look(1) && term.view == 1 && term.dirtyTop == -1, "looking back a line");
    feed("\r\nsix");
    check(term.view == 2 && row_text(-2) == "two" && term.scrolls == scrolls && term.pushed == 3,
          "output leaves who looks back at the same text");
    check(term.look(50) && term.view == 3 && !term.look(1) && term.look(-50) && term.view == 0 && !term.look(-1), "and no further than the ends");
    feed("\r\n\r\n");
    check(term.seen(-1, 0).ch == 'f' && term.seen(-1, 0).bg.kind == vt::Colour::Indexed, "colours are kept");
    start(4, 10);
    feed("a\r\nb\r\nc\r\nd" E "[2;4r" E "[4;1H\n\n");
    check(term.historyCount == 0, "a region that does not start at the top keeps nothing");
    scrolls = term.scrolls;
    feed(E "[1;3r" E "[3;1H\n");
    check(term.historyCount == 1 && row_text(-1) == "a" && term.scrolls != scrolls, "one that does, does");
    feed(E "[r" E "[1;1H" E "[M" E "[2T");
    check(term.historyCount == 1, "deleted lines are not kept");
    feed(E "[2S");
    check(term.historyCount == 3, "lines scrolled up are");
    feed(E "[?1049h" "x\r\ny\r\nz\r\n1\r\n2\r\n3");
    check(term.historyCount == 3 && term.view == 0, "the alternate screen keeps nothing");
    feed(E "[3J" E "[?1049l");
    check(term.historyCount == 3, "nor forgets");
    term.look(2);
    feed(E "[3J");
    check(term.historyCount == 0 && term.view == 0, "ESC [ 3 J forgets them");
    start(4, 10);
    feed("a\r\nb\r\nc\r\nd");
    term.resize(2, 10);
    check(screen_is("c|d") && row_text(-1) == "b" && row_text(-2) == "a", "a smaller window keeps what it cuts off");
    start(3, 10);
    for (int i = 0; i < vt::kMaxHistory + 10; ++i) feed("line " + std::to_string(i) + "\r\n");
    check(term.historyCount == vt::kMaxHistory && row_text(-vt::kMaxHistory) == "line 8" && row_text(-1) == "line 5007" &&
              term.pushed == vt::kMaxHistory + 8,
          "the oldest go when there are too many");
    feed(E "c");
    check(term.historyCount == 0, "a reset forgets");
    // the mouse modes
    feed(E "[?1000h" E "[?1006h");
    check(term.mouseMode == 1000 && term.mouseSgr, "a program asks for the mouse");
    feed(E "[?1000;1002h");
    check(term.mouseMode == 1002, "with drags");
    feed(E "[?1002l" E "[?1006l");
    check(term.mouseMode == 0 && !term.mouseSgr, "and gives it back");
}

int main(int argc, char** argv) {
    if (argc >= 4 && std::strcmp(argv[1], "dump") == 0) {
        start(std::atoi(argv[2]), std::atoi(argv[3]));
        feed(read_all(stdin));
        for (int r = 0; r < term.rows; ++r) std::printf("%s\n", row_text(r).c_str());
        std::printf("cursor %d %d\n", term.cursorRow, term.cursorCol);
        return 0;
    }
    if (argc >= 4 && std::strcmp(argv[1], "fuzz") == 0) {
        // The same bytes in pieces of odd sizes, the screen resized between
        // them: nothing may be read or written out of bounds.
        const std::string data = read_all(stdin);
        start(std::atoi(argv[2]), std::atoi(argv[3]));
        unsigned seed = 12345;
        size_t at = 0;
        unsigned long cells = 0;
        while (at < data.size()) {
            seed = seed * 1103515245u + 12345u;
            const size_t piece = 1 + (seed >> 16) % 97;
            term.feed(data.data() + at, piece < data.size() - at ? piece : data.size() - at);
            at += piece;
            term.outLen = 0;
            if ((seed >> 8) % 13 == 0) term.resize(1 + (seed >> 12) % 60, 1 + (seed >> 4) % 200);
            if ((seed >> 5) % 7 == 0) term.look(static_cast<int>((seed >> 9) % 80) - 40);
            for (int r = -term.historyCount; r < 0; r += 1 + term.historyCount / 8) cells += term.seen(r, 0).ch != 0;
            if (term.dirtyBottom > term.rows || term.view > term.historyCount) std::abort();
            for (int r = 0; r < term.rows; ++r) cells += term.at(r, term.cols - 1).ch != 0;
        }
        std::printf("fuzz: %zu bytes, ended at %dx%d (%lu)\n", data.size(), term.rows, term.cols, cells);
        return 0;
    }
    cases();
    history_cases();
    std::printf("VT SCORE pass=%d fail=%d\n", passed, failed);
    return failed ? 1 : 0;
}
