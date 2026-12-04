// Install InstantOS (/Apps/Installer): the window the live system opens to
// put InstantOS on the PC (the Figma section "08 · Installer" on the page
// "Sign-in & accounts": 08a-08g). Five steps down the left: Get started,
// Type of install (update an installed InstantOS or a clean install), Where
// to install (any partition but the EFI system partition, Microsoft reserved,
// the one in use and those too small; another system's is named in red and
// its sheet says what goes), Install (instant-install's steps with a
// progress bar) and Finish (restart). The work is /bin/instant-install's:
// this window runs it with --progress and follows its "@" lines
// (@step N TOTAL what, @files DONE TOTAL BYTES, @fail why, @done), keeping
// the rest as the details.
#include <cstdint.hpp>
#include <cstring.hpp>
#include <instantos/accounts.h>
#include <instantos/paths.h>
#include <syscall.hpp>
#include <ui/clipboard.hpp>
#include <ui/controls.hpp>
#include <ui/dialogs.hpp>
#include <ui/graphics.hpp>
#include <ui/theme.hpp>
#include <ui/window.hpp>

namespace installer {

using ui::Color;
using ui::Rect;

constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);
constexpr const char* kInstaller = "/bin/instant-install";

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

// "12.4 GB", "750 MB" (decimal units, as Windows' installer shows them).
void append_bytes(char* out, std::size_t size, std::uint64_t bytes) {
    const char* unit = "MB";
    std::uint64_t scale = 1000000ULL;
    if (bytes >= 1000000000ULL) {
        unit = "GB";
        scale = 1000000000ULL;
    }
    const std::uint64_t tenths = (bytes * 10 + scale / 2) / scale;
    append_u64(out, size, tenths / 10);
    if (tenths < 1000) {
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

// Draws `text` wrapped to rect's width from its top; returns the height used.
int draw_wrapped(ui::Canvas* canvas, const Rect& rect, const char* text, const ui::Font& font, Color color,
                 int lineHeight) {
    int y = 0;
    const char* p = text;
    while (*p) {
        // The longest run of whole words that fits.
        const char* end = p;
        const char* lastBreak = nullptr;
        while (*end && *end != '\n') {
            const char* next = end;
            while (*next && *next != ' ' && *next != '\n') ++next;
            if (font.width(p, static_cast<std::size_t>(next - p)) > rect.width && lastBreak) break;
            lastBreak = next;
            end = next;
            if (*end == ' ') ++end;
        }
        const char* lineEnd = lastBreak ? lastBreak : end;
        if (canvas) {
            char line[256];
            std::size_t n = static_cast<std::size_t>(lineEnd - p);
            if (n >= sizeof(line)) n = sizeof(line) - 1;
            for (std::size_t i = 0; i < n; ++i) line[i] = p[i];
            line[n] = 0;
            canvas->text(rect.x, rect.y + y + font.ascent() + (lineHeight - font.line_height()) / 2, line, font, color);
        }
        y += lineHeight;
        p = lineEnd;
        while (*p == ' ') ++p;
        if (*p == '\n') ++p;
    }
    return y;
}

// ---- icons -----------------------------------------------------------------

struct CachedIcon {
    char name[32];
    Color color;
    int size;
    ui::Image image;
    bool loaded;
};
CachedIcon gIcons[48];
int gIconCount = 0;

const ui::Image* icon(const char* name, Color color, int size = 16) {
    for (int i = 0; i < gIconCount; ++i) {
        CachedIcon& c = gIcons[i];
        if (c.size == size && c.color.r == color.r && c.color.g == color.g && c.color.b == color.b &&
            std::strcmp(c.name, name) == 0) {
            return c.loaded ? &c.image : nullptr;
        }
    }
    if (gIconCount >= 48) return nullptr;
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

// ---- partitions --------------------------------------------------------------

// GPT type GUIDs as GPT stores them.
constexpr std::uint8_t kMsReserved[16] = {0x16, 0xE3, 0xC9, 0xE3, 0x5C, 0x0B, 0xB8, 0x4D,
                                          0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE};
constexpr std::uint8_t kWinRecovery[16] = {0xA4, 0xBB, 0x94, 0xDE, 0xD1, 0x06, 0x40, 0x4D,
                                           0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79, 0xD6, 0xAC};

enum class Kind : std::uint8_t {
    Choosable,   // can be installed onto
    Locked,      // never: the EFI system partition, Microsoft reserved
    Unusable,    // not now: in use, too small, not an installed InstantOS (update)
};

struct Part {
    std::PartitionRecord rec;
    std::PartitionDetails det;
    char dev[16];          // disk1p2
    char name[64];         // what people call it: the label, the GPT name
    char fs[16];           // NTFS, ext4, FAT32 ...
    char owner[24];        // Windows, Linux, InstantOS, Boot menu ...
    char reason[24];       // a chip: Too small, In use, Not installed
    Kind kind;
    bool instantos;        // InstantOS's (its type)
    bool installed;        // an installed InstantOS (its ext4, labelled so)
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

std::uint64_t sys(std::Syscall number, std::uint64_t a = 0, std::uint64_t b = 0, std::uint64_t c = 0) {
    return _syscall_impl(static_cast<std::uint64_t>(number), a, b, c);
}

bool sys_failed(std::uint64_t result) { return result >= static_cast<std::uint64_t>(-4095); }

int read_partitions(Part* parts, int capacity, std::uint64_t need, bool updating) {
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
                                                                     : "\xE2\x80\x94");
        p.instantos = (p.rec.flags & std::PartitionInstantOS) != 0;
        p.installed = p.instantos && std::strcmp(fs, "ext4") == 0;
        const bool esp = (p.rec.flags & std::PartitionEsp) != 0;
        const bool reserved = same_guid(p.rec.typeGuid, kMsReserved);
        if (p.det.label[0]) copy(p.name, sizeof(p.name), p.det.label);
        else if (p.installed || p.instantos) copy(p.name, sizeof(p.name), "InstantOS");
        else if (esp) copy(p.name, sizeof(p.name), "EFI system partition");
        else if (reserved) copy(p.name, sizeof(p.name), "Microsoft reserved");
        else if (p.rec.name[0] && std::strcmp(p.rec.name, "Basic data partition") != 0) copy(p.name, sizeof(p.name), p.rec.name);
        else {
            copy(p.name, sizeof(p.name), "Partition ");
            append_u64(p.name, sizeof(p.name), p.rec.index);
        }
        if (esp) copy(p.owner, sizeof(p.owner), "Boot menu");
        else if (reserved || same_guid(p.rec.typeGuid, kWinRecovery)) copy(p.owner, sizeof(p.owner), "Windows");
        else if (p.instantos) copy(p.owner, sizeof(p.owner), "InstantOS");
        else if (std::strcmp(fs, "ntfs") == 0 || std::strcmp(fs, "bitlocker") == 0) copy(p.owner, sizeof(p.owner), "Windows");
        else if (std::strcmp(fs, "ext4") == 0 || std::strcmp(fs, "btrfs") == 0 || std::strcmp(fs, "luks") == 0 ||
                 std::strcmp(fs, "swap") == 0) copy(p.owner, sizeof(p.owner), "Linux");
        else if (std::strcmp(fs, "fat32") == 0) copy(p.owner, sizeof(p.owner), "Files");
        else copy(p.owner, sizeof(p.owner), "Unknown");
        p.another = !p.instantos && (std::strcmp(p.owner, "Windows") == 0 || std::strcmp(p.owner, "Linux") == 0);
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
        } else if (updating && !p.installed) {
            p.kind = Kind::Unusable;
        } else if (!updating && need && p.rec.lengthByte < need) {
            p.kind = Kind::Unusable;
            copy(p.reason, sizeof(p.reason), "Too small");
        }
    }
    return count;
}

// ---- controls ---------------------------------------------------------------

// Text that wraps.
class Paragraph : public ui::Control {
public:
    using ui::Control::Control;
    Paragraph& set(const char* text, const ui::Font* font, ui::ThemeColor color, int lineHeight) {
        copy(text_, sizeof(text_), text);
        font_ = font;
        color_ = color;
        lineHeight_ = lineHeight;
        invalidate();
        return *this;
    }
    int height_for(int width) const {
        return draw_wrapped(nullptr, { 0, 0, width, 0 }, text_, *font_, ui::theme().*color_, lineHeight_);
    }

protected:
    void paint(ui::Canvas& canvas) override {
        if (font_) draw_wrapped(&canvas, { 0, 0, bounds().width, bounds().height }, text_, *font_, ui::theme().*color_, lineHeight_);
    }

private:
    char text_[400] = {};
    const ui::Font* font_ = nullptr;
    ui::ThemeColor color_ = &ui::Theme::text;
    int lineHeight_ = 20;
};

// A rounded box with an icon, a title and wrapped text (08a's card), or a
// coloured alert line (warning, danger, info).
class Note : public ui::Control {
public:
    using ui::Control::Control;
    // Theme colours (&Theme::infoSoft ...), so a change of theme reaches it;
    // no edge: nullptr.
    void set(const char* iconName, const char* title, const char* body, ui::ThemeColor fill, ui::ThemeColor edge,
             ui::ThemeColor ink, ui::ThemeColor iconInk, bool strong) {
        copy(icon_, sizeof(icon_), iconName);
        copy(title_, sizeof(title_), title ? title : "");
        copy(body_, sizeof(body_), body ? body : "");
        fill_ = fill;
        edge_ = edge;
        ink_ = ink;
        iconInk_ = iconInk;
        strong_ = strong;
        invalidate();
    }
    int height_for(int width) const {
        const ui::Theme& t = ui::theme();
        int h = 0;
        if (title_[0]) h += 22;
        if (body_[0]) h += draw_wrapped(nullptr, { 0, 0, width - 56, 0 }, body_, title_[0] ? t.fontSmall() : t.fontMedium(), t.*ink_, 18);
        return h + (title_[0] ? 30 : 22);
    }

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const Rect r = { 0, 0, bounds().width, bounds().height };
        canvas.fill_rounded(r, title_[0] ? t.cardRadius : t.radius, t.*fill_);
        if (edge_) canvas.frame(r, t.*edge_, 1, title_[0] ? t.cardRadius : t.radius);
        const int top = title_[0] ? 16 : 11;
        draw_icon(canvas, icon_, title_[0] ? 16 : 12, top, title_[0] ? 20 : 18, t.*iconInk_);
        const int x = title_[0] ? 48 : 40;
        int y = top;
        if (title_[0]) {
            canvas.text({ x, y, r.width - x - 16, 20 }, title_, t.fontMedium(), t.text);
            y += 22;
        }
        draw_wrapped(&canvas, { x, y, r.width - x - 16, r.height - y }, body_,
                     title_[0] ? t.fontSmall() : (strong_ ? t.fontMedium() : t.font()), t.*ink_, 18);
    }

private:
    char icon_[24] = {};
    char title_[96] = {};
    char body_[300] = {};
    ui::ThemeColor fill_ = &ui::Theme::canvas, edge_ = nullptr, ink_ = &ui::Theme::text, iconInk_ = &ui::Theme::text;
    bool strong_ = false;
};

// The steps down the left.
class StepRail : public ui::Control {
public:
    using ui::Control::Control;
    void set_step(int step) {
        step_ = step;
        invalidate();
    }
    void set_footer(const char* text) {
        copy(footer_, sizeof(footer_), text);
        invalidate();
    }

protected:
    void paint(ui::Canvas& canvas) override {
        static const char* kSteps[] = { "Get started", "Type of install", "Where to install", "Install", "Finish" };
        const ui::Theme& t = ui::theme();
        const Rect r = { 0, 0, bounds().width, bounds().height };
        canvas.fill(r, t.canvas);
        canvas.fill({ r.width - 1, 0, 1, r.height }, t.divider);
        canvas.text({ 24, 22, r.width - 48, 16 }, "STEPS", t.fontLabel(), t.textDim);
        for (int i = 0; i < 5; ++i) {
            const Rect row = { 12, 52 + i * 44, r.width - 24, 36 };
            const bool current = i == step_;
            if (current) {
                canvas.fill_rounded(row, t.rowRadius, t.accentSoft);
                canvas.fill_rounded({ row.x, row.y + 10, 3, 16 }, 1, t.accent);
            }
            const ui::Point centre = { row.x + 24, row.y + 18 };
            if (i < step_) {
                canvas.fill_circle(centre, 12, t.success);
                draw_icon(canvas, "check", centre.x - 7, centre.y - 7, 14, t.accentText);
            } else if (current) {
                canvas.fill_circle(centre, 12, t.accent);
            } else {
                canvas.fill_circle(centre, 12, t.borderControl);
                canvas.fill_circle(centre, 11, t.canvas);
            }
            if (i >= step_) {
                char number[2] = { static_cast<char>('1' + i), 0 };
                canvas.text({ centre.x - 12, centre.y - 12, 24, 24 }, number, t.fontSmallMedium(),
                            current ? t.accentText : t.textDim, ui::AlignCenter | ui::AlignMiddle);
            }
            canvas.text({ row.x + 46, row.y, row.width - 50, row.height }, kSteps[i],
                        current ? t.fontMedium() : t.font(), current ? t.accent : (i < step_ ? t.text : t.textDim));
        }
        canvas.text({ 24, r.height - 36, r.width - 32, 18 }, footer_, t.fontSmall(), t.textDim);
    }

private:
    int step_ = 0;
    char footer_[64] = {};
};

// "Update InstantOS" / "Clean install": a big radio choice.
class OptionCard : public ui::Control {
public:
    using ui::Control::Control;
    void set(const char* iconName, const char* title, const char* body, const char* meta) {
        copy(icon_, sizeof(icon_), iconName);
        copy(title_, sizeof(title_), title);
        copy(body_, sizeof(body_), body);
        copy(meta_, sizeof(meta_), meta ? meta : "");
        invalidate();
    }
    void set_selected(bool selected) {
        selected_ = selected;
        invalidate();
    }
    bool selected() const { return selected_; }
    int height_for(int width) const {
        const ui::Theme& t = ui::theme();
        int h = 20 + 22 + draw_wrapped(nullptr, { 0, 0, width - 140, 0 }, body_, t.font(), t.textDim, 19);
        if (meta_[0]) h += 26;
        return h + 20;
    }
    ui::Callback<void()> on_choose;

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const Rect r = { 0, 0, bounds().width, bounds().height };
        const bool on = selected_ && enabled();
        canvas.fill_rounded(r, t.cardRadius, on ? t.accentSoft : (hovered() && enabled() ? t.canvas : t.window));
        canvas.frame(r, on ? t.accent : t.border, on ? 2 : 1, t.cardRadius);
        const Color ink = enabled() ? t.text : t.textDisabled;
        canvas.fill_rounded({ 20, 20, 40, 40 }, 10, on ? t.accent : (enabled() ? t.accentSoft : t.subtle));
        draw_icon(canvas, icon_, 30, 30, 20, on ? t.accentText : (enabled() ? t.accent : t.textDisabled));
        canvas.text({ 76, 20, r.width - 140, 20 }, title_, t.fontTitle(), ink);
        int y = 44 + draw_wrapped(&canvas, { 76, 44, r.width - 140, r.height }, body_, t.font(),
                                  enabled() ? t.textDim : t.textDisabled, 19);
        if (meta_[0]) {
            draw_icon(canvas, "hard-drive", 76, y + 8, 14, enabled() ? t.accent : t.textDisabled);
            canvas.text({ 96, y + 6, r.width - 160, 18 }, meta_, t.fontSmallMedium(),
                        enabled() ? t.accent : t.textDisabled);
        }
        const ui::Point radio = { r.width - 30, 32 };
        canvas.fill_circle(radio, 10, on ? t.accent : (enabled() ? t.borderControl : t.border));
        canvas.fill_circle(radio, on ? 8 : 9, on ? t.window : t.window);
        if (on) canvas.fill_circle(radio, 5, t.accent);
    }
    void mouse_down(const ui::MouseEvent&) override {
        if (enabled() && on_choose) on_choose();
    }
    bool key_down(const ui::KeyEvent& key) override {
        if (key.key == std::KeySpace && enabled() && on_choose) {
            on_choose();
            return true;
        }
        return false;
    }
    void mouse_enter() override { invalidate(); }
    void mouse_leave() override { invalidate(); }
    void focus_changed(bool) override { invalidate(); }
    bool focusable() const override { return enabled(); }
    Rect focus_ring(int* radius) const override {
        *radius = ui::theme().cardRadius + 2;
        return { -2, -2, bounds().width + 4, bounds().height + 4 };
    }

private:
    char icon_[24] = {};
    char title_[48] = {};
    char body_[200] = {};
    char meta_[96] = {};
    bool selected_ = false;
};

// The partitions, by disk (08c): Name, File system, Size, Used by.
class PartitionTable : public ui::Control {
public:
    using ui::Control::Control;
    void set(Part* parts, int count) {
        parts_ = parts;
        count_ = count;
        if (selected_ >= count_ || (selected_ >= 0 && parts_[selected_].kind != Kind::Choosable)) selected_ = -1;
        if (selected_ < 0) {
            // The first InstantOS partition that can be chosen, else none.
            for (int i = 0; i < count_; ++i) {
                if (parts_[i].kind == Kind::Choosable && parts_[i].instantos) {
                    selected_ = i;
                    break;
                }
            }
        }
        invalidate();
    }
    int selected() const { return selected_; }
    int height_needed() const {
        int h = 33;
        int lastDisk = -1;
        for (int i = 0; i < count_; ++i) {
            if (static_cast<int>(parts_[i].rec.disk) != lastDisk) {
                h += 28;
                lastDisk = static_cast<int>(parts_[i].rec.disk);
            }
            h += 36;
        }
        return h + 6;
    }
    ui::Callback<void()> on_change;

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const Rect r = { 0, 0, bounds().width, bounds().height };
        canvas.fill_rounded(r, t.cardRadius, t.window);
        canvas.fill_top_rounded({ 0, 0, r.width, 32 }, t.cardRadius, t.canvas);
        const int cFs = r.width * 46 / 100, cSize = r.width * 78 / 100, cBy = r.width * 82 / 100;
        canvas.text({ 40, 0, 200, 32 }, "Name", t.fontSmallMedium(), t.textDim);
        canvas.text({ cFs, 0, 100, 32 }, "File system", t.fontSmallMedium(), t.textDim);
        canvas.text({ cSize - 80, 0, 80, 32 }, "Size", t.fontSmallMedium(), t.textDim, ui::AlignRight | ui::AlignMiddle);
        canvas.text({ cBy, 0, r.width - cBy, 32 }, "Used by", t.fontSmallMedium(), t.textDim);
        canvas.fill({ 0, 32, r.width, 1 }, t.divider);
        int y = 33;
        int lastDisk = -1;
        for (int i = 0; i < count_; ++i) {
            const Part& p = parts_[i];
            if (static_cast<int>(p.rec.disk) != lastDisk) {
                lastDisk = static_cast<int>(p.rec.disk);
                std::uint64_t diskBytes = 0;
                for (int k = 0; k < count_; ++k) {
                    if (parts_[k].rec.disk == p.rec.disk) {
                        const std::uint64_t end = parts_[k].rec.startByte + parts_[k].rec.lengthByte;
                        if (end > diskBytes) diskBytes = end;
                    }
                }
                char label[64] = "DISK ";
                append_u64(label, sizeof(label), p.rec.disk);
                append(label, sizeof(label), " \xC2\xB7 ");
                append_bytes(label, sizeof(label), diskBytes);
                draw_icon(canvas, "hard-drive", 16, y + 7, 14, t.textDim);
                canvas.text({ 40, y, r.width - 48, 28 }, label, t.fontLabel(), t.textDim);
                y += 28;
            }
            const Rect row = { 8, y, r.width - 16, 34 };
            rows_[i] = row;
            const bool sel = i == selected_;
            if (sel) {
                canvas.fill_rounded(row, t.rowRadius, t.accentSoft);
                canvas.fill_rounded({ row.x, row.y + 9, 3, 16 }, 1, focused() ? t.accent : t.textDim);
            } else if (i == hover_ && p.kind == Kind::Choosable) {
                canvas.fill_rounded(row, t.rowRadius, t.controlHover);
            }
            const Color ink = p.kind == Kind::Choosable ? t.text : t.textDim;
            const ui::Font& nameFont = sel ? t.fontMedium() : t.font();
            const int nameWidth = nameFont.width(p.name);
            canvas.text({ 40, y, cFs - 48, 34 }, p.name, nameFont, ink);
            if (40 + nameWidth + 8 < cFs - 8) canvas.text({ 40 + nameWidth + 8, y + 1, cFs - nameWidth - 56, 34 }, p.dev, t.fontSmall(), t.textDim);
            canvas.text({ cFs, y, cSize - cFs - 90, 34 }, p.fs, t.font(), ink);
            char size[24] = {};
            append_bytes(size, sizeof(size), p.rec.lengthByte);
            canvas.text({ cSize - 90, y, 90, 34 }, size, t.font(), ink, ui::AlignRight | ui::AlignMiddle);
            const int chipX = cBy - 8;
            if (p.kind == Kind::Locked) {
                draw_icon(canvas, "lock", chipX, y + 10, 14, t.textDim);
                canvas.text({ chipX + 20, y, r.width - chipX - 24, 34 }, p.owner, t.font(), t.textDim);
            } else if (p.reason[0]) {
                const int w = t.fontSmallMedium().width(p.reason) + 16;
                canvas.fill_rounded({ chipX, y + 7, w, 20 }, 6, t.warningSoft);
                canvas.text({ chipX, y + 7, w, 20 }, p.reason, t.fontSmallMedium(), t.warning, ui::AlignCenter | ui::AlignMiddle);
            } else if (p.instantos) {
                const int w = t.fontSmallMedium().width(p.owner) + 16;
                canvas.fill_rounded({ chipX, y + 7, w, 20 }, 6, t.successSoft);
                canvas.text({ chipX, y + 7, w, 20 }, p.owner, t.fontSmallMedium(), t.success, ui::AlignCenter | ui::AlignMiddle);
            } else {
                canvas.text({ chipX + 4, y, r.width - chipX - 8, 34 }, p.owner, t.font(), ink);
            }
            y += 36;
        }
        canvas.frame(r, t.border, 1, t.cardRadius);
    }
    void mouse_down(const ui::MouseEvent& mouse) override {
        for (int i = 0; i < count_; ++i) {
            if (rows_[i].contains(mouse.x, mouse.y) && parts_[i].kind == Kind::Choosable) choose(i);
        }
    }
    void mouse_move(const ui::MouseEvent& mouse) override {
        int over = -1;
        for (int i = 0; i < count_; ++i) {
            if (rows_[i].contains(mouse.x, mouse.y)) over = i;
        }
        if (over != hover_) {
            hover_ = over;
            invalidate();
        }
    }
    void mouse_leave() override {
        hover_ = -1;
        invalidate();
    }
    bool key_down(const ui::KeyEvent& key) override {
        const int step = key.key == std::KeyDown ? 1 : key.key == std::KeyUp ? -1 : 0;
        if (!step) return false;
        for (int i = selected_ + step; i >= 0 && i < count_; i += step) {
            if (parts_[i].kind == Kind::Choosable) {
                choose(i);
                break;
            }
        }
        return true;
    }
    void focus_changed(bool) override { invalidate(); }
    bool focusable() const override { return true; }
    Rect focus_ring(int* radius) const override {
        *radius = ui::theme().cardRadius + 2;
        return { -2, -2, bounds().width + 4, bounds().height + 4 };
    }

private:
    void choose(int i) {
        if (selected_ == i) return;
        selected_ = i;
        invalidate();
        if (on_change) on_change();
    }

    Part* parts_ = nullptr;
    int count_ = 0;
    int selected_ = -1;
    int hover_ = -1;
    Rect rows_[64] = {};
};

// instant-install's steps (08e): done (a check), running (a spinner), to come.
class StepList : public ui::Control {
public:
    using ui::Control::Control;
    void begin(const char* const* names, int count) {
        count_ = count;
        for (int i = 0; i < count && i < 8; ++i) {
            copy(names_[i], sizeof(names_[i]), names[i]);
            notes_[i][0] = 0;
        }
        current_ = -1;
        failed_ = false;
        invalidate();
    }
    void set_current(int index) {
        current_ = index;
        invalidate();
    }
    void set_note(int index, const char* note) {
        if (index >= 0 && index < count_) copy(notes_[index], sizeof(notes_[index]), note);
        invalidate();
    }
    void set_failed() {
        failed_ = true;
        invalidate();
    }
    void finish() {
        current_ = count_;
        invalidate();
    }
    void tick() {
        angle_ = (angle_ + 1) % 12;
        if (current_ >= 0 && current_ < count_) invalidate({ 0, current_ * 40, 48, 40 });
    }
    int height_needed() const { return count_ * 40; }

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const Rect r = { 0, 0, bounds().width, bounds().height };
        canvas.fill_rounded(r, t.cardRadius, t.window);
        for (int i = 0; i < count_; ++i) {
            const int y = i * 40;
            if (i > 0) canvas.fill({ 16, y, r.width - 32, 1 }, t.divider);
            const ui::Point c = { 26, y + 20 };
            const bool done = i < current_;
            const bool now = i == current_;
            if (done) {
                canvas.fill_circle(c, 10, t.success);
                draw_icon(canvas, "check", c.x - 6, c.y - 6, 12, t.accentText);
            } else if (now && failed_) {
                canvas.fill_circle(c, 10, t.danger);
                draw_icon(canvas, "close", c.x - 6, c.y - 6, 12, t.accentText);
            } else if (now) {
                // A spinner: twelve dots, the brightest turning.
                for (int k = 0; k < 12; ++k) {
                    static const int dx[12] = { 0, 4, 7, 8, 7, 4, 0, -4, -7, -8, -7, -4 };
                    static const int dy[12] = { -8, -7, -4, 0, 4, 7, 8, 7, 4, 0, -4, -7 };
                    const int age = (angle_ - k + 12) % 12;
                    Color dot = t.accent;
                    dot.a = static_cast<std::uint8_t>(age < 4 ? 255 - age * 50 : 50);
                    canvas.fill_circle({ c.x + dx[k], c.y + dy[k] }, 2, dot);
                }
            } else {
                canvas.fill_circle(c, 10, t.borderControl);
                canvas.fill_circle(c, 9, t.window);
            }
            canvas.text({ 48, y, r.width - 220, 40 }, names_[i], now ? t.fontMedium() : t.font(),
                        i <= current_ ? t.text : t.textDim);
            if (notes_[i][0]) {
                canvas.text({ r.width - 236, y, 220, 40 }, notes_[i], t.fontSmall(), t.textDim, ui::AlignRight | ui::AlignMiddle);
            }
        }
        canvas.frame(r, t.border, 1, t.cardRadius);
    }

private:
    char names_[8][64] = {};
    char notes_[8][64] = {};
    int count_ = 0;
    int current_ = -1;
    int angle_ = 0;
    bool failed_ = false;
};

class ProgressBar : public ui::Control {
public:
    using ui::Control::Control;
    void set_value(int permille) {
        value_ = permille < 0 ? 0 : permille > 1000 ? 1000 : permille;
        invalidate();
    }

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const Rect r = { 0, 0, bounds().width, bounds().height };
        canvas.fill_rounded(r, r.height / 2, t.subtle);
        const int w = r.width * value_ / 1000;
        if (w > 0) canvas.fill_rounded({ 0, 0, w < r.height ? r.height : w, r.height }, r.height / 2, t.accent);
    }

private:
    int value_ = 0;
};

// instant-install's own lines (the details), the last ones that fit.
class LogView : public ui::Control {
public:
    using ui::Control::Control;
    void add(const char* line) {
        if (count_ == kLines) {
            for (int i = 1; i < kLines; ++i) copy(lines_[i - 1], sizeof(lines_[0]), lines_[i]);
            --count_;
        }
        copy(lines_[count_++], sizeof(lines_[0]), line);
        invalidate();
    }
    void clear() {
        count_ = 0;
        invalidate();
    }
    // Everything, one line each (for the clipboard).
    void text(char* out, std::size_t size) const {
        out[0] = 0;
        for (int i = 0; i < count_; ++i) {
            append(out, size, lines_[i]);
            append(out, size, "\n");
        }
    }

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const Rect r = { 0, 0, bounds().width, bounds().height };
        canvas.fill_rounded(r, t.cardRadius, t.canvas);
        canvas.frame(r, t.border, 1, t.cardRadius);
        const int lineHeight = 20;
        const int fit = (r.height - 20) / lineHeight;
        const int first = count_ > fit ? count_ - fit : 0;
        for (int i = first; i < count_; ++i) {
            const bool bad = starts_with(lines_[i], "instant-install:");
            canvas.text({ 14, 10 + (i - first) * lineHeight, r.width - 28, lineHeight }, lines_[i], t.fontMono(),
                        bad ? t.danger : t.textDim);
        }
    }

private:
    static constexpr int kLines = 120;
    char lines_[kLines][160] = {};
    int count_ = 0;
};

// The question before erasing (08d): what goes, and whether InstantOS starts first.
class EraseSheet : public ui::Sheet {
public:
    explicit EraseSheet(ui::Window* window)
        : ui::Sheet(window), title_(this), body_(this), target_(this), first_(this, "Start InstantOS first when the PC turns on"),
          firstNote_(this), cancel_(this, "Cancel"), erase_(this, "Erase and install") {
        const ui::Theme& t = ui::theme();
        title_.set_font(&t.fontTitle());
        firstNote_.set_font(&t.fontSmall()).set_color(&ui::Theme::textDim).set_text("Your other systems stay in the boot menu.");
        erase_.set_style(ui::Button::Style::Danger);
        cancel_.on_click = [this] { close_sheet(); };
        erase_.on_click = [this] {
            close_sheet();
            if (on_erase) on_erase(first_.checked());
        };
        first_.set_checked(true);
        set_visible(false);
    }
    void show(const Part& p) {
        const ui::Theme& t = ui::theme();
        char title[96] = "Erase ";
        append(title, sizeof(title), p.name);
        append(title, sizeof(title), " (");
        append(title, sizeof(title), p.dev);
        append(title, sizeof(title), ")?");
        title_.set_text(title);
        char body[240] = {};
        append_bytes(body, sizeof(body), p.rec.lengthByte);
        append(body, sizeof(body), " \xC2\xB7 ");
        append(body, sizeof(body), p.fs);
        if (p.used) {
            append(body, sizeof(body), " \xC2\xB7 ");
            append_bytes(body, sizeof(body), p.used);
            append(body, sizeof(body), " used");
        }
        append(body, sizeof(body), ". ");
        if (p.another) {
            append(body, sizeof(body), p.owner);
            append(body, sizeof(body), " on it goes, and its files can\xE2\x80\x99t be brought back. Every other partition stays as it is.");
        } else {
            append(body, sizeof(body), "Its files can\xE2\x80\x99t be brought back. Every other partition stays as it is.");
        }
        body_.set(body, &t.font(), &ui::Theme::textDim, 19);
        char target[64] = "Disk ";
        append_u64(target, sizeof(target), p.rec.disk);
        append(target, sizeof(target), " \xC2\xB7 partition ");
        append_u64(target, sizeof(target), p.rec.index);
        copy(targetText_, sizeof(targetText_), target);
        char erase[48] = "Erase ";
        append(erase, sizeof(erase), p.another ? p.owner : "");
        append(erase, sizeof(erase), p.another ? " and install" : "and install");
        erase_.set_text(erase);
        bring_to_front();
        open_sheet({ 448, 300 });
        // Enter does not erase: only the button itself does.
        window()->set_default_button(nullptr);
        window()->set_cancel_button(&cancel_);
        cancel_.focus();
    }

    ui::Callback<void(bool)> on_erase;

protected:
    void place() override {
        const ui::Theme& t = ui::theme();
        const Rect c = card();
        title_.set_bounds({ c.x + 80, c.y + 24, c.width - 104, 22 });
        const int bodyHeight = body_.height_for(c.width - 104);
        body_.set_bounds({ c.x + 80, c.y + 52, c.width - 104, bodyHeight });
        int y = c.y + 52 + bodyHeight + 12;
        target_.set_bounds({ c.x + 80, y, c.width - 104, 32 });
        y += 44;
        first_.set_bounds({ c.x + 80, y, c.width - 104, 24 });
        firstNote_.set_bounds({ c.x + 110, y + 26, c.width - 134, 16 });
        const int eraseWidth = t.fontMedium().width(erase_.text()) + 40;
        erase_.set_bounds({ c.right() - 24 - eraseWidth, c.bottom() - 56, eraseWidth, 40 });
        cancel_.set_bounds({ c.right() - 24 - eraseWidth - 8 - 100, c.bottom() - 56, 100, 40 });
    }
    void paint(ui::Canvas& canvas) override {
        ui::Sheet::paint(canvas);
        const ui::Theme& t = ui::theme();
        const Rect c = card();
        canvas.fill_rounded({ c.x + 24, c.y + 24, 40, 40 }, 10, t.dangerSoft);
        draw_icon(canvas, "alert", c.x + 34, c.y + 34, 20, t.danger);
        canvas.fill({ c.x, c.bottom() - 72, c.width, 1 }, t.divider);
        const Rect box = target_.bounds();
        canvas.fill_rounded(box, t.radius, t.canvas);
        canvas.frame(box, t.border, 1, t.radius);
        draw_icon(canvas, "hard-drive", box.x + 10, box.y + 8, 16, t.textDim);
        canvas.text({ box.x + 34, box.y, box.width - 40, box.height }, targetText_, t.fontSmallMedium(), t.text);
    }

private:
    ui::Label title_;
    Paragraph body_;
    ui::Control target_;
    ui::CheckBox first_;
    ui::Label firstNote_;
    ui::Button cancel_;
    ui::Button erase_;
    char targetText_[64] = {};
};

// ---- the window ----------------------------------------------------------------

enum class Page : std::uint8_t { Welcome, Type, Where, Installing, Done, Failed };

class InstallerApp : public ui::Window {
public:
    InstallerApp() = default;

protected:
    void on_create() override;
    void on_size(ui::Size size) override;
    void on_paint(ui::Canvas& canvas, const Rect& dirty) override;
    void on_timer(int id) override;
    void on_readable(std::Handle handle) override;
    bool on_close() override;

private:
    void show(Page page);
    void layout_page();
    void refresh_partitions();
    void update_where();
    void next();
    void back();
    void start_install(bool bootFirst);
    bool run_installer(const char* const* argv);
    void line(const char* text);
    void finished(int status);
    int percent() const;

    ui::Font heading_;
    ui::Font big_;
    StepRail rail_{ this };
    ui::Label title_{ this };
    Paragraph subtitle_{ this };
    // Welcome
    ui::Label languageLabel_{ this };
    ui::Select language_{ this };
    ui::Label keyboardLabel_{ this };
    ui::Select keyboard_{ this };
    ui::Label languageNote_{ this };
    Note needs_{ this };
    // Type
    OptionCard update_{ this };
    OptionCard clean_{ this };
    // Where
    PartitionTable table_{ this };
    Note alert_{ this };
    // Installing
    ui::Label percent_{ this };
    ui::Label eta_{ this };
    ProgressBar bar_{ this };
    StepList steps_{ this };
    LogView log_{ this };
    // Done / Failed
    ui::Control badge_{ this };
    ui::Label summary_{ this };
    // The footer
    ui::Button left_{ this };
    ui::Button back_{ this, "Back" };
    ui::Button next_{ this, "Next" };
    ui::Label footerNote_{ this };
    EraseSheet erase_{ this };
    ui::MessageSheet message_{ this };   // last: drawn over the rest

    Page page_ = Page::Welcome;
    Part parts_[64] = {};
    int partCount_ = 0;
    int installedIndex_ = -1;   // the installed InstantOS found (update)
    bool updating_ = false;
    std::uint64_t need_ = 0;
    bool needKnown_ = false;
    bool showDetails_ = false;

    std::uint64_t pid_ = 0;
    std::Handle out_ = 0;
    bool needRun_ = false;       // the child is `--need`
    char pending_[512] = {};
    std::size_t pendingLength_ = 0;
    int step_ = 0;
    int stepCount_ = 6;
    long files_ = 0;
    long filesTotal_ = 0;
    long long bytes_ = 0;
    std::uint64_t startedNs_ = 0;
    char failure_[300] = {};
    char target_[64] = {};
    int spinnerTimer_ = 0;
    int countdownTimer_ = 0;
    int countdown_ = 0;
};

std::uint64_t now_ns() { return sys(std::Syscall::GetUnixTimeNs); }

void InstallerApp::on_create() {
    const ui::Theme& t = ui::theme();
    heading_.load(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 28);
    big_.load(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 20);
    title_.set_font(&heading_);
    percent_.set_font(&big_);
    eta_.set_color(&ui::Theme::textDim);
    languageLabel_.set_font(&t.fontSmallMedium()).set_text("Language");
    keyboardLabel_.set_font(&t.fontSmallMedium()).set_text("Keyboard layout");
    language_.add("English (United States)").set_selected(0);
    keyboard_.add("US").set_selected(0);
    languageNote_.set_font(&t.fontSmall()).set_color(&ui::Theme::textDim)
        .set_text("More languages and layouts come later. You can change both in Settings.");
    needs_.set("hard-drive", "Pick any partition for it",
               "It\xE2\x80\x99s erased and made into InstantOS\xE2\x80\x99s. The other partitions, and the systems on them, stay as they are.",
               &ui::Theme::canvas, &ui::Theme::border, &ui::Theme::textDim, &ui::Theme::accent, false);
    update_.set("reload", "Update InstantOS",
                "Replaces the system\xE2\x80\x99s files and keeps everything else: your files, accounts, settings and apps.", nullptr);
    clean_.set("download", "Clean install",
               "Erases a partition and puts a new InstantOS on it. Choose this for a first install or to start over.", nullptr);
    update_.on_choose = [this] {
        updating_ = true;
        update_.set_selected(true);
        clean_.set_selected(false);
    };
    clean_.on_choose = [this] {
        updating_ = false;
        update_.set_selected(false);
        clean_.set_selected(true);
    };
    table_.on_change = [this] { update_where(); };
    footerNote_.set_font(&t.fontSmall()).set_color(&ui::Theme::textDim);
    next_.set_style(ui::Button::Style::Primary);
    left_.set_style(ui::Button::Style::Ghost);
    back_.on_click = [this] { back(); };
    next_.on_click = [this] { next(); };
    left_.on_click = [this] {
        switch (page_) {
            case Page::Welcome: close(); break;
            case Page::Where: refresh_partitions(); break;
            case Page::Installing:
                showDetails_ = !showDetails_;
                left_.set_text(showDetails_ ? "Hide details" : "Show details");
                layout_page();
                break;
            case Page::Failed: {
                static char text[120 * 162];
                log_.text(text, sizeof(text));
                ui::clipboard_set(text, std::strlen(text));
                break;
            }
            default: break;
        }
    };
    erase_.on_erase = [this](bool first) { start_install(first); };
    message_.on_choice = [](int) {};

    ac_status_info status = {};
    const bool live = ac_status(&status) == 0 && (status.flags & AC_LIVE);
    char footer[64] = {};
    append(footer, sizeof(footer), live ? "Live image \xC2\xB7 built " : "InstantOS \xC2\xB7 built ");
    // __DATE__ is "Dec  1 2026".
    const char* date = __DATE__;
    char day[3] = { date[4] == ' ' ? date[5] : date[4], date[4] == ' ' ? static_cast<char>(0) : date[5], static_cast<char>(0) };
    append(footer, sizeof(footer), day);
    append(footer, sizeof(footer), " ");
    char month[4] = { date[0], date[1], date[2], 0 };
    append(footer, sizeof(footer), month);
    append(footer, sizeof(footer), " ");
    append(footer, sizeof(footer), date + 7);
    rail_.set_footer(footer);

    // What an install takes, asked once (the partitions too small say so).
    const char* const argv[] = { kInstaller, "--need", nullptr };
    needRun_ = true;
    if (!run_installer(argv)) needRun_ = false;
    spinnerTimer_ = set_timer(90);
    show(Page::Welcome);
}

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
        const int n = static_cast<int>(parse_long(p));
        stepCount_ = static_cast<int>(parse_long(p));
        step_ = n;
        steps_.set_current(n - 1);
        if (step_ > 1) steps_.set_note(step_ - 2, step_ == 2 ? target_ : "");
        layout_page();
        return;
    }
    if (starts_with(text, "@files ")) {
        const char* p = text + 7;
        files_ = parse_long(p);
        filesTotal_ = parse_long(p);
        bytes_ = parse_long(p);
        char note[64] = {};
        append_u64(note, sizeof(note), static_cast<std::uint64_t>(files_));
        append(note, sizeof(note), " of ");
        append_u64(note, sizeof(note), static_cast<std::uint64_t>(filesTotal_));
        append(note, sizeof(note), " files \xC2\xB7 ");
        append_bytes(note, sizeof(note), static_cast<std::uint64_t>(bytes_));
        steps_.set_note(step_ - 1, note);
        layout_page();
        return;
    }
    if (starts_with(text, "@fail ")) {
        copy(failure_, sizeof(failure_), text + 6);
        return;
    }
    if (starts_with(text, "@done")) return;
    log_.add(text);
}

void InstallerApp::finished(int status) {
    if (needRun_) {
        needRun_ = false;
        if (page_ == Page::Where) refresh_partitions();
        return;
    }
    const bool ok = (status & 0x7F) == 0 && ((status >> 8) & 0xFF) == 0;
    if (ok) {
        steps_.finish();
        show(Page::Done);
    } else {
        steps_.set_failed();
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

void InstallerApp::start_install(bool bootFirst) {
    const int i = table_.selected();
    if (i < 0) return;
    if (pid_ && needRun_) {
        // Still measuring (a quick user): its answer is not needed now.
        unwatch(out_);
        std::close(out_);
        out_ = 0;
        std::wait(pid_, nullptr, 0);
        pid_ = 0;
        needRun_ = false;
    }
    const Part& p = parts_[i];
    copy(target_, sizeof(target_), p.dev);
    static char dev[16];
    copy(dev, sizeof(dev), p.dev);
    const char* argv[8];
    int n = 0;
    argv[n++] = kInstaller;
    argv[n++] = "--yes";
    argv[n++] = "--progress";
    if (updating_) {
        argv[n++] = "--update";
    } else {
        if (!p.instantos) argv[n++] = "--erase-other";
        if (bootFirst) argv[n++] = "--boot-first";
    }
    argv[n++] = dev;
    argv[n] = nullptr;
    static const char* kInstallSteps[] = { "Erasing the partition", "Making the file system", "Copying the system",
                                           "Unpacking the toolchain and the browser", "Adding InstantOS to the boot menu",
                                           "Finishing up" };
    static const char* kUpdateSteps[] = { "Opening InstantOS", "Replacing the system\xE2\x80\x99s files",
                                          "Updating the toolchain and the browser", "Adding InstantOS to the boot menu",
                                          "Finishing up" };
    steps_.begin(updating_ ? kUpdateSteps : kInstallSteps, updating_ ? 5 : 6);
    stepCount_ = updating_ ? 5 : 6;
    step_ = 0;
    files_ = filesTotal_ = 0;
    bytes_ = 0;
    failure_[0] = 0;
    log_.clear();
    startedNs_ = now_ns();
    showDetails_ = false;
    show(Page::Installing);
    if (!run_installer(argv)) {
        copy(failure_, sizeof(failure_), "The installer (/bin/instant-install) could not be started.");
        show(Page::Failed);
    }
}

void InstallerApp::refresh_partitions() {
    partCount_ = read_partitions(parts_, 64, needKnown_ ? need_ : 0, updating_);
    installedIndex_ = -1;
    for (int i = 0; i < partCount_; ++i) {
        if (parts_[i].installed && parts_[i].kind != Kind::Locked && !(parts_[i].rec.flags & std::PartitionMounted)) {
            installedIndex_ = i;
            break;
        }
    }
    table_.set(parts_, partCount_);
    update_where();
}

void InstallerApp::update_where() {
    const ui::Theme& t = ui::theme();
    const int i = table_.selected();
    char text[300] = {};
    if (i < 0) {
        bool any = false;
        for (int k = 0; k < partCount_; ++k) any = any || parts_[k].kind == Kind::Choosable;
        if (updating_) copy(text, sizeof(text), "Choose the InstantOS to update.");
        else if (any) copy(text, sizeof(text), "Choose the partition to install InstantOS onto.");
        else {
            copy(text, sizeof(text), "No partition can take InstantOS. It needs ");
            append_bytes(text, sizeof(text), need_);
            append(text, sizeof(text), " or more; make room with Windows\xE2\x80\x99 Disk Management.");
        }
        alert_.set("info", nullptr, text, &ui::Theme::infoSoft, nullptr, &ui::Theme::info, &ui::Theme::info, true);
        next_.set_enabled(false);
    } else {
        const Part& p = parts_[i];
        if (updating_) {
            copy(text, sizeof(text), "The system\xE2\x80\x99s files on ");
            append(text, sizeof(text), p.dev);
            append(text, sizeof(text), " are replaced. Your files, accounts and settings stay.");
            alert_.set("info", nullptr, text, &ui::Theme::infoSoft, nullptr, &ui::Theme::info, &ui::Theme::info, true);
        } else if (p.another) {
            copy(text, sizeof(text), p.name);
            append(text, sizeof(text), " (");
            append(text, sizeof(text), p.dev);
            append(text, sizeof(text), ") holds ");
            append(text, sizeof(text), p.owner);
            append(text, sizeof(text), ". Erasing it removes ");
            append(text, sizeof(text), p.owner);
            append(text, sizeof(text), " from this PC");
            if (p.used) {
                append(text, sizeof(text), ", with its ");
                append_bytes(text, sizeof(text), p.used);
                append(text, sizeof(text), " of files");
            }
            append(text, sizeof(text), ".");
            alert_.set("alert", nullptr, text, &ui::Theme::dangerSoft, nullptr, &ui::Theme::danger, &ui::Theme::danger, true);
        } else {
            copy(text, sizeof(text), "Everything on ");
            append(text, sizeof(text), p.name);
            append(text, sizeof(text), " (");
            append(text, sizeof(text), p.dev);
            append(text, sizeof(text), ") will be erased");
            if (p.used) {
                append(text, sizeof(text), ": ");
                append_bytes(text, sizeof(text), p.used);
                append(text, sizeof(text), " of files");
            }
            append(text, sizeof(text), ".");
            alert_.set("alert", nullptr, text, &ui::Theme::warningSoft, nullptr, &ui::Theme::warning, &ui::Theme::warning, true);
        }
        next_.set_enabled(true);
    }
    if (page_ == Page::Where) set_default_button(next_.enabled() ? &next_ : nullptr);
    layout_page();
}

void InstallerApp::next() {
    switch (page_) {
        case Page::Welcome:
            refresh_partitions();
            if (installedIndex_ >= 0) {
                if (!update_.selected() && !clean_.selected()) update_.on_choose();
            } else {
                clean_.on_choose();
            }
            show(Page::Type);
            break;
        case Page::Type:
            refresh_partitions();
            show(Page::Where);
            break;
        case Page::Where: {
            const int i = table_.selected();
            if (i < 0) return;
            if (updating_) start_install(false);
            else erase_.show(parts_[i]);
            break;
        }
        case Page::Done:
            sys(std::Syscall::Reboot, static_cast<std::uint64_t>(std::RebootMode::Restart));
            break;
        case Page::Failed:
            refresh_partitions();
            show(Page::Where);
            break;
        default: break;
    }
}

void InstallerApp::back() {
    switch (page_) {
        case Page::Type: show(Page::Welcome); break;
        case Page::Where: show(Page::Type); break;
        case Page::Done:
        case Page::Failed: close(); break;
        default: break;
    }
}

bool InstallerApp::on_close() {
    if (pid_ && !needRun_) {
        message_.show("InstantOS is being installed",
                      "Closing now would leave the partition half written. Wait until it\xE2\x80\x99s done.", "OK");
        return false;
    }
    return true;
}

void InstallerApp::on_timer(int id) {
    if (id == spinnerTimer_) {
        if (page_ == Page::Installing) {
            steps_.tick();
            // The time left, from the pace so far.
            const int p = percent();
            percent_.set_text("");
            char text[16] = {};
            append_u64(text, sizeof(text), static_cast<std::uint64_t>(p));
            append(text, sizeof(text), "%");
            percent_.set_text(text);
            bar_.set_value(p * 10);
            char eta[48] = {};
            const std::uint64_t elapsed = (now_ns() - startedNs_) / 1000000000ULL;
            if (p >= 5 && p < 100) {
                const std::uint64_t left = elapsed * static_cast<std::uint64_t>(100 - p) / static_cast<std::uint64_t>(p);
                if (left < 90) copy(eta, sizeof(eta), "About a minute left");
                else {
                    copy(eta, sizeof(eta), "About ");
                    append_u64(eta, sizeof(eta), (left + 30) / 60);
                    append(eta, sizeof(eta), " minutes left");
                }
            } else {
                copy(eta, sizeof(eta), "Working it out\xE2\x80\xA6");
            }
            eta_.set_text(eta);
            ui::Rect r = percent_.bounds();
            eta_.set_bounds({ r.x + big_.width(text) + 10, r.y + 4, 260, 22 });
        }
        return;
    }
    if (id == countdownTimer_) {
        if (--countdown_ <= 0) {
            kill_timer(countdownTimer_);
            countdownTimer_ = 0;
            sys(std::Syscall::Reboot, static_cast<std::uint64_t>(std::RebootMode::Restart));
            return;
        }
        char text[48] = "Restarting in ";
        append_u64(text, sizeof(text), static_cast<std::uint64_t>(countdown_));
        append(text, sizeof(text), countdown_ == 1 ? " second" : " seconds");
        footerNote_.set_text(text);
    }
}

void InstallerApp::show(Page page) {
    const ui::Theme& t = ui::theme();
    page_ = page;
    const bool welcome = page == Page::Welcome, type = page == Page::Type, where = page == Page::Where;
    const bool installing = page == Page::Installing, done = page == Page::Done, failed = page == Page::Failed;
    languageLabel_.set_visible(welcome);
    language_.set_visible(welcome);
    keyboardLabel_.set_visible(welcome);
    keyboard_.set_visible(welcome);
    languageNote_.set_visible(welcome);
    needs_.set_visible(welcome);
    update_.set_visible(type);
    clean_.set_visible(type);
    table_.set_visible(where);
    alert_.set_visible(where);
    percent_.set_visible(installing);
    eta_.set_visible(installing);
    bar_.set_visible(installing);
    steps_.set_visible(installing);
    log_.set_visible(failed);
    badge_.set_visible(done || failed);
    summary_.set_visible(done);
    footerNote_.set_visible(done);
    back_.set_visible(type || where || done || failed);
    next_.set_visible(!installing || true);
    next_.set_enabled(!installing);
    left_.set_visible(welcome || where || installing || failed);
    if (countdownTimer_ && !done) {
        kill_timer(countdownTimer_);
        countdownTimer_ = 0;
    }
    switch (page) {
        case Page::Welcome:
            rail_.set_step(0);
            title_.set_text("Install InstantOS");
            subtitle_.set("Put InstantOS on this PC to keep your files, accounts and settings between restarts. It takes about five minutes.",
                          &t.font(), &ui::Theme::textDim, 22);
            left_.set_text("Try InstantOS first");
            left_.set_style(ui::Button::Style::Standard);
            next_.set_text("Install now");
            break;
        case Page::Type: {
            rail_.set_step(1);
            title_.set_text("Which type of install?");
            char meta[96] = {};
            if (installedIndex_ >= 0) {
                subtitle_.set("An InstantOS is already on this PC. You can update it or start over.", &t.font(), &ui::Theme::textDim, 22);
                copy(meta, sizeof(meta), "InstantOS on ");
                append(meta, sizeof(meta), parts_[installedIndex_].dev);
                append(meta, sizeof(meta), " \xC2\xB7 ");
                append_bytes(meta, sizeof(meta), parts_[installedIndex_].rec.lengthByte);
                update_.set_enabled(true);
            } else {
                subtitle_.set("There\xE2\x80\x99s no InstantOS on this PC yet, so this is a clean install.", &t.font(), &ui::Theme::textDim, 22);
                copy(meta, sizeof(meta), "No installed InstantOS was found");
                update_.set_enabled(false);
            }
            update_.set("reload", "Update InstantOS",
                        "Replaces the system\xE2\x80\x99s files and keeps everything else: your files, accounts, settings and apps.",
                        meta);
            next_.set_text("Next");
            break;
        }
        case Page::Where:
            rail_.set_step(2);
            title_.set_text(updating_ ? "Which InstantOS should be updated?" : "Where do you want to install it?");
            subtitle_.set(updating_ ? "Only installed InstantOS partitions can be chosen."
                                    : "Pick any partition. It\xE2\x80\x99s erased and made into InstantOS\xE2\x80\x99s; the others stay as they are.",
                          &t.font(), &ui::Theme::textDim, 22);
            left_.set_text("Refresh");
            left_.set_style(ui::Button::Style::Ghost);
            next_.set_text("Next");
            update_where();
            break;
        case Page::Installing:
            rail_.set_step(3);
            title_.set_text(updating_ ? "Updating InstantOS" : "Installing InstantOS");
            subtitle_.set(updating_ ? "Your files, accounts, settings and apps stay where they are."
                                    : "Keep the PC on. You can go on using the live system meanwhile.",
                          &t.font(), &ui::Theme::textDim, 22);
            left_.set_text("Show details");
            left_.set_style(ui::Button::Style::Ghost);
            next_.set_text("Next");
            percent_.set_text("0%");
            bar_.set_value(0);
            eta_.set_text("Working it out\xE2\x80\xA6");
            break;
        case Page::Done: {
            rail_.set_step(4);
            title_.set_text(updating_ ? "InstantOS is updated" : "InstantOS is installed");
            subtitle_.set(updating_ ? "It starts when the PC restarts, with your files as they were."
                                    : "It starts when the PC restarts. The first start asks you to make your account.",
                          &t.font(), &ui::Theme::textDim, 22);
            char text[120] = {};
            append(text, sizeof(text), target_);
            append(text, sizeof(text), " \xC2\xB7 ");
            append_u64(text, sizeof(text), static_cast<std::uint64_t>(filesTotal_));
            append(text, sizeof(text), " files \xC2\xB7 ");
            const std::uint64_t seconds = (now_ns() - startedNs_) / 1000000000ULL;
            if (seconds >= 60) {
                append_u64(text, sizeof(text), seconds / 60);
                append(text, sizeof(text), " min ");
            }
            append_u64(text, sizeof(text), seconds % 60);
            append(text, sizeof(text), " s");
            summary_.set_font(&t.fontSmall()).set_color(&ui::Theme::textDim).set_text(text);
            back_.set_text("Restart later");
            next_.set_text("Restart now");
            countdown_ = 10;
            footerNote_.set_text("Restarting in 10 seconds");
            countdownTimer_ = set_timer(1000);
            break;
        }
        case Page::Failed:
            rail_.set_step(3);
            title_.set_text("The install didn\xE2\x80\x99t finish");
            {
                char text[400] = {};
                copy(text, sizeof(text), failure_);
                const char last = text[0] ? text[std::strlen(text) - 1] : '.';
                if (last != '.' && last != ')') append(text, sizeof(text), ".");
                append(text, sizeof(text), " Try again, or look at the details below.");
                subtitle_.set(text, &t.font(), &ui::Theme::textDim, 22);
            }
            left_.set_text("Copy details");
            left_.set_style(ui::Button::Style::Ghost);
            back_.set_text("Close");
            next_.set_text("Try again");
            break;
    }
    if (page != Page::Done && page != Page::Failed) back_.set_text("Back");
    set_default_button(next_.visible() && next_.enabled() ? &next_ : nullptr);
    set_cancel_button(back_.visible() ? &back_ : nullptr);
    layout_page();
    // The keyboard starts where the page's choice is.
    if (page == Page::Type) (update_.selected() ? update_ : clean_).focus();
    else if (page == Page::Where) table_.focus();
    else if (next_.visible() && next_.enabled()) next_.focus();
    static const char* kNames[] = { "welcome", "type", "where", "installing", "done", "failed" };
    char line[64] = "[installer] page ";
    append(line, sizeof(line), kNames[static_cast<int>(page)]);
    append(line, sizeof(line), "\n");
    std::serial_write(line, std::strlen(line));
    invalidate();
}

void InstallerApp::on_size(ui::Size) { layout_page(); }

void InstallerApp::layout_page() {
    const ui::Theme& t = ui::theme();
    const Rect all = { 0, 0, client_size().width, client_size().height };
    const int railWidth = 232;
    rail_.set_bounds({ 0, 0, railWidth, all.height });
    const int x = railWidth + 40;
    const int width = all.width - x - 40 > 300 ? all.width - x - 40 : 300;
    int y = 40;
    if (page_ == Page::Done || page_ == Page::Failed) {
        badge_.set_bounds({ x, y, 48, 48 });
        y += 64;
    }
    title_.set_bounds({ x, y, width, 36 });
    y += 44;
    const int subtitleHeight = subtitle_.height_for(width);
    subtitle_.set_bounds({ x, y, width, subtitleHeight });
    y += subtitleHeight + 20;
    const int footerY = all.height - 72;
    switch (page_) {
        case Page::Welcome:
            languageLabel_.set_bounds({ x, y, width, 18 });
            language_.set_bounds({ x, y + 20, 360, 40 });
            y += 76;
            keyboardLabel_.set_bounds({ x, y, width, 18 });
            keyboard_.set_bounds({ x, y + 20, 360, 40 });
            y += 68;
            languageNote_.set_bounds({ x, y, width, 18 });
            y += 40;
            needs_.set_bounds({ x, y, width, needs_.height_for(width) });
            break;
        case Page::Type: {
            const int h1 = update_.height_for(width) + 26;
            update_.set_bounds({ x, y, width, h1 });
            y += h1 + 16;
            clean_.set_bounds({ x, y, width, clean_.height_for(width) });
            break;
        }
        case Page::Where: {
            const int alertHeight = alert_.height_for(width);
            const int room = footerY - 16 - alertHeight - 12 - y;
            const int tableHeight = table_.height_needed() < room ? table_.height_needed() : room;
            table_.set_bounds({ x, y, width, tableHeight });
            alert_.set_bounds({ x, y + tableHeight + 12, width, alertHeight });
            break;
        }
        case Page::Installing:
            percent_.set_bounds({ x, y, 80, 28 });
            eta_.set_bounds({ x + big_.width(percent_.text()) + 10, y + 4, 260, 22 });
            y += 36;
            bar_.set_bounds({ x, y, width, 6 });
            y += 24;
            if (showDetails_) {
                steps_.set_visible(false);
                log_.set_visible(true);
                log_.set_bounds({ x, y, width, footerY - 16 - y });
            } else {
                log_.set_visible(false);
                steps_.set_visible(true);
                steps_.set_bounds({ x, y, width, steps_.height_needed() });
            }
            break;
        case Page::Done:
            summary_.set_bounds({ x, y, width, 18 });
            break;
        case Page::Failed:
            log_.set_bounds({ x, y, width, footerY - 16 - y });
            break;
    }
    const int buttonY = footerY + 16;
    const int right = all.width - 32;
    const int nextWidth = t.fontMedium().width(next_.text()) + 48 > 140 ? t.fontMedium().width(next_.text()) + 48 : 140;
    next_.set_bounds({ right - nextWidth, buttonY, nextWidth, 40 });
    const int backWidth = t.fontMedium().width(back_.text()) + 48 > 100 ? t.fontMedium().width(back_.text()) + 48 : 100;
    back_.set_bounds({ right - nextWidth - 8 - backWidth, buttonY, backWidth, 40 });
    const int leftWidth = t.fontMedium().width(left_.text()) + 40;
    left_.set_bounds({ railWidth + 1 + 24, buttonY, leftWidth, 40 });
    footerNote_.set_bounds({ railWidth + 1 + 32, buttonY, 260, 40 });
    erase_.set_bounds(all);
    message_.set_bounds(all);
    invalidate();
}

void InstallerApp::on_paint(ui::Canvas& canvas, const Rect& dirty) {
    (void)dirty;
    const ui::Theme& t = ui::theme();
    const Rect all = { 0, 0, client_size().width, client_size().height };
    canvas.fill(all, t.window);
    canvas.fill({ 232, all.height - 72, all.width - 232, 1 }, t.divider);
    if (badge_.visible()) {
        const Rect b = badge_.bounds();
        const bool ok = page_ == Page::Done;
        canvas.fill_circle({ b.x + 24, b.y + 24 }, 24, ok ? t.successSoft : t.dangerSoft);
        draw_icon(canvas, ok ? "check" : "close", b.x + 12, b.y + 12, 24, ok ? t.success : t.danger);
    }
}

}  // namespace installer

int main(int, char**) {
    return ui::run<installer::InstallerApp>({ .width = 880, .height = 600, .title = "Install InstantOS" });
}
