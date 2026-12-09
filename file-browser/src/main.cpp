#include <cstdint.hpp>
#include <cstring.hpp>
#include <instantos/paths.h>
#include <stdlib.h>
#include <syscall.hpp>
#include <time.hpp>
#include <fcntl.h>
#include <instantos/clipboard.h>
#include <ui/dialogs.hpp>
#include <ui/shadow.hpp>
#include <instantos/settings.h>
#include <timezone.hpp>
#include <ui/app.hpp>
#include <ui/menu.hpp>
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
    char full[256];           // its path in Recent and Starred (else empty: the folder's)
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

bool is_image_name(const char* name) {
    const char* ext = extension_of(name);
    return equals_folded(ext, "png") || equals_folded(ext, "jpg") || equals_folded(ext, "jpeg");
}

// What the preview calls it: "JPEG image", "Text document" ...
const char* kind_label(const BrowserEntry& entry) {
    const char* ext = extension_of(entry.dir.name);
    if (entry.bundle) return "Application";
    if (entry.dir.type == std::FileType::Directory) return "Folder";
    if (equals_folded(ext, "jpg") || equals_folded(ext, "jpeg")) return "JPEG image";
    if (equals_folded(ext, "png")) return "PNG image";
    if (equals_folded(ext, "svg")) return "SVG image";
    if (equals_folded(ext, "txt") || equals_folded(ext, "md")) return "Text document";
    if (equals_folded(ext, "c") || equals_folded(ext, "h") || equals_folded(ext, "cpp")) return "Source code";
    if (equals_folded(ext, "ttf") || equals_folded(ext, "otf")) return "Font";
    if (entry.executable) return "Program";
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

// Recent and Starred are lists, not folders: their entries carry their path.
void entry_path(const char* folder, const BrowserEntry& entry, char* out, std::size_t size) {
    if (entry.full[0]) {
        copy_string(out, size, entry.full);
        return;
    }
    build_child_path(folder, entry.dir.name, out, size);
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

// The path bar (Figma Apps 01 "Path"): the subtle field, the house and the
// home folder's name (or the drive and "System" outside it), the folders in
// Medium 13 between 14 px chevrons, the last one in the strong ink.
class Breadcrumb : public ui::Control {
public:
    using Control::Control;
    ui::Callback<void(const char*)> on_navigate;
    const ui::Image* chevron = nullptr;
    const ui::Image* root = nullptr;    // the drive, before "System"
    const ui::Image* house = nullptr;   // before the home folder

    void set_path(const char* path, const char* home) {
        copy_string(path_, sizeof(path_), path);
        copy_string(home_, sizeof(home_), home ? home : "");
        invalidate();
    }

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const ui::Rect all = { 0, 0, bounds().width, bounds().height };
        canvas.fill_rounded(all, 8, t.subtle);
        Segment segments[kMaxSegments];
        const int count = layout(segments);
        const ui::Image* lead = homeLed_ ? house : root;
        if (lead && lead->valid()) canvas.image(*lead, ui::Point { 10, (all.height - lead->height()) / 2 });
        for (int i = 0; i < count; ++i) {
            const Segment& s = segments[i];
            const bool last = i == count - 1;
            if (i > 0 && chevron && chevron->valid()) {
                canvas.image(*chevron, ui::Point { s.rect.x - 6 - chevron->width(), (all.height - chevron->height()) / 2 });
            }
            canvas.text(s.rect, s.name, t.fontMedium(), last ? t.text : t.textDim, ui::AlignLeft | ui::AlignMiddle);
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

    int layout(Segment* segments) {
        const ui::Theme& t = ui::theme();
        const int chevronWidth = chevron && chevron->valid() ? chevron->width() : 14;
        int count = 0;
        int x = 30;
        auto add = [&](const char* name, const char* path) {
            if (count == kMaxSegments) {
                return;
            }
            Segment& s = segments[count++];
            copy_string(s.name, sizeof(s.name), name);
            copy_string(s.path, sizeof(s.path), path);
            const int width = t.fontMedium().width(s.name);
            s.rect = { x, 0, width, bounds().height };
            x += width + 6 + chevronWidth + 6;
        };
        if (path_[0] == ':') {   // Recent, Starred
            homeLed_ = true;
            add(path_[1] == 'r' ? "Recent" : "Starred", path_);
            return count;
        }
        // Under the home folder: from it ("maya"), else from the root.
        const std::size_t hn = std::strlen(home_);
        homeLed_ = hn > 1 && std::strncmp(path_, home_, hn) == 0 && (path_[hn] == '\0' || path_[hn] == '/');
        char path[256] = "/";
        const char* p = path_;
        if (homeLed_) {
            const char* base = home_;
            for (const char* c = home_; *c; ++c) {
                if (*c == '/' && c[1]) base = c + 1;
            }
            add(base, home_);
            copy_string(path, sizeof(path), home_);
            p = path_ + hn;
        } else {
            add("System", "/");
        }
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
            add(name, path);
        }
        return count;
    }

    char path_[256] = "/";
    char home_[256] = {};
    bool homeLed_ = false;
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

// The sidebar (Figma Apps 01 "Sidebar"): section labels (SemiBold 12, dim)
// and 32 px rows 2 apart, the chosen one on the accent's soft colour with
// its icon in the deep accent and its name in SemiBold.
class SideNav : public ui::Control {
public:
    using Control::Control;
    static constexpr int kMax = 32;
    struct Item {
        bool section;
        char name[64];
        char path[256];
        char badge[12];
        const ui::Image* icon;
        const ui::Image* iconOn;
        int id;          // what it is to the window (a place, a drive, Recent ...)
    };
    void clear() {
        count_ = 0;
        selected_ = -1;
        invalidate();
    }
    Item* add_section(const char* name) {
        if (count_ >= kMax) return nullptr;
        Item& it = items_[count_++];
        it = {};
        it.section = true;
        copy_string(it.name, sizeof(it.name), name);
        return &it;
    }
    Item* add(const char* name, const char* path, const ui::Image* icon, const ui::Image* iconOn, int id) {
        if (count_ >= kMax) return nullptr;
        Item& it = items_[count_++];
        it = {};
        copy_string(it.name, sizeof(it.name), name);
        copy_string(it.path, sizeof(it.path), path);
        it.icon = icon;
        it.iconOn = iconOn;
        it.id = id;
        return &it;
    }
    int count() const { return count_; }
    const Item& item(int i) const { return items_[i]; }
    void set_selected(int i) {
        if (i != selected_) {
            selected_ = i;
            invalidate();
        }
    }
    int selected() const { return selected_; }
    ui::Callback<void(int)> on_open;

protected:
    int row_top(int i) const {
        // Sections: 32 tall (the label 10 down); after a row group 6 more.
        int y = 12;
        for (int k = 0; k < i; ++k) {
            if (items_[k].section) y += 34;
            else y += 34;
            if (k + 1 < count_ && items_[k + 1].section && !items_[k].section) y += 30;
        }
        return y;
    }
    int at(int y) const {
        for (int i = 0; i < count_; ++i) {
            if (items_[i].section) continue;
            const int t = row_top(i);
            if (y >= t && y < t + 32) return i;
        }
        return -1;
    }
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        for (int i = 0; i < count_; ++i) {
            const Item& it = items_[i];
            const int y = row_top(i);
            if (it.section) {
                c.text({ 16, y + 10, bounds().width - 32, 16 }, it.name, t.fontLabel(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
                continue;
            }
            const bool on = i == selected_;
            const ui::Rect r = { 8, y, bounds().width - 17, 32 };
            if (on) c.fill_rounded(r, 8, t.accentSoft);
            else if (i == hover_) c.fill_rounded(r, 8, t.controlHover);
            const ui::Image* icon = on && it.iconOn ? it.iconOn : it.icon;
            if (icon && icon->valid()) c.image(*icon, ui::Point { r.x + 8, y + 8 });
            int right = r.right() - 8;
            if (it.badge[0]) {
                const int bw = mono11().width(it.badge);
                c.text({ right - bw, y, bw, 32 }, it.badge, mono11(), t.textDim, ui::AlignRight | ui::AlignMiddle);
                right -= bw + 10;
            }
            c.text({ r.x + 34, y, right - r.x - 34, 32 }, it.name, on ? semi13() : t.font(),
                   on ? t.text : t.color("text/strong", t.text), ui::AlignLeft | ui::AlignMiddle);
        }
    }
    void mouse_move(const ui::MouseEvent& m) override {
        const int h = at(m.y);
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
        const int i = at(m.y);
        if (m.button == ui::MouseLeft && i >= 0 && on_open) on_open(i);
    }

public:
    // SemiBold 13 and JetBrains Mono 11, as the design has them.
    static const ui::Font& semi13() {
        static ui::Font f;
        static bool tried = false;
        if (!tried) {
            tried = true;
            f.load_em(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 13.0f);
        }
        return f.valid() ? f : ui::theme().fontMedium();
    }
    static const ui::Font& mono11() {
        static ui::Font f;
        static bool tried = false;
        if (!tried) {
            tried = true;
            f.load_em(INSTANTOS_FONTS_DIR "JetBrainsMono-Regular.ttf", 11.0f);
        }
        return f.valid() ? f : ui::theme().fontMono();
    }

private:
    Item items_[kMax] = {};
    int count_ = 0;
    int selected_ = -1;
    int hover_ = -1;
};

// List or Grid (Figma's segmented control).
class ViewToggle : public ui::Control {
public:
    using Control::Control;
    bool grid = false;
    ui::Callback<void(bool)> on_change;

protected:
    int split() const { return 2 + ui::theme().fontMedium().width("List") + 24; }
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        c.fill_rounded({ 0, 0, bounds().width, bounds().height }, 8, t.subtle);
        const ui::Rect list = { 2, 2, split() - 2, bounds().height - 4 };
        const ui::Rect tiles = { split(), 2, bounds().width - split() - 2, bounds().height - 4 };
        c.fill_rounded(grid ? tiles : list, 6, t.window);
        c.text(list, "List", t.fontMedium(), grid ? t.color("text/strong", t.text) : t.text, ui::AlignCenter | ui::AlignMiddle);
        c.text(tiles, "Grid", t.fontMedium(), grid ? t.text : t.color("text/strong", t.text), ui::AlignCenter | ui::AlignMiddle);
    }
    void mouse_up(const ui::MouseEvent& m) override {
        if (m.button != ui::MouseLeft) return;
        const bool want = m.x >= split();
        if (want != grid) {
            grid = want;
            invalidate();
            if (on_change) on_change(grid);
        }
    }
};

// Pictures as thumbnails, folders and other files as large icons (Figma
// Apps 01 "Grid"): 146 x 126 items 12 apart, a 134 x 90 picture, the name
// under it; the chosen one on the accent's soft colour with a 2 px ring.
class GridView : public ui::Control {
public:
    using Control::Control;
    static constexpr int kItemW = 146, kItemH = 126, kGap = 12, kPad = 16;
    int count = 0;
    int selected = -1;
    // The window's listing: gEntries through its visible_ indices, in folder.
    const std::uint32_t* visible = nullptr;
    const char* folder = "/";
    const BrowserEntry& entry(int i) const { return gEntries[visible[i]]; }
    void path_of(int i, char* out, std::size_t size) const { entry_path(folder, entry(i), out, size); }
    ui::Callback<void(int)> on_select;
    ui::Callback<void(int)> on_activate;
    const ui::Image* folderIcon = nullptr;
    const ui::Image* fileIcon = nullptr;
    const ui::Image* programIcon = nullptr;

    void reset() {
        scroll_ = 0;
        for (Thumb& t : thumbs_) {
            t.index = -1;
            t.image.reset();
        }
        invalidate();
    }
    void ensure_visible(int i) {
        if (i < 0) return;
        const int cols = columns();
        const int y = kPad + (i / cols) * (kItemH + kGap);
        if (y < scroll_) scroll_ = y - kPad;
        if (y + kItemH > scroll_ + bounds().height) scroll_ = y + kItemH + kPad - bounds().height;
        if (scroll_ < 0) scroll_ = 0;
        invalidate();
    }

protected:
    struct Thumb {
        int index = -1;
        ui::Image image;
        bool failed = false;
    };
    int columns() const {
        const int c = (bounds().width - 2 * kPad + kGap) / (kItemW + kGap);
        return c < 1 ? 1 : c;
    }
    ui::Rect item(int i) const {
        const int cols = columns();
        return { kPad + (i % cols) * (kItemW + kGap), kPad + (i / cols) * (kItemH + kGap) - scroll_, kItemW, kItemH };
    }
    int content_height() const { return kPad * 2 + ((count + columns() - 1) / columns()) * (kItemH + kGap); }
    Thumb* thumb_for(int i) {
        for (Thumb& t : thumbs_) {
            if (t.index == i) return &t;
        }
        // The slot of an item furthest from this one.
        Thumb* victim = &thumbs_[0];
        int far = -1;
        for (Thumb& t : thumbs_) {
            const int d = t.index < 0 ? 1 << 30 : (t.index > i ? t.index - i : i - t.index);
            if (d > far) {
                far = d;
                victim = &t;
            }
        }
        victim->index = i;
        victim->failed = false;
        victim->image.reset();
        char path[256];
        path_of(i, path, sizeof(path));
        if (victim->image.load(path) && victim->image.width() > 0) {
            // Cover 134 x 90.
            const int w = victim->image.width(), h = victim->image.height();
            int tw = 134, th = 134 * h / w;
            if (th < 90) {
                th = 90;
                tw = 90 * w / h;
            }
            victim->image.resize(tw, th);
        } else {
            victim->failed = true;
        }
        return victim;
    }
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        c.fill({ 0, 0, bounds().width, bounds().height }, t.window);
        for (int i = 0; i < count; ++i) {
            const ui::Rect r = item(i);
            if (r.bottom() < 0 || r.y > bounds().height) continue;
            const BrowserEntry& e = entry(i);
            const bool on = i == selected;
            if (on) {
                c.fill_rounded(r, 10, t.accentSoft);
                c.frame(r, t.accent, 2, 10);
            } else if (i == hover_) {
                c.fill_rounded(r, 10, t.controlHover);
            }
            const ui::Rect pic = { r.x + 6, r.y + 6, 134, 90 };
            bool drawn = false;
            if (e.dir.type == std::FileType::Regular && is_image_name(e.dir.name)) {
                Thumb* th = thumb_for(i);
                if (th && !th->failed && th->image.valid()) {
                    ui::Canvas clip = c.clipped(pic);
                    clip.image(th->image, ui::Point { pic.x + (134 - th->image.width()) / 2, pic.y + (90 - th->image.height()) / 2 });
                    // Rounded corners in the item's colour.
                    const ui::Color around = on ? t.accentSoft : i == hover_ ? t.controlHover : t.window;
                    for (int dy = 0; dy < 8; ++dy) {
                        for (int dx = 0; dx < 8; ++dx) {
                            const int xs[2] = { pic.x + dx, pic.right() - 1 - dx };
                            const int ys[2] = { pic.y + dy, pic.bottom() - 1 - dy };
                            for (int x : xs) {
                                for (int y : ys) {
                                    if (!ui::in_rounded_rect(pic, 8, x, y)) c.fill({ x, y, 1, 1 }, around);
                                }
                            }
                        }
                    }
                    drawn = true;
                }
            }
            if (!drawn) {
                c.fill_rounded(pic, 8, t.subtle);
                const ui::Image* icon = e.dir.type == std::FileType::Directory ? folderIcon : e.executable || e.bundle ? programIcon : fileIcon;
                if (icon && icon->valid()) {
                    c.image(*icon, ui::Point { pic.x + (pic.width - icon->width()) / 2, pic.y + (pic.height - icon->height()) / 2 });
                }
            }
            c.text({ r.x + 8, r.y + 104 + (on ? 2 : 0), r.width - 16, 16 }, e.dir.name, t.fontSmallMedium(),
                   on ? t.text : t.color("text/strong", t.text), ui::AlignCenter | ui::AlignMiddle);
        }
    }
    int at(int x, int y) const {
        for (int i = 0; i < count; ++i) {
            if (item(i).contains(x, y)) return i;
        }
        return -1;
    }
    void mouse_move(const ui::MouseEvent& m) override {
        const int h = at(m.x, m.y);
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
        if (m.button != ui::MouseLeft) return;
        focus();
        const int i = at(m.x, m.y);
        if (i < 0) return;
        if (i != selected) {
            selected = i;
            invalidate();
            if (on_select) on_select(i);
        }
        if (m.clicks >= 2 && on_activate) on_activate(i);
    }
    bool wheel(int delta) override {
        const int max = content_height() - bounds().height;
        scroll_ -= delta * 48;
        if (scroll_ > max) scroll_ = max;
        if (scroll_ < 0) scroll_ = 0;
        invalidate();
        return true;
    }
    bool focusable() const override { return true; }
    bool key_down(const ui::KeyEvent& key) override {
        if (count == 0) return false;
        const int cols = columns();
        int to = selected < 0 ? 0 : selected;
        switch (key.key) {
        case std::KeyLeft: to -= 1; break;
        case std::KeyRight: to += 1; break;
        case std::KeyUp: to -= cols; break;
        case std::KeyDown: to += cols; break;
        case std::KeyHome: to = 0; break;
        case std::KeyEnd: to = count - 1; break;
        case std::KeyEnter:
        case std::KeypadEnter:
            if (selected >= 0 && on_activate) on_activate(selected);
            return true;
        default: return false;
        }
        if (to < 0) to = 0;
        if (to >= count) to = count - 1;
        if (to != selected) {
            selected = to;
            ensure_visible(to);
            if (on_select) on_select(to);
        }
        return true;
    }

private:
    Thumb thumbs_[24];
    int scroll_ = 0;
    int hover_ = -1;
};

// The preview pane (Figma Apps 01 "Preview pane"): the picture (or the
// file's icon), its name and kind, Open / Share / more, the details card.
class PreviewPane : public ui::Control {
public:
    explicit PreviewPane(ui::Window* window)
        : ui::Control(window), open_(this, "Open"), share_(this, "Share"), more_(this, "") {
        open_.set_style(ui::Button::Style::Primary);
        more_.set_style(ui::Button::Style::Ghost);
        share_.set_enabled(false);   // nothing to share with yet
    }
    ui::Button open_;
    ui::Button share_;
    ui::Button more_;

    void show(const BrowserEntry* e, const char* path) {
        has_ = e != nullptr;
        picture_.reset();
        rows_ = 0;
        if (e) {
            entry_ = *e;
            copy_string(path_, sizeof(path_), path);
            if (e->dir.type == std::FileType::Regular && is_image_name(e->dir.name) && picture_.load(path)) {
                const int w = picture_.width(), h = picture_.height();
                char dim[32] = {};
                append_uint(dim, sizeof(dim), static_cast<std::uint64_t>(w));
                append_text(dim, sizeof(dim), " \xC3\x97 ");
                append_uint(dim, sizeof(dim), static_cast<std::uint64_t>(h));
                add_row("Dimensions", dim);
                int tw = 248, th = 248 * h / (w ? w : 1);
                if (th < 166) {
                    th = 166;
                    tw = 166 * w / (h ? h : 1);
                }
                picture_.resize(tw, th);
            }
            char size[24] = {};
            format_size(*e, size, sizeof(size));
            if (e->dir.type != std::FileType::Directory) add_row("Size", size);
            char when[32] = {};
            format_modified(e->modified, when, sizeof(when));
            if (when[0]) add_row("Modified", when);
            add_row("Where", path);
            // Size first, as the design lists them.
            if (rows_ > 1 && std::strcmp(rowNames_[0], "Dimensions") == 0 && std::strcmp(rowNames_[1], "Size") == 0) {
                char n[24], v[96];
                copy_string(n, sizeof(n), rowNames_[0]);
                copy_string(v, sizeof(v), rowValues_[0]);
                copy_string(rowNames_[0], sizeof(n), rowNames_[1]);
                copy_string(rowValues_[0], sizeof(v), rowValues_[1]);
                copy_string(rowNames_[1], sizeof(n), n);
                copy_string(rowValues_[1], sizeof(v), v);
            }
        }
        open_.set_visible(has_);
        share_.set_visible(has_);
        more_.set_visible(has_);
        layout();
        invalidate();
    }
    const ui::Image* folderIcon = nullptr;
    const ui::Image* fileIcon = nullptr;

protected:
    void add_row(const char* name, const char* value) {
        if (rows_ >= 5) return;
        copy_string(rowNames_[rows_], sizeof(rowNames_[0]), name);
        copy_string(rowValues_[rows_], sizeof(rowValues_[0]), value);
        ++rows_;
    }
    void layout() {
        const ui::Theme& t = ui::theme();
        open_.set_bounds({ 17, 248, t.fontMedium().width("Open") + 24, 28 });
        const int sx = open_.bounds().right() + 8;
        share_.set_bounds({ sx, 248, t.fontMedium().width("Share") + 48, 28 });
        more_.set_bounds({ share_.bounds().right() + 8, 248, 28, 28 });
    }
    void resized() override { layout(); }
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const int w = bounds().width;
        c.fill({ 0, 0, w, bounds().height }, t.panel);
        c.fill({ 0, 0, 1, bounds().height }, t.divider);
        if (!has_) {
            c.text({ 17, 16, w - 34, 20 }, "Nothing selected", t.font(), t.textDim);
            return;
        }
        const ui::Rect pic = { 17, 16, w - 32, 166 };
        if (picture_.valid()) {
            ui::Canvas clip = c.clipped(pic);
            clip.image(picture_, ui::Point { pic.x + (pic.width - picture_.width()) / 2, pic.y + (pic.height - picture_.height()) / 2 });
        } else {
            c.fill_rounded(pic, 8, t.subtle);
            const ui::Image* icon = entry_.dir.type == std::FileType::Directory ? folderIcon : fileIcon;
            if (icon && icon->valid()) c.image(*icon, ui::Point { pic.x + (pic.width - icon->width()) / 2, pic.y + (pic.height - icon->height()) / 2 });
        }
        c.text({ 17, 196, w - 34, 20 }, entry_.dir.name, SideNav::semi13(), t.text, ui::AlignLeft | ui::AlignMiddle);
        c.text({ 17, 218, w - 34, 16 }, kind_label(entry_), t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        // The details card.
        if (rows_ > 0) {
            const ui::Rect card = { 17, 290, w - 33, rows_ * 33 + 1 };
            c.fill_rounded(card, 12, t.window);
            c.frame(card, t.border, 1, 12);
            for (int i = 0; i < rows_; ++i) {
                const int y = card.y + 1 + i * 33;
                if (i) c.fill({ card.x + 1, y, card.width - 2, 1 }, t.divider);
                c.text({ card.x + 13, y, 90, 32 }, rowNames_[i], t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
                c.text({ card.x + 100, y, card.width - 113, 32 }, rowValues_[i], SideNav::mono11(), t.color("text/strong", t.text),
                       ui::AlignRight | ui::AlignMiddle);
            }
        }
    }

private:
    bool has_ = false;
    BrowserEntry entry_ = {};
    char path_[256] = {};
    ui::Image picture_;
    char rowNames_[5][24] = {};
    char rowValues_[5][96] = {};
    int rows_ = 0;
};

// One side of the conflict's comparison: a picture or icon, the name, when
// it changed, its size.
struct ConflictSide {
    char name[128];
    std::uint64_t modified;
    std::uint64_t size;
    ui::Image picture;
};

void short_when(std::uint64_t seconds, char* out, std::size_t size) {
    out[0] = '\0';
    if (!seconds) return;
    static const char* const kMonths[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    const std::int64_t local = std::tz::local(static_cast<std::int64_t>(seconds));
    const std::Time::DateTime d = std::Time::from_unix(static_cast<std::uint64_t>(local));
    append_uint(out, size, d.day);
    append_text(out, size, " ");
    append_text(out, size, d.month >= 1 && d.month <= 12 ? kMonths[d.month - 1] : "");
    append_text(out, size, " ");
    append_uint(out, size, d.year);
    append_text(out, size, " ");
    char clock[16] = {};
    std::tz::clock_text(clock, sizeof(clock), local, false);
    append_text(out, size, clock);
}

// Figma Apps 02 "Copy conflict": the copy icon on the warning's soft colour,
// "N files already exist in X", the two files side by side (the newer one
// marked), Replace / Keep both / Skip, "Do this for all", Cancel copy and
// Continue in the actions' band.
class ConflictSheet : public ui::Sheet {
public:
    explicit ConflictSheet(ui::Window* window)
        : ui::Sheet(window), replace_(this, "Replace"), both_(this, "Keep both"), skip_(this, "Skip"), all_(this, ""),
          cancel_(this, "Cancel copy"), continue_(this, "Continue") {
        continue_.set_style(ui::Button::Style::Primary);
        cancel_.on_click = [this] {
            close_sheet();
            if (on_answer) on_answer(-1, false);
        };
        continue_.on_click = [this] {
            const int choice = replace_.checked() ? 1 : skip_.checked() ? 3 : 2;
            const bool all = all_.visible() && all_.checked();
            close_sheet();
            if (on_answer) on_answer(choice, all);
        };
        set_visible(false);
    }
    ConflictSide existing = {};
    ConflictSide incoming = {};
    char folder[64] = {};
    int conflicts = 1;
    // 1 replace, 2 keep both, 3 skip; -1 cancel. `all`: for every conflict.
    ui::Callback<void(int, bool)> on_answer;

    void show() {
        both_.set_checked(true);
        all_.set_checked(true);
        char label[64] = "Do this for all ";
        append_uint(label, sizeof(label), static_cast<std::uint64_t>(conflicts));
        append_text(label, sizeof(label), " files");
        copy_string(allLabel_, sizeof(allLabel_), label);
        all_.set_text(allLabel_);
        all_.set_visible(conflicts > 1);
        bring_to_front();
        set_footer(61);
        open_sheet({ 500, conflicts > 1 ? 561 : 525 });
        window()->set_default_button(&continue_);
        window()->set_cancel_button(&cancel_);
    }

protected:
    void place() override {
        const ui::Rect c = card();
        const int x = c.x + 25;
        replace_.set_bounds({ x, c.y + 315, 300, 20 });
        both_.set_bounds({ x, c.y + 361, 300, 20 });
        skip_.set_bounds({ x, c.y + 407, 300, 20 });
        all_.set_bounds({ x, c.y + 459, 400, 20 });
        const ui::Theme& t = ui::theme();
        const int cw = t.fontMedium().width("Continue") + 24;
        const int xw = t.fontMedium().width("Cancel copy") + 26;
        continue_.set_bounds({ c.right() - 25 - cw, c.bottom() - 46, cw, 32 });
        cancel_.set_bounds({ c.right() - 25 - cw - 8 - xw, c.bottom() - 46, xw, 32 });
    }
    void paint(ui::Canvas& canvas) override {
        Sheet::paint(canvas);
        const ui::Theme& t = ui::theme();
        const ui::Rect c = card();
        const int x = c.x + 25;
        canvas.fill_rounded({ x, c.y + 25, 40, 40 }, 10, t.warningSoft);
        static ui::Image copyIcon;
        if (!copyIcon.valid()) load_icon(copyIcon, "copy", 20, t.warning);
        canvas.image(copyIcon, ui::Point { x + 10, c.y + 35 });
        char title[160] = {};
        if (conflicts > 1) {
            append_uint(title, sizeof(title), static_cast<std::uint64_t>(conflicts));
            append_text(title, sizeof(title), " files already exist in ");
        } else {
            copy_string(title, sizeof(title), incoming.name);
            append_text(title, sizeof(title), " already exists in ");
        }
        append_text(title, sizeof(title), folder);
        canvas.text({ x, c.y + 81, c.width - 50, 24 }, title, heading18(), t.text, ui::AlignLeft | ui::AlignMiddle, -0.27f);
        canvas.text({ x, c.y + 111, c.width - 50, 20 }, conflicts > 1 ? "They have the same names as files you are copying."
                                                                     : "It has the same name as the file you are copying.",
                    t.font(), t.color("text/strong", t.text));
        canvas.text({ x, c.y + 131, c.width - 50, 20 }, "Pick what to do with them.", t.font(), t.color("text/strong", t.text));
        // The comparison.
        const ui::Rect cmp = { x, c.y + 167, c.width - 50, 131 };
        canvas.fill_rounded(cmp, 12, t.window);
        canvas.frame(cmp, t.border, 1, 12);
        canvas.fill({ cmp.x + cmp.width / 2, cmp.y + 1, 1, cmp.height - 2 }, t.divider);
        char inLabel[96] = "In ";
        append_text(inLabel, sizeof(inLabel), folder);
        side(canvas, { cmp.x, cmp.y, cmp.width / 2, cmp.height }, inLabel, existing,
             existing.modified > incoming.modified);
        side(canvas, { cmp.x + cmp.width / 2, cmp.y, cmp.width - cmp.width / 2, cmp.height }, "Copying", incoming,
             incoming.modified > existing.modified);
        // The choices' second lines.
        char line[96] = "Overwrite the files in ";
        append_text(line, sizeof(line), folder);
        canvas.text({ x + 28, c.y + 335, 400, 16 }, line, t.fontSmall(), t.textDim);
        canvas.text({ x + 28, c.y + 381, 400, 16 }, "Copies get \xE2\x80\x9C(2)\xE2\x80\x9D added to their name", t.fontSmall(), t.textDim);
        copy_string(line, sizeof(line), "Leave the files in ");
        append_text(line, sizeof(line), folder);
        append_text(line, sizeof(line), " as they are");
        canvas.text({ x + 28, c.y + 427, 400, 16 }, line, t.fontSmall(), t.textDim);
    }

private:
    static const ui::Font& heading18() {
        static ui::Font f;
        static bool tried = false;
        if (!tried) {
            tried = true;
            f.load_em(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 18.0f);
        }
        return f.valid() ? f : ui::theme().fontHeading();
    }
    void side(ui::Canvas& canvas, const ui::Rect& r, const char* label, const ConflictSide& f, bool newer) {
        const ui::Theme& t = ui::theme();
        canvas.text({ r.x + 15, r.y + 14, r.width - 30, 16 }, label, t.fontSmall(), t.textDim);
        const ui::Rect pic = { r.x + 15, r.y + 42, 40, 40 };
        if (f.picture.valid()) {
            ui::Canvas clip = canvas.clipped(pic);
            clip.image(f.picture, ui::Point { pic.x + (40 - f.picture.width()) / 2, pic.y + (40 - f.picture.height()) / 2 });
        } else {
            canvas.fill_rounded(pic, 6, t.subtle);
            static ui::Image fileIcon;
            if (!fileIcon.valid()) load_icon(fileIcon, "file", 20, t.kindFile);
            canvas.image(fileIcon, ui::Point { pic.x + 10, pic.y + 10 });
        }
        canvas.text({ r.x + 65, r.y + 38, r.width - 80, 20 }, f.name, t.font(), t.text);
        char when[48] = {};
        short_when(f.modified, when, sizeof(when));
        canvas.text({ r.x + 65, r.y + 58, r.width - 80, 16 }, when, SideNav::mono11(), t.textDim);
        BrowserEntry e = {};
        e.size = f.size;
        char size[24] = {};
        format_size(e, size, sizeof(size));
        canvas.text({ r.x + 65, r.y + 74, r.width - 80, 16 }, size, SideNav::mono11(), t.textDim);
        if (newer) {
            static ui::Image arrow;
            if (!arrow.valid()) load_icon(arrow, "arrow-right-circle", 14, t.color("accent/soft-text", t.accent));
            const int w = 6 + 14 + 4 + t.fontSmallMedium().width("Newer") + 8;
            const ui::Rect chip = { r.x + 15, r.y + 95, w, 22 };
            canvas.fill_rounded(chip, 4, t.accentSoft);
            canvas.image(arrow, ui::Point { chip.x + 6, chip.y + 4 });
            canvas.text({ chip.x + 24, chip.y + 3, w - 26, 16 }, "Newer", t.fontSmallMedium(), t.color("accent/soft-text", t.accent));
        }
    }

    ui::RadioButton replace_;
    ui::RadioButton both_;
    ui::RadioButton skip_;
    ui::CheckBox all_;
    ui::Button cancel_;
    ui::Button continue_;
    char allLabel_[64] = {};
};

// The copy's progress (Figma Apps 02, bottom right): "Copying to X", a
// chip while it waits for you, the bar, "424 / 1,248 files".
class CopyCard : public ui::Control {
public:
    using Control::Control;
    char folder[64] = {};
    int done = 0;
    int total = 0;
    bool waiting = false;

protected:
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const ui::Rect all = { 0, 0, bounds().width, bounds().height };
        c.fill_rounded(all, 12, t.color("overlay/bg", t.window));
        c.frame(all, t.color("overlay/border", t.border), 1, 12);
        static ui::Image copyIcon;
        if (!copyIcon.valid()) load_icon(copyIcon, "copy", 16, t.color("text/strong", t.text));
        c.image(copyIcon, ui::Point { 15, 18 });
        char title[96] = "Copying to ";
        append_text(title, sizeof(title), folder);
        c.text({ 39, 16, all.width - 180, 20 }, title, SideNav::semi13(), t.text);
        if (waiting) {
            static ui::Image alert;
            if (!alert.valid()) load_icon(alert, "alert", 14, t.warning);
            const int w = 6 + 14 + 4 + t.fontSmallMedium().width("Waiting for you") + 8;
            const ui::Rect chip = { all.width - 15 - w, 15, w, 22 };
            c.fill_rounded(chip, 4, t.warningSoft);
            c.image(alert, ui::Point { chip.x + 6, chip.y + 4 });
            c.text({ chip.x + 24, chip.y + 3, w - 26, 16 }, "Waiting for you", t.fontSmallMedium(), t.warning);
        }
        const ui::Rect bar = { 15, 46, all.width - 30, 4 };
        c.fill_rounded(bar, 2, t.subtle);
        const int filled = total > 0 ? bar.width * done / total : 0;
        if (filled > 0) c.fill_rounded({ bar.x, bar.y, filled, 4 }, 2, waiting ? t.warning : t.accent);
        char line[64] = {};
        append_uint(line, sizeof(line), static_cast<std::uint64_t>(done));
        append_text(line, sizeof(line), " / ");
        append_uint(line, sizeof(line), static_cast<std::uint64_t>(total));
        c.text({ 15, 60, 200, 16 }, line, SideNav::mono11(), t.color("text/strong", t.text));
        const int lw = SideNav::mono11().width(line);
        c.text({ 15 + lw + 6, 60, 200, 16 }, waiting ? "files \xC2\xB7 paused" : "files", t.fontSmall(), t.textDim);
    }
};

class FileBrowser : public ui::Window {
    // Docked in this order: the toolbar and its line, the sidebar and its
    // line, the preview pane, then the content (Figma Apps 01).
    ui::Panel toolbar_{this};
    ui::Button back_{&toolbar_};
    ui::Button forward_{&toolbar_};
    ui::Button up_{&toolbar_};
    Breadcrumb crumbs_{&toolbar_};
    ViewToggle view_{&toolbar_};
    ui::TextBox search_{&toolbar_};
    ui::Panel toolbarLine_{this};
    SideNav nav_{this};
    ui::Panel sidebarLine_{this};
    PreviewPane preview_{this};
    ui::Panel content_{this};
    ColumnHeader header_{&content_};
    ui::ListBox list_{&content_};
    GridView grid_{&content_};
    ui::Label toast_{&content_};
    ui::Menu* menu_ = nullptr;
    int toastTimer_ = 0;
    CopyCard copyCard_{&content_};
    ConflictSheet conflict_{this};
    // Copy and paste (Ctrl+C / Ctrl+X / Ctrl+V): the paths copied, then a
    // job of steps (folders to make, files to copy) run on a timer.
    static constexpr int kClip = 64;
    static constexpr int kJobs = 1024;
    char clip_[kClip][256] = {};
    int clipCount_ = 0;
    bool clipCut_ = false;
    struct Step {
        char from[256];
        char to[256];
        bool dir;
        bool top;     // one of the copied items itself (a cut removes it after)
    };
    Step* steps_ = nullptr;
    int stepCount_ = 0;
    int stepAt_ = 0;
    int files_ = 0;
    int filesDone_ = 0;
    int conflicts_ = 0;
    int policy_ = 0;          // 0 ask, 1 replace, 2 keep both, 3 skip (for all)
    int jobTimer_ = 0;
    bool jobWaiting_ = false;
    bool jobCut_ = false;
    char jobFolder_[256] = {};
    bool gridMode_ = false;
    // What the folder is: a real folder, or Recent / Starred (a list of paths).
    enum Listing { RealFolder, RecentFiles, StarredFiles };
    Listing listing_ = RealFolder;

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

    ui::Image folderIcon_, programIcon_, fileIcon_, folderBig_, fileBig_, programBig_;
    ui::Image placeIcons_[kPlaceKinds], placeIconsSelected_[kPlaceKinds], diskIcon_, diskIconSelected_;
    ui::Image recentIcon_, recentIconOn_, starIcon_, starIconOn_;
    ui::Image backIcon_, backIconOff_, forwardIcon_, forwardIconOff_, upIcon_, upIconOff_;
    ui::Image searchIcon_, chevronIcon_, rootIcon_, houseIcon_, moreIcon_, shareIcon_;
    ui::Image bundleIcons_[kMaxBundleIcons];
    int bundleIconCount_ = 0;

    void on_create() override {
        const ui::Theme& t = ui::theme();
        const ui::Size size = client_size();
        load_icons();

        // The toolbar (52, the chrome colour): back, forward, up, the path,
        // List / Grid, search.
        toolbar_.set_bounds({ 0, 0, size.width, 52 }).set_dock(ui::Dock::Top);
        toolbar_.set_background(&ui::Theme::canvas);
        back_.set_icon(&backIcon_, &backIconOff_).set_flat(true).set_bounds({ 12, 10, kNavButton, kNavButton });
        forward_.set_icon(&forwardIcon_, &forwardIconOff_).set_flat(true).set_bounds({ 48, 10, kNavButton, kNavButton });
        up_.set_icon(&upIcon_, &upIconOff_).set_flat(true).set_bounds({ 84, 10, kNavButton, kNavButton });
        crumbs_.chevron = &chevronIcon_;
        crumbs_.root = &rootIcon_;
        crumbs_.house = &houseIcon_;
        crumbs_.set_bounds({ 120, 10, size.width - 120 - 12 - 220 - 4 - 104 - 4, kNavButton })
            .set_anchor(ui::AnchorLeft | ui::AnchorTop | ui::AnchorRight);
        view_.set_bounds({ size.width - 12 - 220 - 4 - 104, 10, 104, 32 }).set_anchor(ui::AnchorTop | ui::AnchorRight);
        search_.set_icon(&searchIcon_).set_placeholder("Search")
            .set_bounds({ size.width - 12 - 220, 10, 220, 32 })
            .set_anchor(ui::AnchorTop | ui::AnchorRight);
        toolbarLine_.set_bounds({ 0, 0, size.width, 1 }).set_dock(ui::Dock::Top);
        toolbarLine_.set_background(&ui::Theme::divider);

        const int bodyHeight = size.height - 53;
        nav_.set_bounds({ 0, 0, 211, bodyHeight }).set_dock(ui::Dock::Left);
        sidebarLine_.set_bounds({ 0, 0, 1, bodyHeight }).set_dock(ui::Dock::Left);
        sidebarLine_.set_background(&ui::Theme::divider);
        preview_.set_bounds({ 0, 0, 280, bodyHeight }).set_dock(ui::Dock::Right);
        preview_.folderIcon = &folderBig_;
        preview_.fileIcon = &fileBig_;
        preview_.more_.set_icon(&moreIcon_);
        preview_.share_.set_icon(&shareIcon_);

        content_.set_dock(ui::Dock::Fill);
        content_.set_background(&ui::Theme::window);
        header_.set_bounds({ 0, 0, size.width, 33 }).set_dock(ui::Dock::Top);
        list_.set_dock(ui::Dock::Fill);
        grid_.set_dock(ui::Dock::Fill);
        grid_.visible = visible_;
        grid_.folder = currentPath_;
        grid_.folderIcon = &folderBig_;
        grid_.fileIcon = &fileBig_;
        grid_.programIcon = &programBig_;
        toast_.set_font(&t.fontSmall()).set_color(&ui::Theme::textDim);
        toast_.set_visible(false);
        copyCard_.set_visible(false);
        {
            char key[64] = {};
            user_key(key, sizeof(key), "files.view");
            gridMode_ = is_get_int(key, 1) != 0;
        }
        view_.grid = gridMode_;
        set_view(gridMode_);

        back_.on_click = [this] { go_back(); };
        forward_.on_click = [this] { go_forward(); };
        up_.on_click = [this] { open_parent(); };
        view_.on_change = [this](bool grid) {
            char key[64] = {};
            user_key(key, sizeof(key), "files.view");
            is_set_int(key, grid ? 1 : 0);
            set_view(grid);
        };
        crumbs_.on_navigate = [this](const char* path) { navigate(path); };
        search_.on_change = [this](const char*) { apply_filter(nullptr); };
        search_.on_enter = [this](const char*) { focus_items(); };
        list_.row_text = [this](int row) -> const char* { return gEntries[visible_[row]].dir.name; };
        list_.draw_row = [this](ui::Canvas& canvas, int row, const ui::Rect& rect, bool selected) {
            draw_entry(canvas, row, rect, selected);
        };
        list_.on_activate = [this](int row) { open_entry(row); };
        list_.on_select = [this](int row) {
            grid_.selected = row;
            show_status();
        };
        grid_.on_activate = [this](int row) { open_entry(row); };
        grid_.on_select = [this](int row) {
            list_.set_selected(row);
            show_status();
        };
        nav_.on_open = [this](int i) { open_nav(i); };
        preview_.open_.on_click = [this] { open_entry(selected_row()); };
        preview_.more_.on_click = [this] { open_more(); };

        load_places();
        load_mounts();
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
        focus_items();
    }

    // "user.NAME.KEY" for the account running Files (HOME's last part).
    static void user_key(char* out, std::size_t size, const char* key) {
        out[0] = '\0';
        const char* home = home_dir();
        if (home && std::strncmp(home, "/Users/", 7) == 0) {
            append_text(out, size, "user.");
            append_text(out, size, home + 7);
            append_text(out, size, ".");
        } else if (home && std::strncmp(home, "/home/", 6) == 0) {
            append_text(out, size, "user.");
            append_text(out, size, home + 6);
            append_text(out, size, ".");
        }
        append_text(out, size, key);
    }

    void set_view(bool grid) {
        gridMode_ = grid;
        header_.set_visible(!grid);
        list_.set_visible(!grid);
        grid_.set_visible(grid);
        focus_items();
        invalidate();
    }

    void focus_items() {
        if (gridMode_) grid_.focus();
        else list_.focus();
    }

    int selected_row() const { return gridMode_ ? grid_.selected : list_.selected(); }

    void on_timer(int id) override {
        if (id == jobTimer_) {
            run_job();
            return;
        }
        if (id == toastTimer_) {
            toastTimer_ = 0;
            toast_.set_visible(false);
        }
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
        if (key.ctrl() && (key.key == std::KeyC || key.key == std::KeyX) && focused_control() != &search_) {
            copy_selection(key.key == std::KeyX);
            return true;
        }
        if (key.ctrl() && key.key == std::KeyV && focused_control() != &search_) {
            paste_here();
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
        load_icon(folderBig_, "folder", 40, t.kindFolder);
        load_icon(fileBig_, "file", 40, t.kindFile);
        load_icon(programBig_, "app", 40, t.kindProgram);
        // Sidebar icons: strong ink, the chosen one in the deep accent.
        static const char* const kPlaceIcons[kPlaceKinds] = { "house", "file-text", "download", "image", "music",
                                                              "monitor", "folder", "hard-drive" };
        const ui::Color rest = t.color("text/strong", t.text);
        const ui::Color on = t.color("accent/soft-text", t.accent);
        for (int i = 0; i < kPlaceKinds; ++i) {
            load_icon(placeIcons_[i], kPlaceIcons[i], kIconSize, rest);
            load_icon(placeIconsSelected_[i], kPlaceIcons[i], kIconSize, on);
        }
        load_icon(recentIcon_, "clock", kIconSize, rest);
        load_icon(recentIconOn_, "clock", kIconSize, on);
        load_icon(starIcon_, "star", kIconSize, rest);
        load_icon(starIconOn_, "star", kIconSize, on);
        load_icon(diskIcon_, "hard-drive", kIconSize, rest);
        load_icon(diskIconSelected_, "hard-drive", kIconSize, on);
        load_icon(backIcon_, "chevron-left", kIconSize, rest);
        load_icon(backIconOff_, "chevron-left", kIconSize, t.textDisabled);
        load_icon(forwardIcon_, "chevron-right", kIconSize, rest);
        load_icon(forwardIconOff_, "chevron-right", kIconSize, t.textDisabled);
        load_icon(upIcon_, "arrow-up", kIconSize, rest);
        load_icon(upIconOff_, "arrow-up", kIconSize, t.textDisabled);
        load_icon(searchIcon_, "search", kIconSize, t.textDim);
        load_icon(chevronIcon_, "chevron-right", 14, t.textDisabled);
        load_icon(rootIcon_, "hard-drive", 14, t.textDim);
        load_icon(houseIcon_, "house", 14, t.textDim);
        load_icon(moreIcon_, "more-v", kIconSize, rest);
        load_icon(shareIcon_, "share", kIconSize, t.textDim);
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
        load_places();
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

    enum NavId { NavFolder = 1, NavRecent = 2, NavStarred = 3 };

    // The sidebar (Figma Apps 01): Places (Home, Recent, Starred, the usual
    // folders that exist), Drives (System, the other disks), and with system
    // folders shown, the Unix folders at the root.
    void load_places() {
        nav_.clear();
        nav_.add_section("Places");
        const char* home = home_dir();
        if (home) nav_.add("Home", home, &placeIcons_[PlaceHome], &placeIconsSelected_[PlaceHome], NavFolder);
        nav_.add("Recent", "", &recentIcon_, &recentIconOn_, NavRecent);
        nav_.add("Starred", "", &starIcon_, &starIconOn_, NavStarred);
        if (home) {
            static const struct { const char* name; int kind; } kUsual[] = {
                { "Documents", PlaceDocuments }, { "Downloads", PlaceDownloads }, { "Pictures", PlacePictures },
                { "Music", PlaceMusic }, { "Desktop", PlaceDesktop }, { "Videos", PlaceFolder },
            };
            for (const auto& usual : kUsual) {
                char path[256] = {};
                copy_string(path, sizeof(path), home);
                append_text(path, sizeof(path), "/");
                append_text(path, sizeof(path), usual.name);
                if (is_directory(path)) {
                    nav_.add(usual.name, path, &placeIcons_[usual.kind], &placeIconsSelected_[usual.kind], NavFolder);
                }
            }
        }
        nav_.add_section("Drives");
        nav_.add("System", "/", &diskIcon_, &diskIconSelected_, NavFolder);
        {
            static std::DirEntry drives[16];
            const std::uint64_t found = std::readdir(INSTANTOS_XTDRIVES_DIR, drives, 16);
            for (std::uint64_t i = 0; found != fail && i < found; ++i) {
                if (drives[i].name[0] == '.') continue;
                char path[256] = INSTANTOS_XTDRIVES_DIR "/";
                append_text(path, sizeof(path), drives[i].name);
                if (SideNav::Item* it = nav_.add(drives[i].name, path, &diskIcon_, &diskIconSelected_, NavFolder)) {
                    copy_string(it->badge, sizeof(it->badge), "Disk");
                }
            }
        }
        if (showSystem_) {
            nav_.add_section("System folders");
            const std::uint64_t found = std::readdir("/", gDirScratch, kMaxEntries);
            for (std::uint64_t i = 0; found != fail && i < found; ++i) {
                const std::DirEntry& dir = gDirScratch[i];
                if (dir.type != std::FileType::Directory || dir.name[0] == '.' || !is_system_folder(dir.name)) {
                    continue;
                }
                char path[256] = "/";
                append_text(path, sizeof(path), dir.name);
                nav_.add(dir.name, path, &placeIcons_[PlaceFolder], &placeIconsSelected_[PlaceFolder], NavFolder);
            }
        }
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

    // The sidebar row for where we are: Recent or Starred, else the place
    // whose folder holds this one most closely.
    void sync_place() {
        int match = -1;
        std::size_t best = 0;
        for (int i = 0; i < nav_.count(); ++i) {
            const SideNav::Item& it = nav_.item(i);
            if (it.section) continue;
            if (listing_ == RecentFiles || listing_ == StarredFiles) {
                if (it.id == (listing_ == RecentFiles ? NavRecent : NavStarred)) match = i;
                continue;
            }
            if (it.id != NavFolder) continue;
            const std::size_t n = std::strlen(it.path);
            const bool root = n == 1 && it.path[0] == '/';
            const bool holds = root || (std::strncmp(currentPath_, it.path, n) == 0 &&
                                        (currentPath_[n] == '\0' || currentPath_[n] == '/'));
            if (holds && (match < 0 || n > best)) {
                match = i;
                best = n;
            }
        }
        nav_.set_selected(match);
    }

    void open_nav(int i) {
        if (i < 0 || i >= nav_.count()) return;
        const SideNav::Item& it = nav_.item(i);
        if (it.id == NavRecent) navigate(":recent");
        else if (it.id == NavStarred) navigate(":starred");
        else navigate(it.path);
    }

    // ---- folders ---------------------------------------------------------------

    const char* selected_name() const {
        const int row = gridMode_ ? grid_.selected : list_.selected();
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
        listing_ = std::strcmp(currentPath_, ":recent") == 0 ? RecentFiles
                   : std::strcmp(currentPath_, ":starred") == 0 ? StarredFiles : RealFolder;
        crumbs_.set_path(currentPath_, home_dir());
        grid_.reset();
        {
            // "Search Documents": the folder's own name ("Root" at /).
            const char* name = currentPath_;
            for (const char* p = currentPath_; *p; ++p) {
                if (*p == '/' && p[1]) {
                    name = p + 1;
                }
            }
            char placeholder[80] = "Search ";
            append_text(placeholder, sizeof(placeholder),
                        listing_ == RecentFiles ? "Recent" : listing_ == StarredFiles ? "Starred"
                        : path_is_root(currentPath_) ? "System" : name);
            search_.set_placeholder(placeholder);
        }
        readOnly_ = current_read_only();
        message_[0] = '\0';
        count_ = 0;
        bundleIconCount_ = 0;
        hiddenCount_ = 0;
        const bool atRoot = path_is_root(currentPath_);
        if (listing_ != RealFolder) {
            load_list(listing_ == RecentFiles ? "recent.files." : "files.starred.");
            sort_entries(gEntries, count_);
            apply_filter(keep);
            back_.set_enabled(backCount_ > 0);
            forward_.set_enabled(forwardCount_ > 0);
            up_.set_enabled(false);
            sync_place();
            return;
        }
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
            entry.full[0] = '\0';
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

    // Recent or Starred: the paths in the account's list (KEY0, KEY1 ...)
    // that still exist.
    void load_list(const char* prefix) {
        char fullPrefix[96] = {};
        user_key(fullPrefix, sizeof(fullPrefix), prefix);
        static char lines[8192];
        const int n = is_list(fullPrefix, lines, sizeof(lines));
        for (const char* line = lines; n > 0 && *line && count_ < kMaxEntries;) {
            const char* end = line;
            while (*end && *end != '\n') ++end;
            const char* eq = line;
            while (eq < end && *eq != '=') ++eq;
            if (eq + 1 < end && eq[1] == '/') {
                char path[256] = {};
                std::size_t m = static_cast<std::size_t>(end - eq - 1);
                if (m >= sizeof(path)) m = sizeof(path) - 1;
                std::memcpy(path, eq + 1, m);
                std::Stat st = {};
                bool dup = false;
                for (std::uint32_t k = 0; k < count_; ++k) dup = dup || std::strcmp(gEntries[k].full, path) == 0;
                if (!dup && std::stat(path, &st) != fail) {
                    BrowserEntry& entry = gEntries[count_++];
                    entry = {};
                    const char* base = path;
                    for (const char* c = path; *c; ++c) {
                        if (*c == '/' && c[1]) base = c + 1;
                    }
                    copy_string(entry.dir.name, sizeof(entry.dir.name), base);
                    const bool dir = (st.st_mode & 0170000) == 0040000;
                    entry.dir.type = dir ? std::FileType::Directory : std::FileType::Regular;
                    entry.executable = !dir && is_launchable_name(base);
                    entry.size = dir ? 0 : st.st_size;
                    entry.modified = st.st_mtime;
                    entry.icon = -1;
                    copy_string(entry.full, sizeof(entry.full), path);
                }
            }
            line = *end ? end + 1 : end;
        }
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
        grid_.count = static_cast<int>(visibleCount_);
        grid_.selected = selected;
        grid_.ensure_visible(selected);
        grid_.invalidate();
        show_status();
    }

    void set_message(const char* text, bool error) {
        copy_string(message_, sizeof(message_), text);
        messageIsError_ = error;
        show_status();
    }

    // A message shows a moment at the bottom of the files; the preview
    // follows the selection.
    void show_status() {
        if (message_[0] != '\0') {
            toast_.set_text(message_).set_color(messageIsError_ ? &ui::Theme::danger : &ui::Theme::textDim);
            const ui::Rect c = content_.bounds();
            toast_.set_bounds({ 16, c.height - 28, c.width - 32, 20 });
            toast_.set_visible(true);
            toast_.bring_to_front();
            if (toastTimer_) kill_timer(toastTimer_);
            toastTimer_ = set_timer(4000, false);
            message_[0] = '\0';
        }
        const int row = selected_row();
        if (row >= 0 && static_cast<std::uint32_t>(row) < visibleCount_) {
            const BrowserEntry& entry = gEntries[visible_[row]];
            char path[256];
            entry_path(currentPath_, entry, path, sizeof(path));
            preview_.show(&entry, path);
        } else {
            preview_.show(nullptr, "");
        }
    }

    // The ⋮ menu: star, copy the path, show where it is, move it to Trash.
    void open_more() {
        const int row = selected_row();
        if (row < 0 || static_cast<std::uint32_t>(row) >= visibleCount_) return;
        if (!menu_) menu_ = new ui::Menu(this);
        const ui::Theme& t = ui::theme();
        static ui::Image star, copy, folder, trash;
        load_icon(star, "star", 16, t.text);
        load_icon(copy, "copy", 16, t.text);
        load_icon(folder, "folder", 16, t.text);
        load_icon(trash, "trash", 16, t.danger);
        const BrowserEntry& entry = gEntries[visible_[row]];
        char path[256];
        entry_path(currentPath_, entry, path, sizeof(path));
        const bool starred = is_starred(path);
        static ui::Image paste;
        load_icon(paste, "clipboard", 16, t.text);
        menu_->clear();
        menu_->add(starred ? "Remove star" : "Star", &star);
        menu_->add("Copy path", &copy);
        menu_->add("Show in folder", &folder, false, listing_ != RealFolder);
        menu_->add_separator();
        menu_->add("Move to Trash", &trash, true);
        menu_->add_separator();
        menu_->add("Copy", &copy);
        menu_->add("Paste here", &paste, false, clipCount_ > 0 && listing_ == RealFolder);
        static char chosen[256];
        copy_string(chosen, sizeof(chosen), path);
        menu_->on_choose = [this, starred](int i) {
            if (i == 0) {
                set_star(chosen, !starred);
                if (listing_ == StarredFiles) load_directory();
            } else if (i == 1) {
                ic_set_text(chosen, std::strlen(chosen));
                set_message("Path copied", false);
            } else if (i == 2) {
                char parent[256];
                build_parent_path(chosen, parent, sizeof(parent));
                const char* base = chosen;
                for (const char* c = chosen; *c; ++c) {
                    if (*c == '/' && c[1]) base = c + 1;
                }
                char keep[256];
                copy_string(keep, sizeof(keep), base);
                navigate(parent, keep);
            } else if (i == 4) {
                move_to_trash(chosen);
            } else if (i == 6) {
                copy_selection(false);
            } else if (i == 7) {
                paste_here();
            }
        };
        const ui::Rect b = preview_.more_.bounds();
        const ui::Rect p = preview_.bounds();
        menu_->open_at({ p.x + b.right(), p.y + b.bottom() + 4 }, true);
    }

    bool is_starred(const char* path) {
        char prefix[96] = {};
        user_key(prefix, sizeof(prefix), "files.starred.");
        static char lines[8192];
        const int n = is_list(prefix, lines, sizeof(lines));
        for (const char* line = lines; n > 0 && *line;) {
            const char* end = line;
            while (*end && *end != '\n') ++end;
            const char* eq = line;
            while (eq < end && *eq != '=') ++eq;
            const std::size_t m = static_cast<std::size_t>(end - eq - 1);
            if (eq < end && std::strlen(path) == m && std::strncmp(eq + 1, path, m) == 0) return true;
            line = *end ? end + 1 : end;
        }
        return false;
    }

    // Stars are the list files.starred (newest first): written again whole.
    void set_star(const char* path, bool on) {
        char prefix[96] = {};
        user_key(prefix, sizeof(prefix), "files.starred.");
        static char lines[8192];
        const int n = is_list(prefix, lines, sizeof(lines));
        static char keep[32][256];
        int kept = 0;
        for (const char* line = lines; n > 0 && *line && kept < 32;) {
            const char* end = line;
            while (*end && *end != '\n') ++end;
            const char* eq = line;
            while (eq < end && *eq != '=') ++eq;
            if (eq < end) {
                std::size_t m = static_cast<std::size_t>(end - eq - 1);
                if (m >= sizeof(keep[0])) m = sizeof(keep[0]) - 1;
                std::memcpy(keep[kept], eq + 1, m);
                keep[kept][m] = '\0';
                if (std::strcmp(keep[kept], path) != 0) ++kept;
            }
            line = *end ? end + 1 : end;
        }
        is_delete_prefix(prefix);
        char base[96] = {};
        user_key(base, sizeof(base), "files.starred");
        for (int i = kept - 1; i >= 0; --i) is_push(base, keep[i], 32);
        if (on) is_push(base, path, 32);
        set_message(on ? "Starred" : "Star removed", false);
    }

    // Into ~/.local/share/Trash/files (as the desktop's Trash has it).
    void move_to_trash(const char* path) {
        const char* home = home_dir();
        if (!home) {
            set_message("There's no home folder for the Trash", true);
            return;
        }
        char trash[256] = {};
        copy_string(trash, sizeof(trash), home);
        const char* parts[] = { "/.local", "/share", "/Trash", "/files" };
        for (const char* part : parts) {
            append_text(trash, sizeof(trash), part);
            std::mkdir(trash, 0700);
        }
        const char* base = path;
        for (const char* c = path; *c; ++c) {
            if (*c == '/' && c[1]) base = c + 1;
        }
        append_text(trash, sizeof(trash), "/");
        append_text(trash, sizeof(trash), base);
        if (_syscall_impl(static_cast<std::uint64_t>(std::Syscall::Rename), reinterpret_cast<std::uint64_t>(path),
                          reinterpret_cast<std::uint64_t>(trash), 0) >= 0x8000000000000000ull) {
            set_message("Couldn't move it to the Trash", true);
            return;
        }
        set_message("Moved to the Trash", false);
        load_directory();
    }

    // ---- copy and paste --------------------------------------------------------

    void copy_selection(bool cut) {
        const int row = selected_row();
        if (row < 0 || static_cast<std::uint32_t>(row) >= visibleCount_) return;
        entry_path(currentPath_, gEntries[visible_[row]], clip_[0], sizeof(clip_[0]));
        clipCount_ = 1;
        clipCut_ = cut;
        ic_set_text(clip_[0], std::strlen(clip_[0]));
        set_message(cut ? "Cut: paste it where it goes (Ctrl+V)" : "Copied: paste it where it goes (Ctrl+V)", false);
    }

    static const char* base_of(const char* path) {
        const char* base = path;
        for (const char* c = path; *c; ++c) {
            if (*c == '/' && c[1]) base = c + 1;
        }
        return base;
    }

    // Steps for `from` copied to `to`: the folder, then what is in it.
    void add_steps(const char* from, const char* to, bool top, int depth) {
        if (stepCount_ >= kJobs || depth > 12) return;
        std::Stat st = {};
        if (std::stat(from, &st) == fail) return;
        const bool dir = (st.st_mode & 0170000) == 0040000;
        Step& step = steps_[stepCount_++];
        copy_string(step.from, sizeof(step.from), from);
        copy_string(step.to, sizeof(step.to), to);
        step.dir = dir;
        step.top = top;
        if (!dir) {
            ++files_;
            std::Stat there = {};
            if (std::stat(to, &there) != fail) ++conflicts_;
            return;
        }
        std::DirEntry found[64];
        const std::uint64_t n = std::readdir(from, found, 64);
        for (std::uint64_t i = 0; n != fail && i < n && i < 64; ++i) {
            if (std::strcmp(found[i].name, ".") == 0 || std::strcmp(found[i].name, "..") == 0) continue;
            char a[256], b[256];
            build_child_path(from, found[i].name, a, sizeof(a));
            build_child_path(to, found[i].name, b, sizeof(b));
            add_steps(a, b, false, depth + 1);
        }
    }

    void paste_here() {
        if (clipCount_ == 0 || listing_ != RealFolder || jobTimer_) return;
        if (!steps_) steps_ = new Step[kJobs];
        stepCount_ = stepAt_ = files_ = filesDone_ = conflicts_ = 0;
        policy_ = 0;
        jobCut_ = clipCut_;
        copy_string(jobFolder_, sizeof(jobFolder_), currentPath_);
        for (int i = 0; i < clipCount_; ++i) {
            char to[256];
            build_child_path(currentPath_, base_of(clip_[i]), to, sizeof(to));
            if (std::strcmp(to, clip_[i]) == 0 && !clipCut_) {
                // Pasting where it is: a copy beside it.
                free_name(to, sizeof(to));
            }
            const std::size_t n = std::strlen(clip_[i]);
            if (std::strncmp(currentPath_, clip_[i], n) == 0 && (currentPath_[n] == '/' || currentPath_[n] == '\0')) {
                set_message("A folder can't go into itself", true);
                return;
            }
            add_steps(clip_[i], to, true, 0);
        }
        if (stepCount_ == 0) return;
        copy_string(copyCard_.folder, sizeof(copyCard_.folder), path_is_root(jobFolder_) ? "System" : base_of(jobFolder_));
        copyCard_.done = 0;
        copyCard_.total = files_;
        copyCard_.waiting = false;
        const ui::Rect c = content_.bounds();
        copyCard_.set_bounds({ c.width - 16 - 360, c.height - 16 - 91, 360, 91 });
        copyCard_.set_visible(true);
        copyCard_.bring_to_front();
        jobTimer_ = set_timer(15, true);
    }

    // "name (2).ext", "name (3).ext" ... the first one free.
    static void free_name(char* path, std::size_t size) {
        char stem[256], ext[64] = {};
        copy_string(stem, sizeof(stem), path);
        char* slash = nullptr;
        for (char* c = stem; *c; ++c) {
            if (*c == '/') slash = c;
        }
        char* dot = nullptr;
        for (char* c = slash ? slash + 1 : stem; *c; ++c) {
            if (*c == '.') dot = c;
        }
        if (dot && dot != (slash ? slash + 1 : stem)) {
            copy_string(ext, sizeof(ext), dot);
            *dot = '\0';
        }
        for (int n = 2; n < 1000; ++n) {
            char candidate[256] = {};
            copy_string(candidate, sizeof(candidate), stem);
            append_text(candidate, sizeof(candidate), " (");
            append_uint(candidate, sizeof(candidate), static_cast<std::uint64_t>(n));
            append_text(candidate, sizeof(candidate), ")");
            append_text(candidate, sizeof(candidate), ext);
            std::Stat st = {};
            if (std::stat(candidate, &st) == fail) {
                copy_string(path, size, candidate);
                return;
            }
        }
    }

    static bool copy_one(const char* from, const char* to) {
        const std::FileHandle in = std::open(from, O_RDONLY);
        if (in == fail) return false;
        const std::FileHandle out = std::open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out == fail) {
            std::close(in);
            return false;
        }
        static char buffer[65536];
        bool ok = true;
        for (;;) {
            const std::uint64_t n = std::read(in, buffer, sizeof(buffer));
            if (n == 0 || n == fail) break;
            if (std::write(out, buffer, n) != n) {
                ok = false;
                break;
            }
        }
        std::close(in);
        std::close(out);
        return ok;
    }

    void finish_job(const char* message, bool error) {
        if (jobTimer_) kill_timer(jobTimer_);
        jobTimer_ = 0;
        copyCard_.set_visible(false);
        if (jobCut_) clipCount_ = 0;
        set_message(message, error);
        if (std::strcmp(currentPath_, jobFolder_) == 0) load_directory(selected_name());
    }

    // A few steps a tick (about 8 ms of work), so the window keeps up.
    void run_job() {
        if (jobWaiting_) return;
        const std::uint64_t start = std::gettime();
        while (stepAt_ < stepCount_ && std::gettime() - start < 8) {
            Step& step = steps_[stepAt_];
            if (step.dir) {
                if (jobCut_ && step.top && std::strcmp(step.from, step.to) != 0 &&
                    _syscall_impl(static_cast<std::uint64_t>(std::Syscall::Rename), reinterpret_cast<std::uint64_t>(step.from),
                                  reinterpret_cast<std::uint64_t>(step.to), 0) < 0x8000000000000000ull) {
                    // Moved whole: skip what is inside it.
                    const std::size_t n = std::strlen(step.from);
                    int next = stepAt_ + 1;
                    while (next < stepCount_ && std::strncmp(steps_[next].from, step.from, n) == 0 && steps_[next].from[n] == '/') {
                        if (!steps_[next].dir) ++filesDone_;
                        ++next;
                    }
                    stepAt_ = next;
                    continue;
                }
                std::mkdir(step.to, 0755);
                ++stepAt_;
                continue;
            }
            std::Stat there = {};
            if (std::stat(step.to, &there) != fail) {
                if (policy_ == 0) {
                    ask_conflict(step);
                    return;
                }
                if (policy_ == 3) {   // skip
                    ++stepAt_;
                    ++filesDone_;
                    continue;
                }
                if (policy_ == 2) free_name(step.to, sizeof(step.to));
            }
            if (jobCut_ && _syscall_impl(static_cast<std::uint64_t>(std::Syscall::Rename), reinterpret_cast<std::uint64_t>(step.from),
                                         reinterpret_cast<std::uint64_t>(step.to), 0) < 0x8000000000000000ull) {
                // Moved.
            } else if (!copy_one(step.from, step.to)) {
                char line[200] = "Couldn't copy ";
                append_text(line, sizeof(line), base_of(step.from));
                finish_job(line, true);
                return;
            } else if (jobCut_) {
                std::unlink(step.from);
            }
            ++stepAt_;
            ++filesDone_;
        }
        copyCard_.done = filesDone_;
        copyCard_.invalidate();
        if (stepAt_ >= stepCount_) {
            char line[96] = {};
            append_uint(line, sizeof(line), static_cast<std::uint64_t>(filesDone_));
            append_text(line, sizeof(line), filesDone_ == 1 ? " file " : " files ");
            append_text(line, sizeof(line), jobCut_ ? "moved" : "copied");
            finish_job(line, false);
        }
    }

    // The file is there already: ask (with both side by side).
    void ask_conflict(Step& step) {
        jobWaiting_ = true;
        copyCard_.waiting = true;
        copyCard_.invalidate();
        auto fill = [](ConflictSide& side, const char* path) {
            copy_string(side.name, sizeof(side.name), base_of(path));
            std::Stat st = {};
            std::stat(path, &st);
            side.modified = st.st_mtime;
            side.size = st.st_size;
            side.picture.reset();
            if (is_image_name(path) && side.picture.load(path) && side.picture.width() > 0) {
                const int w = side.picture.width(), h = side.picture.height();
                if (w >= h) side.picture.resize(40 * w / h, 40);
                else side.picture.resize(40, 40 * h / w);
            }
        };
        fill(conflict_.existing, step.to);
        fill(conflict_.incoming, step.from);
        copy_string(conflict_.folder, sizeof(conflict_.folder), path_is_root(jobFolder_) ? "System" : base_of(jobFolder_));
        conflict_.conflicts = conflicts_ > 0 ? conflicts_ : 1;
        conflict_.on_answer = [this](int choice, bool all) {
            jobWaiting_ = false;
            copyCard_.waiting = false;
            if (choice < 0) {
                finish_job("Copy cancelled", false);
                return;
            }
            Step& now = steps_[stepAt_];
            if (all) policy_ = choice;
            if (choice == 3) {
                ++stepAt_;
                ++filesDone_;
            } else {
                if (choice == 2) free_name(now.to, sizeof(now.to));
                if (choice == 1 || choice == 2) {
                    if (!copy_one(now.from, now.to)) {
                        finish_job("Couldn't copy it", true);
                        return;
                    }
                    if (jobCut_) std::unlink(now.from);
                }
                ++stepAt_;
                ++filesDone_;
            }
            --conflicts_;
        };
        conflict_.show();
    }

    void open_entry(int row) {
        if (row < 0 || static_cast<std::uint32_t>(row) >= visibleCount_) {
            return;
        }
        const BrowserEntry& entry = gEntries[visible_[row]];
        char target[256];
        entry_path(currentPath_, entry, target, sizeof(target));

        if (entry.bundle) {
            open_bundle(target, entry.dir.name);
            return;
        }
        if (entry.dir.type == std::FileType::Directory) {
            navigate(target);
            return;
        }
        if (!entry.executable && is_image_name(entry.dir.name)) {
            // Pictures open in Photos.
            static ui::AppManifest photos;
            if (ui::find_app("Photos", photos)) {
                const char* const argv[] = { photos.launch, target, nullptr };
                if (std::spawn(photos.launch, argv) != fail) {
                    char recentKey[96] = {};
                    user_key(recentKey, sizeof(recentKey), "recent.files");
                    is_push(recentKey, target, 20);
                    return;
                }
            }
        }
        if (!entry.executable) {
            // Recent files remember it (the launcher lists them too).
            char recentKey[96] = {};
            user_key(recentKey, sizeof(recentKey), "recent.files");
            is_push(recentKey, target, 20);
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
    return ui::run<FileBrowser>({ .width = 1158, .height = 742, .title = "Files" });
}
