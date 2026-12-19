// file-chooser: the system's file dialog as a program of its own, for
// programs that are not on the UI library (Electron, Chromium, ports). It
// shows one window, and prints what was chosen on its standard output, one
// absolute path a line, then exits 0; cancelled (Cancel, Escape, the close
// button) it prints nothing and exits 1.
//
//   file-chooser open|save|folder [--multiple] [--title TEXT] [--path PATH]
//                [--button TEXT] [--filter "Name|ext,ext"]... [--hidden]
//                [--no-confirm] [--no-create]
//
// --path is the folder to start in, or for save a file path (its folder,
// and its name in the name field). A filter's extensions have no dot; "*"
// is every file. The first filter is chosen at start (--filter-index N
// another). Saving a name without an extension adds the chosen filter's
// first one; saving over a file asks first unless --no-confirm.
#include <cstdint.hpp>
#include <cstring.hpp>
#include <instantos/paths.h>
#include <stdlib.h>
#include <syscall.hpp>
#include <time.hpp>
#include <ui/dialogs.hpp>
#include <ui/ui.hpp>
#include <zandex/abi.h>

// A posix program: it must see the whole file system (a native one sees only
// its namespace), and its caller hands it a pipe as descriptor 1.
ZDEX_POSIX_NOTE;

namespace {

constexpr std::uint64_t kFail = static_cast<std::uint64_t>(-1);
constexpr int kMaxEntries = 2048;
constexpr int kMaxPlaces = 24;
constexpr int kMaxFilters = 16;
constexpr int kMaxExts = 12;
constexpr int kSidebar = 200;
constexpr int kFooter = 64;
constexpr int kHeader = 28;
constexpr int kModifiedColumn = 236;   // from the list's right edge
constexpr int kSizeRight = 20;

enum class Mode { Open, Save, Folder };

struct Options {
    Mode mode = Mode::Open;
    bool multiple = false;
    bool hidden = false;
    bool confirm = true;
    bool create = true;
    const char* title = nullptr;
    const char* path = nullptr;
    const char* button = nullptr;
    int filterIndex = 0;
} gOptions;

struct Filter {
    char name[96];
    char exts[kMaxExts][16];
    int count;      // 0: every file
};
Filter gFilters[kMaxFilters];
int gFilterCount = 0;

struct Entry {
    char name[256];
    bool folder;
    std::uint64_t size;
    std::uint64_t modified;
};

void copy_text(char* out, std::size_t size, const char* text) {
    std::size_t n = 0;
    while (text && text[n] && n + 1 < size) {
        out[n] = text[n];
        ++n;
    }
    out[n] = '\0';
}

void append_text(char* out, std::size_t size, const char* text) {
    const std::size_t n = std::strlen(out);
    if (n < size) {
        copy_text(out + n, size - n, text);
    }
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

int compare_folded(const char* a, const char* b) {
    for (;; ++a, ++b) {
        const char x = lower(*a), y = lower(*b);
        if (x != y || x == '\0') {
            return x - y;
        }
    }
}

bool ends_with_ext(const char* name, const char* ext) {
    const std::size_t n = std::strlen(name), e = std::strlen(ext);
    if (n <= e + 1 || name[n - e - 1] != '.') {
        return false;
    }
    return compare_folded(name + n - e, ext) == 0;
}

bool has_extension(const char* name) {
    const char* dot = nullptr;
    for (const char* p = name; *p; ++p) {
        if (*p == '.') dot = p;
    }
    return dot && dot != name && dot[1];
}

bool is_folder(const char* path) {
    std::Stat st = {};
    return std::stat(path, &st) != kFail && (st.st_mode & 0170000) == 0040000;
}

bool exists(const char* path) {
    std::Stat st = {};
    return std::stat(path, &st) != kFail;
}

// "/a/b/" -> "/a/b", "a//b" kept as given otherwise.
void trim_slash(char* path) {
    std::size_t n = std::strlen(path);
    while (n > 1 && path[n - 1] == '/') {
        path[--n] = '\0';
    }
}

void parent_of(const char* path, char* out, std::size_t size) {
    copy_text(out, size, path);
    trim_slash(out);
    char* slash = nullptr;
    for (char* p = out; *p; ++p) {
        if (*p == '/') slash = p;
    }
    if (!slash || slash == out) {
        copy_text(out, size, "/");
    } else {
        *slash = '\0';
    }
}

void join(const char* folder, const char* name, char* out, std::size_t size) {
    if (name[0] == '/') {
        copy_text(out, size, name);
        return;
    }
    copy_text(out, size, folder);
    if (out[0] == '\0' || out[std::strlen(out) - 1] != '/') {
        append_text(out, size, "/");
    }
    append_text(out, size, name);
}

void format_size(std::uint64_t bytes, char* out, std::size_t size) {
    static const char* const kUnits[] = { "bytes", "KB", "MB", "GB", "TB" };
    int unit = 0;
    std::uint64_t whole = bytes, tenth = 0;
    while (whole >= 1024 && unit < 4) {
        tenth = (whole % 1024) * 10 / 1024;
        whole /= 1024;
        ++unit;
    }
    char digits[24];
    int n = 0;
    std::uint64_t v = whole;
    do {
        digits[n++] = static_cast<char>('0' + v % 10);
        v /= 10;
    } while (v);
    std::size_t o = 0;
    while (n > 0 && o + 1 < size) out[o++] = digits[--n];
    if (unit > 0 && whole < 10 && o + 3 < size) {
        out[o++] = '.';
        out[o++] = static_cast<char>('0' + tenth);
    }
    out[o] = '\0';
    append_text(out, size, " ");
    append_text(out, size, kUnits[unit]);
}

void format_date(std::uint64_t seconds, char* out, std::size_t size) {
    out[0] = '\0';
    if (seconds == 0) return;
    static const char* const kMonths[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                             "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    const std::Time::DateTime d = std::Time::from_unix(seconds);
    char line[40] = {};
    std::size_t n = 0;
    if (d.day >= 10) line[n++] = static_cast<char>('0' + d.day / 10);
    line[n++] = static_cast<char>('0' + d.day % 10);
    line[n++] = ' ';
    const char* m = d.month >= 1 && d.month <= 12 ? kMonths[d.month - 1] : "";
    for (int i = 0; m[i]; ++i) line[n++] = m[i];
    line[n++] = ' ';
    int y = d.year;
    for (int i = 3; i >= 0; --i) {
        line[n + i] = static_cast<char>('0' + y % 10);
        y /= 10;
    }
    n += 4;
    line[n++] = ',';
    line[n++] = ' ';
    line[n++] = static_cast<char>('0' + d.hour / 10);
    line[n++] = static_cast<char>('0' + d.hour % 10);
    line[n++] = ':';
    line[n++] = static_cast<char>('0' + d.minute / 10);
    line[n++] = static_cast<char>('0' + d.minute % 10);
    line[n] = '\0';
    copy_text(out, size, line);
}

bool load_icon(ui::Image& image, const char* name, ui::Color color) {
    char path[128] = INSTANTOS_ICONS_DIR;
    append_text(path, sizeof(path), name);
    append_text(path, sizeof(path), ".svg");
    if (!image.load_svg(path, 16, 16)) return false;
    image.tint(color);
    return true;
}

// "C files|c,h" -> name "C files", extensions c and h.
void add_filter(const char* spec) {
    if (gFilterCount == kMaxFilters) return;
    Filter& f = gFilters[gFilterCount++];
    f = {};
    const char* bar = nullptr;
    for (const char* p = spec; *p; ++p) {
        if (*p == '|') bar = p;
    }
    if (!bar) {
        copy_text(f.name, sizeof(f.name), spec);
        return;
    }
    const std::size_t nameLength = static_cast<std::size_t>(bar - spec);
    copy_text(f.name, nameLength + 1 < sizeof(f.name) ? nameLength + 1 : sizeof(f.name), spec);
    const char* p = bar + 1;
    while (*p) {
        char ext[16] = {};
        std::size_t n = 0;
        while (*p && *p != ',') {
            if (n + 1 < sizeof(ext) && !(n == 0 && *p == '.')) ext[n++] = *p;
            ++p;
        }
        if (*p == ',') ++p;
        if (n == 0) continue;
        if (std::strcmp(ext, "*") == 0) {
            f.count = 0;
            return;
        }
        if (f.count < kMaxExts) copy_text(f.exts[f.count++], sizeof(f.exts[0]), ext);
    }
}

// The column titles over the list.
class ColumnHeader : public ui::Control {
public:
    using Control::Control;

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const int w = bounds().width - t.scrollBarWidth;
        const int h = bounds().height;
        const ui::Font& font = t.fontSmallMedium();
        canvas.fill({ 0, 0, bounds().width, h }, t.window);
        canvas.text({ 40, 0, w - kModifiedColumn - 40, h }, "Name", font, t.textDim, ui::AlignLeft | ui::AlignMiddle);
        if (ui::theme().font().width("0") > 0 && w > 520) {
            canvas.text({ w - kModifiedColumn, 0, 140, h }, "Modified", font, t.textDim, ui::AlignLeft | ui::AlignMiddle);
        }
        canvas.text({ w - kSizeRight - 90, 0, 90, h }, "Size", font, t.textDim, ui::AlignRight | ui::AlignMiddle);
        canvas.fill({ 0, h - 1, bounds().width, 1 }, t.divider);
    }
};

// A name asked for in a sheet: New folder.
class NameSheet : public ui::Sheet {
public:
    explicit NameSheet(ui::Window* window)
        : Sheet(window), title_(this), name_(this), cancel_(this, "Cancel"), ok_(this, "Create") {
        title_.set_font(&ui::theme().fontTitle());
        ok_.set_style(ui::Button::Style::Primary);
        ok_.on_click = [this] { answer(true); };
        cancel_.on_click = [this] { answer(false); };
        name_.on_enter = [this](const char*) { answer(true); };
        set_footer(0);
    }
    void show(const char* title, const char* name) {
        title_.set_text(title);
        name_.set_text(name);
        name_.set_error(false);
        open_sheet({ 400, 152 });
        window()->set_default_button(&ok_);
        window()->set_cancel_button(&cancel_);
        window()->focus(&name_);
        name_.select_all();
    }
    void set_error(bool error) { name_.set_error(error); }
    ui::Callback<bool(const char*)> on_accept;   // false keeps the sheet open

protected:
    void place() override {
        const ui::Theme& t = ui::theme();
        const ui::Rect c = card();
        title_.set_bounds({ c.x + 20, c.y + 16, c.width - 40, 22 });
        name_.set_bounds({ c.x + 20, c.y + 50, c.width - 40, t.controlHeight });
        const int y = c.bottom() - 20 - t.controlHeight;
        ok_.set_bounds({ c.right() - 20 - 96, y, 96, t.controlHeight });
        cancel_.set_bounds({ c.right() - 20 - 96 - t.spacing - 88, y, 88, t.controlHeight });
    }

private:
    void answer(bool ok) {
        if (ok && on_accept && !on_accept(name_.text())) {
            name_.set_error(true);
            return;
        }
        close_sheet();
    }
    ui::Label title_;
    ui::TextBox name_;
    ui::Button cancel_;
    ui::Button ok_;
};

class Chooser : public ui::Window {
public:
    ~Chooser() override {
        free(entries_);
        free(scratch_);
    }

protected:
    void on_create() override {
        entries_ = static_cast<Entry*>(malloc(sizeof(Entry) * kMaxEntries));
        scratch_ = static_cast<std::DirEntry*>(malloc(sizeof(std::DirEntry) * 256));
        showHidden_ = gOptions.hidden;
        load_icons();

        back_.set_style(ui::Button::Style::Ghost).set_icon(&backIcon_);
        back_.on_click = [this] { go_back(); };
        up_.set_style(ui::Button::Style::Ghost).set_icon(&upIcon_);
        up_.on_click = [this] { go_up(); };
        path_.set_filled(true).set_select_on_focus(true);
        path_.on_enter = [this](const char* text) { type_path(text); };
        newFolder_.set_icon(&newFolderIcon_);
        newFolder_.on_click = [this] { ask_new_folder(); };
        newFolder_.set_visible(gOptions.mode != Mode::Open && gOptions.create);

        places_.set_sidebar(true);
        places_.row_text = [this](int row) -> const char* { return row < placeCount_ ? placeNames_[row] : ""; };
        places_.draw_row = [this](ui::Canvas& c, int row, const ui::Rect& r, bool selected) {
            draw_place(c, row, r, selected);
        };
        places_.on_select = [this](int row) {
            if (!fillingPlaces_ && row >= 0 && row < placeCount_) navigate(placePaths_[row], true);
        };

        list_.set_multiple(gOptions.multiple && gOptions.mode == Mode::Open);
        list_.row_text = [this](int row) -> const char* { return row < count_ ? entries_[row].name : ""; };
        list_.draw_row = [this](ui::Canvas& c, int row, const ui::Rect& r, bool selected) {
            draw_entry(c, row, r, selected);
        };
        list_.on_select = [this](int row) { selection_changed(row); };
        list_.on_activate = [this](int row) { activate(row); };

        nameLabel_.set_text(gOptions.mode == Mode::Folder ? "Folder" : "Name").set_font(&ui::theme().fontSmallMedium());
        name_.set_placeholder(gOptions.mode == Mode::Save ? "File name" : "Type a name or a path");
        name_.on_enter = [this](const char*) { accept(); };
        name_.set_visible(gOptions.mode != Mode::Folder);
        folderName_.set_font(&ui::theme().fontSmall()).set_color(&ui::Theme::textDim);
        folderName_.set_visible(gOptions.mode == Mode::Folder);

        for (int i = 0; i < gFilterCount; ++i) {
            char label[160];
            copy_text(label, sizeof(label), gFilters[i].name);
            if (gFilters[i].count > 0) {
                append_text(label, sizeof(label), " (");
                for (int e = 0; e < gFilters[i].count && e < 4; ++e) {
                    append_text(label, sizeof(label), e ? ", *." : "*.");
                    append_text(label, sizeof(label), gFilters[i].exts[e]);
                }
                append_text(label, sizeof(label), gFilters[i].count > 4 ? ", ...)" : ")");
            }
            filter_.add(label);
        }
        filter_.set_selected(gOptions.filterIndex >= 0 && gOptions.filterIndex < gFilterCount ? gOptions.filterIndex : 0);
        filter_.on_change = [this](int) { reload(true); };
        filter_.set_visible(gFilterCount > 0 && gOptions.mode != Mode::Folder);

        const char* label = gOptions.button ? gOptions.button
                          : gOptions.mode == Mode::Save ? "Save"
                          : gOptions.mode == Mode::Folder ? "Select folder" : "Open";
        ok_.set_text(label).set_style(ui::Button::Style::Primary);
        ok_.on_click = [this] { accept(); };
        cancel_.on_click = [this] { finish_with(false); };
        set_default_button(&ok_);
        set_cancel_button(&cancel_);

        confirm_.on_choice = [this](int choice) {
            if (choice == 0) print_and_exit(pending_);
            else focus(&name_);
        };
        newFolderSheet_.on_accept = [this](const char* name) { return make_folder(name); };

        // Where to start.
        char start[512] = {};
        const char* home = getenv("HOME");
        if (gOptions.path && gOptions.path[0]) {
            if (gOptions.path[0] == '/') copy_text(start, sizeof(start), gOptions.path);
            else join(home && home[0] ? home : "/", gOptions.path, start, sizeof(start));
            trim_slash(start);
            if (!is_folder(start)) {
                char name[256] = {};
                const char* slash = start;
                for (const char* p = start; *p; ++p) {
                    if (*p == '/') slash = p;
                }
                copy_text(name, sizeof(name), slash + 1);
                char folder[512];
                parent_of(start, folder, sizeof(folder));
                copy_text(start, sizeof(start), folder);
                if (gOptions.mode == Mode::Save) name_.set_text(name);
                else copy_text(select_, sizeof(select_), name);
            }
        }
        if (!start[0] || !is_folder(start)) copy_text(start, sizeof(start), home && is_folder(home) ? home : "/");
        fill_places();
        layout();
        navigate(start, true);
        if (gOptions.mode == Mode::Save) {
            focus(&name_);
            select_stem();
        } else {
            focus(&list_);
        }
    }

    void on_size(ui::Size) override { layout(); }

    void on_paint(ui::Canvas& canvas, const ui::Rect& dirty) override {
        ui::Window::on_paint(canvas, dirty);
        const ui::Theme& t = ui::theme();
        const int w = client_size().width, h = client_size().height;
        canvas.fill({ 0, t.toolbarHeight, w, 1 }, t.divider);
        canvas.fill({ kSidebar, t.toolbarHeight + 1, 1, h - t.toolbarHeight - 1 - kFooter }, t.divider);
        canvas.fill({ 0, h - kFooter, w, 1 }, t.divider);
    }

    bool on_key_down(const ui::KeyEvent& key) override {
        if (key.alt() && key.key == std::KeyUp) { go_up(); return true; }
        if (key.alt() && key.key == std::KeyLeft) { go_back(); return true; }
        if (key.key == std::KeyBackspace && focused_control() == &list_) { go_up(); return true; }
        if (key.ctrl() && key.key == std::KeyH) {
            showHidden_ = !showHidden_;
            reload(false);
            return true;
        }
        if (key.ctrl() && key.key == std::KeyL) {
            focus(&path_);
            path_.select_all();
            return true;
        }
        if (key.ctrl() && key.shift() && key.key == std::KeyN && newFolder_.visible()) {
            ask_new_folder();
            return true;
        }
        if (key.key == std::KeyF5) { reload(false); return true; }
        return false;
    }

    // Typing in the list goes to the list (letters jump); typing a '/' or
    // '~' starts a path in the name field.
    bool on_char(const char* text, const ui::KeyEvent&) override {
        if ((text[0] == '/' || text[0] == '~') && name_.visible()) {
            focus(&name_);
            name_.set_text(text);
            return true;
        }
        return false;
    }

    bool on_close() override {
        finish_with(false);
        return true;
    }

private:
    void layout() {
        const ui::Theme& t = ui::theme();
        const int w = client_size().width, h = client_size().height;
        const int bar = t.toolbarHeight;
        const int y = (bar - t.controlHeight) / 2;
        back_.set_bounds({ 8, y, 32, t.controlHeight });
        up_.set_bounds({ 44, y, 32, t.controlHeight });
        int right = w - 12;
        if (newFolder_.visible()) {
            newFolder_.set_text("New folder");
            const int bw = t.fontMedium().width("New folder") + 48;
            newFolder_.set_bounds({ right - bw, y, bw, t.controlHeight });
            right -= bw + t.spacing;
        }
        path_.set_bounds({ 84, y, right - 84, t.controlHeight });

        const int top = bar + 1;
        const int bottom = h - kFooter;
        places_.set_bounds({ 0, top, kSidebar, bottom - top });
        header_.set_bounds({ kSidebar + 1, top, w - kSidebar - 1, kHeader });
        list_.set_bounds({ kSidebar + 1, top + kHeader, w - kSidebar - 1, bottom - top - kHeader });

        const int fy = bottom + (kFooter - t.controlHeight) / 2;
        int x = w - 16;
        const int okWidth = t.fontMedium().width(ok_.text()) + 40 > 96 ? t.fontMedium().width(ok_.text()) + 40 : 96;
        x -= okWidth;
        ok_.set_bounds({ x, fy, okWidth, t.controlHeight });
        x -= t.spacing + 88;
        cancel_.set_bounds({ x, fy, 88, t.controlHeight });
        if (filter_.visible()) {
            const int fw = w > 760 ? 240 : 180;
            x -= 2 * t.spacing + fw;
            filter_.set_bounds({ x, fy, fw, t.controlHeight });
        }
        x -= 2 * t.spacing;
        nameLabel_.set_bounds({ 16, fy, 52, t.controlHeight });
        name_.set_bounds({ 72, fy, x - 72, t.controlHeight });
        folderName_.set_bounds({ 72, fy, x - 72, t.controlHeight });
    }

    void load_icons() {
        const ui::Theme& t = ui::theme();
        load_icon(folderIcon_, "folder", t.kindFolder);
        load_icon(folderIconOn_, "folder", t.accent);
        load_icon(fileIcon_, "file", t.kindFile);
        load_icon(homeIcon_, "house", t.textDim);
        load_icon(homeIconOn_, "house", t.accent);
        load_icon(driveIcon_, "hard-drive", t.textDim);
        load_icon(driveIconOn_, "hard-drive", t.accent);
        load_icon(placeIcon_, "folder", t.textDim);
        load_icon(backIcon_, "arrow-left", t.text);
        load_icon(upIcon_, "arrow-up", t.text);
        load_icon(newFolderIcon_, "folder-plus", t.text);
    }

    void on_theme_changed() override {
        load_icons();
        invalidate();
    }

    void add_place(const char* name, const char* path, int kind) {
        if (placeCount_ == kMaxPlaces || !is_folder(path)) return;
        copy_text(placeNames_[placeCount_], sizeof(placeNames_[0]), name);
        copy_text(placePaths_[placeCount_], sizeof(placePaths_[0]), path);
        placeKinds_[placeCount_++] = kind;
    }

    // Home and its usual folders, the system's root, then the other drives.
    void fill_places() {
        placeCount_ = 0;
        const char* home = getenv("HOME");
        if (home && home[0] && std::strcmp(home, "/") != 0) {
            add_place("Home", home, 0);
            static const char* const kFolders[] = { "Desktop", "Documents", "Downloads", "Pictures",
                                                    "Music", "Videos", "Projects" };
            for (const char* folder : kFolders) {
                char path[512];
                join(home, folder, path, sizeof(path));
                add_place(folder, path, 1);
            }
        }
        add_place("System", "/", 2);
        std::DirEntry drives[16];
        const std::uint64_t found = std::readdir(INSTANTOS_XTDRIVES_DIR, drives, 16);
        if (found != kFail) {
            for (std::uint64_t i = 0; i < found; ++i) {
                if (drives[i].name[0] == '.') continue;
                char path[512];
                join(INSTANTOS_XTDRIVES_DIR, drives[i].name, path, sizeof(path));
                add_place(drives[i].name, path, 2);
            }
        }
        places_.set_count(placeCount_);
    }

    void draw_place(ui::Canvas& c, int row, const ui::Rect& r, bool selected) {
        const ui::Theme& t = ui::theme();
        const ui::Image* icon = placeKinds_[row] == 0 ? (selected ? &homeIconOn_ : &homeIcon_)
                              : placeKinds_[row] == 2 ? (selected ? &driveIconOn_ : &driveIcon_)
                              : (selected ? &folderIconOn_ : &placeIcon_);
        if (icon->valid()) c.image(*icon, ui::Point { r.x + 16, r.y + (r.height - 16) / 2 });
        c.text({ r.x + 40, r.y, r.width - 48, r.height }, placeNames_[row], selected ? t.fontMedium() : t.font(),
               selected ? t.accent : t.text, ui::AlignLeft | ui::AlignMiddle);
    }

    void draw_entry(ui::Canvas& c, int row, const ui::Rect& r, bool selected) {
        const ui::Theme& t = ui::theme();
        const Entry& e = entries_[row];
        const ui::Image& icon = e.folder ? folderIcon_ : fileIcon_;
        if (icon.valid()) c.image(icon, ui::Point { r.x + 16, r.y + (r.height - 16) / 2 });
        const int w = r.width;
        const bool wide = list_.bounds().width - t.scrollBarWidth > 520;
        const int nameRight = wide ? w - kModifiedColumn - 8 : w - kSizeRight - 100;
        c.text({ r.x + 40, r.y, nameRight - 40, r.height }, e.name, selected ? t.fontMedium() : t.font(),
               selected ? t.selectionText : t.text, ui::AlignLeft | ui::AlignMiddle);
        char text[48];
        if (wide) {
            format_date(e.modified, text, sizeof(text));
            c.text({ r.x + w - kModifiedColumn + (t.scrollBarWidth - 2), r.y, 150, r.height }, text, t.font(), t.textDim,
                   ui::AlignLeft | ui::AlignMiddle);
        }
        if (!e.folder) {
            format_size(e.size, text, sizeof(text));
            c.text({ r.x + w - kSizeRight - 100 + (t.scrollBarWidth - 2), r.y, 100, r.height }, text, t.font(), t.textDim,
                   ui::AlignRight | ui::AlignMiddle);
        }
    }

    bool matches_filter(const char* name) const {
        if (gFilterCount == 0 || gOptions.mode == Mode::Folder) return true;
        const int index = filter_.selected();
        if (index < 0 || index >= gFilterCount) return true;
        const Filter& f = gFilters[index];
        if (f.count == 0) return true;
        for (int i = 0; i < f.count; ++i) {
            if (ends_with_ext(name, f.exts[i])) return true;
        }
        return false;
    }

    // Reads `path` into the list: folders first, then files, by name; dot
    // names only with Ctrl+H; files only when they match the filter.
    bool read_folder(const char* path) {
        if (!entries_ || !scratch_) return false;
        int count = 0;
        // readdir in pieces is not offered: one call, as many as fit.
        const std::uint64_t found = std::readdir(path, scratch_, 256);
        if (found == kFail) return false;
        std::DirEntry* all = scratch_;
        std::uint64_t total = found;
        std::DirEntry* big = nullptr;
        if (found >= 255) {
            big = static_cast<std::DirEntry*>(malloc(sizeof(std::DirEntry) * kMaxEntries));
            if (big) {
                const std::uint64_t again = std::readdir(path, big, kMaxEntries);
                if (again != kFail) {
                    all = big;
                    total = again;
                }
            }
        }
        for (std::uint64_t i = 0; i < total && count < kMaxEntries; ++i) {
            const char* name = all[i].name;
            if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) continue;
            if (name[0] == '.' && !showHidden_) continue;
            char full[768];
            join(path, name, full, sizeof(full));
            std::Stat st = {};
            const bool statted = std::stat(full, &st) != kFail;
            const bool folder = statted ? (st.st_mode & 0170000) == 0040000 : all[i].type == std::FileType::Directory;
            if (!folder && (gOptions.mode == Mode::Folder || !matches_filter(name))) continue;
            Entry& e = entries_[count++];
            copy_text(e.name, sizeof(e.name), name);
            e.folder = folder;
            e.size = statted ? st.st_size : 0;
            e.modified = statted ? st.st_mtime : 0;
        }
        free(big);
        for (int i = 1; i < count; ++i) {
            Entry moving = entries_[i];
            int j = i - 1;
            while (j >= 0 && (entries_[j].folder != moving.folder ? moving.folder
                                                                  : compare_folded(moving.name, entries_[j].name) < 0)) {
                entries_[j + 1] = entries_[j];
                --j;
            }
            entries_[j + 1] = moving;
        }
        count_ = count;
        return true;
    }

    void navigate(const char* path, bool remember) {
        char target[512];
        copy_text(target, sizeof(target), path);
        trim_slash(target);
        if (!read_folder(target)) {
            path_.set_error(true);
            return;
        }
        path_.set_error(false);
        if (remember && folder_[0] && std::strcmp(folder_, target) != 0 && historyCount_ < kHistory) {
            copy_text(history_[historyCount_++], sizeof(history_[0]), folder_);
        }
        copy_text(folder_, sizeof(folder_), target);
        path_.set_text(folder_);
        back_.set_enabled(historyCount_ > 0);
        up_.set_enabled(std::strcmp(folder_, "/") != 0);
        list_.clear_selection();
        list_.set_count(count_);
        int select = -1;
        for (int i = 0; select_[0] && i < count_; ++i) {
            if (std::strcmp(entries_[i].name, select_) == 0) select = i;
        }
        select_[0] = '\0';
        if (select >= 0) list_.set_selected(select);
        else if (count_ > 0 && gOptions.mode != Mode::Save) list_.set_selected(0);
        list_.ensure_visible(select >= 0 ? select : 0);
        // The place that holds it, the longest match.
        int best = -1;
        std::size_t bestLength = 0;
        for (int i = 0; i < placeCount_; ++i) {
            const std::size_t n = std::strlen(placePaths_[i]);
            const bool under = std::strncmp(folder_, placePaths_[i], n) == 0 &&
                               (folder_[n] == '\0' || folder_[n] == '/' || n == 1);
            if (under && n >= bestLength) {
                best = i;
                bestLength = n;
            }
        }
        fillingPlaces_ = true;
        if (best >= 0) places_.set_selected(best);
        else places_.clear_selection();
        fillingPlaces_ = false;
        update_folder_name();
    }

    void reload(bool keepSelection) {
        if (keepSelection && list_.selected() >= 0 && list_.selected() < count_) {
            copy_text(select_, sizeof(select_), entries_[list_.selected()].name);
        }
        navigate(folder_, false);
    }

    void go_up() {
        if (std::strcmp(folder_, "/") == 0) return;
        const char* slash = folder_;
        for (const char* p = folder_; *p; ++p) {
            if (*p == '/') slash = p;
        }
        copy_text(select_, sizeof(select_), slash + 1);
        char parent[512];
        parent_of(folder_, parent, sizeof(parent));
        navigate(parent, true);
    }

    void go_back() {
        if (historyCount_ == 0) return;
        --historyCount_;
        navigate(history_[historyCount_], false);
        back_.set_enabled(historyCount_ > 0);
    }

    // "~", "~/x", "/abs", or relative to the folder shown.
    void expand(const char* text, char* out, std::size_t size) {
        const char* home = getenv("HOME");
        if (text[0] == '~' && (text[1] == '\0' || text[1] == '/')) {
            copy_text(out, size, home && home[0] ? home : "/");
            append_text(out, size, text + 1);
        } else {
            join(folder_, text, out, size);
        }
        trim_slash(out);
    }

    void type_path(const char* text) {
        char path[512];
        expand(text[0] ? text : "/", path, sizeof(path));
        if (is_folder(path)) {
            navigate(path, true);
            focus(&list_);
            return;
        }
        if (gOptions.mode == Mode::Open && exists(path)) {
            print_and_exit(path);
            return;
        }
        path_.set_error(true);
    }

    void selection_changed(int row) {
        if (row < 0 || row >= count_) return;
        const Entry& e = entries_[row];
        if (gOptions.mode == Mode::Save) {
            if (!e.folder) name_.set_text(e.name);
        } else if (gOptions.mode == Mode::Open) {
            if (list_.multiple() && list_.marked_count() > 1) {
                char text[512] = {};
                int files = 0;
                for (int i = 0; i < count_; ++i) {
                    if (!list_.marked(i) || entries_[i].folder) continue;
                    if (files++) append_text(text, sizeof(text), " ");
                    append_text(text, sizeof(text), "\"");
                    append_text(text, sizeof(text), entries_[i].name);
                    append_text(text, sizeof(text), "\"");
                }
                name_.set_text(text);
            } else {
                name_.set_text(e.folder ? "" : e.name);
            }
        }
        update_folder_name();
    }

    void update_folder_name() {
        if (gOptions.mode != Mode::Folder) return;
        char path[768];
        const int row = list_.selected();
        if (row >= 0 && row < count_ && entries_[row].folder && list_.marked(row)) join(folder_, entries_[row].name, path, sizeof(path));
        else copy_text(path, sizeof(path), folder_);
        folderName_.set_text(path);
    }

    // Enter or a double click on a row.
    void activate(int row) {
        if (row < 0 || row >= count_) return;
        char path[768];
        join(folder_, entries_[row].name, path, sizeof(path));
        if (entries_[row].folder) {
            navigate(path, true);
            return;
        }
        if (gOptions.mode == Mode::Open) {
            if (list_.multiple() && list_.marked_count() > 1) accept();
            else print_and_exit(path);
        } else if (gOptions.mode == Mode::Save) {
            name_.set_text(entries_[row].name);
            accept();
        }
    }

    // The default button (Enter anywhere but the path field and the list).
    void accept() {
        const ui::Theme& t = ui::theme();
        (void)t;
        if (gOptions.mode == Mode::Folder) {
            char path[768];
            const int row = list_.selected();
            if (row >= 0 && row < count_ && list_.marked(row) && entries_[row].folder) join(folder_, entries_[row].name, path, sizeof(path));
            else copy_text(path, sizeof(path), folder_);
            print_and_exit(path);
            return;
        }
        const char* typed = name_.text();
        if (gOptions.mode == Mode::Open) {
            if (list_.multiple() && list_.marked_count() > 1) {
                Out out;
                for (int i = 0; i < count_; ++i) {
                    if (!list_.marked(i) || entries_[i].folder) continue;
                    char path[768];
                    join(folder_, entries_[i].name, path, sizeof(path));
                    out.add(path);
                }
                if (out.count > 0) out.finish();
                return;
            }
            if (typed[0]) {
                char path[768];
                expand(typed, path, sizeof(path));
                if (is_folder(path)) {
                    name_.set_text("");
                    navigate(path, true);
                    focus(&list_);
                } else if (exists(path)) {
                    print_and_exit(path);
                } else {
                    name_.set_error(true);
                }
                return;
            }
            const int row = list_.selected();
            if (row >= 0) activate(row);
            return;
        }
        // Save.
        if (!typed[0]) {
            name_.set_error(true);
            focus(&name_);
            return;
        }
        char path[768];
        expand(typed, path, sizeof(path));
        if (is_folder(path)) {
            name_.set_text("");
            navigate(path, true);
            focus(&name_);
            return;
        }
        // The folder it goes in must be there.
        char folder[768];
        parent_of(path, folder, sizeof(folder));
        if (!is_folder(folder)) {
            name_.set_error(true);
            return;
        }
        const char* base = path;
        for (const char* p = path; *p; ++p) {
            if (*p == '/') base = p + 1;
        }
        const int f = filter_.selected();
        if (!has_extension(base) && f >= 0 && f < gFilterCount && gFilters[f].count > 0) {
            append_text(path, sizeof(path), ".");
            append_text(path, sizeof(path), gFilters[f].exts[0]);
        }
        if (gOptions.confirm && exists(path)) {
            copy_text(pending_, sizeof(pending_), path);
            const char* name = path;
            for (const char* p = path; *p; ++p) {
                if (*p == '/') name = p + 1;
            }
            char title[320];
            copy_text(title, sizeof(title), "Replace ");
            append_text(title, sizeof(title), name);
            append_text(title, sizeof(title), "?");
            confirm_.show(title, "A file with this name is already here. Replacing it overwrites it.", "Replace",
                          "Cancel");
            return;
        }
        print_and_exit(path);
    }

    // Selects the name without its extension, as Windows does.
    void select_stem() {
        name_.select_all();
    }

    void ask_new_folder() {
        char name[64] = "New folder";
        for (int i = 2; i < 100; ++i) {
            char path[768];
            join(folder_, name, path, sizeof(path));
            if (!exists(path)) break;
            copy_text(name, sizeof(name), "New folder ");
            char digits[4] = { static_cast<char>(i >= 10 ? '0' + i / 10 : '0' + i), static_cast<char>(i >= 10 ? '0' + i % 10 : 0), 0, 0 };
            append_text(name, sizeof(name), digits);
        }
        newFolderSheet_.show("New folder", name);
    }

    bool make_folder(const char* name) {
        if (!name[0]) return false;
        for (const char* p = name; *p; ++p) {
            if (*p == '/') return false;
        }
        char path[768];
        join(folder_, name, path, sizeof(path));
        if (exists(path) || std::mkdir(path) == kFail) return false;
        copy_text(select_, sizeof(select_), name);
        navigate(folder_, false);
        if (gOptions.mode == Mode::Folder) {
            navigate(path, true);
        }
        focus(&list_);
        return true;
    }

    struct Out {
        char buffer[16384];
        std::size_t used = 0;
        int count = 0;
        void add(const char* path) {
            const std::size_t n = std::strlen(path);
            if (used + n + 1 > sizeof(buffer)) return;
            std::memcpy(buffer + used, path, n);
            used += n;
            buffer[used++] = '\n';
            ++count;
        }
        [[noreturn]] void finish() {
            std::size_t done = 0;
            while (done < used) {
                const std::uint64_t n = std::write(1, buffer + done, used - done);
                if (n == kFail || n == 0) break;
                done += n;
            }
            std::exit(0);
        }
    };

    [[noreturn]] void print_and_exit(const char* path) {
        Out out;
        out.add(path);
        out.finish();
    }

    [[noreturn]] void finish_with(bool) { std::exit(1); }

    static constexpr int kHistory = 32;

    ui::Button back_{this};
    ui::Button up_{this};
    ui::TextBox path_{this};
    ui::Button newFolder_{this};
    ui::ListBox places_{this};
    ColumnHeader header_{this};
    ui::ListBox list_{this};
    ui::Label nameLabel_{this};
    ui::TextBox name_{this};
    ui::Label folderName_{this};
    ui::Select filter_{this};
    ui::Button cancel_{this, "Cancel"};
    ui::Button ok_{this, "Open"};
    ui::MessageSheet confirm_{this};
    NameSheet newFolderSheet_{this};    // last: drawn over the rest

    ui::Image folderIcon_, folderIconOn_, fileIcon_, homeIcon_, homeIconOn_, driveIcon_, driveIconOn_, placeIcon_;
    ui::Image backIcon_, upIcon_, newFolderIcon_;
    Entry* entries_ = nullptr;
    std::DirEntry* scratch_ = nullptr;
    int count_ = 0;
    char folder_[512] = {};
    char select_[256] = {};
    char pending_[768] = {};
    char history_[kHistory][512] = {};
    int historyCount_ = 0;
    char placeNames_[kMaxPlaces][64] = {};
    char placePaths_[kMaxPlaces][512] = {};
    int placeKinds_[kMaxPlaces] = {};
    int placeCount_ = 0;
    bool fillingPlaces_ = false;
    bool showHidden_ = false;
};

int usage() {
    const char* text = "usage: file-chooser open|save|folder [--multiple] [--title TEXT] [--path PATH]\n"
                       "       [--button TEXT] [--filter \"Name|ext,ext\"]... [--filter-index N]\n"
                       "       [--hidden] [--no-confirm] [--no-create]\n";
    std::write(2, text, std::strlen(text));
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    if (std::strcmp(argv[1], "open") == 0) gOptions.mode = Mode::Open;
    else if (std::strcmp(argv[1], "save") == 0) gOptions.mode = Mode::Save;
    else if (std::strcmp(argv[1], "folder") == 0) gOptions.mode = Mode::Folder;
    else return usage();
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        const bool value = i + 1 < argc;
        if (std::strcmp(a, "--multiple") == 0) gOptions.multiple = true;
        else if (std::strcmp(a, "--hidden") == 0) gOptions.hidden = true;
        else if (std::strcmp(a, "--no-confirm") == 0) gOptions.confirm = false;
        else if (std::strcmp(a, "--no-create") == 0) gOptions.create = false;
        else if (std::strcmp(a, "--title") == 0 && value) gOptions.title = argv[++i];
        else if (std::strcmp(a, "--path") == 0 && value) gOptions.path = argv[++i];
        else if (std::strcmp(a, "--button") == 0 && value) gOptions.button = argv[++i];
        else if (std::strcmp(a, "--filter") == 0 && value) add_filter(argv[++i]);
        else if (std::strcmp(a, "--filter-index") == 0 && value) gOptions.filterIndex = atoi(argv[++i]);
        else return usage();
    }
    const char* title = gOptions.title && gOptions.title[0] ? gOptions.title
                      : gOptions.mode == Mode::Save ? "Save as"
                      : gOptions.mode == Mode::Folder ? "Choose a folder"
                      : gOptions.multiple ? "Open files" : "Open file";
    ui::run<Chooser>({ .width = 900, .height = 580, .title = title });
    return 1;
}
