// Photos (Figma Apps 06 "Photos · Viewer"): the pictures in ~/Pictures (or
// the folder of the one it is given) one at a time: All photos, zoom, rotate,
// favourite (photos.liked), move to the Trash; the arrows, the position and
// date, the filmstrip. All photos shows them as a grid.
#include <cstdint.hpp>
#include <cstring.hpp>
#include <instantos/paths.h>
#include <instantos/settings.h>
#include <stdlib.h>
#include <syscall.hpp>
#include <time.hpp>
#include <timezone.hpp>
#include <ui/app.hpp>
#include <ui/ui.hpp>

namespace {

constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);
constexpr int kMax = 256;
constexpr int kToolbar = 48;
constexpr int kStrip = 65;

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
bool ends_ci(const char* name, const char* ext) {
    const std::size_t n = std::strlen(name), m = std::strlen(ext);
    if (n < m) return false;
    for (std::size_t i = 0; i < m; ++i) {
        if (lower(name[n - m + i]) != ext[i]) return false;
    }
    return true;
}
bool is_picture(const char* name) { return ends_ci(name, ".png") || ends_ci(name, ".jpg") || ends_ci(name, ".jpeg"); }

const ui::Image* icon(const char* name, Color color, int size = 16) {
    struct Cached {
        char name[32];
        std::uint32_t color;
        int size;
        std::uint32_t generation;
        ui::Image image;
    };
    static Cached cache[48];
    static int next = 0;
    const std::uint32_t key = static_cast<std::uint32_t>(color.r) << 16 | static_cast<std::uint32_t>(color.g) << 8 | color.b;
    for (Cached& c : cache) {
        if (c.size == size && c.color == key && c.generation == ui::theme_generation() && std::strcmp(c.name, name) == 0) {
            return c.image.valid() ? &c.image : nullptr;
        }
    }
    Cached& c = cache[next];
    next = (next + 1) % 48;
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

const ui::Font& mono12() {
    static ui::Font f;
    static bool tried = false;
    if (!tried) {
        tried = true;
        f.load_em(INSTANTOS_FONTS_DIR "JetBrainsMono-Regular.ttf", 12.0f);
    }
    return f.valid() ? f : ui::theme().fontMono();
}

void user_key(char* out, std::size_t size, const char* key) {
    out[0] = '\0';
    const char* home = getenv("HOME");
    if (home && std::strncmp(home, "/Users/", 7) == 0) {
        append(out, size, "user.");
        append(out, size, home + 7);
        append(out, size, ".");
    }
    append(out, size, key);
}

// Rounds `r`'s corners in `outside` (a picture drawn into a rounded frame).
void round_corners(ui::Canvas& c, const Rect& r, int radius, Color outside) {
    for (int dy = 0; dy < radius; ++dy) {
        for (int dx = 0; dx < radius; ++dx) {
            const int xs[2] = { r.x + dx, r.right() - 1 - dx };
            const int ys[2] = { r.y + dy, r.bottom() - 1 - dy };
            for (int x : xs) {
                for (int y : ys) {
                    if (!ui::in_rounded_rect(r, radius, x, y)) c.fill({ x, y, 1, 1 }, outside);
                }
            }
        }
    }
}

struct Photo {
    char path[256];
    char name[96];
    std::uint64_t modified;
};
Photo gPhotos[kMax];
int gCount = 0;
char gFolder[256] = {};

void load_folder(const char* folder) {
    copy(gFolder, sizeof(gFolder), folder);
    gCount = 0;
    static std::DirEntry found[kMax];
    const std::uint64_t n = std::readdir(folder, found, kMax);
    for (std::uint64_t i = 0; n != fail && i < n && i < kMax && gCount < kMax; ++i) {
        if (found[i].type != std::FileType::Regular || !is_picture(found[i].name)) continue;
        Photo& p = gPhotos[gCount++];
        copy(p.path, sizeof(p.path), folder);
        append(p.path, sizeof(p.path), "/");
        append(p.path, sizeof(p.path), found[i].name);
        copy(p.name, sizeof(p.name), found[i].name);
        std::Stat st = {};
        p.modified = std::stat(p.path, &st) != fail ? st.st_mtime : 0;
    }
    // By name.
    for (int i = 1; i < gCount; ++i) {
        Photo v = gPhotos[i];
        int j = i;
        while (j > 0 && std::strcmp(gPhotos[j - 1].name, v.name) > 0) {
            gPhotos[j] = gPhotos[j - 1];
            --j;
        }
        gPhotos[j] = v;
    }
}

// Thumbnails, made once (64 x 44 for the strip, 156 x 104 for the grid).
struct Thumbs {
    int index[96];
    ui::Image small[96];
    ui::Image large[96];
    int next = 0;
    Thumbs() {
        for (int& i : index) i = -1;
    }
    void clear() {
        for (int i = 0; i < 96; ++i) {
            index[i] = -1;
            small[i].reset();
            large[i].reset();
        }
    }
    int slot(int photo) {
        for (int i = 0; i < 96; ++i) {
            if (index[i] == photo) return i;
        }
        const int s = next;
        next = (next + 1) % 96;
        index[s] = photo;
        small[s].reset();
        large[s].reset();
        ui::Image full;
        if (full.load(gPhotos[photo].path) && full.width() > 0 && full.height() > 0) {
            auto cover = [&](ui::Image& out, int w, int h) {
                int tw = w, th = w * full.height() / full.width();
                if (th < h) {
                    th = h;
                    tw = h * full.width() / full.height();
                }
                out.scaled_from(full, tw, th);
            };
            cover(small[s], 64, 44);
            cover(large[s], 156, 104);
        }
        return s;
    }
};
Thumbs gThumbs;
char gStartPath[256] = {};

}  // namespace

class PhotosApp : public ui::Window {
public:
    void show(int index);
    void set_grid(bool grid);

protected:
    void on_create() override;
    void on_size(ui::Size) override {
        prepare();
        invalidate();
    }
    void on_paint(ui::Canvas& canvas, const Rect& dirty) override;
    void on_mouse_move(const ui::MouseEvent& m) override;
    void on_mouse_down(const ui::MouseEvent& m) override;
    void on_wheel(const ui::MouseEvent& mouse, int delta) override;
    bool on_key_down(const ui::KeyEvent& key) override;

private:
    enum Button { None = -1, Back, Zoom, Rotate, Crop, Heart, Share, Trash, Edit, Prev, Next };
    Rect button(int b) const;
    Rect stage() const;
    Rect photo_rect() const;
    int strip_first() const;
    int strip_at(int x, int y) const;
    int grid_at(int x, int y) const;
    bool liked() const;
    void toggle_liked();
    void trash();
    void rotate();
    void prepare();

    int current_ = -1;
    bool grid_ = false;
    bool zoomed_ = false;
    int hover_ = None;
    int scroll_ = 0;          // the grid's
    ui::Image full_;          // the picture, as rotated
    ui::Image shown_;         // scaled to the stage
    char message_[96] = {};
};

Rect PhotosApp::button(int b) const {
    const int w = client_size().width;
    switch (b) {
    case Back: return { 12, 8, ui::theme().fontMedium().width("All photos") + 46, 32 };
    case Edit: return { w - 12 - 71, 8, 71, 32 };
    case Prev: return { stage().x + 163, stage().y + stage().height / 2 - 20, 40, 40 };
    case Next: return { stage().right() - 163 - 40, stage().y + stage().height / 2 - 20, 40, 40 };
    default: break;
    }
    // zoom, rotate, crop, heart, share, trash: 36 apart, left of Edit.
    const int i = b - Zoom;
    return { w - 12 - 71 - 4 - (6 - i) * 36, 8, 32, 32 };
}

Rect PhotosApp::stage() const {
    const ui::Size s = client_size();
    return { 0, kToolbar, s.width, s.height - kToolbar - kStrip };
}

Rect PhotosApp::photo_rect() const {
    const Rect st = stage();
    if (!shown_.valid()) return {};
    return { st.x + (st.width - shown_.width()) / 2, st.y + 67 + (st.height - 67 - 24 - shown_.height()) / 2, shown_.width(),
             shown_.height() };
}

void PhotosApp::prepare() {
    shown_.reset();
    if (!full_.valid()) return;
    const Rect st = stage();
    const int maxW = zoomed_ ? full_.width() : st.width - 2 * 220 < 320 ? st.width - 80 : st.width - 2 * 220;
    const int maxH = zoomed_ ? full_.height() : st.height - 67 - 24;
    int w = full_.width(), h = full_.height();
    if (w > maxW) {
        h = h * maxW / w;
        w = maxW;
    }
    if (h > maxH) {
        w = w * maxH / h;
        h = maxH;
    }
    shown_.scaled_from(full_, w > 0 ? w : 1, h > 0 ? h : 1);
}

void PhotosApp::show(int index) {
    if (gCount == 0) {
        current_ = -1;
        set_title("Photos");
        invalidate();
        return;
    }
    if (index < 0) index = 0;
    if (index >= gCount) index = gCount - 1;
    current_ = index;
    grid_ = false;
    zoomed_ = false;
    message_[0] = '\0';
    full_.reset();
    if (!full_.load(gPhotos[index].path)) copy(message_, sizeof(message_), "This picture can't be read");
    prepare();
    char title[160] = {};
    copy(title, sizeof(title), gPhotos[index].name);
    append(title, sizeof(title), " \xE2\x80\x94 Photos");
    set_title(title);
    invalidate();
}

void PhotosApp::set_grid(bool grid) {
    grid_ = grid;
    scroll_ = 0;
    set_title("Photos");
    invalidate();
}

// A quarter turn clockwise, in the view.
void PhotosApp::rotate() {
    if (!full_.valid()) return;
    const int w = full_.width(), h = full_.height();
    ui::Image turned;
    if (!turned.create(h, w)) return;
    const Color* src = full_.pixels();
    Color* dst = turned.pixels();
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) dst[x * h + (h - 1 - y)] = src[y * w + x];
    }
    full_ = static_cast<ui::Image&&>(turned);
    prepare();
    invalidate();
}

bool PhotosApp::liked() const {
    if (current_ < 0) return false;
    char prefix[96] = {};
    user_key(prefix, sizeof(prefix), "photos.liked.");
    static char lines[8192];
    const int n = is_list(prefix, lines, sizeof(lines));
    const char* path = gPhotos[current_].path;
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

void PhotosApp::toggle_liked() {
    if (current_ < 0) return;
    const bool on = !liked();
    char prefix[96] = {};
    user_key(prefix, sizeof(prefix), "photos.liked.");
    static char lines[8192];
    static char keep[64][256];
    int kept = 0;
    const int n = is_list(prefix, lines, sizeof(lines));
    for (const char* line = lines; n > 0 && *line && kept < 64;) {
        const char* end = line;
        while (*end && *end != '\n') ++end;
        const char* eq = line;
        while (eq < end && *eq != '=') ++eq;
        if (eq < end) {
            std::size_t m = static_cast<std::size_t>(end - eq - 1);
            if (m > 255) m = 255;
            std::memcpy(keep[kept], eq + 1, m);
            keep[kept][m] = '\0';
            if (std::strcmp(keep[kept], gPhotos[current_].path) != 0) ++kept;
        }
        line = *end ? end + 1 : end;
    }
    is_delete_prefix(prefix);
    char base[96] = {};
    user_key(base, sizeof(base), "photos.liked");
    for (int i = kept - 1; i >= 0; --i) is_push(base, keep[i], 64);
    if (on) is_push(base, gPhotos[current_].path, 64);
    invalidate();
}

// Into ~/.local/share/Trash/files (the desktop's Trash).
void PhotosApp::trash() {
    if (current_ < 0) return;
    const char* home = getenv("HOME");
    if (!home) return;
    char dir[256] = {};
    copy(dir, sizeof(dir), home);
    const char* parts[] = { "/.local", "/share", "/Trash", "/files" };
    for (const char* part : parts) {
        append(dir, sizeof(dir), part);
        std::mkdir(dir, 0700);
    }
    append(dir, sizeof(dir), "/");
    append(dir, sizeof(dir), gPhotos[current_].name);
    if (_syscall_impl(static_cast<std::uint64_t>(std::Syscall::Rename), reinterpret_cast<std::uint64_t>(gPhotos[current_].path),
                      reinterpret_cast<std::uint64_t>(dir), 0) >= 0x8000000000000000ull) {
        copy(message_, sizeof(message_), "Couldn't move it to the Trash");
        invalidate();
        return;
    }
    const int at = current_;
    gThumbs.clear();
    load_folder(gFolder);
    if (gCount == 0) set_grid(true);
    else show(at < gCount ? at : gCount - 1);
}

int PhotosApp::strip_first() const {
    const int shown = gCount < 11 ? gCount : 11;
    int first = current_ - shown / 2;
    if (first + shown > gCount) first = gCount - shown;
    return first < 0 ? 0 : first;
}

int PhotosApp::strip_at(int x, int y) const {
    const ui::Size s = client_size();
    if (y < s.height - kStrip + 11 || y > s.height - 10) return -1;
    const int shown = gCount < 11 ? gCount : 11;
    const int left = (s.width - (shown * 70 - 6)) / 2;
    for (int i = 0; i < shown; ++i) {
        if (x >= left + i * 70 && x < left + i * 70 + 64) return strip_first() + i;
    }
    return -1;
}

int PhotosApp::grid_at(int x, int y) const {
    const int w = client_size().width;
    const int cols = (w - 48 + 12) / 168 < 1 ? 1 : (w - 48 + 12) / 168;
    for (int i = 0; i < gCount; ++i) {
        const Rect r = { 24 + (i % cols) * 168, kToolbar + 24 + (i / cols) * 140 - scroll_, 156, 104 };
        if (r.contains(x, y)) return i;
    }
    return -1;
}

void PhotosApp::on_create() {
    if (gStartPath[0]) {
        // A picture: its folder, at it. A folder: its pictures.
        std::Stat st = {};
        const bool folder = std::stat(gStartPath, &st) != fail && (st.st_mode & 0170000) == 0040000;
        if (folder) {
            load_folder(gStartPath);
            set_grid(true);
            return;
        }
        char dir[256];
        copy(dir, sizeof(dir), gStartPath);
        char* slash = nullptr;
        for (char* c = dir; *c; ++c) {
            if (*c == '/') slash = c;
        }
        if (slash) *slash = '\0';
        load_folder(dir[0] ? dir : "/");
        for (int i = 0; i < gCount; ++i) {
            if (std::strcmp(gPhotos[i].path, gStartPath) == 0) {
                show(i);
                return;
            }
        }
        show(0);
        return;
    }
    const char* home = getenv("HOME");
    char pictures[256] = {};
    copy(pictures, sizeof(pictures), home ? home : "");
    append(pictures, sizeof(pictures), "/Pictures");
    load_folder(pictures);
    set_grid(true);
}

void PhotosApp::on_paint(ui::Canvas& c, const Rect& dirty) {
    (void)dirty;
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    const Color strong = t.color("text/strong", t.text);
    const Color chrome = t.color("bg/chrome", t.canvas);
    c.fill({ 0, 0, s.width, s.height }, t.panel);
    c.fill({ 0, 0, s.width, kToolbar }, chrome);
    c.fill({ 0, kToolbar - 1, s.width, 1 }, t.divider);
    if (grid_) {
        c.text({ 24, 0, 400, kToolbar }, "All photos", t.fontTitle(), t.text, ui::AlignLeft | ui::AlignMiddle);
        char count[48] = {};
        append_u64(count, sizeof(count), static_cast<std::uint64_t>(gCount));
        append(count, sizeof(count), gCount == 1 ? " photo" : " photos");
        c.text({ s.width - 224, 0, 200, kToolbar }, count, t.fontSmall(), t.textDim, ui::AlignRight | ui::AlignMiddle);
        if (gCount == 0) {
            c.text({ 0, s.height / 2 - 20, s.width, 20 }, "No photos yet", t.fontTitle(), t.text, ui::AlignCenter | ui::AlignMiddle);
            c.text({ 0, s.height / 2 + 4, s.width, 20 }, "Pictures (PNG, JPEG) in your Pictures folder show up here.", t.font(),
                   t.textDim, ui::AlignCenter | ui::AlignMiddle);
            return;
        }
        ui::Canvas area = c.clipped({ 0, kToolbar, s.width, s.height - kToolbar });
        const int cols = (s.width - 48 + 12) / 168 < 1 ? 1 : (s.width - 48 + 12) / 168;
        for (int i = 0; i < gCount; ++i) {
            const Rect r = { 24 + (i % cols) * 168, kToolbar + 24 + (i / cols) * 140 - scroll_, 156, 104 };
            if (r.bottom() + 24 < kToolbar || r.y > s.height) continue;
            const int slot = gThumbs.slot(i);
            area.fill_rounded(r, 8, t.subtle);
            if (gThumbs.large[slot].valid()) {
                ui::Canvas clip = area.clipped(r);
                clip.image(gThumbs.large[slot], ui::Point { r.x + (156 - gThumbs.large[slot].width()) / 2,
                                                            r.y + (104 - gThumbs.large[slot].height()) / 2 });
                round_corners(area, r, 8, t.panel);
            }
            if (i == hover_ - 100) area.frame(r, t.accent, 2, 8);
            area.text({ r.x, r.bottom() + 6, 156, 16 }, gPhotos[i].name, t.fontSmall(), strong, ui::AlignLeft | ui::AlignMiddle);
        }
        return;
    }
    // The viewer's toolbar: All photos, the tools, Edit.
    {
        const Rect b = button(Back);
        if (hover_ == Back) c.fill_rounded(b, 8, t.controlHover);
        if (const ui::Image* im = icon("chevron-left", t.text)) c.image(*im, ui::Point { b.x + 12, b.y + 8 });
        c.text({ b.x + 34, b.y, b.width - 34, 32 }, "All photos", t.fontMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
        static const char* const kTools[6] = { "zoom-in", "rotate-cw", "crop", "heart", "share", "trash" };
        for (int i = 0; i < 6; ++i) {
            const Rect r = button(Zoom + i);
            const bool off = Zoom + i == Crop || Zoom + i == Share;   // not yet
            if (hover_ == Zoom + i && !off) c.fill_rounded(r, 8, t.controlHover);
            Color ink = off ? t.textDisabled : strong;
            if (Zoom + i == Heart && liked()) ink = ui::rgb(0xc0473d);
            if (Zoom + i == Zoom && zoomed_) ink = t.color("accent/soft-text", t.accent);
            if (const ui::Image* im = icon(kTools[i], ink)) c.image(*im, ui::Point { r.x + 8, r.y + 8 });
        }
        // Edit: picture editing comes later.
        const Rect e = button(Edit);
        c.fill_rounded(e, 8, t.subtle);
        if (const ui::Image* im = icon("sliders", t.textDisabled)) c.image(*im, ui::Point { e.x + 12, e.y + 8 });
        c.text({ e.x + 34, e.y, 34, 32 }, "Edit", t.fontMedium(), t.textDisabled, ui::AlignLeft | ui::AlignMiddle);
    }
    if (current_ < 0) {
        c.text({ 0, s.height / 2 - 10, s.width, 20 }, "No photo", t.font(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
        return;
    }
    const Rect st = stage();
    // The pill: the position and when.
    {
        char pos[24] = {};
        append_u64(pos, sizeof(pos), static_cast<std::uint64_t>(current_ + 1));
        append(pos, sizeof(pos), " / ");
        append_u64(pos, sizeof(pos), static_cast<std::uint64_t>(gCount));
        char when[48] = {};
        if (gPhotos[current_].modified) {
            static const char* const kMonths[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
            const std::int64_t local = std::tz::local(static_cast<std::int64_t>(gPhotos[current_].modified));
            const std::Time::DateTime d = std::Time::from_unix(static_cast<std::uint64_t>(local));
            append_u64(when, sizeof(when), d.day);
            append(when, sizeof(when), " ");
            append(when, sizeof(when), d.month >= 1 && d.month <= 12 ? kMonths[d.month - 1] : "");
            append(when, sizeof(when), " ");
            append_u64(when, sizeof(when), d.year);
            append(when, sizeof(when), " ");
            char clock[16] = {};
            std::tz::clock_text(clock, sizeof(clock), local, false);
            append(when, sizeof(when), clock);
        }
        const int w1 = mono12().width(pos), w2 = when[0] ? mono12().width(when) : 0;
        const int w = 13 + w1 + (w2 ? 13 + w2 : 0) + 13;
        const Rect pill = { (s.width - w) / 2, st.y + 23, w, 32 };
        c.fill_rounded(pill, 8, t.window);
        c.frame(pill, t.border, 1, 8);
        c.text({ pill.x + 13, pill.y, w1, 32 }, pos, mono12(), t.text, ui::AlignLeft | ui::AlignMiddle);
        if (w2) c.text({ pill.x + 26 + w1, pill.y, w2, 32 }, when, mono12(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    }
    // The picture.
    if (shown_.valid()) {
        const Rect r = photo_rect();
        ui::Canvas clip = c.clipped({ st.x, st.y + 60, st.width, st.height - 60 });
        clip.image(shown_, ui::Point { r.x, r.y });
        if (!zoomed_) round_corners(c, r, 8, t.panel);
    } else {
        c.text({ 0, st.y + st.height / 2 - 10, s.width, 20 }, message_[0] ? message_ : "This picture can't be read", t.font(),
               t.textDim, ui::AlignCenter | ui::AlignMiddle);
    }
    // The arrows.
    for (int b = Prev; b <= Next; ++b) {
        if ((b == Prev && current_ == 0) || (b == Next && current_ >= gCount - 1)) continue;
        const Rect r = button(b);
        c.fill_circle({ r.x + 20, r.y + 20 }, 20, hover_ == b ? t.controlHover : t.window);
        if (const ui::Image* im = icon(b == Prev ? "chevron-left" : "chevron-right", strong)) c.image(*im, ui::Point { r.x + 12, r.y + 12 });
    }
    // The filmstrip.
    c.fill({ 0, s.height - kStrip, s.width, kStrip }, chrome);
    c.fill({ 0, s.height - kStrip, s.width, 1 }, t.divider);
    const int shown = gCount < 11 ? gCount : 11;
    const int left = (s.width - (shown * 70 - 6)) / 2;
    for (int i = 0; i < shown; ++i) {
        const int index = strip_first() + i;
        const Rect r = { left + i * 70, s.height - kStrip + 11, 64, 44 };
        const int slot = gThumbs.slot(index);
        c.fill_rounded(r, 8, t.subtle);
        if (gThumbs.small[slot].valid()) {
            ui::Canvas clip = c.clipped(r);
            clip.image(gThumbs.small[slot], ui::Point { r.x + (64 - gThumbs.small[slot].width()) / 2, r.y + (44 - gThumbs.small[slot].height()) / 2 });
            round_corners(c, r, 8, chrome);
        }
        if (index == current_) c.frame(r.inset(-2), t.accent, 2, 10);
    }
    if (message_[0] && shown_.valid()) {
        c.text({ 0, st.bottom() - 24, s.width, 20 }, message_, t.fontSmall(), t.danger, ui::AlignCenter | ui::AlignMiddle);
    }
}

void PhotosApp::on_mouse_move(const ui::MouseEvent& m) {
    int h = None;
    if (grid_) {
        const int i = grid_at(m.x, m.y);
        h = i >= 0 ? 100 + i : None;
    } else {
        for (int b = Back; b <= Next; ++b) {
            if (button(b).contains(m.x, m.y)) h = b;
        }
    }
    if (h != hover_) {
        hover_ = h;
        invalidate();
    }
}

void PhotosApp::on_mouse_down(const ui::MouseEvent& m) {
    if (m.button != ui::MouseLeft) return;
    if (grid_) {
        const int i = grid_at(m.x, m.y);
        if (i >= 0) show(i);
        return;
    }
    const int strip = strip_at(m.x, m.y);
    if (strip >= 0) {
        show(strip);
        return;
    }
    for (int b = Back; b <= Next; ++b) {
        if (!button(b).contains(m.x, m.y)) continue;
        switch (b) {
        case Back: set_grid(true); break;
        case Zoom:
            zoomed_ = !zoomed_;
            prepare();
            invalidate();
            break;
        case Rotate: rotate(); break;
        case Heart: toggle_liked(); break;
        case Trash: trash(); break;
        case Prev:
            if (current_ > 0) show(current_ - 1);
            break;
        case Next:
            if (current_ < gCount - 1) show(current_ + 1);
            break;
        default: break;
        }
        return;
    }
    if (m.clicks >= 2 && photo_rect().contains(m.x, m.y)) {
        zoomed_ = !zoomed_;
        prepare();
        invalidate();
    }
}

void PhotosApp::on_wheel(const ui::MouseEvent&, int delta) {
    if (!grid_) {
        if (delta > 0 && current_ > 0) show(current_ - 1);
        else if (delta < 0 && current_ < gCount - 1) show(current_ + 1);
        return;
    }
    const int cols = (client_size().width - 48 + 12) / 168 < 1 ? 1 : (client_size().width - 48 + 12) / 168;
    const int rows = (gCount + cols - 1) / cols;
    int max = rows * 140 + 48 - (client_size().height - kToolbar);
    if (max < 0) max = 0;
    scroll_ -= delta * 70;
    if (scroll_ > max) scroll_ = max;
    if (scroll_ < 0) scroll_ = 0;
    invalidate();
}

bool PhotosApp::on_key_down(const ui::KeyEvent& key) {
    if (grid_) return false;
    switch (key.key) {
    case std::KeyLeft:
        if (current_ > 0) show(current_ - 1);
        return true;
    case std::KeyRight:
        if (current_ < gCount - 1) show(current_ + 1);
        return true;
    case std::KeyEscape:
    case std::KeyBackspace:
        set_grid(true);
        return true;
    case std::KeyDelete:
        trash();
        return true;
    default:
        return false;
    }
}

int main(int argc, char** argv) {
    if (argc > 1 && argv[1] && argv[1][0] == '/') copy(gStartPath, sizeof(gStartPath), argv[1]);
    return ui::run<PhotosApp>({ .width = 1238, .height = 766, .title = "Photos" });
}
