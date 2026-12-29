// The desktop's icons and its context menus (Figma "Screens · Shell", 09
// Context menus): System, what is in ~/Desktop, then Trash, in a column from
// the top left. A click picks one, a double click opens it, a right-click
// opens its menu (Open, Open with, Cut, Copy, Rename, Share, Add to Starred,
// Properties, Move to Trash); a right-click on the wallpaper opens the
// desktop's (New folder, New document, Paste, Sort icons by, Refresh, Change
// wallpaper, Display settings, Open terminal here).
//
// Trash is ~/.local/share/Trash/files. Share stays off until there is
// something to share with.
#include "common.hpp"
#include "hosted.hpp"

// std::Stat is the kernel's; mlibc's <sys/stat.h> makes st_mtime a macro.
#ifdef st_mtime
#undef st_mtime
#endif

namespace {

constexpr int kMaxItems = 48;
enum class Kind { System, Folder, File, Trash };
struct Item {
    char name[96];
    char path[256];
    Kind kind;
    std::uint64_t mtime;
    Rect rect;
    int lines;
};
Item gItems[kMaxItems];
int gCount = 0;
int gSelected = -1;
bool gLoaded = false;
std::uint64_t gLastPress = 0;
int gLastPressed = -1;

// The file clipboard of the desktop: a path, and whether it was cut.
char gClip[256] = {};
bool gClipCut = false;

// Renaming: the item and the text typed so far.
int gRenaming = -1;
char gRename[96] = {};

// ---- menus ------------------------------------------------------------------
enum Action {
    ActNone, ActOpen, ActOpenWith, ActCut, ActCopy, ActRename, ActShare, ActStar, ActProperties, ActTrash,
    ActNewFolder, ActNewDocument, ActPaste, ActSort, ActRefresh, ActWallpaper, ActDisplay, ActTerminal,
    ActWithNotes, ActWithBrowser, ActWithOther, ActNewText, ActSortName, ActSortKind, ActSortModified,
};
struct Entry {
    const char* icon;
    const char* label;
    const char* keys;
    Action action;
    bool submenu;
    bool danger;
    bool disabled;
    bool separator;
    bool check;
};
constexpr int kMaxEntries = 16;
struct Menu {
    bool open;
    Rect rect;
    const char* title;   // a submenu's heading, or null
    Entry entries[kMaxEntries];
    int count;
    int hover;
};
Menu gMenu = {};
Menu gSub = {};
int gSubOf = -1;   // the entry of gMenu the submenu belongs to
int gMenuItem = -1;   // the item the menu is for (-1: the desktop)

// Names compared as people read them (case aside).
int compare_names(const char* a, const char* b) {
    for (;; ++a, ++b) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        if (x != y || !x) return static_cast<unsigned char>(x) - static_cast<unsigned char>(y);
    }
}

bool has_slash(const char* text) {
    for (; *text; ++text) {
        if (*text == '/') return true;
    }
    return false;
}

void copy_to(char* out, std::size_t size, const char* text) {
    std::size_t n = 0;
    for (; text && text[n] && n + 1 < size; ++n) out[n] = text[n];
    out[n] = '\0';
}

const char* home() {
    const char* h = session_home();
    return h && h[0] ? h : "/root";
}
void desktop_dir(char* out, std::size_t size) {
    copy_to(out, size, home());
    append_text(out, size, "/Desktop");
}
void trash_dir(char* out, std::size_t size) {
    copy_to(out, size, home());
    append_text(out, size, "/.local/share/Trash/files");
}
void make_dirs(const char* path) {
    char part[256] = {};
    for (std::size_t i = 0; path[i] && i + 1 < sizeof(part); ++i) {
        part[i] = path[i];
        if (path[i + 1] == '/' || path[i + 1] == '\0') {
            part[i + 1] = '\0';
            std::Stat st = {};
            if (std::stat(part, &st) == fail) std::mkdir(part, 0755);
        }
    }
}

bool rename_path(const char* from, const char* to) {
    return _syscall_impl(static_cast<std::uint64_t>(std::Syscall::Rename), reinterpret_cast<std::uint64_t>(from),
                         reinterpret_cast<std::uint64_t>(to), 0) < 0x8000000000000000ull;
}

// `dir/name`, or `dir/name 2` ... when that is taken.
void free_name(const char* dir, const char* name, char* out, std::size_t size) {
    for (int n = 1; n < 100; ++n) {
        copy_to(out, size, dir);
        append_text(out, size, "/");
        // Before the extension: "notes 2.txt".
        const char* dot = nullptr;
        for (const char* p = name; *p; ++p) {
            if (*p == '.' && p != name) dot = p;
        }
        if (n == 1) {
            append_text(out, size, name);
        } else {
            char base[96] = {};
            const std::size_t len = dot ? static_cast<std::size_t>(dot - name) : std::strlen(name);
            for (std::size_t i = 0; i < len && i + 1 < sizeof(base); ++i) base[i] = name[i];
            append_text(out, size, base);
            append_text(out, size, " ");
            char digits[4] = { static_cast<char>('0' + n / 10), static_cast<char>('0' + n % 10), 0, 0 };
            if (n < 10) { digits[0] = static_cast<char>('0' + n); digits[1] = 0; }
            append_text(out, size, digits);
            if (dot) append_text(out, size, dot);
        }
        std::Stat st = {};
        if (std::stat(out, &st) == fail) return;
    }
}

bool copy_file(const char* from, const char* to) {
    const std::FileHandle in = std::open(from, O_RDONLY);
    if (in == fail) return false;
    const std::FileHandle out = std::open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out == fail) {
        std::close(in);
        return false;
    }
    static char buffer[16384];
    bool ok = true;
    for (;;) {
        const std::uint64_t n = std::read(in, buffer, sizeof(buffer));
        if (n == 0 || n == fail) break;
        if (std::write(out, buffer, n) != n) { ok = false; break; }
    }
    std::close(in);
    std::close(out);
    return ok;
}

// ---- the items -----------------------------------------------------------------

int sort_mode() {
    char k[96];
    user_key(k, sizeof(k), "desktop.sort");
    return static_cast<int>(is_get_int(k, 0));   // 0 name, 1 kind, 2 modified
}

int label_lines(const char* name) {
    return ui::theme().fontSmallMedium().width(name) > 88 ? 2 : 1;
}

void lay_out(int barY) {
    int x = 16, y = 16;
    for (int i = 0; i < gCount; ++i) {
        const int h = gItems[i].lines == 2 ? 108 : 90;
        if (y + h > barY - 8 && y > 16) {
            y = 16;
            x += 96 + 8;
        }
        gItems[i].rect = { x, y, 96, h };
        y += h + 8;
    }
}

void load(int barY) {
    gCount = 0;
    auto add = [](const char* name, const char* path, Kind kind, std::uint64_t mtime) {
        if (gCount >= kMaxItems) return;
        Item& it = gItems[gCount++];
        copy_to(it.name, sizeof(it.name), name);
        copy_to(it.path, sizeof(it.path), path);
        it.kind = kind;
        it.mtime = mtime;
        it.lines = label_lines(name);
    };
    add("System", "/", Kind::System, 0);
    char dir[256];
    desktop_dir(dir, sizeof(dir));
    static std::DirEntry entries[kMaxItems];
    const std::uint64_t n = std::readdir(dir, entries, kMaxItems - 2);
    const int first = gCount;
    for (std::uint64_t i = 0; n != fail && i < n; ++i) {
        const std::DirEntry& e = entries[i];
        if (e.name[0] == '.') continue;
        char path[256];
        copy_to(path, sizeof(path), dir);
        append_text(path, sizeof(path), "/");
        append_text(path, sizeof(path), e.name);
        std::Stat st = {};
        std::stat(path, &st);
        add(e.name, path, e.type == std::FileType::Directory ? Kind::Folder : Kind::File, st.st_mtime);
    }
    // Sorted as chosen (folders first by kind).
    const int mode = sort_mode();
    for (int i = first + 1; i < gCount; ++i) {
        for (int j = i; j > first; --j) {
            const Item& a = gItems[j];
            const Item& b = gItems[j - 1];
            bool before = false;
            if (mode == 1 && a.kind != b.kind) before = a.kind == Kind::Folder;
            else if (mode == 2) before = a.mtime > b.mtime;
            else before = compare_names(a.name, b.name) < 0;
            if (!before) break;
            const Item t = gItems[j];
            gItems[j] = gItems[j - 1];
            gItems[j - 1] = t;
        }
    }
    char trash[256];
    trash_dir(trash, sizeof(trash));
    add("Trash", trash, Kind::Trash, 0);
    if (gSelected >= gCount) gSelected = -1;
    lay_out(barY);
    gLoaded = true;
}

bool text_file(const char* name) {
    const char* dot = nullptr;
    for (const char* p = name; *p; ++p) {
        if (*p == '.') dot = p;
    }
    if (!dot) return true;
    static const char* const kText[] = { ".txt", ".md", ".log", ".csv", ".ini", ".cfg", ".conf", ".sh", ".c", ".h",
                                         ".cpp", ".hpp", ".py", ".js", ".json", ".rs", ".go", ".lua", ".html", ".css" };
    for (const char* e : kText) {
        if (compare_names(dot, e) == 0) return true;
    }
    return false;
}

void open_item(int i) {
    if (i < 0 || i >= gCount) return;
    const Item& it = gItems[i];
    if (it.kind == Kind::Trash) make_dirs(it.path);
#ifdef ZANDEX_HOSTED
    if (it.kind == Kind::File) {   // the program the host system opens it with
        const char* const argv[] = { "/Apps/Files/open", it.path, nullptr };
        spawn_in_session(argv[0], argv);
        return;
    }
#endif
    if (it.kind == Kind::File && text_file(it.name)) {
        char k[96];
        user_key(k, sizeof(k), "recent.files");
        is_push(k, it.path, 20);
        launch_app_bundle_with("Notepad", it.path, nullptr);
        return;
    }
    launch_app_bundle_with("Files", it.path, nullptr);
}

// ---- menus -------------------------------------------------------------------

Entry entry(const char* icon, const char* label, const char* keys, Action action) {
    Entry e = {};
    e.icon = icon;
    e.label = label;
    e.keys = keys;
    e.action = action;
    return e;
}
Entry separator() {
    Entry e = {};
    e.separator = true;
    return e;
}

int menu_height(const Menu& m) {
    int h = 7 + (m.title ? 32 : 0);
    for (int i = 0; i < m.count; ++i) h += m.entries[i].separator ? 9 : 32;
    return h + 7;
}
Rect entry_rect(const Menu& m, int i) {
    int y = m.rect.y + 7 + (m.title ? 32 : 0);
    for (int k = 0; k < i; ++k) y += m.entries[k].separator ? 9 : 32;
    return { m.rect.x + 7, y, m.rect.width - 14, m.entries[i].separator ? 9 : 32 };
}
void place(Menu& m, int x, int y, int screenW, int barY) {
    m.rect = { x, y, 260, menu_height(m) };
    if (m.rect.right() > screenW - 8) m.rect.x = screenW - 8 - m.rect.width;
    if (m.rect.bottom() > barY - 8) m.rect.y = barY - 8 - m.rect.height;
    if (m.rect.y < 8) m.rect.y = 8;
}

bool starred(const char* path) {
    char k[96];
    user_key(k, sizeof(k), "files.starred.");
    for (int i = 0; i < 20; ++i) {
        char key[112];
        copy_to(key, sizeof(key), k);
        char d[4] = { static_cast<char>('0' + i / 10), static_cast<char>('0' + i % 10), 0, 0 };
        if (i < 10) { d[0] = static_cast<char>('0' + i); d[1] = 0; }
        append_text(key, sizeof(key), d);
        char value[256];
        if (is_get(key, value, sizeof(value)) > 0 && std::strcmp(value, path) == 0) return true;
    }
    return false;
}

void open_menu_for(int item, int x, int y, int screenW, int barY) {
    gMenu = {};
    gSub = {};
    gSubOf = -1;
    gMenuItem = item;
    gMenu.open = true;
    gMenu.hover = -1;
    Entry* e = gMenu.entries;
    int& n = gMenu.count;
    if (item >= 0) {
        const Item& it = gItems[item];
        const bool file = it.kind == Kind::File || it.kind == Kind::Folder;
        e[n++] = entry("external-link", "Open", "Enter", ActOpen);
        if (it.kind == Kind::File) {
            Entry with = entry("app-window", "Open with", nullptr, ActOpenWith);
            with.submenu = true;
            e[n++] = with;
        }
        if (file) {
            e[n++] = separator();
            e[n++] = entry("scissors", "Cut", "Ctrl X", ActCut);
            Entry c = entry("copy", "Copy", "Ctrl C", ActCopy);
            c.disabled = it.kind != Kind::File;
            e[n++] = c;
            e[n++] = entry("pencil", "Rename", "F2", ActRename);
            Entry share = entry("share", "Share", nullptr, ActShare);
            share.disabled = true;
            e[n++] = share;
            e[n++] = separator();
            e[n++] = entry("star", starred(it.path) ? "Remove from Starred" : "Add to Starred", nullptr, ActStar);
        }
        e[n++] = entry("info", "Properties", "Alt Enter", ActProperties);
        if (file) {
            e[n++] = separator();
            Entry trash = entry("trash", "Move to Trash", "Del", ActTrash);
            trash.danger = true;
            e[n++] = trash;
        }
    } else {
        e[n++] = entry("folder-plus", "New folder", "Ctrl Shift N", ActNewFolder);
        Entry doc = entry("file", "New document", nullptr, ActNewDocument);
        doc.submenu = true;
        e[n++] = doc;
        e[n++] = separator();
        Entry paste = entry("clipboard", "Paste", "Ctrl V", ActPaste);
        paste.disabled = gClip[0] == '\0';
        e[n++] = paste;
        Entry sort = entry("grid", "Sort icons by", nullptr, ActSort);
        sort.submenu = true;
        e[n++] = sort;
        e[n++] = entry("refresh", "Refresh", nullptr, ActRefresh);
        e[n++] = separator();
        e[n++] = entry("image", "Change wallpaper", nullptr, ActWallpaper);
        e[n++] = entry("monitor", "Display settings", nullptr, ActDisplay);
        e[n++] = entry("terminal", "Open terminal here", nullptr, ActTerminal);
    }
    place(gMenu, x, y, screenW, barY);
}

void open_submenu(int index, int screenW, int barY) {
    const Entry& parent = gMenu.entries[index];
    gSub = {};
    gSub.open = true;
    gSub.hover = -1;
    gSubOf = index;
    Entry* e = gSub.entries;
    int& n = gSub.count;
    if (parent.action == ActOpenWith) {
        gSub.title = "Open with";
        Entry notes = entry("file-text", "Notepad", nullptr, ActWithNotes);
        notes.check = gMenuItem >= 0 && text_file(gItems[gMenuItem].name);
        e[n++] = notes;
        e[n++] = entry("globe", "Browser", nullptr, ActWithBrowser);
        e[n++] = separator();
        e[n++] = entry(nullptr, "Choose another app\xE2\x80\xA6", nullptr, ActWithOther);
    } else if (parent.action == ActNewDocument) {
        e[n++] = entry("file-text", "Text document", nullptr, ActNewText);
    } else {
        const int mode = sort_mode();
        Entry a = entry(nullptr, "Name", nullptr, ActSortName);
        a.check = mode == 0;
        Entry b = entry(nullptr, "Kind", nullptr, ActSortKind);
        b.check = mode == 1;
        Entry c = entry(nullptr, "Date modified", nullptr, ActSortModified);
        c.check = mode == 2;
        e[n++] = a;
        e[n++] = b;
        e[n++] = c;
    }
    const Rect row = entry_rect(gMenu, index);
    place(gSub, gMenu.rect.right() + 4, row.y - 6, screenW, barY);
    if (gSub.rect.x < gMenu.rect.right()) gSub.rect.x = gMenu.rect.x - 4 - gSub.rect.width;   // no room on the right
}

void close_menus() {
    gMenu.open = false;
    gSub.open = false;
    gSubOf = -1;
}

void set_sort(int mode) {
    char k[96];
    user_key(k, sizeof(k), "desktop.sort");
    is_set_int(k, mode);
}

void start_rename(int item) {
    gRenaming = item;
    copy_to(gRename, sizeof(gRename), gItems[item].name);
    std::compositor_control_window(0, std::WindowControlAction::GrabKeyboard);
}

void finish_rename(bool keep) {
    if (gRenaming >= 0 && keep && gRename[0] && std::strcmp(gRename, gItems[gRenaming].name) != 0 &&
        !has_slash(gRename)) {
        char dir[256], to[256];
        desktop_dir(dir, sizeof(dir));
        copy_to(to, sizeof(to), dir);
        append_text(to, sizeof(to), "/");
        append_text(to, sizeof(to), gRename);
        std::Stat st = {};
        if (std::stat(to, &st) == fail) rename_path(gItems[gRenaming].path, to);
    }
    gRenaming = -1;
    gLoaded = false;
    std::compositor_control_window(0, std::WindowControlAction::ReleaseKeyboard);
}

void act(Action a, int screenW, int barY) {
    const int item = gMenuItem;
    const Item* it = item >= 0 ? &gItems[item] : nullptr;
    char dir[256];
    desktop_dir(dir, sizeof(dir));
    close_menus();
    switch (a) {
    case ActOpen: open_item(item); break;
    case ActWithNotes: if (it) launch_app_bundle_with("Notepad", it->path, nullptr); break;
    case ActWithBrowser:
        if (it && !launch_app_bundle_with("Ladybird", it->path, nullptr)) launch_app_bundle_with("Browser", it->path, nullptr);
        break;
    case ActWithOther: start_menu_toggle(); break;
    case ActCut:
    case ActCopy:
        if (it) {
            copy_to(gClip, sizeof(gClip), it->path);
            gClipCut = a == ActCut;
        }
        break;
    case ActRename: if (it) start_rename(item); break;
    case ActStar:
        if (it) {
            char k[96];
            user_key(k, sizeof(k), "files.starred");
            if (!starred(it->path)) is_push(k, it->path, 20);
        }
        break;
#ifdef ZANDEX_HOSTED
    case ActProperties:
        if (it) {
            const char* const argv[] = { "/Apps/Files/properties", it->kind == Kind::System ? "/" : it->path, nullptr };
            spawn_in_session(argv[0], argv);
        }
        break;
#else
    case ActProperties: if (it) launch_app_bundle_with("Files", it->kind == Kind::System ? "/" : it->path, nullptr); break;
#endif
    case ActTrash:
        if (it) {
            char trash[256], to[256];
            trash_dir(trash, sizeof(trash));
            make_dirs(trash);
            free_name(trash, it->name, to, sizeof(to));
            rename_path(it->path, to);
            gSelected = -1;
        }
        break;
    case ActNewFolder: {
        make_dirs(dir);
        char path[256];
        free_name(dir, "New folder", path, sizeof(path));
        std::mkdir(path, 0755);
        break;
    }
    case ActNewText: {
        make_dirs(dir);
        char path[256];
        free_name(dir, "New document.txt", path, sizeof(path));
        const std::FileHandle f = std::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (f != fail) std::close(f);
        break;
    }
    case ActPaste:
        if (gClip[0]) {
            make_dirs(dir);
            const char* name = gClip;
            for (const char* p = gClip; *p; ++p) {
                if (*p == '/') name = p + 1;
            }
            char to[256];
            free_name(dir, name, to, sizeof(to));
            if (gClipCut) {
                if (rename_path(gClip, to)) gClip[0] = '\0';
            } else {
                copy_file(gClip, to);
            }
        }
        break;
    case ActSortName: set_sort(0); break;
    case ActSortKind: set_sort(1); break;
    case ActSortModified: set_sort(2); break;
    case ActRefresh: break;
    case ActWallpaper: launch_background_switcher(); break;
    case ActDisplay: launch_settings("display"); break;
    case ActTerminal: {
        make_dirs(dir);
        char command[300] = "cd '";
        append_text(command, sizeof(command), dir);
        append_text(command, sizeof(command), "' && exec bash");
        launch_app_bundle_with("Terminal", "-c", command);
        break;
    }
    default: break;
    }
    gLoaded = false;
    (void)screenW;
    (void)barY;
}

int item_at(int x, int y) {
    for (int i = 0; i < gCount; ++i) {
        if (gItems[i].rect.contains(x, y)) return i;
    }
    return -1;
}

}  // namespace

bool desktop_menu_open() { return gMenu.open; }

void desktop_icons_changed() { gLoaded = false; }

bool desktop_key(const std::Event& event) {
    if (event.type != std::EventType::Key) return false;
    if (gRenaming >= 0) {
        if (event.key.action == std::KeyEventAction::Release) return true;
        const std::uint16_t k = event.key.keycode;
        if (k == std::KeyEnter || k == std::KeypadEnter) finish_rename(true);
        else if (k == std::KeyEscape) finish_rename(false);
        else if (k == std::KeyBackspace) {
            const std::size_t n = std::strlen(gRename);
            if (n) gRename[n - 1] = '\0';
        } else if (event.key.text[0] && static_cast<unsigned char>(event.key.text[0]) >= 32) {
            char t[sizeof(event.key.text) + 1] = {};
            std::memcpy(t, event.key.text, sizeof(event.key.text));
            append_text(gRename, sizeof(gRename), t);
        }
        return true;
    }
    if (gMenu.open && event.key.action != std::KeyEventAction::Release && event.key.keycode == std::KeyEscape) {
        close_menus();
        return true;
    }
    return false;
}

// A press on the desktop (no window or bar under it) or on an open menu.
bool desktop_pointer(const std::Event& event, std::uint16_t previousButtons, bool onDesktop, int screenW, int barY,
                     Rect* dirty) {
    if (event.type != std::EventType::Pointer) return false;
    if (!gLoaded) load(barY);
    const int x = event.pointer.x, y = event.pointer.y;
    const bool left = (event.pointer.buttons & 0x1u) && !(previousButtons & 0x1u);
    const bool right = (event.pointer.buttons & 0x2u) && !(previousButtons & 0x2u);
    // Hover in the menus (a submenu opens from its entry).
    if (gMenu.open && !left && !right) {
        int hover = -1, subHover = -1;
        if (gSub.open && gSub.rect.contains(x, y)) {
            for (int i = 0; i < gSub.count; ++i) {
                if (!gSub.entries[i].separator && entry_rect(gSub, i).contains(x, y)) subHover = i;
            }
        } else if (gMenu.rect.contains(x, y)) {
            for (int i = 0; i < gMenu.count; ++i) {
                if (!gMenu.entries[i].separator && entry_rect(gMenu, i).contains(x, y)) hover = i;
            }
            if (hover >= 0 && gMenu.entries[hover].submenu && gSubOf != hover) open_submenu(hover, screenW, barY);
            else if (hover >= 0 && !gMenu.entries[hover].submenu) { gSub.open = false; gSubOf = -1; }
        }
        if (hover != gMenu.hover || subHover != gSub.hover) {
            gMenu.hover = hover >= 0 ? hover : (gSub.open ? gSubOf : -1);
            gSub.hover = subHover;
            *dirty = dirty->unite(gMenu.rect).unite(gSub.rect);
        }
        return gMenu.rect.contains(x, y) || (gSub.open && gSub.rect.contains(x, y));
    }
    if (!left && !right) return false;
    // A press in a menu.
    if (gMenu.open) {
        const Rect before = gMenu.rect.unite(gSub.rect);
        *dirty = dirty->unite(before);
        if (gSub.open && gSub.rect.contains(x, y)) {
            for (int i = 0; i < gSub.count; ++i) {
                const Entry& e = gSub.entries[i];
                if (!e.separator && !e.disabled && entry_rect(gSub, i).contains(x, y)) act(e.action, screenW, barY);
            }
            *dirty = { 0, 0, 1 << 15, 1 << 15 };
            return true;
        }
        if (gMenu.rect.contains(x, y)) {
            for (int i = 0; i < gMenu.count; ++i) {
                const Entry& e = gMenu.entries[i];
                if (e.separator || e.disabled || !entry_rect(gMenu, i).contains(x, y)) continue;
                if (e.submenu) open_submenu(i, screenW, barY);
                else act(e.action, screenW, barY);
            }
            *dirty = { 0, 0, 1 << 15, 1 << 15 };
            return true;
        }
        close_menus();
        if (!onDesktop) return false;
    }
    if (gRenaming >= 0) finish_rename(true);
    if (!onDesktop) {
        if (gSelected >= 0 && left) {
            gSelected = -1;
            *dirty = dirty->unite({ 0, 0, 220, barY });
        }
        return false;
    }
    const int hit = item_at(x, y);
    *dirty = { 0, 0, 1 << 15, 1 << 15 };
    if (left) {
        const std::uint64_t now = std::Time::uptime_milliseconds();
        if (hit >= 0 && hit == gLastPressed && now - gLastPress < 450) {
            open_item(hit);
            gLastPressed = -1;
        } else {
            gLastPressed = hit;
            gLastPress = now;
        }
        gSelected = hit;
        return true;
    }
    // Right: the item's menu, or the desktop's.
    gSelected = hit;
    open_menu_for(hit, x, y, screenW, barY);
    return true;
}

// The icons, over the wallpaper and under the windows.
void draw_desktop_icons(ui::Canvas& canvas, int barY) {
    if (greeter_active()) return;
    if (!gLoaded) load(barY);
    const ui::Theme& t = ui::theme();
    const ui::Color ink = t.color("text/primary", t.text);
    const ui::Color strong = t.color("text/strong", t.text);
    static ui::Image icons[5];
    static bool iconsLoaded = false;
    if (!iconsLoaded) {
        iconsLoaded = true;
        load_line_icon(&icons[0], "hard-drive", 24, strong);
        load_line_icon(&icons[1], "folder", 24, t.color("app/blue", t.accent));
        load_line_icon(&icons[2], "file-text", 24, strong);
        load_line_icon(&icons[3], "trash", 24, strong);
        load_line_icon(&icons[4], "file", 24, strong);
    }
    for (int i = 0; i < gCount; ++i) {
        const Item& it = gItems[i];
        const Rect r = it.rect;
        if (i == gSelected) {
            canvas.fill_rounded(r, 8, t.selection);
            canvas.frame(r, t.accent, 1, 8);
        }
        const Rect tile = { r.x + 24, r.y + 10, 48, 48 };
        canvas.fill_rounded(tile, 12, t.color("overlay/bg", t.window));
        const ui::Image& image = it.kind == Kind::System ? icons[0] : it.kind == Kind::Folder ? icons[1]
                               : it.kind == Kind::Trash ? icons[3] : text_file(it.name) ? icons[2] : icons[4];
#ifdef ZANDEX_HOSTED
        const ui::Image* own = it.kind == Kind::File ? hosted_file_icon(it.path) : nullptr;
        if (own) canvas.image(*own, ui::Point { tile.x + 8, tile.y + 8 });
        else
#endif
        if (image.valid()) canvas.image(image, ui::Point { tile.x + 12, tile.y + 12 });
        const char* label = i == gRenaming ? gRename : it.name;
        if (i == gRenaming) {
            const Rect field = { r.x + 2, r.y + 62, r.width - 4, 20 };
            canvas.fill_rounded(field, 4, t.field);
            canvas.frame(field, t.accent, 1, 4);
        }
        // The name centred under the tile, on two lines when it is long.
        const ui::Font& font = t.fontSmallMedium();
        if (it.lines == 2 && i != gRenaming) {
            // Break at the last space that fits, else at the width.
            const std::size_t n = std::strlen(label);
            std::size_t cut = n;
            for (std::size_t k = n; k > 0; --k) {
                if (label[k - 1] == ' ' && font.width(label, k - 1) <= 88) { cut = k - 1; break; }
            }
            if (cut == n) {
                cut = 0;
                while (cut < n && font.width(label, cut + 1) <= 88) ++cut;
            }
            char first[96] = {};
            for (std::size_t k = 0; k < cut && k + 1 < sizeof(first); ++k) first[k] = label[k];
            canvas.text({ r.x + 4, r.y + 64, 88, 16 }, first, font, ink, ui::AlignCenter | ui::AlignMiddle);
            const char* rest = label + cut + (label[cut] == ' ' ? 1 : 0);
            canvas.text({ r.x + 4, r.y + 80, 88, 16 }, rest, font, ink, ui::AlignCenter | ui::AlignMiddle);
        } else {
            canvas.text({ r.x + 4, r.y + 64, 88, 16 }, label, font, ink, ui::AlignCenter | ui::AlignMiddle);
        }
    }
}

namespace {
void draw_menu(ui::Canvas& canvas, const Menu& m) {
    const ui::Theme& t = ui::theme();
    const ui::Color ink = t.color("text/primary", t.text);
    const ui::Color strong = t.color("text/strong", t.text);
    draw_drop_shadow(canvas, m.rect, 12, 24, 8, t.shadow, 0.12f);
    canvas.fill_rounded(m.rect, 12, t.color("overlay/bg", t.window));
    canvas.frame(m.rect, t.color("overlay/border", t.border), 1, 12);
    if (m.title) {
        canvas.text({ m.rect.x + 16, m.rect.y + 13, 200, 16 }, m.title, t.fontSmallMedium(), strong,
                    ui::AlignLeft | ui::AlignMiddle);
    }
    for (int i = 0; i < m.count; ++i) {
        const Entry& e = m.entries[i];
        const Rect r = entry_rect(m, i);
        if (e.separator) {
            canvas.fill({ r.x, r.y + 4, r.width + 2, 1 }, t.color("overlay/border", t.border));
            continue;
        }
        if (i == m.hover && !e.disabled) canvas.fill_rounded(r, 6, t.subtle);
        const ui::Color colour = e.disabled ? t.textDisabled : e.danger ? t.danger : ink;
        const ui::Color iconColour = e.disabled ? t.textDisabled : e.danger ? t.danger : strong;
        if (e.icon) {
            const ui::Image& image = named_line_icon(e.icon, 16, iconColour);
            if (image.valid()) canvas.image(image, ui::Point { r.x + 10, r.y + 8 });
        }
        // The label as wide as what is on its right leaves.
        const int right = e.keys ? 10 + mono_small().width(e.keys) + 12 : (e.submenu || e.check) ? 34 : 10;
        canvas.text({ r.x + 36, r.y + 6, r.width - 36 - right, 20 }, e.label, t.font(), colour, ui::AlignLeft | ui::AlignMiddle);
        if (e.keys) {
            canvas.text({ r.right() - 10 - 100, r.y + 8, 100, 16 }, e.keys, mono_small(), e.disabled ? t.textDisabled : t.textDim,
                        ui::AlignRight | ui::AlignMiddle);
        }
        if (e.submenu) {
            const ui::Image& chevron = named_line_icon("chevron-right", 14, t.textDim);
            if (chevron.valid()) canvas.image(chevron, ui::Point { r.right() - 24, r.y + 9 });
        }
        if (e.check) {
            const ui::Image& check = named_line_icon("check", 16, t.accent);
            if (check.valid()) canvas.image(check, ui::Point { r.right() - 26, r.y + 8 });
        }
    }
}
}  // namespace

void draw_desktop_menus(ui::Canvas& canvas) {
    if (!gMenu.open) return;
    draw_menu(canvas, gMenu);
    if (gSub.open) draw_menu(canvas, gSub);
}
