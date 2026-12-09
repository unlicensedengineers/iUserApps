// Install Zandex (/Apps/Installer): the window the live system opens to put
// Zandex on the PC (Figma "Screens · Setup & sign-in", 02-06). Full screen:
// the theme's wallpaper and a 960 x 620 card on it, the steps down the left
// (Language, Disk, Account, Install, Done) and the step's page on the right.
//
// The work is /bin/instant-install's: this window runs it with --progress and
// follows its "@" lines (@step N TOTAL what, @files DONE TOTAL BYTES, @fail
// why, @done), keeping the rest as the details. What Zandex can't do yet is
// shown, greyed and said so: other languages and keyboard layouts, erasing a
// whole disk, encryption. The account is asked for here and handed to the
// new system (instant-install --account), whose first start makes it.
#include <cstdint.hpp>
#include <cstring.hpp>
#include <fcntl.h>
#include <instantos/accounts.h>
#include <instantos/paths.h>
#include <syscall.hpp>
#include <ui/clipboard.hpp>
#include <ui/controls.hpp>
#include <ui/dialogs.hpp>
#include <ui/graphics.hpp>
#include <ui/shadow.hpp>
#include <ui/theme.hpp>
#include <ui/wallpaper.hpp>
#include <ui/window.hpp>

namespace installer {

using ui::Color;
using ui::Rect;

constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);
constexpr const char* kInstaller = "/bin/instant-install";
constexpr const char* kAccountFile = "/tmp/zandex-first-account";

// ---- text ------------------------------------------------------------------

void copy(char* out, std::size_t size, const char* text) {
    std::size_t n = 0;
    for (; text && text[n] && n + 1 < size; ++n) out[n] = text[n];
    out[n] = 0;
}

void append(char* out, std::size_t size, const char* text) {
    std::size_t n = 0;
    while (n < size && out[n]) ++n;
    for (std::size_t i = 0; text && text[i] && n + 1 < size; ++i) out[n++] = text[i];
    if (n < size) out[n] = 0;
}

void append_u64(char* out, std::size_t size, std::uint64_t value) {
    char digits[24];
    int d = 0;
    do {
        digits[d++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value);
    char text[24];
    int n = 0;
    while (d > 0) text[n++] = digits[--d];
    text[n] = 0;
    append(out, size, text);
}

// "300 GB", "64 GB", "750 MB", "9.4 GB" (decimal units, as disks are sold).
void append_bytes(char* out, std::size_t size, std::uint64_t bytes) {
    const char* unit = "MB";
    std::uint64_t scale = 1000000ULL;
    if (bytes >= 1000000000ULL) {
        unit = "GB";
        scale = 1000000000ULL;
    }
    const std::uint64_t tenths = (bytes * 10 + scale / 2) / scale;
    append_u64(out, size, tenths / 10);
    if (tenths < 100 && tenths % 10) {
        append(out, size, ".");
        append_u64(out, size, tenths % 10);
    }
    append(out, size, " ");
    append(out, size, unit);
}

bool starts_with(const char* text, const char* prefix) {
    for (; *prefix; ++text, ++prefix) {
        if (*text != *prefix) return false;
    }
    return true;
}

long parse_long(const char*& p) {
    while (*p == ' ') ++p;
    long value = 0;
    while (*p >= '0' && *p <= '9') value = value * 10 + (*p++ - '0');
    return value;
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// Whether `text` contains `needle`, ignoring case.
bool contains(const char* text, const char* needle) {
    if (!needle[0]) return true;
    for (; *text; ++text) {
        std::size_t i = 0;
        while (needle[i] && text[i] && lower(text[i]) == lower(needle[i])) ++i;
        if (!needle[i]) return true;
    }
    return false;
}

std::uint64_t sys(std::Syscall number, std::uint64_t a = 0, std::uint64_t b = 0, std::uint64_t c = 0) {
    return _syscall_impl(static_cast<std::uint64_t>(number), a, b, c);
}

bool sys_failed(std::uint64_t result) { return result >= static_cast<std::uint64_t>(-4095); }

std::uint64_t now_ns() { return sys(std::Syscall::GetUnixTimeNs); }

// ---- icons -----------------------------------------------------------------

struct CachedIcon {
    char name[32];
    Color color;
    int size;
    ui::Image image;
    bool loaded;
};
CachedIcon gIcons[64];
int gIconCount = 0;

const ui::Image* icon(const char* name, Color color, int size) {
    for (int i = 0; i < gIconCount; ++i) {
        CachedIcon& c = gIcons[i];
        if (c.size == size && c.color == color && std::strcmp(c.name, name) == 0) return c.loaded ? &c.image : nullptr;
    }
    if (gIconCount >= 64) return nullptr;
    CachedIcon& c = gIcons[gIconCount++];
    copy(c.name, sizeof(c.name), name);
    c.color = color;
    c.size = size;
    char path[128] = INSTANTOS_ICONS_DIR;
    append(path, sizeof(path), name);
    append(path, sizeof(path), ".svg");
    c.loaded = c.image.load_svg(path, size, size);
    if (c.loaded) c.image.tint(color);
    return c.loaded ? &c.image : nullptr;
}

void draw_icon(ui::Canvas& canvas, const char* name, int x, int y, int size, Color color) {
    if (const ui::Image* image = icon(name, color, size)) canvas.image(*image, ui::Point{ x, y });
}

// A ring of `thickness`: the part from `start` (degrees, 0 = up, clockwise)
// over `span` in `color`, the rest in `track`. The "running" mark.
void draw_ring(ui::Canvas& canvas, int cx, int cy, int r, int thickness, int start, int span, Color color, Color track) {
    // The angle of (dx, dy) in degrees, 0 at the top, clockwise, to 5 degrees.
    auto angle = [](int dx, int dy) {
        const int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
        const int lo = ax < ay ? ax : ay, hi = ax < ay ? ay : ax;
        int a = 0;
        if (hi) {
            static const int kTan[10] = { 0, 9, 18, 27, 36, 47, 58, 70, 84, 100 };   // tan(5k degrees) x 100
            const int ratio = lo * 100 / hi;
            while (a < 9 && kTan[a + 1] <= ratio) ++a;
            a *= 5;
        }
        const int base = ax > ay ? 90 - a : a;   // from the vertical axis
        if (dx >= 0 && dy < 0) return base;
        if (dx >= 0) return 180 - base;
        if (dy >= 0) return 180 + base;
        return 360 - base;
    };
    const int outer = r * r, inner = (r - thickness) * (r - thickness);
    for (int y = -r; y <= r; ++y) {
        for (int x = -r; x <= r; ++x) {
            const int d = x * x + y * y;
            if (d > outer || d < inner) continue;
            int a = angle(x, y) - start;
            while (a < 0) a += 360;
            canvas.blend_pixel(cx + x, cy + y, a <= span ? color : track, 255);
        }
    }
}

// ---- partitions --------------------------------------------------------------

// GPT type GUIDs as GPT stores them.
constexpr std::uint8_t kMsReserved[16] = {0x16, 0xE3, 0xC9, 0xE3, 0x5C, 0x0B, 0xB8, 0x4D,
                                          0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE};
constexpr std::uint8_t kWinRecovery[16] = {0xA4, 0xBB, 0x94, 0xDE, 0xD1, 0x06, 0x40, 0x4D,
                                           0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79, 0xD6, 0xAC};

enum class Kind : std::uint8_t {
    Choosable,   // can be installed onto
    Locked,      // never: the EFI system partition, Microsoft reserved (not listed)
    Unusable,    // not now: in use, too small
};

struct Part {
    std::PartitionRecord rec;
    std::PartitionDetails det;
    char dev[16];          // disk1p2
    char name[64];         // the label, the GPT name
    char fs[16];           // NTFS, ext4, FAT32 ...
    char owner[24];        // Windows, Linux, Zandex, Boot menu ...
    char reason[24];       // a chip: Too small, In use
    Kind kind;
    bool ours;             // Zandex's GPT type already (instant-install needs --erase-other otherwise)
    bool installed;        // an installed Zandex (its ext4, its type)
    bool another;          // another system's (Windows, Linux)
    std::uint64_t used;    // bytes in use, when known (mounted read-only)
};

bool same_guid(const std::uint8_t* a, const std::uint8_t* b) {
    for (int i = 0; i < 16; ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

// The kernel's statfs (KernelStatfs).
struct FsStats {
    std::uint64_t blockSize;
    std::uint64_t totalBlocks;
    std::uint64_t freeBlocks;
    std::uint64_t totalInodes;
    std::uint64_t freeInodes;
    std::uint64_t nameMax;
    std::uint32_t fsType;
    std::uint32_t reserved;
};

int read_partitions(Part* parts, int capacity, std::uint64_t need) {
    static std::PartitionRecord records[64];
    const std::uint64_t n = sys(std::Syscall::PartitionList, reinterpret_cast<std::uint64_t>(records), 64);
    if (sys_failed(n)) return 0;
    int count = 0;
    for (std::uint64_t i = 0; i < n && i < 64 && count < capacity; ++i) {
        Part& p = parts[count++];
        p = {};
        p.rec = records[i];
        sys(std::Syscall::PartitionInfo, p.rec.disk, p.rec.index, reinterpret_cast<std::uint64_t>(&p.det));
        copy(p.dev, sizeof(p.dev), "disk");
        append_u64(p.dev, sizeof(p.dev), p.rec.disk);
        append(p.dev, sizeof(p.dev), "p");
        append_u64(p.dev, sizeof(p.dev), p.rec.index);
        const char* fs = p.det.fsType;
        copy(p.fs, sizeof(p.fs), std::strcmp(fs, "ntfs") == 0        ? "NTFS"
                                 : std::strcmp(fs, "fat32") == 0     ? "FAT32"
                                 : std::strcmp(fs, "ext4") == 0      ? "ext4"
                                 : std::strcmp(fs, "bitlocker") == 0 ? "BitLocker"
                                 : std::strcmp(fs, "luks") == 0      ? "LUKS"
                                 : std::strcmp(fs, "btrfs") == 0     ? "Btrfs"
                                 : std::strcmp(fs, "swap") == 0      ? "swap"
                                                                     : "");
        const bool ours = (p.rec.flags & std::PartitionInstantOS) != 0;
        p.ours = ours;
        p.installed = ours && std::strcmp(fs, "ext4") == 0;
        const bool esp = (p.rec.flags & std::PartitionEsp) != 0;
        const bool reserved = same_guid(p.rec.typeGuid, kMsReserved);
        if (p.det.label[0]) copy(p.name, sizeof(p.name), p.det.label);
        else if (p.rec.name[0] && std::strcmp(p.rec.name, "Basic data partition") != 0) copy(p.name, sizeof(p.name), p.rec.name);
        if (esp) copy(p.owner, sizeof(p.owner), "Boot menu");
        else if (reserved || same_guid(p.rec.typeGuid, kWinRecovery)) copy(p.owner, sizeof(p.owner), "Windows");
        else if (ours) copy(p.owner, sizeof(p.owner), "Zandex");
        else if (std::strcmp(fs, "ntfs") == 0 || std::strcmp(fs, "bitlocker") == 0) copy(p.owner, sizeof(p.owner), "Windows");
        else if (std::strcmp(fs, "ext4") == 0 || std::strcmp(fs, "btrfs") == 0 || std::strcmp(fs, "luks") == 0 ||
                 std::strcmp(fs, "swap") == 0) copy(p.owner, sizeof(p.owner), "Linux");
        else if (std::strcmp(fs, "fat32") == 0) copy(p.owner, sizeof(p.owner), "Files");
        else copy(p.owner, sizeof(p.owner), "Empty");
        p.another = !ours && (std::strcmp(p.owner, "Windows") == 0 || std::strcmp(p.owner, "Linux") == 0);
        if (p.det.mountPath[0] && (p.rec.flags & std::PartitionReadOnlyMount)) {
            FsStats st = {};
            if (!sys_failed(sys(std::Syscall::Statfs, reinterpret_cast<std::uint64_t>(p.det.mountPath), 0,
                                reinterpret_cast<std::uint64_t>(&st))) && st.totalBlocks) {
                p.used = (st.totalBlocks - st.freeBlocks) * st.blockSize;
            }
        }
        p.kind = Kind::Choosable;
        if (esp || reserved) {
            p.kind = Kind::Locked;
        } else if (p.rec.flags & std::PartitionMounted) {
            p.kind = Kind::Unusable;
            copy(p.reason, sizeof(p.reason), "In use");
        } else if (need && p.rec.lengthByte < need && !p.installed) {
            p.kind = Kind::Unusable;
            copy(p.reason, sizeof(p.reason), "Too small");
        }
    }
    return count;
}

// "Disk 1 · Partition 3 · 64 GB" (people count disks from 1).
void part_title(const Part& p, char* out, std::size_t size) {
    copy(out, size, "Disk ");
    append_u64(out, size, p.rec.disk + 1);
    append(out, size, " \xC2\xB7 Partition ");
    append_u64(out, size, p.rec.index);
    append(out, size, " \xC2\xB7 ");
    append_bytes(out, size, p.rec.lengthByte);
}

// "NTFS · Windows · 48 GB used", "Zandex is installed here", "No file system".
void part_detail(const Part& p, char* out, std::size_t size) {
    out[0] = 0;
    if (p.installed) {
        copy(out, size, "Zandex is installed here");
        return;
    }
    if (p.fs[0]) {
        append(out, size, p.fs);
        append(out, size, " \xC2\xB7 ");
    }
    append(out, size, std::strcmp(p.owner, "Empty") == 0 ? "No file system" : p.owner);
    if (p.name[0] && std::strcmp(p.name, p.owner) != 0) {
        append(out, size, " \xC2\xB7 \xE2\x80\x9C");
        append(out, size, p.name);
        append(out, size, "\xE2\x80\x9D");
    }
    if (p.used) {
        append(out, size, " \xC2\xB7 ");
        append_bytes(out, size, p.used);
        append(out, size, " used");
    }
}

// ---- the languages -------------------------------------------------------------

struct Language {
    const char* name;      // in itself
    const char* english;
    bool available;
};
constexpr Language kLanguages[] = {
    { "English", "English (United States)", true },
    { "Nederlands", "Dutch", false },
    { "Deutsch", "German", false },
    { "Fran\xC3\xA7" "ais", "French", false },
    { "Espa\xC3\xB1ol", "Spanish", false },
};
constexpr int kLanguageCount = sizeof(kLanguages) / sizeof(kLanguages[0]);

// ---- the window ----------------------------------------------------------------

enum class Page : std::uint8_t { Language, Disk, Account, Installing, Done, Failed };

constexpr int kCardW = 960, kCardH = 620, kSide = 240, kPad = 40;
constexpr int kContentX = kSide + kPad, kContentW = kCardW - kSide - 2 * kPad;   // 280, 640
constexpr int kFooterY = 555;
constexpr int kRowH = 59;
constexpr int kDiskRows = 2;   // partitions shown at once, as the design (the list scrolls)

class InstallerApp : public ui::Window {
public:
    InstallerApp() = default;

protected:
    void on_create() override;
    void on_size(ui::Size size) override;
    void on_paint(ui::Canvas& canvas, const Rect& dirty) override;
    void on_timer(int id) override;
    void on_readable(std::Handle handle) override;
    void on_mouse_down(const ui::MouseEvent& mouse) override;
    void on_mouse_move(const ui::MouseEvent& mouse) override;
    void on_wheel(const ui::MouseEvent& mouse, int delta) override;
    void on_theme_changed() override;
    bool on_close() override;

private:
    // Painting
    void paint_side(ui::Canvas& c);
    void paint_language(ui::Canvas& c);
    void paint_disk(ui::Canvas& c);
    void paint_account(ui::Canvas& c);
    void paint_installing(ui::Canvas& c);
    void paint_done(ui::Canvas& c, bool ok);
    void paint_head(ui::Canvas& c, int step, const char* title, const char* subtitle);
    Rect at(int x, int y, int w, int h) const { return { card_.x + x, card_.y + y, w, h }; }

    // Flow
    void show(Page page);
    void layout();
    void next();
    void back();
    void refresh_partitions();
    void choose_partition(int index);
    void update_disk_options();
    bool account_ready(bool say);
    int strength() const;
    void start_install();
    bool run_installer(const char* const* argv);
    void line(const char* text);
    void finished(int status);
    int percent() const;

    // Lists
    int visible_language(int row) const;
    int language_rows() const;
    int disk_at(int y) const;   // the partition under card-relative y, or -1

    ui::Font title_;      // Inter Semi Bold 24
    ui::Font logo_;       // Inter Medium 18
    ui::Font initials_;   // Inter Semi Bold 20
    ui::Font mono_;       // JetBrains Mono 11
    ui::Image wall_;
    int wallW_ = 0, wallH_ = 0;
    bool wallDark_ = false;
    Rect card_ = {};

    // Language
    ui::TextBox search_{ this };
    // Disk
    ui::RadioButton optA_{ this };
    ui::RadioButton optB_{ this };
    ui::CheckBox bootFirst_{ this, "Start Zandex first when the PC turns on" };
    ui::CheckBox encrypt_{ this, "Encrypt the disk (not available yet)" };
    // Account
    ui::TextBox name_{ this };
    ui::TextBox host_{ this };
    ui::TextBox password_{ this };
    ui::TextBox confirm_{ this };
    ui::CheckBox autoLogin_{ this, "Sign in automatically" };
    // Footer
    ui::Button left_{ this };
    ui::Button back_{ this, "Back" };
    ui::Button next_{ this, "Continue" };
    ui::MessageSheet message_{ this };   // last: drawn over the rest

    Page page_ = Page::Language;
    int hoverRow_ = -1;

    Part parts_[64] = {};
    int partCount_ = 0;
    int listed_[64] = {};   // the partitions listed (not Locked), in order
    int listedCount_ = 0;
    int selected_ = -1;     // index into parts_
    int recommended_ = -1;
    int diskScroll_ = 0;
    bool updating_ = false;
    std::uint64_t need_ = 0;
    bool needKnown_ = false;
    bool live_ = false;
    bool showDetails_ = false;
    char userName_[32] = {};
    char error_[160] = {};

    // The run of instant-install
    std::uint64_t pid_ = 0;
    std::Handle out_ = 0;
    bool needRun_ = false;
    char pending_[512] = {};
    std::size_t pendingLength_ = 0;
    int step_ = 0;
    int stepCount_ = 6;
    long files_ = 0;
    long filesTotal_ = 0;
    long long bytes_ = 0;
    std::uint64_t startedNs_ = 0;
    std::uint64_t tookS_ = 0;
    char failure_[300] = {};
    char log_[64][120] = {};
    int logCount_ = 0;
    int spinnerTimer_ = 0;
    int spin_ = 0;
};

// ---- setup ------------------------------------------------------------------------

void InstallerApp::on_create() {
    title_.load(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 24);
    logo_.load(INSTANTOS_FONTS_DIR "Inter-Medium.ttf", 18);
    initials_.load(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 20);
    mono_.load(INSTANTOS_FONTS_DIR "JetBrainsMono-Regular.ttf", 11);

    search_.set_placeholder("Search languages");
    if (const ui::Image* s = icon("search", ui::theme().textDim, 16)) search_.set_icon(s);
    search_.on_change = [this](const char*) { invalidate(); };

    optA_.on_change = [this](bool on) {
        if (!on) return;
        optB_.set_checked(false);
        update_disk_options();
    };
    optB_.on_change = [this](bool on) {
        if (!on) return;
        optA_.set_checked(false);
        update_disk_options();
    };
    bootFirst_.set_checked(true);
    encrypt_.set_enabled(false);

    name_.set_placeholder("Your full name");
    host_.set_text("zandex-pc");
    password_.set_password(true);
    confirm_.set_password(true);
    name_.on_change = [this](const char*) {
        // The user name: the first word of the name, lower case, from a letter on.
        std::size_t n = 0;
        const char* text = name_.text();
        while (*text == ' ') ++text;
        for (; *text && *text != ' ' && n + 1 < sizeof(userName_); ++text) {
            const char c = lower(*text);
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
                if (n == 0 && !(c >= 'a' && c <= 'z')) continue;
                userName_[n++] = c;
            }
        }
        userName_[n] = 0;
        error_[0] = 0;
        account_ready(false);
        invalidate();
    };
    host_.on_change = [this](const char*) { account_ready(false); invalidate(); };
    password_.on_change = [this](const char*) { error_[0] = 0; account_ready(false); invalidate(); };
    confirm_.on_change = [this](const char*) { error_[0] = 0; account_ready(false); invalidate(); };

    next_.set_style(ui::Button::Style::Primary);
    left_.set_style(ui::Button::Style::Ghost);
    back_.on_click = [this] { back(); };
    next_.on_click = [this] { next(); };
    left_.on_click = [this] {
        switch (page_) {
            case Page::Language:
            case Page::Done: close(); break;
            case Page::Installing:
                showDetails_ = !showDetails_;
                left_.set_text(showDetails_ ? "Hide details" : "Show details");
                invalidate();
                break;
            case Page::Failed: {
                static char text[64 * 122 + 320];
                text[0] = 0;
                for (int i = 0; i < logCount_; ++i) {
                    append(text, sizeof(text), log_[i]);
                    append(text, sizeof(text), "\n");
                }
                append(text, sizeof(text), failure_);
                ui::clipboard_set(text, std::strlen(text));
                break;
            }
            default: break;
        }
    };
    message_.on_choice = [this](int choice) {
        if (choice == 0 && page_ == Page::Account) start_install();
    };

    ac_status_info status = {};
    live_ = ac_status(&status) == 0 && (status.flags & AC_LIVE);

    // What an install takes, asked once (the partitions too small say so).
    const char* const argv[] = { kInstaller, "--need", nullptr };
    needRun_ = true;
    if (!run_installer(argv)) needRun_ = false;
    spinnerTimer_ = set_timer(100);
    set_fullscreen(true);
    refresh_partitions();
    show(Page::Language);
}

void InstallerApp::on_theme_changed() {
    wallW_ = 0;   // the wallpaper follows the mode
    for (int i = 0; i < gIconCount; ++i) gIcons[i].image.reset();
    gIconCount = 0;
    if (const ui::Image* s = icon("search", ui::theme().textDim, 16)) search_.set_icon(s);
    show(page_);
}

void InstallerApp::on_size(ui::Size) { layout(); }

// ---- the flow -------------------------------------------------------------------------

void InstallerApp::show(Page page) {
    page_ = page;
    hoverRow_ = -1;
    const bool language = page == Page::Language, disk = page == Page::Disk, account = page == Page::Account;
    search_.set_visible(language);
    optA_.set_visible(disk);
    optB_.set_visible(disk);
    bootFirst_.set_visible(disk && !updating_);
    encrypt_.set_visible(disk);
    name_.set_visible(account);
    host_.set_visible(account);
    password_.set_visible(account);
    confirm_.set_visible(account);
    autoLogin_.set_visible(account);
    back_.set_visible(disk || account || page == Page::Failed);
    left_.set_visible(language || page == Page::Installing || page == Page::Done || page == Page::Failed);
    next_.set_visible(true);
    next_.set_enabled(true);
    next_.set_icon(nullptr);
    left_.set_icon(nullptr);
    const ui::Theme& t = ui::theme();
    back_.set_icon(icon("arrow-left", t.text, 16));
    switch (page) {
        case Page::Language:
            left_.set_text("Try without installing");
            next_.set_text("Continue");
            next_.set_icon(icon("arrow-right", t.accentText, 16));
            break;
        case Page::Disk:
            next_.set_icon(icon("arrow-right", t.accentText, 16));
            update_disk_options();
            break;
        case Page::Account:
            next_.set_text("Install Zandex");
            next_.set_icon(icon("arrow-right", t.accentText, 16));
            account_ready(false);
            name_.focus();
            break;
        case Page::Installing:
            showDetails_ = false;
            left_.set_text("Show details");
            left_.set_icon(icon("terminal", t.text, 16));
            next_.set_text("Continue");
            next_.set_enabled(false);
            break;
        case Page::Done:
            left_.set_text("Keep trying the live session");
            next_.set_text("Restart now");
            next_.set_icon(icon("reload", t.accentText, 16));
            break;
        case Page::Failed:
            left_.set_text("Copy details");
            back_.set_text("Close");
            back_.set_icon(nullptr);
            next_.set_text("Try again");
            break;
    }
    if (page != Page::Failed) back_.set_text("Back");
    if (page != Page::Disk && page != Page::Account) set_default_button(next_.enabled() ? &next_ : nullptr);
    layout();
    invalidate();
}

void InstallerApp::layout() {
    const ui::Size size = client_size();
    card_ = { (size.width - kCardW) / 2, (size.height - kCardH) / 2, kCardW, kCardH };
    if (card_.x < 0) card_.x = 0;
    if (card_.y < 0) card_.y = 0;
    search_.set_bounds(at(kContentX, 136, kContentW, 32));
    // The disk page: the options under the list and the bar.
    const int optY = 136 + kDiskRows * kRowH + 2 + 20 + 22 + 28 + 21;
    optA_.set_bounds(at(kContentX, optY, kContentW, 22));
    optB_.set_bounds(at(kContentX, optY + 46, kContentW, 22));
    bootFirst_.set_bounds(at(kContentX, optY + 98, kContentW, 22));
    encrypt_.set_bounds(at(kContentX, optY + (updating_ ? 98 : 128), kContentW, 22));
    // The account page.
    const int fx = kContentX + 88, fw = kContentW - 88;
    name_.set_bounds(at(fx, 158, fw, 32));
    host_.set_bounds(at(fx, 226, fw, 32));
    const int half = (fw - 12) / 2;
    password_.set_bounds(at(fx, 316, half, 32));
    confirm_.set_bounds(at(fx + half + 12, 316, fw - half - 12, 32));
    autoLogin_.set_bounds(at(fx, 384, fw, 22));
    // The footer.
    const ui::Font& f = ui::theme().fontMedium();
    const int nextW = f.width(next_.text()) + 52;
    next_.set_bounds(at(kContentX + kContentW - nextW, kFooterY + 17, nextW, 32));
    const int backW = f.width(back_.text()) + (page_ == Page::Failed ? 28 : 52);
    back_.set_bounds(at(kContentX, kFooterY + 17, backW, 32));
    const int leftW = f.width(left_.text()) + (page_ == Page::Installing ? 52 : 26);
    left_.set_bounds(at(back_.visible() ? kContentX + backW + 12 : kContentX, kFooterY + 17, leftW, 32));
    invalidate();
}

void InstallerApp::next() {
    switch (page_) {
        case Page::Language:
            refresh_partitions();
            show(Page::Disk);
            break;
        case Page::Disk:
            if (selected_ < 0) return;
            if (updating_) start_install();
            else show(Page::Account);
            break;
        case Page::Account: {
            if (!account_ready(true)) return;
            const Part& p = parts_[selected_];
            if (p.another) {
                char title[120] = "Erase ";
                append(title, sizeof(title), p.owner);
                append(title, sizeof(title), " on Disk ");
                append_u64(title, sizeof(title), p.rec.disk + 1);
                append(title, sizeof(title), "?");
                char body[240] = "Partition ";
                append_u64(body, sizeof(body), p.rec.index);
                append(body, sizeof(body), " holds ");
                append(body, sizeof(body), p.owner);
                if (p.used) {
                    append(body, sizeof(body), " and ");
                    append_bytes(body, sizeof(body), p.used);
                    append(body, sizeof(body), " of files");
                }
                append(body, sizeof(body), ". Installing Zandex there removes them, and they can\xE2\x80\x99t be brought back. "
                                           "The other partitions stay as they are.");
                message_.show(title, body, "Erase and install", "Cancel");
            } else {
                start_install();
            }
            break;
        }
        case Page::Done:
            sys(std::Syscall::Reboot, static_cast<std::uint64_t>(std::RebootMode::Restart));
            break;
        case Page::Failed:
            refresh_partitions();
            show(Page::Disk);
            break;
        default: break;
    }
}

void InstallerApp::back() {
    switch (page_) {
        case Page::Disk: show(Page::Language); break;
        case Page::Account: show(Page::Disk); break;
        case Page::Failed: close(); break;
        default: break;
    }
}

bool InstallerApp::on_close() {
    if (pid_ && !needRun_) {
        message_.show("Zandex is being installed",
                      "Closing now would leave the partition half written. Wait until it\xE2\x80\x99s done.", "OK");
        return false;
    }
    std::unlink(kAccountFile);
    return true;
}

// ---- the disk page ------------------------------------------------------------------------

void InstallerApp::refresh_partitions() {
    const long was = selected_ >= 0 ? static_cast<long>(parts_[selected_].rec.disk) * 1000 + parts_[selected_].rec.index : -1;
    partCount_ = read_partitions(parts_, 64, needKnown_ ? need_ : 0);
    listedCount_ = 0;
    selected_ = -1;
    recommended_ = -1;
    std::uint64_t best = 0;
    for (int i = 0; i < partCount_; ++i) {
        const Part& p = parts_[i];
        if (p.kind == Kind::Locked) continue;
        listed_[listedCount_++] = i;
        if (p.kind != Kind::Choosable) continue;
        if (static_cast<long>(p.rec.disk) * 1000 + p.rec.index == was) selected_ = i;
        // Recommended: an installed Zandex, else the biggest that isn't another system's.
        const std::uint64_t score = p.installed ? ~0ULL : (p.another ? 0 : p.rec.lengthByte);
        if (score > best) {
            best = score;
            recommended_ = i;
        }
    }
    if (selected_ < 0) selected_ = recommended_;
    diskScroll_ = 0;
    choose_partition(selected_);
}

void InstallerApp::choose_partition(int index) {
    if (index >= 0 && parts_[index].kind != Kind::Choosable) return;
    selected_ = index;
    const bool installed = index >= 0 && parts_[index].installed;
    optA_.set_checked(true);
    optB_.set_checked(false);
    optA_.set_text(installed ? "Update Zandex" : "Install on this partition");
    optB_.set_text(installed ? "Erase it and install fresh" : "Erase the whole disk");
    update_disk_options();
}

void InstallerApp::update_disk_options() {
    const bool installed = selected_ >= 0 && parts_[selected_].installed;
    updating_ = installed && optA_.checked();
    optA_.set_enabled(selected_ >= 0);
    optB_.set_enabled(selected_ >= 0 && installed);   // erasing a whole disk: not yet
    bootFirst_.set_visible(page_ == Page::Disk && !updating_);
    if (page_ == Page::Disk) {
        next_.set_text(updating_ ? "Update Zandex" : "Continue");
        next_.set_enabled(selected_ >= 0);
        set_default_button(next_.enabled() ? &next_ : nullptr);
        layout();
    }
    invalidate();
}

int InstallerApp::disk_at(int y) const {
    if (y < 136 || y >= 136 + kDiskRows * kRowH) return -1;
    const int row = (y - 136) / kRowH + diskScroll_;
    return row < listedCount_ ? listed_[row] : -1;
}

// ---- the account page ---------------------------------------------------------------------

int InstallerApp::strength() const {
    const char* p = password_.text();
    const std::size_t n = std::strlen(p);
    if (n == 0) return -1;
    bool upper = false, lowerCase = false, digit = false, other = false;
    for (const char* c = p; *c; ++c) {
        if (*c >= 'A' && *c <= 'Z') upper = true;
        else if (*c >= 'a' && *c <= 'z') lowerCase = true;
        else if (*c >= '0' && *c <= '9') digit = true;
        else other = true;
    }
    int score = n >= 8 ? 1 : 0;
    if (n >= 12) ++score;
    if (upper && lowerCase) ++score;
    if (digit || other) ++score;
    return n < 6 ? 0 : (score < 1 ? 1 : score);
}

bool InstallerApp::account_ready(bool say) {
    const char* problem = nullptr;
    if (!name_.text()[0]) problem = "Type your name.";
    else if (!userName_[0]) problem = "Your name needs a letter (a-z) to make a user name from.";
    else if (std::strcmp(userName_, "root") == 0 || std::strcmp(userName_, "live") == 0) problem = "Choose another name.";
    else if (!host_.text()[0]) problem = "Give the computer a name.";
    else if (!password_.text()[0]) problem = "Choose a password.";
    else if (std::strcmp(password_.text(), confirm_.text()) != 0) problem = "The passwords don\xE2\x80\x99t match.";
    else {
        for (const char* c = password_.text(); *c; ++c) {
            if (*c == '\n' || *c == '\r') problem = "A password can\xE2\x80\x99t have line breaks.";
        }
        for (const char* c = name_.text(); *c; ++c) {
            if (*c == '\n' || *c == '\r') problem = "A name can\xE2\x80\x99t have line breaks.";
        }
    }
    if (say) copy(error_, sizeof(error_), problem ? problem : "");
    if (page_ == Page::Account) {
        next_.set_enabled(problem == nullptr);
        set_default_button(next_.enabled() ? &next_ : nullptr);
    }
    if (say) invalidate();
    return problem == nullptr;
}

// ---- running instant-install ------------------------------------------------------------

bool InstallerApp::run_installer(const char* const* argv) {
    std::Handle pipe[2] = {};
    if (sys_failed(std::pipe(pipe))) return false;
    // The child gets the pipe as stdout and stderr; ours are put back after.
    constexpr std::uint64_t kFile = 1ULL << 48;
    const std::Handle savedOut = std::dup(kFile | 1);
    const std::Handle savedErr = std::dup(kFile | 2);
    std::dup2(pipe[1], kFile | 1);
    std::dup2(pipe[1], kFile | 2);
    static const char* const env[] = { "PATH=/bin:/usr/bin", "HOME=/root", nullptr };
    const std::uint64_t pid = std::spawn(argv[0], argv, env);
    // Ours back, or none when there were none (an app started from the
    // desktop has no stdout): a write end left here would keep the pipe open
    // after the child, so its end would never be seen.
    if (!sys_failed(savedOut)) {
        std::dup2(savedOut, kFile | 1);
        std::close(savedOut);
    } else {
        std::close(kFile | 1);
    }
    if (!sys_failed(savedErr)) {
        std::dup2(savedErr, kFile | 2);
        std::close(savedErr);
    } else {
        std::close(kFile | 2);
    }
    std::close(pipe[1]);
    if (pid == fail || sys_failed(pid)) {
        std::close(pipe[0]);
        return false;
    }
    pid_ = pid;
    out_ = pipe[0];
    pendingLength_ = 0;
    watch(out_);
    return true;
}

void InstallerApp::on_readable(std::Handle handle) {
    if (handle != out_) return;
    char buffer[1024];
    const std::uint64_t n = std::read(out_, buffer, sizeof(buffer));
    if (n == 0 || sys_failed(n)) {
        unwatch(out_);
        std::close(out_);
        out_ = 0;
        if (pendingLength_) {
            pending_[pendingLength_] = 0;
            line(pending_);
            pendingLength_ = 0;
        }
        int status = -1;
        std::wait(pid_, &status, 0);
        pid_ = 0;
        finished(status);
        return;
    }
    for (std::uint64_t i = 0; i < n; ++i) {
        const char c = buffer[i];
        if (c == '\n' || pendingLength_ + 1 >= sizeof(pending_)) {
            pending_[pendingLength_] = 0;
            line(pending_);
            pendingLength_ = 0;
            if (c == '\n') continue;
        }
        pending_[pendingLength_++] = c;
    }
}

// One line of instant-install's output.
void InstallerApp::line(const char* text) {
    if (needRun_) {
        const char* p = text;
        const long long value = parse_long(p);
        if (value > 0) {
            need_ = static_cast<std::uint64_t>(value);
            needKnown_ = true;
        }
        return;
    }
    if (starts_with(text, "@step ")) {
        const char* p = text + 6;
        step_ = static_cast<int>(parse_long(p));
        stepCount_ = static_cast<int>(parse_long(p));
        invalidate();
        return;
    }
    if (starts_with(text, "@files ")) {
        const char* p = text + 7;
        files_ = parse_long(p);
        filesTotal_ = parse_long(p);
        bytes_ = parse_long(p);
        invalidate();
        return;
    }
    if (starts_with(text, "@fail ")) {
        copy(failure_, sizeof(failure_), text + 6);
        return;
    }
    if (starts_with(text, "@done")) return;
    if (logCount_ == 64) {
        for (int i = 1; i < 64; ++i) copy(log_[i - 1], sizeof(log_[0]), log_[i]);
        --logCount_;
    }
    copy(log_[logCount_++], sizeof(log_[0]), text);
    if (showDetails_) invalidate();
}

void InstallerApp::finished(int status) {
    if (needRun_) {
        needRun_ = false;
        if (page_ == Page::Disk || page_ == Page::Language) refresh_partitions();
        return;
    }
    std::unlink(kAccountFile);
    tookS_ = (now_ns() - startedNs_) / 1000000000ULL;
    const bool ok = (status & 0x7F) == 0 && ((status >> 8) & 0xFF) == 0;
    if (ok) {
        step_ = stepCount_ + 1;
        show(Page::Done);
    } else {
        if (!failure_[0]) copy(failure_, sizeof(failure_), "instant-install stopped without saying why.");
        show(Page::Failed);
    }
}

int InstallerApp::percent() const {
    // Each step's share of the time (copying the system and unpacking the
    // toolchain are most of it); the copy's own share by files.
    static const int kInstall[6] = { 2, 6, 52, 32, 4, 4 };
    static const int kUpdate[5] = { 2, 60, 30, 4, 4 };
    const int* shares = stepCount_ == 5 ? kUpdate : kInstall;
    int total = 0;
    for (int i = 0; i < stepCount_ && i < step_ - 1; ++i) total += shares[i];
    const bool copying = (stepCount_ == 6 && step_ == 3) || (stepCount_ == 5 && step_ == 2);
    if (copying && filesTotal_ > 0) total += static_cast<int>(shares[step_ - 1] * files_ / filesTotal_);
    return total > 100 ? 100 : total;
}

void InstallerApp::start_install() {
    if (selected_ < 0) return;
    if (pid_ && needRun_) {
        // Still measuring (a quick user): its answer is not needed now.
        unwatch(out_);
        std::close(out_);
        out_ = 0;
        std::wait(pid_, nullptr, 0);
        pid_ = 0;
        needRun_ = false;
    }
    const Part& p = parts_[selected_];
    static char dev[16];
    copy(dev, sizeof(dev), p.dev);
    static char host[64];
    copy(host, sizeof(host), host_.text());
    const char* argv[16];
    int n = 0;
    argv[n++] = kInstaller;
    argv[n++] = "--yes";
    argv[n++] = "--progress";
    if (updating_) {
        argv[n++] = "--update";
    } else {
        // Any partition not Zandex's yet (an empty one too): the user saw
        // what goes on the Disk step, and another system's was asked again.
        if (!p.ours) argv[n++] = "--erase-other";
        if (bootFirst_.checked()) argv[n++] = "--boot-first";
        // The account, for the new system's first start (0600, removed when done).
        std::unlink(kAccountFile);
        const std::FileHandle f = std::open(kAccountFile, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (f == fail) {
            copy(failure_, sizeof(failure_), "The account could not be written down for the new system (/tmp).");
            show(Page::Failed);
            return;
        }
        char text[400] = "name=";
        append(text, sizeof(text), userName_);
        append(text, sizeof(text), "\ndisplay=");
        append(text, sizeof(text), name_.text());
        append(text, sizeof(text), "\npassword=");
        append(text, sizeof(text), password_.text());
        append(text, sizeof(text), autoLogin_.checked() ? "\nauto=1\n" : "\nauto=0\n");
        std::write(f, text, std::strlen(text));
        std::close(f);
        for (char& c : text) c = 0;
        argv[n++] = "--account";
        argv[n++] = kAccountFile;
        argv[n++] = "--hostname";
        argv[n++] = host;
    }
    argv[n++] = dev;
    argv[n] = nullptr;
    stepCount_ = updating_ ? 5 : 6;
    step_ = 0;
    files_ = filesTotal_ = 0;
    bytes_ = 0;
    failure_[0] = 0;
    logCount_ = 0;
    startedNs_ = now_ns();
    show(Page::Installing);
    if (!run_installer(argv)) {
        std::unlink(kAccountFile);
        copy(failure_, sizeof(failure_), "The installer (/bin/instant-install) could not be started.");
        show(Page::Failed);
    }
}

void InstallerApp::on_timer(int id) {
    if (id == spinnerTimer_ && page_ == Page::Installing) {
        spin_ = (spin_ + 30) % 360;
        invalidate();
    }
}

// ---- the lists' mouse ---------------------------------------------------------------

int InstallerApp::language_rows() const {
    int n = 0;
    for (int i = 0; i < kLanguageCount; ++i) {
        if (contains(kLanguages[i].name, search_.text()) || contains(kLanguages[i].english, search_.text())) ++n;
    }
    return n;
}

int InstallerApp::visible_language(int row) const {
    for (int i = 0; i < kLanguageCount; ++i) {
        if (contains(kLanguages[i].name, search_.text()) || contains(kLanguages[i].english, search_.text())) {
            if (row-- == 0) return i;
        }
    }
    return -1;
}

void InstallerApp::on_mouse_down(const ui::MouseEvent& mouse) {
    const int x = mouse.x - card_.x, y = mouse.y - card_.y;
    if (x < kContentX || x >= kContentX + kContentW) return;
    if (page_ == Page::Disk) {
        const int index = disk_at(y);
        if (index >= 0) choose_partition(index);
    }
}

void InstallerApp::on_mouse_move(const ui::MouseEvent& mouse) {
    const int x = mouse.x - card_.x, y = mouse.y - card_.y;
    int row = -1;
    if (x >= kContentX && x < kContentX + kContentW) {
        if (page_ == Page::Language && y >= 188 && y < 188 + language_rows() * kRowH) row = (y - 188) / kRowH;
        if (page_ == Page::Disk && disk_at(y) >= 0) row = (y - 136) / kRowH;
    }
    if (row != hoverRow_) {
        hoverRow_ = row;
        invalidate();
    }
}

void InstallerApp::on_wheel(const ui::MouseEvent&, int delta) {
    if (page_ != Page::Disk || listedCount_ <= kDiskRows) return;
    diskScroll_ += delta > 0 ? -1 : 1;
    if (diskScroll_ < 0) diskScroll_ = 0;
    if (diskScroll_ > listedCount_ - kDiskRows) diskScroll_ = listedCount_ - kDiskRows;
    invalidate();
}

// ---- painting -------------------------------------------------------------------------

void InstallerApp::on_paint(ui::Canvas& canvas, const Rect&) {
    const ui::Theme& t = ui::theme();
    const ui::Size size = client_size();
    // The wallpaper, made once per size and mode.
    if (wallW_ != size.width || wallH_ != size.height || wallDark_ != t.dark) {
        if (wall_.create(size.width, size.height, t.canvas)) {
            ui::Canvas wc(reinterpret_cast<std::uint32_t*>(wall_.pixels()), size.width, size.height, size.width);
            if (!ui::draw_mark_wallpaper(wc)) wc.clear(t.canvas);
        }
        wallW_ = size.width;
        wallH_ = size.height;
        wallDark_ = t.dark;
    }
    if (wall_.valid()) canvas.copy(wall_, { 0, 0, size.width, size.height }, { 0, 0 });
    else canvas.clear(t.canvas);

    ui::draw_drop_shadow(canvas, card_, 16, 48, 16, t.shadow, t.dark ? 0.5f : 0.14f);
    canvas.fill_rounded(card_, 16, t.window);
    // The sidebar: the card's left part in the panel colour.
    canvas.fill_rounded({ card_.x + 1, card_.y + 1, kSide, kCardH - 2 }, 15, t.panel);
    canvas.fill({ card_.x + 24, card_.y + 1, kSide - 23, kCardH - 2 }, t.panel);
    canvas.fill({ card_.x + kSide, card_.y + 1, 1, kCardH - 2 }, t.divider);
    canvas.frame(card_, t.border, 1, 16);
    paint_side(canvas);
    // The footer's line.
    canvas.fill({ card_.x + kSide + 1, card_.y + kFooterY, kCardW - kSide - 2, 1 }, t.divider);

    switch (page_) {
        case Page::Language: paint_language(canvas); break;
        case Page::Disk: paint_disk(canvas); break;
        case Page::Account: paint_account(canvas); break;
        case Page::Installing: paint_installing(canvas); break;
        case Page::Done: paint_done(canvas, true); break;
        case Page::Failed: paint_done(canvas, false); break;
    }
}

void InstallerApp::paint_side(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    draw_icon(c, "zandex-mark", card_.x + 29, card_.y + 29, 22, t.text);
    c.text(at(62, 26, 140, 28), "Zandex", logo_, t.text, ui::AlignLeft | ui::AlignMiddle);

    static const char* kSteps[5] = { "Language", "Disk", "Account", "Install", "Done" };
    const int current = page_ == Page::Language ? 0
                      : page_ == Page::Disk     ? 1
                      : page_ == Page::Account  ? 2
                      : page_ == Page::Installing || page_ == Page::Failed ? 3
                                                : 4;
    for (int i = 0; i < 5; ++i) {
        const Rect row = at(20, 80 + i * 40, 199, 36);
        // An update has no account step: it counts as done once chosen.
        const bool done = i < current;
        const bool active = i == current;
        if (active) c.fill_rounded(row, 8, t.accentSoft);
        const ui::Point dot{ row.x + 19, row.y + 18 };
        char n[2] = { static_cast<char>('1' + i), 0 };
        if (done) {
            c.fill_circle(dot, 11, t.success);
            draw_icon(c, "check", dot.x - 7, dot.y - 7, 14, t.accentText);
        } else if (active) {
            c.fill_circle(dot, 11, page_ == Page::Failed ? t.danger : t.accent);
            c.text({ dot.x - 11, dot.y - 11, 22, 22 }, n, t.fontSmallMedium(), t.accentText, ui::AlignCenter | ui::AlignMiddle);
        } else {
            c.fill_circle(dot, 11, t.borderControl);
            c.fill_circle(dot, 10, t.panel);
            c.text({ dot.x - 11, dot.y - 11, 22, 22 }, n, t.fontSmall(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
        }
        c.text({ row.x + 40, row.y, 150, 36 }, kSteps[i], active ? t.fontTitle() : t.font(), active ? t.text : done ? t.text : t.textDim,
               ui::AlignLeft | ui::AlignMiddle);
    }

    // The version, and what has changed on this PC so far.
#ifdef ZANDEX_VERSION
    const char* version = "Zandex " ZANDEX_VERSION;
#else
    // __DATE__ is "Dec  8 2026".
    static char version[40] = {};
    if (!version[0]) {
        const char* date = __DATE__;
        copy(version, sizeof(version), "Zandex \xC2\xB7 ");
        char day[3] = { date[4] == ' ' ? date[5] : date[4], date[4] == ' ' ? static_cast<char>(0) : date[5], 0 };
        append(version, sizeof(version), day);
        append(version, sizeof(version), " ");
        char month[4] = { date[0], date[1], date[2], 0 };
        append(version, sizeof(version), month);
        append(version, sizeof(version), " ");
        append(version, sizeof(version), date + 7);
    }
#endif
    c.text(at(29, 543, 200, 16), version, mono_, t.textDim, ui::AlignLeft | ui::AlignMiddle);
    const char* first = page_ == Page::Installing ? (updating_ ? "Updating Zandex" : "Installing")
                      : page_ == Page::Done      ? "Installed. It starts"
                      : live_                    ? "Live session \xC2\xB7 nothing is"
                                                 : "Nothing on this PC";
    const char* second = page_ == Page::Installing ? "keep the PC on"
                       : page_ == Page::Done      ? "after a restart"
                       : live_                    ? "changed yet"
                                                  : "is changed yet";
    c.text(at(29, 559, 200, 18), first, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    c.text(at(29, 576, 200, 18), second, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
}

void InstallerApp::paint_head(ui::Canvas& c, int step, const char* title, const char* subtitle) {
    const ui::Theme& t = ui::theme();
    char label[16] = "Step ";
    append_u64(label, sizeof(label), static_cast<std::uint64_t>(step));
    append(label, sizeof(label), " of 5");
    c.text(at(kContentX, 35, kContentW, 18), label, t.fontSmallMedium(), t.accent, ui::AlignLeft | ui::AlignMiddle);
    c.text(at(kContentX, 57, kContentW, 36), title, title_, t.text, ui::AlignLeft | ui::AlignMiddle, -1.0f);
    c.text(at(kContentX, 96, kContentW, 20), subtitle, t.font(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
}

void InstallerApp::paint_language(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    paint_head(c, 1, "Welcome. Pick your language",
               "You can try Zandex without installing. Nothing on this computer changes until the last step.");
    const int rows = language_rows();
    if (rows > 0) {
        const Rect list = at(kContentX, 188, kContentW, rows * kRowH + 1);
        c.fill_rounded(list, 12, t.window);
        for (int r = 0; r < rows; ++r) {
            const Language& l = kLanguages[visible_language(r)];
            const Rect row = at(kContentX + 1, 188 + 1 + r * kRowH, kContentW - 2, kRowH - 1);
            const bool chosen = l.available;   // English: the only one there is yet
            if (chosen) {
                if (r == 0) c.fill_top_rounded(row, 11, t.accentSoft);
                else c.fill(row, t.accentSoft);
            } else if (r == hoverRow_) {
                c.fill(row, t.controlHover);
            }
            if (r > 0) c.fill({ row.x, row.y - 1, row.width, 1 }, t.divider);
            const Color ink = l.available ? t.text : t.textDisabled;
            c.text({ row.x + 16, row.y + 11, 400, 20 }, l.name, t.font(), ink, ui::AlignLeft | ui::AlignMiddle);
            c.text({ row.x + 16, row.y + 30, 400, 18 }, l.english, t.fontSmall(), l.available ? t.textDim : t.textDisabled,
                   ui::AlignLeft | ui::AlignMiddle);
            if (chosen) draw_icon(c, "check", row.x + row.width - 32, row.y + 21, 16, t.accent);
            else c.text({ row.x + row.width - 216, row.y, 200, kRowH - 1 }, "Coming later", t.fontSmall(), t.textDisabled,
                        ui::AlignRight | ui::AlignMiddle);
        }
        c.frame(list, t.border, 1, 12);
    } else {
        c.text(at(kContentX, 188, kContentW, 40), "No language matches. Zandex is in English for now.", t.font(), t.textDim,
               ui::AlignLeft | ui::AlignMiddle);
    }
    // The keyboard layout: US, the only one the kernel types yet.
    const int ky = 188 + kRowH * kLanguageCount + 21;
    draw_icon(c, "keyboard", card_.x + kContentX, card_.y + ky + 8, 16, t.textDim);
    c.text(at(kContentX + 28, ky, 200, 32), "Keyboard layout", t.font(), t.text, ui::AlignLeft | ui::AlignMiddle);
    const Rect box = at(kContentX + kContentW - 220, ky, 220, 32);
    c.fill_rounded(box, t.radius, t.subtle);
    c.frame(box, t.border, 1, t.radius);
    c.text({ box.x + 12, box.y, 150, 32 }, "US", t.font(), t.text, ui::AlignLeft | ui::AlignMiddle);
    c.text({ box.x + 40, box.y, 168, 32 }, "more layouts later", t.fontSmall(), t.textDisabled, ui::AlignRight | ui::AlignMiddle);
}

void InstallerApp::paint_disk(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    paint_head(c, 2, "Where should Zandex go?", "Choose a partition. We show exactly what will be erased before anything happens.");
    if (listedCount_ == 0) {
        const Rect box = at(kContentX, 136, kContentW, 76);
        c.fill_rounded(box, 12, t.infoSoft);
        draw_icon(c, "info", box.x + 16, box.y + 16, 16, t.info);
        c.text({ box.x + 44, box.y + 10, box.width - 60, 24 }, "No disk Zandex can use was found", t.fontMedium(), t.info,
               ui::AlignLeft | ui::AlignMiddle);
        c.text({ box.x + 44, box.y + 34, box.width - 60, 32 },
               "Zandex installs on a partition of a SATA disk. Make one in Windows\xE2\x80\x99 Disk Management, then come back.",
               t.fontSmall(), t.info, ui::AlignLeft | ui::AlignMiddle);
        return;
    }
    const int shown = listedCount_ < kDiskRows ? listedCount_ : kDiskRows;
    const Rect list = at(kContentX, 136, kContentW, shown * kRowH + 1);
    c.fill_rounded(list, 12, t.window);
    for (int r = 0; r < shown; ++r) {
        const int index = listed_[r + diskScroll_];
        const Part& p = parts_[index];
        const Rect row = at(kContentX + 1, 136 + 1 + r * kRowH, kContentW - 2, kRowH - 1);
        const bool chosen = index == selected_;
        const bool usable = p.kind == Kind::Choosable;
        if (chosen) {
            if (r == 0) c.fill_top_rounded(row, 11, t.accentSoft);
            else c.fill(row, t.accentSoft);
        } else if (r == hoverRow_ && usable) {
            c.fill(row, t.controlHover);
        }
        if (r > 0) c.fill({ row.x, row.y - 1, row.width, 1 }, t.divider);
        // The radio.
        const ui::Point dot{ row.x + 24, row.y + 29 };
        if (chosen) {
            c.fill_circle(dot, 9, t.accent);
            c.fill_circle(dot, 3, t.accentText);
        } else {
            c.fill_circle(dot, 9, usable ? t.borderControl : t.border);
            c.fill_circle(dot, 8, t.window);
        }
        char title[80], detail[120];
        part_title(p, title, sizeof(title));
        part_detail(p, detail, sizeof(detail));
        c.text({ row.x + 46, row.y + 11, 440, 20 }, title, t.font(), usable ? t.text : t.textDisabled, ui::AlignLeft | ui::AlignMiddle);
        c.text({ row.x + 46, row.y + 30, 440, 18 }, detail, t.fontSmall(), usable ? t.textDim : t.textDisabled,
               ui::AlignLeft | ui::AlignMiddle);
        // The chip on the right.
        const char* chip = !usable ? p.reason : index == recommended_ ? "Recommended" : nullptr;
        if (chip && chip[0]) {
            const bool rec = usable;
            const int w = t.fontSmallMedium().width(chip) + 34;
            const Rect cr{ row.x + row.width - 16 - w, row.y + 19, w, 22 };
            if (!rec || t.dark) c.fill_rounded(cr, 6, rec ? t.accentSoft : t.subtle);
            draw_icon(c, rec ? "arrow-right-circle" : "minus-circle", cr.x + 8, cr.y + 4, 14, rec ? t.accent : t.textDim);
            c.text({ cr.x + 26, cr.y, w - 30, 22 }, chip, t.fontSmallMedium(), rec ? t.accent : t.textDim,
                   ui::AlignLeft | ui::AlignMiddle);
        }
    }
    c.frame(list, t.border, 1, 12);
    if (listedCount_ > kDiskRows) {
        char more[48] = {};
        append_u64(more, sizeof(more), static_cast<std::uint64_t>(listedCount_));
        append(more, sizeof(more), " partitions \xC2\xB7 scroll for more");
        c.text(at(kContentX, 136 + shown * kRowH + 3, kContentW, 16), more, t.fontSmall(), t.textDim, ui::AlignRight | ui::AlignMiddle);
    }

    // After install: the chosen partition's disk, partition by partition, in disk order.
    const int by = 136 + kDiskRows * kRowH + 2 + 20;
    c.text(at(kContentX, by, kContentW, 18), "After install", t.fontSmallMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
    const Rect bar = at(kContentX, by + 22, kContentW, 28);
    c.fill_rounded(bar, 6, t.subtle);
    if (selected_ >= 0) {
        const std::uint32_t disk = parts_[selected_].rec.disk;
        int order[64];
        int count = 0;
        std::uint64_t start = ~0ULL, end = 0;
        for (int i = 0; i < partCount_; ++i) {
            if (parts_[i].rec.disk != disk) continue;
            // Insertion by start.
            int at = count++;
            while (at > 0 && parts_[order[at - 1]].rec.startByte > parts_[i].rec.startByte) {
                order[at] = order[at - 1];
                --at;
            }
            order[at] = i;
            if (parts_[i].rec.startByte < start) start = parts_[i].rec.startByte;
            if (parts_[i].rec.startByte + parts_[i].rec.lengthByte > end) end = parts_[i].rec.startByte + parts_[i].rec.lengthByte;
        }
        const std::uint64_t span = end > start ? end - start : 1;
        int x = bar.x;
        for (int k = 0; k < count && x < bar.right(); ++k) {
            const Part& p = parts_[order[k]];
            int w = static_cast<int>(static_cast<std::uint64_t>(bar.width) * p.rec.lengthByte / span);
            if (w < 24) w = 24;
            if (k == count - 1 || x + w > bar.right()) w = bar.right() - x;
            const bool chosen = order[k] == selected_;
            const bool tiny = w < 70;
            const Color fill = chosen ? t.accent : tiny ? t.textDim : t.subtle;
            const Rect seg{ x, bar.y, w, bar.height };
            // Rounded where the bar is: the first segment's left, the last one's right.
            c.fill_rounded(seg, 6, fill);
            if (k > 0) c.fill({ seg.x, seg.y, w < 8 ? w : 8, seg.height }, fill);
            if (k < count - 1) c.fill({ seg.right() - (w < 8 ? w : 8), seg.y, w < 8 ? w : 8, seg.height }, fill);
            if (k > 0) c.fill({ x, bar.y, 2, bar.height }, t.window);
            if (!tiny) {
                char label[80];
                copy(label, sizeof(label), chosen ? "Zandex" : (std::strcmp(p.owner, "Empty") == 0 ? "Free" : p.owner));
                append(label, sizeof(label), " \xC2\xB7 ");
                append_bytes(label, sizeof(label), p.rec.lengthByte);
                if (!chosen) append(label, sizeof(label), " (kept)");
                char fit[80];
                t.fontSmallMedium().fit(label, w - 18, fit, sizeof(fit));
                c.text({ x + 10, bar.y, w - 12, bar.height }, fit, t.fontSmallMedium(), chosen ? t.accentText : t.text,
                       ui::AlignLeft | ui::AlignMiddle);
            }
            x += w;
        }
    }

    // The options' second lines.
    const bool installed = selected_ >= 0 && parts_[selected_].installed;
    const Rect a = optA_.bounds(), b = optB_.bounds();
    char subA[200] = {};
    Color inkA = t.textDim;
    if (installed) {
        copy(subA, sizeof(subA), "Replaces the system\xE2\x80\x99s files. Your files, accounts, settings and apps stay.");
    } else if (selected_ >= 0 && parts_[selected_].another) {
        const Part& p = parts_[selected_];
        copy(subA, sizeof(subA), "Removes ");
        append(subA, sizeof(subA), p.owner);
        if (p.used) {
            append(subA, sizeof(subA), " and its ");
            append_bytes(subA, sizeof(subA), p.used);
            append(subA, sizeof(subA), " of files");
        }
        append(subA, sizeof(subA), " from this PC. The other partitions stay as they are.");
        inkA = t.danger;
    } else {
        copy(subA, sizeof(subA), "Erases this partition. The other partitions, and the systems on them, stay as they are.");
    }
    c.text({ a.x + 28, a.bottom(), kContentW - 28, 18 }, subA, t.fontSmall(), inkA, ui::AlignLeft | ui::AlignMiddle);
    c.text({ b.x + 28, b.bottom(), kContentW - 28, 18 },
           installed ? "Removes every file on it, then installs a new Zandex"
                     : "Not available yet: Zandex can\xE2\x80\x99t partition a disk. Make a partition first.",
           t.fontSmall(), installed ? t.danger : t.textDisabled, ui::AlignLeft | ui::AlignMiddle);
}

void InstallerApp::paint_account(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    paint_head(c, 3, "Create your account", "This is the administrator. You can add other people later in Settings.");
    // The avatar: the name's initials.
    const ui::Point center{ card_.x + kContentX + 36, card_.y + 136 + 36 };
    c.fill_circle(center, 36, t.accentSoft);
    char initials[8] = {};
    {
        int n = 0;
        bool start = true;
        for (const char* p = name_.text(); *p && n < 2; ++p) {
            if (*p == ' ') {
                start = true;
            } else if (start) {
                initials[n++] = (*p >= 'a' && *p <= 'z') ? static_cast<char>(*p - 'a' + 'A') : *p;
                start = false;
            }
        }
        if (n == 0) initials[0] = '?';
    }
    c.text({ center.x - 36, center.y - 36, 72, 72 }, initials, initials_, t.accent, ui::AlignCenter | ui::AlignMiddle);

    const int fx = kContentX + 88, fw = kContentW - 88;
    const int half = (fw - 12) / 2;
    c.text(at(fx, 136, fw, 18), "Your name", t.fontSmallMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
    c.text(at(fx, 204, fw, 18), "Computer name", t.fontSmallMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
    c.text(at(fx, 262, fw, 18), "Other devices see this name on the network", t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    c.text(at(fx, 294, half, 18), "Password", t.fontSmallMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
    c.text(at(fx + half + 12, 294, half, 18), "Confirm password", t.fontSmallMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
    // How strong the password is: four segments and a word.
    const int s = strength();
    static const char* kWords[5] = { "Too short", "Weak", "Fair", "Good", "Strong" };
    const Color tone = s <= 1 ? t.danger : s == 2 ? t.warning : t.success;
    const int segW = (fw - 72 - 3 * 8) / 4;
    for (int i = 0; i < 4; ++i) {
        const bool lit = s >= 0 && i < (s == 0 ? 1 : s);
        c.fill_rounded(at(fx + i * (segW + 8), 362, segW, 3), 1, lit ? tone : t.subtle);
    }
    if (s >= 0) c.text(at(fx + fw - 72, 354, 72, 18), kWords[s], t.fontSmallMedium(), tone, ui::AlignRight | ui::AlignMiddle);
    // Who they'll be, and what root gets.
    char who[200] = {};
    if (userName_[0]) {
        copy(who, sizeof(who), "You sign in as ");
        append(who, sizeof(who), userName_);
        append(who, sizeof(who), "; your files go in /Users/");
        append(who, sizeof(who), userName_);
        append(who, sizeof(who), ". root gets the same password.");
    }
    c.text(at(fx, 418, fw, 18), who, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    if (error_[0]) c.text(at(fx, 444, fw, 18), error_, t.fontSmall(), t.danger, ui::AlignLeft | ui::AlignMiddle);
}

void InstallerApp::paint_installing(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    const int p = percent();
    char sub[160] = {};
    const std::uint64_t elapsed = (now_ns() - startedNs_) / 1000000000ULL;
    std::uint64_t left = 0;
    if (p >= 5 && p < 100) left = elapsed * static_cast<std::uint64_t>(100 - p) / static_cast<std::uint64_t>(p);
    if (left > 0) {
        if (left < 90) {
            copy(sub, sizeof(sub), "About a minute left");
        } else {
            copy(sub, sizeof(sub), "About ");
            append_u64(sub, sizeof(sub), (left + 30) / 60);
            append(sub, sizeof(sub), " minutes left");
        }
        append(sub, sizeof(sub), ". You can keep using the live session meanwhile.");
    } else {
        copy(sub, sizeof(sub), "Working out how long it takes. You can keep using the live session meanwhile.");
    }
    paint_head(c, 4, updating_ ? "Updating Zandex" : "Installing Zandex", sub);

    const Rect bar = at(kContentX, 136, kContentW, 8);
    c.fill_rounded(bar, 4, t.subtle);
    if (p > 0) {
        const int w = bar.width * p / 100;
        c.fill_rounded({ bar.x, bar.y, w > 8 ? w : 8, bar.height }, 4, t.accent);
    }
    static const char* kInstall[6] = { "Erase the partition", "Make the file system", "Copy system files",
                                       "Unpack the toolchain and the browser", "Set up the start-up menu", "Prepare your account" };
    static const char* kUpdate[5] = { "Open Zandex", "Replace the system\xE2\x80\x99s files", "Update the toolchain and the browser",
                                      "Set up the start-up menu", "Finish" };
    const char* const* steps = stepCount_ == 5 ? kUpdate : kInstall;
    char pct[16] = {};
    append_u64(pct, sizeof(pct), static_cast<std::uint64_t>(p));
    append(pct, sizeof(pct), "%");
    c.text(at(kContentX, 150, 60, 20), pct, t.fontSmallMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
    char what[96] = " \xC2\xB7 ";
    if (step_ >= 1 && step_ <= stepCount_) {
        append(what, sizeof(what), steps[step_ - 1]);
        what[3] = lower(what[3]);
    } else {
        append(what, sizeof(what), "starting");
    }
    c.text(at(kContentX + t.fontSmallMedium().width(pct), 150, 400, 20), what, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    if (left > 0) {
        char l[24] = {};
        append_u64(l, sizeof(l), left < 60 ? 1 : (left + 30) / 60);
        append(l, sizeof(l), " min left");
        c.text(at(kContentX, 150, kContentW, 20), l, t.fontSmall(), t.textDim, ui::AlignRight | ui::AlignMiddle);
    }

    if (showDetails_) {
        const Rect box = at(kContentX, 188, kContentW, 340);
        c.fill_rounded(box, 12, t.subtle);
        const int lines = 340 / 16 - 1;
        const int first = logCount_ > lines ? logCount_ - lines : 0;
        for (int i = first; i < logCount_; ++i) {
            c.text({ box.x + 14, box.y + 10 + (i - first) * 16, box.width - 28, 16 }, log_[i], mono_, t.textDim,
                   ui::AlignLeft | ui::AlignMiddle);
        }
        if (logCount_ == 0) {
            c.text({ box.x + 14, box.y + 10, box.width - 28, 16 }, "Nothing yet.", mono_, t.textDim, ui::AlignLeft | ui::AlignMiddle);
        }
        return;
    }
    const Rect list = at(kContentX, 188, kContentW, stepCount_ * 41 + 1);
    for (int i = 0; i < stepCount_; ++i) {
        const Rect row = at(kContentX, 188 + i * 41, kContentW, 41);
        if (i > 0) c.fill({ row.x + 1, row.y, row.width - 2, 1 }, t.divider);
        const int n = i + 1;
        const bool done = n < step_, running = n == step_;
        const int cy = row.y + 21;
        if (done) draw_icon(c, "circle-check", row.x + 16, cy - 8, 16, t.success);
        else if (running) draw_ring(c, row.x + 24, cy, 8, 2, spin_, 180, t.accent, t.subtle);
        else draw_icon(c, "minus-circle", row.x + 16, cy - 8, 16, t.textDisabled);
        const char* label = steps[i];
        char own[96];
        if (stepCount_ == 6 && i == 5 && name_.text()[0]) {
            copy(own, sizeof(own), "Prepare the account for ");
            append(own, sizeof(own), name_.text());
            label = own;
        }
        c.text({ row.x + 44, row.y, 400, row.height }, label, t.font(), done || running ? t.text : t.textDim,
               ui::AlignLeft | ui::AlignMiddle);
        const char* state = done ? "done" : running ? "running" : "";
        c.text({ row.x, row.y, row.width - 17, row.height }, state, t.font(), t.text, ui::AlignRight | ui::AlignMiddle);
        if (running && i == (stepCount_ == 5 ? 1 : 2) && filesTotal_ > 0) {
            char note[64] = {};
            append_u64(note, sizeof(note), static_cast<std::uint64_t>(files_));
            append(note, sizeof(note), " of ");
            append_u64(note, sizeof(note), static_cast<std::uint64_t>(filesTotal_));
            append(note, sizeof(note), " files \xC2\xB7 ");
            append_bytes(note, sizeof(note), static_cast<std::uint64_t>(bytes_));
            c.text({ row.x, row.y, row.width - 90, row.height }, note, t.fontSmall(), t.textDim, ui::AlignRight | ui::AlignMiddle);
        }
    }
    c.frame(list, t.border, 1, 12);
    const Rect tip = at(kContentX, 188 + stepCount_ * 41 + 21, kContentW, 44);
    c.fill_rounded(tip, 8, t.infoSoft);
    draw_icon(c, "info", tip.x + 12, tip.y + 14, 16, t.info);
    c.text({ tip.x + 38, tip.y, tip.width - 50, tip.height }, "Tip: press Super to open the launcher, then just start typing.",
           t.font(), t.info, ui::AlignLeft | ui::AlignMiddle);
}

void InstallerApp::paint_done(ui::Canvas& c, bool ok) {
    const ui::Theme& t = ui::theme();
    if (ok) {
        paint_head(c, 5, updating_ ? "Zandex is updated" : "Zandex is installed",
                   live_ ? "Restart and remove the USB stick when the screen goes dark." : "It starts the next time this PC does.");
    } else {
        paint_head(c, 4, "The install didn\xE2\x80\x99t finish",
                   "Nothing outside the chosen partition was changed. Copy the details for a bug report, or try again.");
    }
    const Rect box = at(kContentX, 136, kContentW, 70);
    c.fill_rounded(box, 12, ok ? t.successSoft : t.dangerSoft);
    draw_icon(c, ok ? "circle-check" : "x-circle", box.x + 16, box.y + 22, 26, ok ? t.success : t.danger);
    c.text({ box.x + 60, box.y + 14, box.width - 76, 22 }, ok ? "Everything went fine" : "Something went wrong",
           t.fontTitle(), ok ? t.success : t.danger, ui::AlignLeft | ui::AlignMiddle);
    char line2[300] = {};
    if (ok) {
        copy(line2, sizeof(line2), updating_ ? "Updated in " : "Installed in ");
        if (tookS_ >= 60) {
            append_u64(line2, sizeof(line2), tookS_ / 60);
            append(line2, sizeof(line2), " min ");
        }
        append_u64(line2, sizeof(line2), tookS_ % 60);
        append(line2, sizeof(line2), " s");
        if (bytes_ > 0) {
            append(line2, sizeof(line2), " \xC2\xB7 ");
            append_bytes(line2, sizeof(line2), static_cast<std::uint64_t>(bytes_));
            append(line2, sizeof(line2), " copied");
        }
    } else {
        copy(line2, sizeof(line2), failure_);
    }
    char fit[300];
    mono_.fit(line2, box.width - 76, fit, sizeof(fit));
    c.text({ box.x + 60, box.y + 38, box.width - 76, 18 }, fit, mono_, ok ? t.success : t.danger, ui::AlignLeft | ui::AlignMiddle);

    if (!ok) {
        const Rect logBox = at(kContentX, 226, kContentW, 300);
        c.fill_rounded(logBox, 12, t.subtle);
        const int lines = 300 / 16 - 1;
        const int first = logCount_ > lines ? logCount_ - lines : 0;
        for (int i = first; i < logCount_; ++i) {
            c.text({ logBox.x + 14, logBox.y + 10 + (i - first) * 16, logBox.width - 28, 16 }, log_[i], mono_, t.textDim,
                   ui::AlignLeft | ui::AlignMiddle);
        }
        return;
    }
    // The summary.
    char disk[96] = {}, account[120] = {};
    if (selected_ >= 0) {
        const Part& p = parts_[selected_];
        copy(disk, sizeof(disk), "Disk ");
        append_u64(disk, sizeof(disk), p.rec.disk + 1);
        append(disk, sizeof(disk), " \xC2\xB7 Partition ");
        append_u64(disk, sizeof(disk), p.rec.index);
        append(disk, sizeof(disk), " \xC2\xB7 ");
        append_bytes(disk, sizeof(disk), p.rec.lengthByte);
    }
    copy(account, sizeof(account), name_.text());
    append(account, sizeof(account), " \xC2\xB7 administrator");
    const char* labels[4] = { "Disk", updating_ ? "Your files" : "Account", "Computer name", "Language" };
    const char* values[4] = { disk, updating_ ? "Kept as they were" : account, updating_ ? "As it was" : host_.text(),
                              "English \xC2\xB7 US" };
    const Rect list = at(kContentX, 226, kContentW, 4 * 44 + 1);
    for (int i = 0; i < 4; ++i) {
        const Rect row = at(kContentX, 226 + i * 44, kContentW, 44);
        if (i > 0) c.fill({ row.x + 1, row.y, row.width - 2, 1 }, t.divider);
        c.text({ row.x + 17, row.y, 200, row.height }, labels[i], t.font(), t.text, ui::AlignLeft | ui::AlignMiddle);
        c.text({ row.x, row.y, row.width - 17, row.height }, values[i], t.font(), t.textDim, ui::AlignRight | ui::AlignMiddle);
    }
    c.frame(list, t.border, 1, 12);
}

}  // namespace installer

int main(int, char**) {
    return ui::run<installer::InstallerApp>({ .width = 960, .height = 620, .title = "Install Zandex" });
}
