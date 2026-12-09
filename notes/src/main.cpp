// Notes (Figma Apps 08 "Notes · Editor"): notes as Markdown files in
// ~/Notes, listed with their date and first line; the editor shows a note
// as lines of kinds (title, heading, text, bullet, checklist item, code),
// each edited in place; it saves a moment after a change.
#include <cstdint.hpp>
#include <cstring.hpp>
#include <fcntl.h>
#include <instantos/paths.h>
#include <stdlib.h>
#include <syscall.hpp>
#include <time.hpp>
#include <timezone.hpp>
#include <ui/app.hpp>
#include <ui/menu.hpp>
#include <ui/ui.hpp>

namespace {

constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);
constexpr int kMaxNotes = 128;
constexpr int kMaxLines = 160;
constexpr int kList = 300;
constexpr int kToolbar = 49;

using ui::Color;
using ui::Rect;

void copy(char* out, std::size_t size, const char* text) {
    std::size_t i = 0;
    for (; text && text[i] && i + 1 < size; ++i) out[i] = text[i];
    if (size) out[i] = '\0';
}
void append(char* out, std::size_t size, const char* text) {
    std::size_t n = std::strlen(out);
    for (std::size_t i = 0; text && text[i] && n + 1 < size; ++i) out[n++] = text[i];
    out[n] = '\0';
}
void append_u64(char* out, std::size_t size, std::uint64_t v) {
    char d[24];
    int n = 0;
    do {
        d[n++] = static_cast<char>('0' + v % 10);
        v /= 10;
    } while (v);
    char t[24];
    for (int i = 0; i < n; ++i) t[i] = d[n - 1 - i];
    t[n] = '\0';
    append(out, size, t);
}
char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
bool contains_ci(const char* hay, const char* needle) {
    if (!needle[0]) return true;
    for (std::size_t i = 0; hay[i]; ++i) {
        std::size_t j = 0;
        while (needle[j] && lower(hay[i + j]) == lower(needle[j])) ++j;
        if (!needle[j]) return true;
    }
    return false;
}

const ui::Image* icon(const char* name, Color color, int size = 16) {
    struct Cached {
        char name[32];
        std::uint32_t color;
        int size;
        std::uint32_t generation;
        ui::Image image;
    };
    static Cached cache[40];
    static int next = 0;
    const std::uint32_t key = static_cast<std::uint32_t>(color.r) << 16 | static_cast<std::uint32_t>(color.g) << 8 | color.b;
    for (Cached& c : cache) {
        if (c.size == size && c.color == key && c.generation == ui::theme_generation() && std::strcmp(c.name, name) == 0) {
            return c.image.valid() ? &c.image : nullptr;
        }
    }
    Cached& c = cache[next];
    next = (next + 1) % 40;
    copy(c.name, sizeof(c.name), name);
    c.color = key;
    c.size = size;
    c.generation = ui::theme_generation();
    char path[96] = INSTANTOS_ICONS_DIR;
    append(path, sizeof(path), name);
    append(path, sizeof(path), ".svg");
    c.image.reset();
    if (c.image.load_svg(path, size, size)) c.image.tint(color);
    return c.image.valid() ? &c.image : nullptr;
}

const ui::Font& em(const char* file, float size, ui::Font& f, bool& tried, const ui::Font& fallback) {
    if (!tried) {
        tried = true;
        char path[128] = INSTANTOS_FONTS_DIR;
        append(path, sizeof(path), file);
        f.load_em(path, size);
    }
    return f.valid() ? f : fallback;
}
const ui::Font& semi24() { static ui::Font f; static bool t = false; return em("Inter-SemiBold.ttf", 24, f, t, ui::theme().fontHeading()); }
const ui::Font& semi18() { static ui::Font f; static bool t = false; return em("Inter-SemiBold.ttf", 18, f, t, ui::theme().fontHeading()); }
const ui::Font& semi13() { static ui::Font f; static bool t = false; return em("Inter-SemiBold.ttf", 13, f, t, ui::theme().fontMedium()); }
const ui::Font& mono11() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Regular.ttf", 11, f, t, ui::theme().fontMono()); }
const ui::Font& mono13() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Regular.ttf", 13, f, t, ui::theme().fontMono()); }

// "10:20" today, "Yesterday", else "24 Nov".
void when_text(std::uint64_t seconds, char* out, std::size_t size) {
    out[0] = '\0';
    if (!seconds) return;
    static const char* const kMonths[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    const std::int64_t local = std::tz::local(static_cast<std::int64_t>(seconds));
    const std::int64_t today = std::tz::local_now() / 86400;
    if (local / 86400 == today) {
        std::tz::clock_text(out, size, local, false);
    } else if (local / 86400 + 1 == today) {
        copy(out, size, "Yesterday");
    } else {
        const std::Time::DateTime d = std::Time::from_unix(static_cast<std::uint64_t>(local));
        append_u64(out, size, d.day);
        append(out, size, " ");
        append(out, size, d.month >= 1 && d.month <= 12 ? kMonths[d.month - 1] : "");
    }
}

struct Note {
    char path[256];
    char title[96];
    char preview[128];
    char body[4096];
    std::uint64_t modified;
};
Note gNotes[kMaxNotes];
int gNoteCount = 0;
char gDir[256] = {};

bool read_file(const char* path, char* out, std::size_t size) {
    const std::FileHandle f = std::open(path, O_RDONLY);
    if (f == fail) return false;
    std::uint64_t total = 0;
    while (total + 1 < size) {
        const std::uint64_t n = std::read(f, out + total, size - 1 - total);
        if (n == fail || n == 0) break;
        total += n;
    }
    std::close(f);
    out[total] = '\0';
    return true;
}

// A note's title (its "# " line, else the file's name) and first other line.
void describe(Note& n, const char* text, const char* fileName) {
    n.title[0] = n.preview[0] = '\0';
    for (const char* line = text; *line;) {
        const char* end = line;
        while (*end && *end != '\n') ++end;
        char l[160] = {};
        std::size_t m = static_cast<std::size_t>(end - line);
        if (m >= sizeof(l)) m = sizeof(l) - 1;
        std::memcpy(l, line, m);
        const char* p = l;
        while (*p == '#' || *p == ' ') ++p;
        if (!n.title[0] && l[0] == '#' && l[1] == ' ' && *p) {
            copy(n.title, sizeof(n.title), p);
        } else if (!n.preview[0] && *p && std::strncmp(l, "```", 3) != 0 && !(l[0] == '#' && l[1] == ' ')) {
            if (std::strncmp(p, "- [ ] ", 6) == 0 || std::strncmp(p, "- [x] ", 6) == 0) p += 6;
            else if (p[0] == '-' && p[1] == ' ') p += 2;
            copy(n.preview, sizeof(n.preview), p);
        }
        line = *end ? end + 1 : end;
    }
    if (!n.title[0]) {
        copy(n.title, sizeof(n.title), fileName);
        const std::size_t len = std::strlen(n.title);
        if (len > 3) n.title[len - 3] = '\0';
    }
}

void load_notes() {
    gNoteCount = 0;
    const char* home = getenv("HOME");
    copy(gDir, sizeof(gDir), home ? home : "");
    append(gDir, sizeof(gDir), "/Notes");
    std::mkdir(gDir, 0700);
    static std::DirEntry found[kMaxNotes];
    const std::uint64_t n = std::readdir(gDir, found, kMaxNotes);
    for (std::uint64_t i = 0; n != fail && i < n && gNoteCount < kMaxNotes; ++i) {
        const std::size_t len = std::strlen(found[i].name);
        if (found[i].type != std::FileType::Regular || len < 4 || std::strcmp(found[i].name + len - 3, ".md") != 0) continue;
        Note& note = gNotes[gNoteCount];
        copy(note.path, sizeof(note.path), gDir);
        append(note.path, sizeof(note.path), "/");
        append(note.path, sizeof(note.path), found[i].name);
        if (!read_file(note.path, note.body, sizeof(note.body))) continue;
        describe(note, note.body, found[i].name);
        std::Stat st = {};
        note.modified = std::stat(note.path, &st) != fail ? st.st_mtime : 0;
        ++gNoteCount;
    }
    // The newest first.
    for (int i = 1; i < gNoteCount; ++i) {
        static Note v;
        v = gNotes[i];
        int j = i;
        while (j > 0 && gNotes[j - 1].modified < v.modified) {
            gNotes[j] = gNotes[j - 1];
            --j;
        }
        gNotes[j] = v;
    }
}

enum class Kind : std::uint8_t { Title, Heading, Text, Bullet, Check, Code };

}  // namespace

class NotesApp : public ui::Window {
public:
    NotesApp() : search_(this), style_(this), view_(this) {}
    void open(int index);
    void new_note();
    int selected() const { return selected_; }
    const char* filter() const { return search_.text(); }
    void toggle_check(int line);
    bool checked(int line) const { return checked_[line]; }
    void note_menu(int index, ui::Point at);
    void paint_page(ui::Canvas& c);
    void click_page(int y);

protected:
    void on_create() override;
    void on_size(ui::Size) override { layout(); }
    void on_paint(ui::Canvas& canvas, const Rect& dirty) override;
    void on_mouse_down(const ui::MouseEvent& m) override;
    void on_timer(int id) override;
    bool on_key_down(const ui::KeyEvent& key) override;

private:
    void layout();
    void build_lines(const char* text);
    void place_lines();
    void insert_line(int at, Kind kind, const char* text);
    void remove_line(int at);
    void set_kind(int line, Kind kind);
    void changed();
    void save();
    int focused_line() const;
    Rect tool(int i) const;
    bool key_on_line(ui::TextBox* box, const ui::KeyEvent& key);

    ui::TextBox search_;
    ui::Select style_;
    ui::ScrollView view_;
    ui::Control* list_ = nullptr;
    ui::Control* page_ = nullptr;
    ui::Menu* menu_ = nullptr;
    ui::TextBox* lines_[kMaxLines] = {};
    ui::Control* checks_[kMaxLines] = {};
    Kind kinds_[kMaxLines] = {};
    bool checked_[kMaxLines] = {};
    int count_ = 0;
    int selected_ = -1;
    bool dirty_ = false;
    int saveTimer_ = 0;
    std::uint64_t savedAt_ = 0;
};

namespace {

// The list of notes (Figma "List"): 65 px rows, the title in SemiBold 13
// with the date (JetBrains Mono 11) at its right, the first line under it;
// the open one on the accent's soft colour.
class NoteList : public ui::Control {
public:
    NoteList(ui::Window* w, NotesApp* app) : ui::Control(w), app_(app) {}

protected:
    int shown(int* out) const {
        int n = 0;
        for (int i = 0; i < gNoteCount; ++i) {
            if (contains_ci(gNotes[i].title, app_->filter()) || contains_ci(gNotes[i].body, app_->filter())) out[n++] = i;
        }
        return n;
    }
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        c.fill({ 0, 0, bounds().width, bounds().height }, t.panel);
        c.fill({ bounds().width - 1, 0, 1, bounds().height }, t.divider);
        int list[kMaxNotes];
        const int n = shown(list);
        if (n == 0) {
            c.text({ 16, 16, bounds().width - 32, 20 }, gNoteCount ? "No notes match" : "No notes yet", t.font(), t.textDim);
            return;
        }
        for (int k = 0; k < n; ++k) {
            const Note& note = gNotes[list[k]];
            const Rect r = { 0, k * 65, bounds().width - 1, 65 };
            if (list[k] == app_->selected()) c.fill(r, t.accentSoft);
            else if (k == hover_) c.fill(r, t.controlHover);
            if (k) c.fill({ 0, r.y, r.width, 1 }, t.divider);
            char when[24];
            when_text(note.modified, when, sizeof(when));
            const int ww = mono11().width(when);
            c.text({ 16, r.y + 12, r.width - 32 - ww - 8, 20 }, note.title, semi13(), t.text, ui::AlignLeft | ui::AlignMiddle);
            c.text({ r.right() - 16 - ww, r.y + 12, ww, 20 }, when, mono11(), t.textDim, ui::AlignRight | ui::AlignMiddle);
            c.text({ 16, r.y + 34, r.width - 32, 16 }, note.preview, t.fontSmall(), t.color("text/strong", t.text),
                   ui::AlignLeft | ui::AlignMiddle);
        }
    }
    void mouse_move(const ui::MouseEvent& m) override {
        int list[kMaxNotes];
        const int n = shown(list);
        const int h = m.y / 65 < n ? m.y / 65 : -1;
        if (h != hover_) {
            hover_ = h;
            invalidate();
        }
    }
    void mouse_leave() override {
        hover_ = -1;
        invalidate();
    }
    void mouse_down(const ui::MouseEvent& m) override {
        int list[kMaxNotes];
        const int n = shown(list);
        const int k = m.y / 65;
        if (k >= n) return;
        if (m.button == ui::MouseRight) app_->note_menu(list[k], { m.x + bounds().x, m.y + bounds().y });
        else if (m.button == ui::MouseLeft) app_->open(list[k]);
    }

private:
    NotesApp* app_;
    int hover_ = -1;
};

// A checklist item's box (Figma: 18 px, the accent and a tick when done).
class CheckMark : public ui::Control {
public:
    CheckMark(ui::Control* parent, NotesApp* app) : ui::Control(parent), app_(app) {}
    int line = 0;

protected:
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const Rect box = { 0, 1, 18, 18 };
        if (app_->checked(line)) {
            c.fill_rounded(box, 4, t.accent);
            if (const ui::Image* im = icon("check", t.accentText, 12)) c.image(*im, ui::Point { 3, 4 });
        } else {
            c.fill_rounded(box, 4, t.window);
            c.frame(box, t.borderControl, 1, 4);
        }
    }
    void mouse_up(const ui::MouseEvent& m) override {
        if (m.button == ui::MouseLeft) app_->toggle_check(line);
    }

private:
    NotesApp* app_;
};

// Under the lines: the code blocks' shaded boxes and the bullets' dots;
// a click below the text goes to the last line.
class Page : public ui::Control {
public:
    Page(ui::Control* parent, NotesApp* app) : ui::Control(parent), app_(app) {}

protected:
    void paint(ui::Canvas& c) override { app_->paint_page(c); }
    void mouse_down(const ui::MouseEvent& m) override {
        if (m.button == ui::MouseLeft) app_->click_page(m.y);
    }

private:
    NotesApp* app_;
};

}  // namespace

void NotesApp::paint_page(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    for (int i = 0; i < count_; ++i) {
        const Rect b = lines_[i]->bounds();
        if (kinds_[i] == Kind::Code && (i == 0 || kinds_[i - 1] != Kind::Code)) {
            int j = i;
            while (j + 1 < count_ && kinds_[j + 1] == Kind::Code) ++j;
            const Rect last = lines_[j]->bounds();
            const Rect box = { b.x - 14, b.y - 14, b.width + 28, last.bottom() - b.y + 28 };
            c.fill_rounded(box, 8, t.panel);
            c.frame(box, t.border, 1, 8);
        }
        if (kinds_[i] == Kind::Bullet) c.fill_circle({ b.x - 12, b.y + 10 }, 2, t.color("text/strong", t.text));
    }
}

void NotesApp::click_page(int y) {
    // The line at that height, else the last one, the caret at its end.
    for (int i = 0; i < count_; ++i) {
        const Rect b = lines_[i]->bounds();
        if (y < b.bottom() + 7 || i + 1 == count_) {
            lines_[i]->focus();
            lines_[i]->set_caret(std::strlen(lines_[i]->text()));
            return;
        }
    }
}

void NotesApp::on_create() {
    const ui::Theme& t = ui::theme();
    list_ = new NoteList(this, this);
    page_ = new Page(view_.content(), this);   // first, so under the lines
    search_.set_placeholder("Search notes");
    search_.set_icon(icon("search", t.textDim));
    search_.on_change = [this](const char*) { list_->invalidate(); };
    search_.bring_to_front();
    style_.add("Body").add("Heading").add("Title").set_selected(0);
    style_.on_change = [this](int i) {
        int line = -1;
        for (int k = 0; k < count_; ++k) {
            if (lines_[k] && lines_[k]->focused()) line = k;
        }
        if (line < 0) line = count_ > 1 ? 1 : 0;
        if (count_) set_kind(line, i == 1 ? Kind::Heading : i == 2 ? Kind::Title : Kind::Text);
    };
    load_notes();
    layout();
    if (gNoteCount) open(0);
    else new_note();
}

void NotesApp::layout() {
    const ui::Size s = client_size();
    list_->set_bounds({ 0, 65, kList, s.height - 65 });
    search_.set_bounds({ 12, 12, kList - 12 - 52, 32 });
    style_.set_bounds({ kList + 16, 8, 120, 32 });
    view_.set_bounds({ kList, kToolbar, s.width - kList, s.height - kToolbar });
    place_lines();
    invalidate();
}

Rect NotesApp::tool(int i) const { return { kList + 16 + 120 + 16 + i * 34, 10, 30, 30 }; }

int NotesApp::focused_line() const {
    for (int i = 0; i < count_; ++i) {
        if (lines_[i] && lines_[i]->focused()) return i;
    }
    return -1;
}

// A Markdown note as lines.
void NotesApp::build_lines(const char* text) {
    while (count_ > 0) remove_line(count_ - 1);
    bool code = false;
    for (const char* line = text; *line && count_ < kMaxLines;) {
        const char* end = line;
        while (*end && *end != '\n') ++end;
        char l[512] = {};
        std::size_t m = static_cast<std::size_t>(end - line);
        if (m >= sizeof(l)) m = sizeof(l) - 1;
        std::memcpy(l, line, m);
        line = *end ? end + 1 : end;
        if (std::strncmp(l, "```", 3) == 0) {
            code = !code;
            continue;
        }
        if (code) insert_line(count_, Kind::Code, l);
        else if (l[0] == '#' && l[1] == ' ') insert_line(count_, Kind::Title, l + 2);
        else if (l[0] == '#' && l[1] == '#' && l[2] == ' ') insert_line(count_, Kind::Heading, l + 3);
        else if (std::strncmp(l, "- [ ] ", 6) == 0 || std::strncmp(l, "- [x] ", 6) == 0) {
            insert_line(count_, Kind::Check, l + 6);
            checked_[count_ - 1] = l[3] == 'x';
        } else if (l[0] == '-' && l[1] == ' ') insert_line(count_, Kind::Bullet, l + 2);
        else if (l[0]) insert_line(count_, Kind::Text, l);
    }
    if (count_ == 0) insert_line(0, Kind::Title, "");
    if (count_ == 1) insert_line(1, Kind::Text, "");
    place_lines();
}

void NotesApp::insert_line(int at, Kind kind, const char* text) {
    if (count_ >= kMaxLines) return;
    for (int i = count_; i > at; --i) {
        lines_[i] = lines_[i - 1];
        checks_[i] = checks_[i - 1];
        kinds_[i] = kinds_[i - 1];
        checked_[i] = checked_[i - 1];
    }
    ++count_;
    ui::TextBox* box = new ui::TextBox(view_.content());
    box->set_plain(true);
    box->set_text(text);
    if (kind == Kind::Title) box->set_placeholder("Title");
    lines_[at] = box;
    checks_[at] = nullptr;
    kinds_[at] = kind;
    checked_[at] = false;
    box->on_change = [this](const char*) { changed(); };
    box->on_key = [this, box](const ui::KeyEvent& key) -> bool { return key_on_line(box, key); };
}

bool NotesApp::key_on_line(ui::TextBox* box, const ui::KeyEvent& key) {
    int line = -1;
    for (int i = 0; i < count_; ++i) {
        if (lines_[i] == box) line = i;
    }
    if (line < 0 || key.ctrl() || key.alt()) return false;
    if (key.key == std::KeyEnter || key.key == std::KeypadEnter) {
        // A list goes on as a list, code as code, the rest as text; Enter
        // on an empty item ends the list.
        const Kind k = kinds_[line];
        if ((k == Kind::Check || k == Kind::Bullet) && !box->text()[0]) {
            set_kind(line, Kind::Text);
            return true;
        }
        const Kind next = k == Kind::Check || k == Kind::Bullet || k == Kind::Code ? k : Kind::Text;
        char rest[512] = {};
        copy(rest, sizeof(rest), box->text() + box->caret());
        char keep[512] = {};
        copy(keep, sizeof(keep), box->text());
        keep[box->caret()] = '\0';
        box->set_text(keep);
        insert_line(line + 1, next, rest);
        place_lines();
        lines_[line + 1]->focus();
        lines_[line + 1]->set_caret(0);
        changed();
        return true;
    }
    if (key.key == std::KeyBackspace && box->caret() == 0 && line > 0) {
        if (kinds_[line] == Kind::Check || kinds_[line] == Kind::Bullet) {
            set_kind(line, Kind::Text);
            return true;
        }
        char joined[512] = {};
        copy(joined, sizeof(joined), lines_[line - 1]->text());
        const std::size_t at = std::strlen(joined);
        append(joined, sizeof(joined), box->text());
        ui::TextBox* before = lines_[line - 1];
        before->set_text(joined);
        remove_line(line);
        place_lines();
        before->focus();
        before->set_caret(at);
        changed();
        return true;
    }
    if (key.key == std::KeyUp && line > 0) {
        lines_[line - 1]->focus();
        return true;
    }
    if (key.key == std::KeyDown && line + 1 < count_) {
        lines_[line + 1]->focus();
        return true;
    }
    return false;
}

void NotesApp::remove_line(int at) {
    delete checks_[at];
    delete lines_[at];
    for (int i = at; i + 1 < count_; ++i) {
        lines_[i] = lines_[i + 1];
        checks_[i] = checks_[i + 1];
        kinds_[i] = kinds_[i + 1];
        checked_[i] = checked_[i + 1];
    }
    --count_;
    lines_[count_] = nullptr;
    checks_[count_] = nullptr;
}

void NotesApp::set_kind(int line, Kind kind) {
    kinds_[line] = kind;
    if (kind != Kind::Check) checked_[line] = false;
    place_lines();
    lines_[line]->focus();
    changed();
}

void NotesApp::toggle_check(int line) {
    if (line < 0 || line >= count_ || kinds_[line] != Kind::Check) return;
    checked_[line] = !checked_[line];
    place_lines();
    changed();
}

// The lines' places (Figma: the title 48 down at 64, text with 14 between,
// checklist items 34 apart, code in a shaded box).
void NotesApp::place_lines() {
    const ui::Theme& t = ui::theme();
    const int x = 64;
    const int width = view_.bounds().width - 128;
    int y = 32;
    for (int i = 0; i < count_; ++i) {
        ui::TextBox* box = lines_[i];
        const Kind k = kinds_[i];
        if (checks_[i] && k != Kind::Check) {
            delete checks_[i];
            checks_[i] = nullptr;
        }
        int h = 20, indent = 0, after = 14;
        const ui::Font* font = &t.font();
        Color ink = t.color("text/strong", t.text);
        if (k == Kind::Title) {
            h = 32;
            font = &semi24();
            ink = t.text;
            after = 16;
        } else if (k == Kind::Heading) {
            h = 24;
            font = &semi18();
            ink = t.text;
            after = 12;
            if (i) y += 4;
        } else if (k == Kind::Check) {
            indent = 28;
            if (checked_[i]) ink = t.textDim;
        } else if (k == Kind::Bullet) {
            indent = 20;
        } else if (k == Kind::Code) {
            font = &mono13();
            indent = 14;
            after = 0;
            if (i == 0 || kinds_[i - 1] != Kind::Code) y += 14;
        }
        box->set_font(font);
        box->set_text_color(ink);
        box->set_bounds({ x + indent, y, width - indent - (k == Kind::Code ? 14 : 0), h });
        if (k == Kind::Check) {
            if (!checks_[i]) checks_[i] = new CheckMark(view_.content(), this);
            static_cast<CheckMark*>(checks_[i])->line = i;
            checks_[i]->set_bounds({ x, y, 20, 20 });
            checks_[i]->invalidate();
        }
        y += h;
        if (k == Kind::Code && (i + 1 == count_ || kinds_[i + 1] != Kind::Code)) y += 14 + 16;
        else if (k != Kind::Code) y += after;
    }
    view_.set_content_height(y + 48);
    if (page_) page_->set_bounds({ 0, 0, view_.bounds().width, y + 48 > view_.bounds().height ? y + 48 : view_.bounds().height });
    view_.layout();
    view_.content()->invalidate();
    invalidate();
}

void NotesApp::open(int index) {
    if (dirty_) save();
    if (index < 0 || index >= gNoteCount) return;
    selected_ = index;
    static char text[8192];
    if (!read_file(gNotes[index].path, text, sizeof(text))) text[0] = '\0';
    build_lines(text);
    dirty_ = false;
    savedAt_ = gNotes[index].modified;
    list_->invalidate();
    if (count_) lines_[count_ > 1 ? 1 : 0]->focus();
    invalidate();
}

void NotesApp::new_note() {
    if (dirty_) save();
    char path[256] = {};
    for (int n = 1; n < 1000; ++n) {
        copy(path, sizeof(path), gDir[0] ? gDir : "/tmp");
        append(path, sizeof(path), "/Note ");
        append_u64(path, sizeof(path), static_cast<std::uint64_t>(n));
        append(path, sizeof(path), ".md");
        std::Stat st = {};
        if (std::stat(path, &st) == fail) break;
    }
    const std::FileHandle f = std::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f != fail) {
        std::write(f, "# \n", 3);
        std::close(f);
    }
    load_notes();
    for (int i = 0; i < gNoteCount; ++i) {
        if (std::strcmp(gNotes[i].path, path) == 0) open(i);
    }
    if (count_) lines_[0]->focus();
}

void NotesApp::changed() {
    dirty_ = true;
    if (saveTimer_) kill_timer(saveTimer_);
    saveTimer_ = set_timer(800, false);
    invalidate();
}

// The lines as Markdown, to the note's file.
void NotesApp::save() {
    if (selected_ < 0 || selected_ >= gNoteCount) return;
    static char text[8192];
    text[0] = '\0';
    for (int i = 0; i < count_; ++i) {
        const Kind k = kinds_[i];
        const bool codeStart = k == Kind::Code && (i == 0 || kinds_[i - 1] != Kind::Code);
        const bool codeEnd = k == Kind::Code && (i + 1 == count_ || kinds_[i + 1] != Kind::Code);
        if (codeStart) append(text, sizeof(text), "```\n");
        if (k == Kind::Title) append(text, sizeof(text), "# ");
        else if (k == Kind::Heading) append(text, sizeof(text), "## ");
        else if (k == Kind::Bullet) append(text, sizeof(text), "- ");
        else if (k == Kind::Check) append(text, sizeof(text), checked_[i] ? "- [x] " : "- [ ] ");
        append(text, sizeof(text), lines_[i]->text());
        append(text, sizeof(text), "\n");
        if (codeEnd) append(text, sizeof(text), "```\n");
        const bool listEnd = (k == Kind::Check || k == Kind::Bullet) &&
                             (i + 1 == count_ || (kinds_[i + 1] != Kind::Check && kinds_[i + 1] != Kind::Bullet));
        if (k == Kind::Text || k == Kind::Heading || k == Kind::Title || listEnd || codeEnd) append(text, sizeof(text), "\n");
    }
    const std::FileHandle f = std::open(gNotes[selected_].path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f == fail) return;
    std::write(f, text, std::strlen(text));
    std::close(f);
    dirty_ = false;
    savedAt_ = std::getunixtime();
    Note& n = gNotes[selected_];
    copy(n.body, sizeof(n.body), text);
    const char* base = n.path;
    for (const char* c = n.path; *c; ++c) {
        if (*c == '/') base = c + 1;
    }
    describe(n, text, base);
    n.modified = savedAt_;
    list_->invalidate();
    invalidate();
}

void NotesApp::on_timer(int id) {
    if (id == saveTimer_) {
        saveTimer_ = 0;
        save();
    }
}

void NotesApp::note_menu(int index, ui::Point at) {
    if (!menu_) menu_ = new ui::Menu(this);
    menu_->clear();
    menu_->add("Delete note", icon("trash", ui::theme().danger), true);
    static int chosen;
    chosen = index;
    menu_->on_choose = [this](int) {
        // Into the Trash, as Files does.
        const char* home = getenv("HOME");
        if (!home) return;
        char dir[256] = {};
        copy(dir, sizeof(dir), home);
        const char* parts[] = { "/.local", "/share", "/Trash", "/files" };
        for (const char* part : parts) {
            append(dir, sizeof(dir), part);
            std::mkdir(dir, 0700);
        }
        const char* base = gNotes[chosen].path;
        for (const char* c = gNotes[chosen].path; *c; ++c) {
            if (*c == '/') base = c + 1;
        }
        append(dir, sizeof(dir), "/");
        append(dir, sizeof(dir), base);
        if (chosen == selected_) dirty_ = false;
        _syscall_impl(static_cast<std::uint64_t>(std::Syscall::Rename), reinterpret_cast<std::uint64_t>(gNotes[chosen].path),
                      reinterpret_cast<std::uint64_t>(dir), 0);
        load_notes();
        selected_ = -1;
        if (gNoteCount) open(0);
        else new_note();
    };
    menu_->open_at(at);
}

void NotesApp::on_paint(ui::Canvas& c, const Rect& dirty) {
    (void)dirty;
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    const Color strong = t.color("text/strong", t.text);
    c.fill({ 0, 0, s.width, s.height }, t.window);
    // The list's head: search and the new-note button.
    c.fill({ 0, 0, kList, 65 }, t.panel);
    c.fill({ kList - 1, 0, 1, 65 }, t.divider);
    const Rect pen = { kList - 12 - 32, 12, 32, 32 };
    c.fill_rounded(pen, 8, t.accent);
    if (const ui::Image* im = icon("pencil", t.accentText)) c.image(*im, ui::Point { pen.x + 8, pen.y + 8 });
    // The editor's toolbar.
    c.fill({ kList, kToolbar - 1, s.width - kList, 1 }, t.divider);
    static const char* const kTools[5] = { "type", "list", "check", "code", "image" };
    const int line = focused_line();
    for (int i = 0; i < 5; ++i) {
        const Rect r = tool(i);
        const bool on = line >= 0 && ((i == 1 && kinds_[line] == Kind::Bullet) || (i == 2 && kinds_[line] == Kind::Check) ||
                                      (i == 3 && kinds_[line] == Kind::Code) || (i == 0 && kinds_[line] == Kind::Heading));
        if (on) c.fill_rounded(r, 8, t.accentSoft);
        const Color ink = i == 4 ? t.textDisabled : on ? t.color("accent/soft-text", t.accent) : strong;
        if (const ui::Image* im = icon(kTools[i], ink)) c.image(*im, ui::Point { r.x + 7, r.y + 7 });
    }
    // Saved, and when.
    if (selected_ >= 0) {
        char when[24] = {};
        std::tz::clock_text(when, sizeof(when), std::tz::local(static_cast<std::int64_t>(savedAt_)), false);
        const int ww = mono11().width(when);
        const char* word = dirty_ ? "Saving\xE2\x80\xA6" : "Saved";
        const int sw = t.fontSmall().width(word);
        const int right = s.width - 16;
        if (!dirty_) c.text({ right - ww, 0, ww, kToolbar }, when, mono11(), t.textDim, ui::AlignRight | ui::AlignMiddle);
        const int wx = dirty_ ? right - sw : right - ww - 6 - sw;
        c.text({ wx, 0, sw, kToolbar }, word, t.fontSmall(), t.textDim, ui::AlignRight | ui::AlignMiddle);
        if (!dirty_) {
            if (const ui::Image* im = icon("check", t.success, 14)) c.image(*im, ui::Point { wx - 20, kToolbar / 2 - 7 });
        }
    }
}

void NotesApp::on_mouse_down(const ui::MouseEvent& m) {
    if (m.button != ui::MouseLeft) return;
    if (Rect { kList - 12 - 32, 12, 32, 32 }.contains(m.x, m.y)) {
        new_note();
        return;
    }
    int line = focused_line();
    for (int i = 0; i < 4; ++i) {
        if (!tool(i).contains(m.x, m.y)) continue;
        if (line < 0) line = count_ > 1 ? 1 : 0;
        if (count_ == 0) return;
        const Kind want = i == 0 ? Kind::Heading : i == 1 ? Kind::Bullet : i == 2 ? Kind::Check : Kind::Code;
        set_kind(line, kinds_[line] == want ? Kind::Text : want);
        return;
    }
}

bool NotesApp::on_key_down(const ui::KeyEvent& key) {
    if (key.ctrl() && key.key == std::KeyN) {
        new_note();
        return true;
    }
    if (key.ctrl() && key.key == std::KeyF) {
        search_.focus();
        return true;
    }
    if (key.ctrl() && key.key == std::KeyS) {
        save();
        return true;
    }
    return false;
}

int main(int, char**) {
    return ui::run<NotesApp>({ .width = 1238, .height = 766, .title = "Notes" });
}
