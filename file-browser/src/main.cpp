#include <cstdint.hpp>
#include <cstring.hpp>
#include <instantos/paths.h>
#include <stdlib.h>
#include <syscall.hpp>
#include <time.hpp>
#include <ui/app.hpp>
#include <ui/ui.hpp>

// Where to start (main's argument): a folder, and a name to select in it.
char gStartFolder[256] = {};
char gStartSelect[256] = {};

namespace {
constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);
constexpr std::uint32_t kMaxEntries = 512;
constexpr int kMaxPlaces = 16;
constexpr int kMaxDisks = 16;
constexpr int kMaxMounts = 32;
constexpr int kHistory = 32;
constexpr int kIconSize = 16;
constexpr int kNavButton = 32;
constexpr int kSearchWidth = 240;
// Columns (Figma 01): Kind and Modified start this far from the list's
// right edge; Size ends kSizeRight from it, right-aligned.
constexpr int kKindColumn = 372;
constexpr int kModifiedColumn = 252;
constexpr int kSizeRight = 24;
constexpr int kNameX = 40;          // the name, after a 16 px icon at 16
constexpr int kMaxBundleIcons = 16;

// The Unix directories POSIX software needs where it is (plans/layout.md):
// not shown at the root and in Places unless "show system folders" is on
// (the eye button, Ctrl+H). `ls` shows them all.
constexpr const char* kSystemFolders[] = {
    "bin", "boot", "dev", "drivers", "etc", "home", "include", "lib", "lib64", "lost+found", "media",
    "mnt", "netsurf", "opt", "proc", "root", "run", "sbin", "srv", "sys", "target", "test", "tmp", "usr", "var",
};

struct BrowserEntry {
    std::DirEntry dir;
    bool executable;
    bool bundle;        // an app bundle (a folder with app.json): opening it starts the app
    int icon;           // its own icon in bundleIcons_, or -1
    std::uint64_t size;
    std::uint64_t modified;   // Unix seconds, 0 when unknown
};

BrowserEntry gEntries[kMaxEntries];
std::DirEntry gDirScratch[kMaxEntries];

void append_text(char* buffer, std::size_t capacity, const char* text) {
    std::size_t len = std::strlen(buffer);
    std::size_t index = 0;
    while (text[index] != '\0' && len + 1 < capacity) {
        buffer[len++] = text[index++];
    }
    buffer[len] = '\0';
}

void append_uint(char* buffer, std::size_t capacity, std::uint64_t value) {
    char digits[24];
    std::size_t count = 0;
    do {
        digits[count++] = static_cast<char>('0' + (value % 10));
        value /= 10;
    } while (value > 0);
    char text[24];
    for (std::size_t i = 0; i < count; ++i) {
        text[i] = digits[count - 1 - i];
    }
    text[count] = '\0';
    append_text(buffer, capacity, text);
}

void copy_string(char* buffer, std::size_t capacity, const char* text) {
    std::strncpy(buffer, text, capacity - 1);
    buffer[capacity - 1] = '\0';
}

char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

// Whether `name` contains `needle`, ignoring case.
bool contains_folded(const char* name, const char* needle) {
    if (needle[0] == '\0') {
        return true;
    }
    for (std::size_t i = 0; name[i] != '\0'; ++i) {
        std::size_t j = 0;
        while (needle[j] != '\0' && ascii_lower(name[i + j]) == ascii_lower(needle[j])) {
            ++j;
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

const char* extension_of(const char* name) {
    const char* dot = nullptr;
    for (const char* c = name; *c != '\0'; ++c) {
        if (*c == '.') {
            dot = c;
        }
    }
    return dot ? dot + 1 : "";
}

bool equals_folded(const char* a, const char* b) {
    for (; *a != '\0' && *b != '\0'; ++a, ++b) {
        if (ascii_lower(*a) != ascii_lower(*b)) {
            return false;
        }
    }
    return *a == *b;
}

// Files without a dot in the name are programs (/bin has no extensions),
// and NAME.app (an app bundle's program).
bool is_launchable_name(const char* name) {
    if (equals_folded(extension_of(name), "app")) {
        return true;
    }
    for (std::size_t i = 0; name[i] != '\0'; ++i) {
        if (name[i] == '.') {
            return false;
        }
    }
    return name[0] != '\0';
}

bool is_system_folder(const char* name) {
    for (const char* folder : kSystemFolders) {
        if (std::strcmp(name, folder) == 0) {
            return true;
        }
    }
    return false;
}

const char* kind_of(const BrowserEntry& entry) {
    if (entry.bundle) {
        return "Application";
    }
    if (entry.dir.type == std::FileType::Directory) {
        return "Folder";
    }
    if (entry.executable) {
        return "Program";
    }
    const char* ext = extension_of(entry.dir.name);
    if (equals_folded(ext, "ttf") || equals_folded(ext, "otf")) {
        return "Font";
    }
    if (equals_folded(ext, "png") || equals_folded(ext, "jpg") || equals_folded(ext, "svg")) {
        return "Image";
    }
    if (equals_folded(ext, "txt") || equals_folded(ext, "md") || equals_folded(ext, "c") ||
        equals_folded(ext, "h") || equals_folded(ext, "map")) {
        return "Text";
    }
    return "File";
}

// "96 KB", "1.3 MB"; "-" for folders.
void format_size(const BrowserEntry& entry, char* out, std::size_t size) {
    out[0] = '\0';
    if (entry.dir.type == std::FileType::Directory) {
        append_text(out, size, "-");
        return;
    }
    const std::uint64_t bytes = entry.size;
    if (bytes < 1024) {
        append_uint(out, size, bytes);
        append_text(out, size, " B");
    } else if (bytes < 1024 * 1024) {
        append_uint(out, size, (bytes + 512) / 1024);
        append_text(out, size, " KB");
    } else {
        const std::uint64_t tenths = (bytes * 10 + 512 * 1024) / (1024 * 1024);
        append_uint(out, size, tenths / 10);
        append_text(out, size, ".");
        append_uint(out, size, tenths % 10);
        append_text(out, size, " MB");
    }
}

bool path_is_root(const char* path) {
    return path[0] == '/' && path[1] == '\0';
}

void build_child_path(const char* base, const char* name, char* output, std::size_t outputSize) {
    output[0] = '\0';
    append_text(output, outputSize, base);
    if (!path_is_root(base)) {
        append_text(output, outputSize, "/");
    }
    append_text(output, outputSize, name);
}

void build_parent_path(const char* current, char* output, std::size_t outputSize) {
    copy_string(output, outputSize, current);
    std::size_t length = std::strlen(output);
    while (length > 1 && output[length - 1] == '/') {
        output[--length] = '\0';
    }
    while (length > 1 && output[length - 1] != '/') {
        output[--length] = '\0';
    }
    if (length > 1 && output[length - 1] == '/') {
        output[length - 1] = '\0';
    }
    if (output[0] == '\0') {
        copy_string(output, outputSize, "/");
    }
}

int compare_names(const char* lhs, const char* rhs) {
    for (std::size_t index = 0;; ++index) {
        const char a = ascii_lower(lhs[index]);
        const char b = ascii_lower(rhs[index]);
        if (a != b) {
            return a < b ? -1 : 1;
        }
        if (a == '\0') {
            return 0;
        }
    }
}

// Folders first, then by name ignoring case.
bool entry_before(const BrowserEntry& lhs, const BrowserEntry& rhs) {
    const bool lhsDir = lhs.dir.type == std::FileType::Directory;
    const bool rhsDir = rhs.dir.type == std::FileType::Directory;
    if (lhsDir != rhsDir) {
        return lhsDir;
    }
    return compare_names(lhs.dir.name, rhs.dir.name) < 0;
}

void sort_entries(BrowserEntry* entries, std::uint32_t count) {
    for (std::uint32_t i = 1; i < count; ++i) {
        const BrowserEntry moving = entries[i];
        std::uint32_t j = i;
        while (j > 0 && entry_before(moving, entries[j - 1])) {
            entries[j] = entries[j - 1];
            --j;
        }
        entries[j] = moving;
    }
}

// A /System/Assets/icons line icon at `size`, in `color`.
bool load_icon(ui::Image& image, const char* name, int size, ui::Color color) {
    char path[96] = INSTANTOS_ICONS_DIR;
    append_text(path, sizeof(path), name);
    append_text(path, sizeof(path), ".svg");
    if (!image.load_svg(path, size, size)) {
        return false;
    }
    image.tint(color);
    return true;
}


// "Today, 09:12", "Yesterday, 18:40", else "20 Nov 2026".
void format_modified(std::uint64_t seconds, char* out, std::size_t size) {
    out[0] = '\0';
    if (seconds == 0) {
        return;
    }
    static const char* const kMonths[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                             "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    const std::uint64_t now = std::Time::unix_seconds();
    const std::Time::DateTime when = std::Time::from_unix(seconds);
    const std::uint64_t today = now / 86400;
    const std::uint64_t day = seconds / 86400;
    auto two = [](char* at, int v) {
        at[0] = static_cast<char>('0' + v / 10 % 10);
        at[1] = static_cast<char>('0' + v % 10);
    };
    char line[32] = {};
    if (day == today || day + 1 == today) {
        copy_string(line, sizeof(line), day == today ? "Today, " : "Yesterday, ");
        const std::size_t n = std::strlen(line);
        two(line + n, when.hour);
        line[n + 2] = ':';
        two(line + n + 3, when.minute);
        line[n + 5] = '\0';
    } else {
        std::size_t n = 0;
        if (when.day >= 10) {
            line[n++] = static_cast<char>('0' + when.day / 10);
        }
        line[n++] = static_cast<char>('0' + when.day % 10);
        line[n++] = ' ';
        const char* month = when.month >= 1 && when.month <= 12 ? kMonths[when.month - 1] : "";
        for (std::size_t i = 0; month[i]; ++i) {
            line[n++] = month[i];
        }
        line[n++] = ' ';
        int year = when.year;
        for (int d = 3; d >= 0; --d) {
            line[n + d] = static_cast<char>('0' + year % 10);
            year /= 10;
        }
        line[n + 4] = '\0';
    }
    copy_string(out, size, line);
}

// The current folder as clickable segments, "/ > bin > icons", the last
// one as a chip.
class Breadcrumb : public ui::Control {
public:
    using Control::Control;
    ui::Callback<void(const char*)> on_navigate;
    const ui::Image* chevron = nullptr;
    const ui::Image* root = nullptr;    // drawn before the first segment

    void set_path(const char* path) {
        copy_string(path_, sizeof(path_), path);
        invalidate();
    }

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const ui::Rect all = { 0, 0, bounds().width, bounds().height };
        canvas.fill_rounded(all, t.radius, t.subtle);
        Segment segments[kMaxSegments];
        const int count = layout(segments);
        for (int i = 0; i < count; ++i) {
            const Segment& s = segments[i];
            const bool last = i == count - 1;
            if (i == 0 && root && root->valid()) {
                canvas.image(*root, ui::Point { 10, (all.height - root->height()) / 2 });
            }
            if (i > 0 && chevron && chevron->valid()) {
                canvas.image(*chevron, ui::Point { s.rect.x - 6 - chevron->width(), (all.height - chevron->height()) / 2 });
            }
            canvas.text(s.rect, s.name, last ? t.fontMedium() : t.font(), last ? t.text : t.textDim,
                        ui::AlignLeft | ui::AlignMiddle);
        }
    }

    void mouse_down(const ui::MouseEvent& mouse) override {
        if (mouse.button != ui::MouseLeft) {
            return;
        }
        Segment segments[kMaxSegments];
        const int count = layout(segments);
        for (int i = 0; i < count - 1; ++i) {
            if (segments[i].rect.contains(mouse.x, mouse.y) && on_navigate) {
                on_navigate(segments[i].path);
                return;
            }
        }
    }

private:
    static constexpr int kMaxSegments = 12;
    struct Segment {
        char name[64];
        char path[256];
        ui::Rect rect;
    };

    int layout(Segment* segments) const {
        const ui::Theme& t = ui::theme();
        const int chevronWidth = chevron && chevron->valid() ? chevron->width() : 0;
        int count = 0;
        int x = root && root->valid() ? 10 + root->width() + 8 : 12;
        auto add = [&](const char* name, const char* path, bool chip) {
            if (count == kMaxSegments) {
                return;
            }
            Segment& s = segments[count++];
            copy_string(s.name, sizeof(s.name), name);
            copy_string(s.path, sizeof(s.path), path);
            const int width = (chip ? t.fontMedium() : t.font()).width(s.name);
            s.rect = { x, 0, width, bounds().height };
            x += width + 6 + chevronWidth + 6;
        };
        char path[256] = "/";
        add(root && root->valid() ? "Root" : "/", "/", false);
        const char* p = path_;
        while (*p != '\0') {
            while (*p == '/') {
                ++p;
            }
            if (*p == '\0') {
                break;
            }
            char name[64] = {};
            std::size_t n = 0;
            while (p[n] != '\0' && p[n] != '/' && n + 1 < sizeof(name)) {
                name[n] = p[n];
                ++n;
            }
            p += n;
            if (!path_is_root(path)) {
                append_text(path, sizeof(path), "/");
            }
            append_text(path, sizeof(path), name);
            add(name, path, *p == '\0');
        }
        return count;
    }

    char path_[256] = "/";
};

// The list's column titles, lined up with the rows.
class ColumnHeader : public ui::Control {
public:
    using Control::Control;

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const int w = bounds().width - t.scrollBarWidth;
        const int h = bounds().height;
        const ui::Font& font = t.fontSmallMedium();
        canvas.text({ kNameX, 0, w - kKindColumn - kNameX, h }, "Name", font, t.textDim, ui::AlignLeft | ui::AlignMiddle);
        canvas.text({ w - kKindColumn, 0, 120, h }, "Kind", font, t.textDim, ui::AlignLeft | ui::AlignMiddle);
        canvas.text({ w - kModifiedColumn, 0, 140, h }, "Modified", font, t.textDim, ui::AlignLeft | ui::AlignMiddle);
        canvas.text({ w - kSizeRight - 100, 0, 100, h }, "Size", font, t.textDim, ui::AlignRight | ui::AlignMiddle);
        canvas.fill({ 0, h - 1, bounds().width, 1 }, t.divider);
    }
};

class FileBrowser : public ui::Window {
    // Docked in this order: toolbar, its divider, the status line and its
    // divider, the sidebar and its divider, then the list area.
    ui::Panel toolbar_{this};
    ui::Button back_{&toolbar_};
    ui::Button forward_{&toolbar_};
    ui::Button up_{&toolbar_};
    Breadcrumb crumbs_{&toolbar_};
    ui::Button system_{&toolbar_};
    ui::TextBox search_{&toolbar_};
    ui::Panel toolbarLine_{this};
    ui::Panel statusBar_{this};
    ui::Label status_{&statusBar_};
    ui::Panel statusLine_{this};
    ui::Panel sidebar_{this};
    ui::Label placesLabel_{&sidebar_, "Places"};
    ui::ListBox places_{&sidebar_};
    ui::Label disksLabel_{&sidebar_, "Drives"};
    ui::ListBox disks_{&sidebar_};
    ui::Panel sidebarLine_{this};
    ui::Panel content_{this};
    ColumnHeader header_{&content_};
    ui::ListBox list_{&content_};

    char currentPath_[256] = "/";
    bool showSystem_ = false;   // the Unix directories at the root and in Places
    std::uint32_t count_ = 0;
    std::uint32_t visible_[kMaxEntries] = {};
    std::uint32_t visibleCount_ = 0;
    std::uint32_t hiddenCount_ = 0;   // dot files and the root's system folders left out
    // Places (Zandex design): Home and its usual folders, then Root, then the
    // Unix folders at the root when system folders are shown.
    enum PlaceKind { PlaceHome, PlaceDocuments, PlaceDownloads, PlacePictures, PlaceMusic, PlaceDesktop, PlaceFolder,
                     PlaceRoot, kPlaceKinds };
    char placeNames_[kMaxPlaces][64] = {};
    char placePaths_[kMaxPlaces][256] = {};
    int placeKinds_[kMaxPlaces] = {};
    int placeCount_ = 0;
    char diskNames_[kMaxDisks][64] = {};
    int diskCount_ = 0;
    // /etc/mtab's mount points, and which are read-only.
    char mountDirs_[kMaxMounts][64] = {};
    bool mountReadOnly_[kMaxMounts] = {};
    int mountCount_ = 0;
    bool readOnly_ = false;   // the current folder is on a read-only mount
    char backStack_[kHistory][256] = {};
    int backCount_ = 0;
    char forwardStack_[kHistory][256] = {};
    int forwardCount_ = 0;
    char message_[160] = {};
    bool messageIsError_ = false;

    ui::Image folderIcon_, programIcon_, fileIcon_;
    ui::Image placeIcons_[kPlaceKinds], placeIconsSelected_[kPlaceKinds], diskIcon_, diskIconSelected_;
    ui::Image backIcon_, backIconOff_, forwardIcon_, forwardIconOff_, upIcon_, upIconOff_;
    ui::Image searchIcon_, chevronIcon_, shownIcon_, hiddenIcon_, rootIcon_;
    ui::Image bundleIcons_[kMaxBundleIcons];
    int bundleIconCount_ = 0;

    void on_create() override {
        const ui::Theme& t = ui::theme();
        const ui::Size size = client_size();
        load_icons();

        toolbar_.set_bounds({ 0, 0, size.width, t.toolbarHeight }).set_dock(ui::Dock::Top);
        const int navY = (t.toolbarHeight - kNavButton) / 2;
        back_.set_icon(&backIcon_, &backIconOff_).set_flat(true).set_bounds({ 12, navY, kNavButton, kNavButton });
        forward_.set_icon(&forwardIcon_, &forwardIconOff_).set_flat(true)
            .set_bounds({ 12 + kNavButton + 4, navY, kNavButton, kNavButton });
        up_.set_icon(&upIcon_, &upIconOff_).set_flat(true)
            .set_bounds({ 12 + 2 * (kNavButton + 4), navY, kNavButton, kNavButton });
        const int crumbsX = 12 + 3 * (kNavButton + 4) + 8;
        crumbs_.chevron = &chevronIcon_;
        crumbs_.root = &rootIcon_;
        crumbs_.set_bounds({ crumbsX, navY, size.width - crumbsX - kSearchWidth - kNavButton - 30, kNavButton })
            .set_anchor(ui::AnchorLeft | ui::AnchorTop | ui::AnchorRight);
        system_.set_icon(&hiddenIcon_).set_flat(true)
            .set_bounds({ size.width - kSearchWidth - kNavButton - 18, navY, kNavButton, kNavButton })
            .set_anchor(ui::AnchorTop | ui::AnchorRight);
        search_.set_icon(&searchIcon_).set_placeholder("Search")
            .set_bounds({ size.width - kSearchWidth - 12, navY, kSearchWidth, kNavButton })
            .set_anchor(ui::AnchorTop | ui::AnchorRight);
        toolbarLine_.set_bounds({ 0, 0, size.width, 1 }).set_dock(ui::Dock::Top);
        toolbarLine_.set_background(&ui::Theme::divider);

        statusBar_.set_bounds({ 0, 0, size.width, t.statusHeight - 1 }).set_dock(ui::Dock::Bottom);
        status_.set_font(&t.fontSmall()).set_color(&ui::Theme::textDim)
            .set_bounds({ 18, 0, size.width - 36, t.statusHeight - 1 })
            .set_anchor(ui::AnchorLeft | ui::AnchorTop | ui::AnchorRight);
        statusLine_.set_bounds({ 0, 0, size.width, 1 }).set_dock(ui::Dock::Bottom);
        statusLine_.set_background(&ui::Theme::divider);

        const int bodyHeight = size.height - t.toolbarHeight - t.statusHeight - 1;
        sidebar_.set_bounds({ 0, 0, t.sidebarWidth, bodyHeight }).set_dock(ui::Dock::Left);
        sidebar_.set_background(&ui::Theme::panel);
        placesLabel_.set_font(&t.fontLabel()).set_color(&ui::Theme::textDim).set_bounds({ 16, 12, t.sidebarWidth - 32, 20 });
        disksLabel_.set_font(&t.fontLabel()).set_color(&ui::Theme::textDim);
        places_.set_sidebar(true);
        disks_.set_sidebar(true);
        sidebarLine_.set_bounds({ 0, 0, 1, bodyHeight }).set_dock(ui::Dock::Left);
        sidebarLine_.set_background(&ui::Theme::divider);

        content_.set_dock(ui::Dock::Fill);
        header_.set_bounds({ 0, 0, size.width, 33 }).set_dock(ui::Dock::Top);
        list_.set_dock(ui::Dock::Fill);

        back_.on_click = [this] { go_back(); };
        forward_.on_click = [this] { go_forward(); };
        up_.on_click = [this] { open_parent(); };
        system_.on_click = [this] {
            toggle_system_folders();
            list_.focus();   // a toolbar button does not keep the focus
        };
        crumbs_.on_navigate = [this](const char* path) { navigate(path); };
        search_.on_change = [this](const char*) { apply_filter(nullptr); };
        search_.on_enter = [this](const char*) { list_.focus(); };
        list_.row_text = [this](int row) -> const char* { return gEntries[visible_[row]].dir.name; };
        list_.draw_row = [this](ui::Canvas& canvas, int row, const ui::Rect& rect, bool selected) {
            draw_entry(canvas, row, rect, selected);
        };
        list_.on_activate = [this](int row) { open_entry(row); };
        list_.on_select = [this](int) { show_status(); };
        places_.row_text = [this](int row) -> const char* { return placeNames_[row]; };
        places_.draw_row = [this](ui::Canvas& canvas, int row, const ui::Rect& rect, bool selected) {
            draw_place(canvas, row, rect, selected);
        };
        places_.on_activate = [this](int row) { open_place(row); };
        places_.on_select = [this](int row) {
            if (places_.focused()) {
                open_place(row);
            }
        };
        disks_.row_text = [this](int row) -> const char* { return diskNames_[row]; };
        disks_.draw_row = [this](ui::Canvas& canvas, int row, const ui::Rect& rect, bool selected) {
            draw_disk(canvas, row, rect, selected);
        };
        disks_.on_activate = [this](int row) { open_disk(row); };
        disks_.on_select = [this](int row) {
            if (disks_.focused()) {
                open_disk(row);
            }
        };

        load_places();
        load_disks();
        load_mounts();
        layout_sidebar(bodyHeight);
        if (gStartFolder[0] != '\0') {
            // Asked for a folder (the start menu's "Open file location"):
            // there, with the file selected when one was named.
            copy_string(currentPath_, sizeof(currentPath_), gStartFolder);
            load_directory(gStartSelect[0] != '\0' ? gStartSelect : nullptr);
        } else {
            if (const char* home = home_dir(); home && is_directory(home)) {
                copy_string(currentPath_, sizeof(currentPath_), home);
            }
            load_directory();
        }
        list_.focus();
    }

    void on_paint(ui::Canvas& canvas, const ui::Rect& dirty) override {
        canvas.fill(dirty, ui::theme().window);
    }

    bool on_key_down(const ui::KeyEvent& key) override {
        if (key.ctrl() && key.key == std::KeyF) {
            search_.focus();
            search_.select_all();
            return true;
        }
        if (key.ctrl() && key.key == std::KeyH) {
            toggle_system_folders();
            return true;
        }
        if (key.ctrl()) {
            return false;
        }
        if (key.alt()) {
            if (key.key == std::KeyUp) {
                open_parent();
                return true;
            }
            if (key.key == std::KeyLeft) {
                go_back();
                return true;
            }
            if (key.key == std::KeyRight) {
                go_forward();
                return true;
            }
            return false;
        }
        switch (key.key) {
        case std::KeyBackspace:
            open_parent();
            return true;
        case std::KeyF5:
            load_directory(selected_name());
            return true;
        case std::KeyEscape:
            if (search_.text()[0] != '\0') {
                search_.set_text("");
                apply_filter(nullptr);
                list_.focus();
            } else {
                close();
            }
            return true;
        default:
            return false;
        }
    }

    void load_icons() {
        const ui::Theme& t = ui::theme();
        load_icon(folderIcon_, "folder", kIconSize, t.kindFolder);
        load_icon(programIcon_, "app", kIconSize, t.kindProgram);
        load_icon(fileIcon_, "file", kIconSize, t.kindFile);
        // Sidebar icons: strong ink, the selected one in the deep accent.
        static const char* const kPlaceIcons[kPlaceKinds] = { "home", "file", "download", "image", "headphones",
                                                              "monitor", "folder", "hard-drive" };
        const ui::Color rest = t.color("text/strong", t.text);
        const ui::Color on = t.color("accent/soft-text", t.accent);
        for (int i = 0; i < kPlaceKinds; ++i) {
            load_icon(placeIcons_[i], kPlaceIcons[i], kIconSize, rest);
            load_icon(placeIconsSelected_[i], kPlaceIcons[i], kIconSize, on);
        }
        load_icon(diskIcon_, "hard-drive", kIconSize, rest);
        load_icon(diskIconSelected_, "hard-drive", kIconSize, on);
        load_icon(backIcon_, "back", kIconSize, t.text);
        load_icon(backIconOff_, "back", kIconSize, t.textDisabled);
        load_icon(forwardIcon_, "forward", kIconSize, t.text);
        load_icon(forwardIconOff_, "forward", kIconSize, t.textDisabled);
        load_icon(upIcon_, "up", kIconSize, t.text);
        load_icon(upIconOff_, "up", kIconSize, t.textDisabled);
        load_icon(searchIcon_, "search", kIconSize, t.textDim);
        load_icon(chevronIcon_, "chevron", kIconSize, t.textDim);
        load_icon(rootIcon_, "hard-drive", kIconSize, t.textDim);
        load_icon(shownIcon_, "eye", kIconSize, t.accent);
        load_icon(hiddenIcon_, "eye-off", kIconSize, t.text);
    }

    // Light/dark changed: the icons again, and the folder's (its bundles'
    // icons are tinted as they are listed).
    void on_theme_changed() override {
        load_icons();
        load_directory(selected_name());
    }

    // Shows or hides the Unix directories at the root and in Places.
    void toggle_system_folders() {
        showSystem_ = !showSystem_;
        system_.set_icon(showSystem_ ? &shownIcon_ : &hiddenIcon_);
        load_places();
        layout_sidebar(sidebar_.bounds().height);
        load_directory(selected_name());
        set_message(showSystem_ ? "System folders shown (Ctrl+H hides them)" : "System folders hidden (Ctrl+H shows them)",
                    false);
    }

    // A bundle's own icon (its line icon in the program colour), cached for
    // this folder's listing; -1 without one.
    int load_bundle_icon(const ui::AppManifest& manifest) {
        if (manifest.icon[0] == '\0' || bundleIconCount_ >= kMaxBundleIcons) {
            return -1;
        }
        ui::Image& image = bundleIcons_[bundleIconCount_];
        if (!image.load_svg(manifest.icon, kIconSize, kIconSize)) {
            return -1;
        }
        image.tint(ui::theme().kindProgram);
        return bundleIconCount_++;
    }

    void draw_entry(ui::Canvas& canvas, int row, const ui::Rect& rect, bool selected) {
        const ui::Theme& t = ui::theme();
        const BrowserEntry& entry = gEntries[visible_[row]];
        const ui::Image& icon = entry.icon >= 0 ? bundleIcons_[entry.icon]
                              : entry.bundle ? programIcon_
                              : entry.dir.type == std::FileType::Directory ? folderIcon_
                              : entry.executable ? programIcon_ : fileIcon_;
        if (icon.valid()) {
            canvas.image(icon, ui::Point { rect.x + 16, rect.y + (rect.height - kIconSize) / 2 });
        }
        // Columns from the list's width less the scroll bar, as the header
        // has them, whether the bar shows or not.
        const int right = list_.bounds().width - t.scrollBarWidth;
        canvas.text({ kNameX, rect.y, right - kKindColumn - kNameX - 12, rect.height }, entry.dir.name,
                    selected ? t.fontMedium() : t.font(), selected ? t.selectionText : t.text,
                    ui::AlignLeft | ui::AlignMiddle);
        canvas.text({ right - kKindColumn, rect.y, 110, rect.height }, kind_of(entry), t.font(), t.textDim,
                    ui::AlignLeft | ui::AlignMiddle);
        char modified[32];
        format_modified(entry.modified, modified, sizeof(modified));
        canvas.text({ right - kModifiedColumn, rect.y, 140, rect.height }, modified, t.font(), t.textDim,
                    ui::AlignLeft | ui::AlignMiddle);
        char size[24];
        format_size(entry, size, sizeof(size));
        canvas.text({ right - kSizeRight - 100, rect.y, 100, rect.height }, size, t.font(), t.textDim,
                    ui::AlignRight | ui::AlignMiddle);
    }

    void draw_place(ui::Canvas& canvas, int row, const ui::Rect& rect, bool selected) {
        const int kind = placeKinds_[row];
        draw_side_row(canvas, rect, selected ? placeIconsSelected_[kind] : placeIcons_[kind], placeNames_[row], selected);
    }

    void draw_disk(ui::Canvas& canvas, int row, const ui::Rect& rect, bool selected) {
        draw_side_row(canvas, rect, selected ? diskIconSelected_ : diskIcon_, diskNames_[row], selected);
    }

    static void draw_side_row(ui::Canvas& canvas, const ui::Rect& rect, const ui::Image& icon, const char* name,
                              bool selected) {
        const ui::Theme& t = ui::theme();
        if (icon.valid()) {
            canvas.image(icon, ui::Point { rect.x + 16, rect.y + (rect.height - icon.height()) / 2 });
        }
        canvas.text({ rect.x + 40, rect.y, rect.width - 48, rect.height }, name,
                    selected ? t.fontMedium() : t.font(), selected ? t.text : t.color("text/strong", t.text),
                    ui::AlignLeft | ui::AlignMiddle);
    }

    // ---- places ----------------------------------------------------------------

    static const char* home_dir() {
        const char* home = getenv("HOME");
        return home && home[0] == '/' && home[1] != '\0' ? home : nullptr;
    }

    static bool is_directory(const char* path) {
        std::Stat st = {};
        return std::stat(path, &st) != fail && (st.st_mode & 0170000) == 0040000;
    }

    void add_place(const char* name, const char* path, int kind) {
        if (placeCount_ >= kMaxPlaces) {
            return;
        }
        copy_string(placeNames_[placeCount_], sizeof(placeNames_[0]), name);
        copy_string(placePaths_[placeCount_], sizeof(placePaths_[0]), path);
        placeKinds_[placeCount_] = kind;
        ++placeCount_;
    }

    void load_places() {
        placeCount_ = 0;
        if (const char* home = home_dir()) {
            add_place("Home", home, PlaceHome);
            static const struct { const char* name; int kind; } kUsual[] = {
                { "Desktop", PlaceDesktop }, { "Documents", PlaceDocuments }, { "Downloads", PlaceDownloads },
                { "Pictures", PlacePictures }, { "Music", PlaceMusic }, { "Videos", PlaceFolder },
            };
            for (const auto& usual : kUsual) {
                char path[256] = {};
                copy_string(path, sizeof(path), home);
                append_text(path, sizeof(path), "/");
                append_text(path, sizeof(path), usual.name);
                if (is_directory(path)) {
                    add_place(usual.name, path, usual.kind);
                }
            }
        }
        add_place("Root", "/", PlaceRoot);
        if (showSystem_) {
            // The folders at the root, by name.
            const int first = placeCount_;
            const std::uint64_t found = std::readdir("/", gDirScratch, kMaxEntries);
            for (std::uint64_t i = 0; found != fail && i < found && placeCount_ < kMaxPlaces; ++i) {
                const std::DirEntry& dir = gDirScratch[i];
                if (dir.type != std::FileType::Directory || dir.name[0] == '.') {
                    continue;
                }
                char path[256] = "/";
                append_text(path, sizeof(path), dir.name);
                add_place(dir.name, path, PlaceFolder);
            }
            for (int i = first + 1; i < placeCount_; ++i) {
                for (int j = i; j > first && compare_names(placeNames_[j], placeNames_[j - 1]) < 0; --j) {
                    char name[64];
                    char path[256];
                    copy_string(name, sizeof(name), placeNames_[j]);
                    copy_string(path, sizeof(path), placePaths_[j]);
                    copy_string(placeNames_[j], sizeof(name), placeNames_[j - 1]);
                    copy_string(placePaths_[j], sizeof(path), placePaths_[j - 1]);
                    copy_string(placeNames_[j - 1], sizeof(name), name);
                    copy_string(placePaths_[j - 1], sizeof(path), path);
                }
            }
        }
        places_.set_count(placeCount_);
    }

    // The disks: one per mount under /XTDrives (the other partitions, read-only).
    void load_disks() {
        diskCount_ = 0;
        const std::uint64_t found = std::readdir(INSTANTOS_XTDRIVES_DIR, gDirScratch, kMaxEntries);
        for (std::uint64_t i = 0; found != fail && i < found && diskCount_ < kMaxDisks; ++i) {
            const std::DirEntry& dir = gDirScratch[i];
            if (dir.name[0] == '.') {
                continue;
            }
            copy_string(diskNames_[diskCount_++], sizeof(diskNames_[0]), dir.name);
        }
        for (int i = 1; i < diskCount_; ++i) {
            for (int j = i; j > 0 && compare_names(diskNames_[j], diskNames_[j - 1]) < 0; --j) {
                char temp[64];
                copy_string(temp, sizeof(temp), diskNames_[j]);
                copy_string(diskNames_[j], sizeof(temp), diskNames_[j - 1]);
                copy_string(diskNames_[j - 1], sizeof(temp), temp);
            }
        }
        disks_.set_count(diskCount_);
    }

    // The mount points of /etc/mtab ("SOURCE DIR TYPE OPTS 0 0" lines) and
    // whether each is read-only.
    void load_mounts() {
        mountCount_ = 0;
        static char text[4096];
        const std::FileHandle file = std::open("/etc/mtab");
        if (file == fail) {
            return;
        }
        std::uint64_t length = 0;
        while (length + 1 < sizeof(text)) {
            const std::uint64_t got = std::read(file, text + length, sizeof(text) - 1 - length);
            if (got == fail || got == 0) {
                break;
            }
            length += got;
        }
        std::close(file);
        text[length] = '\0';
        const char* line = text;
        while (*line != '\0' && mountCount_ < kMaxMounts) {
            const char* end = line;
            while (*end != '\0' && *end != '\n') {
                ++end;
            }
            char fields[4][64] = {};
            int field = 0;
            const char* c = line;
            while (c < end && field < 4) {
                while (c < end && (*c == ' ' || *c == '\t')) {
                    ++c;
                }
                std::size_t n = 0;
                while (c < end && *c != ' ' && *c != '\t') {
                    if (n + 1 < sizeof(fields[0])) {
                        fields[field][n++] = *c;
                    }
                    ++c;
                }
                if (n > 0) {
                    ++field;
                }
            }
            if (field == 4 && fields[1][0] == '/') {
                copy_string(mountDirs_[mountCount_], sizeof(mountDirs_[0]), fields[1]);
                // OPTS is a comma list; "ro" anywhere in it.
                bool ro = false;
                for (const char* o = fields[3]; *o != '\0';) {
                    ro = ro || (o[0] == 'r' && o[1] == 'o' && (o[2] == ',' || o[2] == '\0'));
                    while (*o != '\0' && *o != ',') {
                        ++o;
                    }
                    if (*o == ',') {
                        ++o;
                    }
                }
                mountReadOnly_[mountCount_++] = ro;
            }
            line = *end == '\n' ? end + 1 : end;
        }
    }

    // Whether currentPath_ is on a read-only mount: the one with the longest
    // mount point that holds it.
    bool current_read_only() const {
        std::size_t best = 0;
        bool ro = false;
        for (int i = 0; i < mountCount_; ++i) {
            const char* dir = mountDirs_[i];
            const std::size_t n = std::strlen(dir);
            const bool holds = path_is_root(dir) ||
                               (std::strncmp(currentPath_, dir, n) == 0 &&
                                (currentPath_[n] == '\0' || currentPath_[n] == '/'));
            if (holds && n >= best) {
                best = n;
                ro = mountReadOnly_[i];
            }
        }
        return ro;
    }

    // Places sized to its rows, then the DISKS section taking the rest; or
    // Places alone when there are no disks.
    void layout_sidebar(int bodyHeight) {
        const ui::Theme& t = ui::theme();
        const int placesTop = 34;
        const bool haveDisks = diskCount_ > 0;
        disksLabel_.set_visible(haveDisks);
        disks_.set_visible(haveDisks);
        if (!haveDisks) {
            places_.set_bounds({ 0, placesTop, t.sidebarWidth, bodyHeight - placesTop }).set_anchor(ui::AnchorAll);
            return;
        }
        const int labelBlock = 16 + 24;   // the gap above DISKS, the label and its gap
        const int disksWanted = diskCount_ * t.rowHeight + 2;
        const int disksMin = (diskCount_ < 3 ? diskCount_ : 3) * t.rowHeight + 2;
        const int placesWanted = placeCount_ * t.rowHeight + 2;
        int placesHeight = bodyHeight - placesTop - labelBlock - (disksWanted < disksMin ? disksWanted : disksMin);
        if (placesHeight > placesWanted) {
            placesHeight = placesWanted;
        }
        if (placesHeight < 2 * t.rowHeight + 2) {
            placesHeight = 2 * t.rowHeight + 2;
        }
        places_.set_bounds({ 0, placesTop, t.sidebarWidth, placesHeight })
            .set_anchor(ui::AnchorLeft | ui::AnchorTop | ui::AnchorRight);
        const int labelTop = placesTop + placesHeight + 16;
        disksLabel_.set_bounds({ 16, labelTop, t.sidebarWidth - 32, 20 });
        const int disksTop = labelTop + 24;
        disks_.set_bounds({ 0, disksTop, t.sidebarWidth, bodyHeight - disksTop }).set_anchor(ui::AnchorAll);
    }

    // The place the current folder is in: the disk it is on, else its first
    // component, or Root.
    void sync_place() {
        for (int i = 0; i < diskCount_; ++i) {
            char dir[96] = INSTANTOS_XTDRIVES_DIR "/";
            append_text(dir, sizeof(dir), diskNames_[i]);
            const std::size_t n = std::strlen(dir);
            if (std::strncmp(currentPath_, dir, n) == 0 && (currentPath_[n] == '\0' || currentPath_[n] == '/')) {
                places_.clear_selection();
                disks_.set_selected(i);
                return;
            }
        }
        disks_.clear_selection();
        // The place whose folder holds this one most closely (Root at the
        // least).
        int match = -1;
        std::size_t best = 0;
        for (int i = 0; i < placeCount_; ++i) {
            const char* path = placePaths_[i];
            const std::size_t n = std::strlen(path);
            const bool root = n == 1 && path[0] == '/';
            const bool holds = root || (std::strncmp(currentPath_, path, n) == 0 &&
                                        (currentPath_[n] == '\0' || currentPath_[n] == '/'));
            if (holds && (match < 0 || n > best)) {
                match = i;
                best = n;
            }
        }
        if (match >= 0) {
            places_.set_selected(match);
        } else {
            places_.clear_selection();
        }
    }

    void open_place(int row) {
        if (row < 0 || row >= placeCount_) {
            return;
        }
        navigate(placePaths_[row]);
    }

    void open_disk(int row) {
        if (row < 0 || row >= diskCount_) {
            return;
        }
        char path[96] = INSTANTOS_XTDRIVES_DIR "/";
        append_text(path, sizeof(path), diskNames_[row]);
        navigate(path);
    }

    // ---- folders ---------------------------------------------------------------

    const char* selected_name() const {
        const int row = list_.selected();
        return row >= 0 && static_cast<std::uint32_t>(row) < visibleCount_ ? gEntries[visible_[row]].dir.name : nullptr;
    }

    static void push(char stack[][256], int& count, const char* path) {
        if (count == kHistory) {
            for (int i = 1; i < kHistory; ++i) {
                copy_string(stack[i - 1], 256, stack[i]);
            }
            --count;
        }
        copy_string(stack[count++], 256, path);
    }

    // Opens `path`, remembering where we were for Back.
    void navigate(const char* path, const char* select = nullptr) {
        if (std::strcmp(path, currentPath_) == 0) {
            return;
        }
        push(backStack_, backCount_, currentPath_);
        forwardCount_ = 0;
        copy_string(currentPath_, sizeof(currentPath_), path);
        search_.set_text("");
        load_directory(select);
    }

    void go_back() {
        if (backCount_ == 0) {
            return;
        }
        push(forwardStack_, forwardCount_, currentPath_);
        copy_string(currentPath_, sizeof(currentPath_), backStack_[--backCount_]);
        search_.set_text("");
        load_directory();
        list_.focus();
    }

    void go_forward() {
        if (forwardCount_ == 0) {
            return;
        }
        push(backStack_, backCount_, currentPath_);
        copy_string(currentPath_, sizeof(currentPath_), forwardStack_[--forwardCount_]);
        search_.set_text("");
        load_directory();
        list_.focus();
    }

    void open_parent() {
        if (path_is_root(currentPath_)) {
            return;
        }
        const char* name = currentPath_;
        for (const char* c = currentPath_; *c != '\0'; ++c) {
            if (*c == '/') {
                name = c + 1;
            }
        }
        char left[256];
        copy_string(left, sizeof(left), name);
        char parent[256];
        build_parent_path(currentPath_, parent, sizeof(parent));
        navigate(parent, left);
        list_.focus();   // a toolbar button does not keep the focus
    }

    // Rereads currentPath_, selecting `select` when it is there.
    void load_directory(const char* select = nullptr) {
        char keep[256] = {};
        if (select) {
            copy_string(keep, sizeof(keep), select);
        }
        crumbs_.set_path(currentPath_);
        {
            // "Search Documents": the folder's own name ("Root" at /).
            const char* name = currentPath_;
            for (const char* p = currentPath_; *p; ++p) {
                if (*p == '/' && p[1]) {
                    name = p + 1;
                }
            }
            char placeholder[80] = "Search ";
            append_text(placeholder, sizeof(placeholder), path_is_root(currentPath_) ? "Root" : name);
            search_.set_placeholder(placeholder);
        }
        readOnly_ = current_read_only();
        message_[0] = '\0';
        count_ = 0;
        bundleIconCount_ = 0;
        hiddenCount_ = 0;
        const bool atRoot = path_is_root(currentPath_);
        const std::uint64_t found = std::readdir(currentPath_, gDirScratch, kMaxEntries);
        for (std::uint64_t index = 0; found != fail && index < found && count_ < kMaxEntries; ++index) {
            const std::DirEntry& dir = gDirScratch[index];
            if (std::strcmp(dir.name, ".") == 0 || std::strcmp(dir.name, "..") == 0) {
                continue;
            }
            // The root shows Apps, System, Users, XTDrives and your files;
            // dot files are hidden everywhere until system folders are shown.
            if (!showSystem_ && (dir.name[0] == '.' || (atRoot && is_system_folder(dir.name)))) {
                ++hiddenCount_;
                continue;
            }
            BrowserEntry& entry = gEntries[count_++];
            entry.dir = dir;
            entry.executable = dir.type == std::FileType::Regular && is_launchable_name(dir.name);
            entry.bundle = false;
            entry.icon = -1;
            entry.size = 0;
            entry.modified = 0;
            char path[256];
            build_child_path(currentPath_, dir.name, path, sizeof(path));
            std::Stat stat = {};
            if (std::stat(path, &stat) != fail) {
                entry.modified = stat.st_mtime;
                if (dir.type == std::FileType::Regular) {
                    entry.size = static_cast<std::uint64_t>(stat.st_size);
                }
            }
            if (dir.type == std::FileType::Regular) {
            } else if (dir.type == std::FileType::Directory && ui::is_bundle(path)) {
                static ui::AppManifest manifest;
                entry.bundle = true;
                if (manifest.load(path)) {
                    entry.icon = load_bundle_icon(manifest);
                }
            }
        }
        sort_entries(gEntries, count_);
        apply_filter(keep);
        if (found == fail) {
            set_message("Cannot read this folder", true);
        }
        back_.set_enabled(backCount_ > 0);
        forward_.set_enabled(forwardCount_ > 0);
        up_.set_enabled(!path_is_root(currentPath_));
        sync_place();
    }

    // Shows the entries whose name contains the search text, selecting
    // `select`, or (null) what is selected now, when it is shown.
    void apply_filter(const char* select) {
        char keep[256] = {};
        const char* previous = select ? select : selected_name();
        if (previous) {
            copy_string(keep, sizeof(keep), previous);
        }
        visibleCount_ = 0;
        int selected = -1;
        for (std::uint32_t i = 0; i < count_; ++i) {
            if (!contains_folded(gEntries[i].dir.name, search_.text())) {
                continue;
            }
            if (keep[0] != '\0' && selected < 0 && std::strcmp(gEntries[i].dir.name, keep) == 0) {
                selected = static_cast<int>(visibleCount_);
            }
            visible_[visibleCount_++] = i;
        }
        if (selected < 0 && visibleCount_ > 0) {
            selected = 0;
        }
        list_.set_count(static_cast<int>(visibleCount_));
        list_.set_selected(selected);
        list_.ensure_visible(selected);
        list_.invalidate();
        show_status();
    }

    void set_message(const char* text, bool error) {
        copy_string(message_, sizeof(message_), text);
        messageIsError_ = error;
        show_status();
    }

    // "36 items  ·  backgrounds selected", or the last message.
    void show_status() {
        const ui::Theme& t = ui::theme();
        if (message_[0] != '\0') {
            status_.set_text(message_).set_color(messageIsError_ ? &ui::Theme::danger : &ui::Theme::textDim);
            message_[0] = '\0';   // until the next change
            return;
        }
        char line[200] = {};
        if (count_ == 0) {
            append_text(line, sizeof(line), "Empty folder");
        } else {
            if (visibleCount_ != count_) {
                append_uint(line, sizeof(line), visibleCount_);
                append_text(line, sizeof(line), " of ");
            }
            append_uint(line, sizeof(line), count_);
            append_text(line, sizeof(line), count_ == 1 ? " item" : " items");
            if (const char* name = selected_name()) {
                append_text(line, sizeof(line), " \xC2\xB7 ");
                append_text(line, sizeof(line), name);
                append_text(line, sizeof(line), " selected");
            }
        }
        if (readOnly_) {
            append_text(line, sizeof(line), " \xC2\xB7 read-only");
        }
        if (hiddenCount_ > 0) {
            append_text(line, sizeof(line), " \xC2\xB7 ");
            append_uint(line, sizeof(line), hiddenCount_);
            append_text(line, sizeof(line), " hidden");
        }
        status_.set_text(line).set_color(&ui::Theme::textDim);
    }

    void open_entry(int row) {
        if (row < 0 || static_cast<std::uint32_t>(row) >= visibleCount_) {
            return;
        }
        const BrowserEntry& entry = gEntries[visible_[row]];
        char target[256];
        build_child_path(currentPath_, entry.dir.name, target, sizeof(target));

        if (entry.bundle) {
            open_bundle(target, entry.dir.name);
            return;
        }
        if (entry.dir.type == std::FileType::Directory) {
            navigate(target);
            return;
        }
        if (!entry.executable) {
            // Other files open in Notepad (it refuses ones that are not text).
            static ui::AppManifest notepad;
            const char* program = ui::find_app("Notepad", notepad) ? notepad.launch : "/bin/notepad";
            const char* const argv[] = { program, target, nullptr };
            if (std::spawn(program, argv) == fail) {
                set_message("Could not start Notepad", true);
                return;
            }
            char line[160] = {};
            append_text(line, sizeof(line), "Opened ");
            append_text(line, sizeof(line), entry.dir.name);
            append_text(line, sizeof(line), " in Notepad");
            set_message(line, false);
            return;
        }
        const std::uint64_t pid = std::spawn(target);
        if (pid == fail) {
            set_message("Could not start it", true);
            return;
        }
        char line[160] = {};
        append_text(line, sizeof(line), "Started ");
        append_text(line, sizeof(line), entry.dir.name);
        set_message(line, false);
    }

    // Starts the app of the bundle folder `path` (its app.json's "launch").
    void open_bundle(const char* path, const char* folder) {
        static ui::AppManifest manifest;
        char line[200] = {};
        if (!manifest.load(path)) {
            append_text(line, sizeof(line), folder);
            append_text(line, sizeof(line), ": ");
            append_text(line, sizeof(line), manifest.error);
            set_message(line, true);
            return;
        }
        const char* const argv[] = { manifest.launch, nullptr };
        if (std::spawn(manifest.launch, argv) == fail) {
            append_text(line, sizeof(line), "Could not start ");
            append_text(line, sizeof(line), manifest.name);
            set_message(line, true);
            return;
        }
        append_text(line, sizeof(line), "Started ");
        append_text(line, sizeof(line), manifest.name);
        set_message(line, false);
    }
};
}

// files.app [PATH]: starts in PATH, or in the folder of the file PATH with
// that file selected.
int main(int argc, char** argv) {
    if (argc > 1 && argv[1] && argv[1][0] == '/') {
        std::Stat st = {};
        const bool folder = std::stat(argv[1], &st) != fail && (st.st_mode & 0170000) == 0040000;
        if (folder) {
            copy_string(gStartFolder, sizeof(gStartFolder), argv[1]);
        } else {
            const char* slash = argv[1];
            for (const char* p = argv[1]; *p; ++p) {
                if (*p == '/') slash = p;
            }
            const std::size_t length = static_cast<std::size_t>(slash - argv[1]);
            if (length == 0) {
                copy_string(gStartFolder, sizeof(gStartFolder), "/");
            } else if (length < sizeof(gStartFolder)) {
                std::memcpy(gStartFolder, argv[1], length);
                gStartFolder[length] = '\0';
            }
            copy_string(gStartSelect, sizeof(gStartSelect), slash + 1);
        }
    }
    return ui::run<FileBrowser>({ .width = 820, .height = 540, .title = "Files" });
}
