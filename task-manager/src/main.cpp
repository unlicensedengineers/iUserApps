// Task Manager (/Apps/TaskManager): what runs and what it costs, after
// Windows 11's. Three pages from the rail on the left:
//   Processes    apps (one row per app bundle, its processes under it) and
//                background processes, with CPU and memory, heat-shaded
//   Performance  CPU, memory, disk and Ethernet, each with a minute of history
//   Details      every process in one sortable table
// "Run new task" starts a program or an app; "End task" ends the selected
// one (asking first for a background process). Ctrl+Shift+Esc opens it from
// anywhere (the compositor). The figures are the kernel's (the SysStats
// syscall, cpu/stats.hpp), read once a second.
#include <cstdint.hpp>
#include <cstdio.hpp>
#include <cstring.hpp>
#include <instantos/paths.h>
#include <syscall.hpp>
#include <zandex/process.h>
#include <ui/app.hpp>
#include <ui/ui.hpp>

namespace {

constexpr int kMaxProcs = 256;
constexpr int kMaxBundles = 32;
constexpr int kHistory = 60;               // seconds of history in a graph
constexpr int kMaxCpus = static_cast<int>(std::kSysStatsMaxCpus);
constexpr int kNavWidth = 0;        // Figma Apps 07: tabs at the top, no rail
constexpr int kHeaderHeight = 240;  // the summary cards and the filter row (Processes)
constexpr int kColumnHeaderHeight = 48;
constexpr int kTileHeight = 68;
constexpr int kTileListWidth = 248;
constexpr int kIconSize = 16;

// ---- text ----------------------------------------------------------------------

void copy(char* dst, std::size_t size, const char* src) {
    std::size_t i = 0;
    for (; src && src[i] && i + 1 < size; ++i) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

void append(char* dst, std::size_t size, const char* src) {
    const std::size_t at = std::strlen(dst);
    copy(dst + at, size - at, src);
}

char lower(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

bool contains_text(const char* text, const char* needle) {
    if (!needle[0]) {
        return true;
    }
    for (; *text; ++text) {
        std::size_t i = 0;
        while (needle[i] && text[i] && lower(text[i]) == lower(needle[i])) {
            ++i;
        }
        if (!needle[i]) {
            return true;
        }
    }
    return false;
}

int compare_text(const char* a, const char* b) {
    for (;; ++a, ++b) {
        const char x = lower(*a);
        const char y = lower(*b);
        if (x != y || !x) {
            return x < y ? -1 : x > y ? 1 : 0;
        }
    }
}

// value with one decimal ("12.3"), value in tenths.
void format_tenths(char* out, std::size_t size, std::uint64_t tenths) {
    std::snprintf(out, size, "%llu.%llu", static_cast<unsigned long long>(tenths / 10),
                  static_cast<unsigned long long>(tenths % 10));
}

// "0 KB", "812 KB", "123.4 MB", "1.9 GB".
void format_bytes(char* out, std::size_t size, std::uint64_t bytes) {
    char number[32];
    if (bytes >= (1ULL << 30)) {
        format_tenths(number, sizeof(number), bytes * 10 / (1ULL << 30));
        std::snprintf(out, size, "%s GB", number);
    } else if (bytes >= (1ULL << 20)) {
        format_tenths(number, sizeof(number), bytes * 10 / (1ULL << 20));
        std::snprintf(out, size, "%s MB", number);
    } else {
        std::snprintf(out, size, "%llu KB", static_cast<unsigned long long>(bytes / 1024));
    }
}

// Bytes per second as "1.2 MB/s" or "640 KB/s".
void format_rate(char* out, std::size_t size, double bytesPerSecond) {
    char text[32];
    format_bytes(text, sizeof(text), static_cast<std::uint64_t>(bytesPerSecond));
    std::snprintf(out, size, "%s/s", text);
}

// Bits per second, as network speeds are given: "24 Kbps", "8.1 Mbps".
void format_bits(char* out, std::size_t size, double bytesPerSecond) {
    const double bits = bytesPerSecond * 8.0;
    char number[32];
    if (bits >= 1e6) {
        format_tenths(number, sizeof(number), static_cast<std::uint64_t>(bits / 1e5));
        std::snprintf(out, size, "%s Mbps", number);
    } else {
        std::snprintf(out, size, "%llu Kbps", static_cast<unsigned long long>(bits / 1e3));
    }
}

void format_percent(char* out, std::size_t size, double fraction) {
    int percent = static_cast<int>(fraction * 100.0 + 0.5);
    percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
    std::snprintf(out, size, "%d%%", percent);
}

// snprintf has no width: two digits by hand.
void two_digits(char* out, std::uint64_t value) {
    out[0] = static_cast<char>('0' + value / 10 % 10);
    out[1] = static_cast<char>('0' + value % 10);
    out[2] = '\0';
}

// "0:04:12:33" (days:hours:minutes:seconds).
void format_uptime(char* out, std::size_t size, std::uint64_t ns) {
    const std::uint64_t s = ns / 1000000000ULL;
    char h[3], m[3], sec[3];
    two_digits(h, s / 3600 % 24);
    two_digits(m, s / 60 % 60);
    two_digits(sec, s % 60);
    std::snprintf(out, size, "%llu:%s:%s:%s", static_cast<unsigned long long>(s / 86400), h, m, sec);
}

// The TSC's kHz as "3.70 GHz".
void format_ghz(char* out, std::size_t size, std::uint32_t khz) {
    char hundredths[3];
    two_digits(hundredths, khz / 10000 % 100);
    std::snprintf(out, size, "%u.%s GHz", khz / 1000000, hundredths);
}

void format_cpu_time(char* out, std::size_t size, std::uint64_t ns) {
    const std::uint64_t s = ns / 1000000000ULL;
    char mm[3] = {};
    char ss[3] = {};
    two_digits(mm, s / 60 % 60);
    two_digits(ss, s % 60);
    std::snprintf(out, size, "%llu:%s:%s", static_cast<unsigned long long>(s / 3600), mm, ss);
}

// ---- the figures ---------------------------------------------------------------

struct History {
    double values[kHistory] = {};
    void push(double v) {
        for (int i = 0; i + 1 < kHistory; ++i) {
            values[i] = values[i + 1];
        }
        values[kHistory - 1] = v;
    }
    double last() const { return values[kHistory - 1]; }
    double max() const {
        double m = 0.0;
        for (double v : values) {
            m = v > m ? v : m;
        }
        return m;
    }
};

struct Bundle {
    char dir[128];        // "/Apps/Ladybird"
    char name[64];        // its app.json name
    ui::Image icon;
    bool expanded;
};

struct Proc {
    std::ProcStatsEntry stats;
    double cpu;           // share of all CPUs over the last second, 0..1
    int bundle;           // its app's index in bundles, or -1
    char display[64];     // what the list shows
};

// One second's figures and the minute before.
class Sampler {
public:
    std::SysStatsInfo now = {};
    double cpu = 0.0;                  // all CPUs, 0..1
    double core[kMaxCpus] = {};
    History cpuHistory;
    History coreHistory[kMaxCpus];
    History memHistory;
    History diskRead;
    History diskWrite;
    History netRx;
    History netTx;
    Proc procs[kMaxProcs];
    int procCount = 0;
    Bundle bundles[kMaxBundles];
    int bundleCount = 0;

    void sample() {
        std::SysStatsInfo next = {};
        if (std::sys_stats(&next) != 0) {
            return;
        }
        const bool first = now.uptimeNs == 0;
        const double seconds = first ? 1.0 : static_cast<double>(next.uptimeNs - now.uptimeNs) / 1e9;
        // CPU: busy over busy + idle since the last reading, per CPU and all.
        std::uint64_t busyAll = 0;
        std::uint64_t spanAll = 0;
        for (std::uint32_t i = 0; i < next.cpuCount && i < static_cast<std::uint32_t>(kMaxCpus); ++i) {
            const std::uint64_t busy = first ? 0 : next.cpuBusyNs[i] - now.cpuBusyNs[i];
            const std::uint64_t idle = first ? 0 : next.cpuIdleNs[i] - now.cpuIdleNs[i];
            busyAll += busy;
            spanAll += busy + idle;
            core[i] = busy + idle ? static_cast<double>(busy) / static_cast<double>(busy + idle) : 0.0;
            coreHistory[i].push(core[i]);
        }
        cpu = spanAll ? static_cast<double>(busyAll) / static_cast<double>(spanAll) : 0.0;
        cpuHistory.push(cpu);
        const std::uint64_t used = next.memTotalBytes > next.memFreeBytes ? next.memTotalBytes - next.memFreeBytes : 0;
        memHistory.push(next.memTotalBytes ? static_cast<double>(used) / static_cast<double>(next.memTotalBytes) : 0.0);
        auto rate = [&](std::uint64_t a, std::uint64_t b) {
            return first || seconds <= 0.0 ? 0.0 : static_cast<double>(a - b) / seconds;
        };
        diskRead.push(rate(next.diskReadBytes, now.diskReadBytes));
        diskWrite.push(rate(next.diskWriteBytes, now.diskWriteBytes));
        netRx.push(rate(next.netRxBytes, now.netRxBytes));
        netTx.push(rate(next.netTxBytes, now.netTxBytes));

        // Processes: CPU from each one's time since the last reading.
        static std::ProcStatsEntry entries[kMaxProcs];
        std::uint64_t total = 0;
        const std::uint64_t got = std::proc_stats(entries, kMaxProcs, &total);
        const int count = got > static_cast<std::uint64_t>(kMaxProcs) ? 0 : static_cast<int>(got);
        const double capacity = seconds * 1e9 * (next.cpuCount ? next.cpuCount : 1);
        static Proc previous[kMaxProcs];
        const int previousCount = procCount;
        std::memcpy(previous, procs, sizeof(Proc) * static_cast<std::size_t>(previousCount));
        procCount = 0;
        for (int i = 0; i < count; ++i) {
            Proc& p = procs[procCount++];
            p.stats = entries[i];
            p.cpu = 0.0;
            for (int k = 0; k < previousCount; ++k) {
                if (previous[k].stats.pid == p.stats.pid && !first) {
                    const std::uint64_t before = previous[k].stats.cpuNs;
                    p.cpu = p.stats.cpuNs > before ? static_cast<double>(p.stats.cpuNs - before) / capacity : 0.0;
                    break;
                }
            }
            p.cpu = p.cpu > 1.0 ? 1.0 : p.cpu;
            name_of(p);
        }
        now = next;
    }

    std::uint64_t memUsed() const {
        return now.memTotalBytes > now.memFreeBytes ? now.memTotalBytes - now.memFreeBytes : 0;
    }

private:
    // "/Apps/Files/files.app" -> the Files bundle, shown as its app.json name;
    // "/bin/audio-manager" -> "audio-manager".
    void name_of(Proc& p) {
        const char* path = p.stats.name;
        const char* base = path;
        for (const char* c = path; *c; ++c) {
            if (*c == '/' && c[1]) {
                base = c + 1;
            }
        }
        copy(p.display, sizeof(p.display), base);
        const std::size_t length = std::strlen(p.display);
        if (length > 4 && std::strcmp(p.display + length - 4, ".app") == 0) {
            p.display[length - 4] = '\0';
        }
        p.bundle = -1;
        static constexpr char kApps[] = INSTANTOS_APPS_DIR "/";
        if (std::strncmp(path, kApps, sizeof(kApps) - 1) != 0) {
            return;
        }
        char dir[128] = {};
        std::size_t n = sizeof(kApps) - 1;
        while (path[n] && path[n] != '/' && n + 1 < sizeof(dir)) {
            ++n;
        }
        std::memcpy(dir, path, n);
        for (int b = 0; b < bundleCount; ++b) {
            if (std::strcmp(bundles[b].dir, dir) == 0) {
                p.bundle = b;
                return;
            }
        }
        if (bundleCount == kMaxBundles) {
            return;
        }
        Bundle& bundle = bundles[bundleCount];
        copy(bundle.dir, sizeof(bundle.dir), dir);
        static ui::AppManifest manifest;
        if (manifest.load(dir)) {
            copy(bundle.name, sizeof(bundle.name), manifest.name);
            if (manifest.icon[0] && bundle.icon.load_svg(manifest.icon, kIconSize, kIconSize)) {
                bundle.icon.tint(ui::theme().text);
            }
        } else {
            copy(bundle.name, sizeof(bundle.name), dir + sizeof(kApps) - 1);
        }
        bundle.expanded = false;
        p.bundle = bundleCount++;
    }

public:
    // Light/dark changed: the bundles' icons in the new text colour.
    void retint_bundles() {
        static ui::AppManifest manifest;
        for (int b = 0; b < bundleCount; ++b) {
            if (manifest.load(bundles[b].dir) && manifest.icon[0] &&
                bundles[b].icon.load_svg(manifest.icon, kIconSize, kIconSize)) {
                bundles[b].icon.tint(ui::theme().text);
            }
        }
    }
};

Sampler gSampler;

// ---- the table: column header and rows -----------------------------------------

enum class Align : std::uint8_t { Left, Right };

struct Column {
    const char* title;
    int width;            // 0: the rest of the row
    Align align;
    bool descendingFirst; // numbers sort biggest first
};

// The columns' x and width for a list `width` wide (columns from the right;
// the flexible one takes what is left).
void layout_columns(const Column* columns, int count, int width, int* xs, int* widths) {
    int fixed = 0;
    for (int i = 0; i < count; ++i) {
        fixed += columns[i].width;
    }
    int x = 0;
    for (int i = 0; i < count; ++i) {
        widths[i] = columns[i].width ? columns[i].width : (width - fixed > 120 ? width - fixed : 120);
        xs[i] = x;
        x += widths[i];
    }
}

// The cell's shade: the heat colour stronger the busier it is.
void draw_heat(ui::Canvas& canvas, const ui::Rect& cell, double level) {
    if (level <= 0.002) {
        return;
    }
    level = level > 1.0 ? 1.0 : level;
    ui::Color heat = ui::theme().color("heat", ui::theme().accent);
    heat.a = static_cast<std::uint8_t>(16 + level * 104);
    canvas.fill(cell, heat);
}

// The titles over a table: two lines for the summed columns (the total, then
// the name), an arrow on the sorted one; a click sorts by a column (again:
// the other way).
class ColumnHeader : public ui::Control {
public:
    using Control::Control;
    const Column* columns = nullptr;
    int count = 0;
    int sorted = 0;
    bool descending = false;
    const char* totals[8] = {};
    ui::Callback<void()> on_sort;
    int listWidth = 0;    // the rows' width (less the scroll bar)

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        int xs[8];
        int ws[8];
        layout_columns(columns, count, listWidth, xs, ws);
        const int h = bounds().height;
        for (int i = 0; i < count; ++i) {
            const int pad = 12;
            const ui::Rect cell = { xs[i] + (i == 0 ? 40 : pad), 0, ws[i] - (i == 0 ? 40 : pad) - pad, h };
            const std::uint32_t align = (columns[i].align == Align::Right ? ui::AlignRight : ui::AlignLeft) |
                                        ui::AlignMiddle;
            if (totals[i]) {
                canvas.text({ cell.x, 6, cell.width, 20 }, totals[i], t.fontTitle(), t.text, align);
                canvas.text({ cell.x, 26, cell.width, 16 }, columns[i].title, t.fontSmallMedium(),
                            i == sorted ? t.text : t.textDim, align);
            } else {
                canvas.text({ cell.x, 26, cell.width, 16 }, columns[i].title, t.fontSmallMedium(),
                            i == sorted ? t.text : t.textDim, align);
            }
            if (i == sorted) {
                // A small caret under the title, pointing the way it sorts.
                const int cx = columns[i].align == Align::Right ? cell.right() - 4 : cell.x + 4;
                const int cy = h - 5;
                for (int r = 0; r < 3; ++r) {
                    const int w = descending ? 3 - r : r + 1;
                    canvas.fill({ cx - w, cy - 1 + r, 2 * w, 1 }, t.textDim);
                }
            }
            if (i > 0) {
                canvas.fill({ xs[i], 8, 1, h - 16 }, t.divider);
            }
        }
        canvas.fill({ 0, h - 1, bounds().width, 1 }, t.divider);
    }

    void mouse_down(const ui::MouseEvent& mouse) override {
        if (mouse.button != ui::MouseLeft) {
            return;
        }
        int xs[8];
        int ws[8];
        layout_columns(columns, count, listWidth, xs, ws);
        for (int i = 0; i < count; ++i) {
            if (mouse.x >= xs[i] && mouse.x < xs[i] + ws[i]) {
                if (sorted == i) {
                    descending = !descending;
                } else {
                    sorted = i;
                    descending = columns[i].descendingFirst;
                }
                invalidate();
                if (on_sort) {
                    on_sort();
                }
                return;
            }
        }
    }
};

// A list whose rows may open: a click on the chevron, Right/Left, or Enter.
class TableList : public ui::ListBox {
public:
    using ListBox::ListBox;
    ui::Callback<bool(int)> can_expand;     // the row has rows under it
    ui::Callback<void(int, bool)> on_expand; // row, open

protected:
    void mouse_down(const ui::MouseEvent& mouse) override {
        ListBox::mouse_down(mouse);
        const int row = selected();
        // The chevron sits left of the icon (x 2..18 of the row).
        if (row >= 0 && mouse.button == ui::MouseLeft && mouse.x < 28 && can_expand && can_expand(row) && on_expand) {
            on_expand(row, true);   // toggles (the app knows the state)
        }
    }

    bool key_down(const ui::KeyEvent& key) override {
        const int row = selected();
        if (row >= 0 && can_expand && can_expand(row) && on_expand &&
            (key.key == std::KeyRight || key.key == std::KeyLeft)) {
            on_expand(row, key.key == std::KeyRight);
            return true;
        }
        return ListBox::key_down(key);
    }
};

// ---- charts --------------------------------------------------------------------

// A minute of `a` (and `b`) from 0 to `scale`, the newest on the right; the
// area under `a` filled. Light grid lines every tenth across and every
// sixth up.
void draw_chart(ui::Canvas& canvas, const ui::Rect& r, const History& a, const History* b, double scale, bool grid) {
    const ui::Theme& t = ui::theme();
    const ui::Color line = t.color("chart/line", t.accent);
    const ui::Color fill = t.color("chart/fill", t.accentSoft);
    const ui::Color line2 = t.color("chart/line-2", t.info);
    const ui::Color gridColour = t.color("chart/grid", t.border);
    canvas.fill(r, t.window);
    if (grid) {
        for (int i = 1; i < 10; ++i) {
            canvas.fill({ r.x + r.width * i / 10, r.y, 1, r.height }, gridColour);
        }
        for (int i = 1; i < 6; ++i) {
            canvas.fill({ r.x, r.y + r.height * i / 6, r.width, 1 }, gridColour);
        }
    }
    scale = scale > 0.0 ? scale : 1.0;
    auto y_of = [&](double v) {
        v = v < 0.0 ? 0.0 : v > scale ? scale : v;
        return r.bottom() - 1 - static_cast<int>(v / scale * (r.height - 2));
    };
    auto x_of = [&](int i) { return r.x + 1 + (r.width - 2) * i / (kHistory - 1); };
    // The area, a column of pixels at a time.
    for (int x = r.x + 1; x < r.right() - 1; ++x) {
        const double at = static_cast<double>(x - r.x - 1) * (kHistory - 1) / (r.width - 3);
        int i = static_cast<int>(at);
        i = i >= kHistory - 1 ? kHistory - 2 : i;
        const double f = at - i;
        const double v = a.values[i] * (1.0 - f) + a.values[i + 1] * f;
        const int top = y_of(v);
        if (top < r.bottom() - 1) {
            canvas.fill({ x, top, 1, r.bottom() - 1 - top }, fill);
        }
    }
    for (int i = 0; i + 1 < kHistory; ++i) {
        canvas.line({ x_of(i), y_of(a.values[i]) }, { x_of(i + 1), y_of(a.values[i + 1]) }, line, 1);
        if (b) {
            canvas.line({ x_of(i), y_of(b->values[i]) }, { x_of(i + 1), y_of(b->values[i + 1]) }, line2, 1);
        }
    }
    canvas.frame(r, gridColour, 1, 0);
}

// A throughput chart's top: the minute's peak rounded up to 1, 2 or 5 x 10^n.
double nice_scale(double peak, double floor) {
    double scale = floor;
    while (scale < peak) {
        const double steps[3] = { 2.0, 2.5, 2.0 };
        for (double step : steps) {
            scale *= step;
            if (scale >= peak) {
                break;
            }
        }
    }
    return scale;
}

// ---- pages ---------------------------------------------------------------------

enum class Resource : std::uint8_t { Cpu, Memory, Disk, Ethernet };
constexpr int kResources = 4;

// Performance: the resources on the left (each with its small graph), the
// chosen one's graph and figures on the right.
class PerformancePage : public ui::Control {
public:
    using Control::Control;
    Resource chosen = Resource::Cpu;
    char adapter[32] = "Ethernet";
    char address[24] = "";

protected:
    bool focusable() const override { return true; }
    void focus_changed(bool) override { invalidate(); }

    void mouse_down(const ui::MouseEvent& mouse) override {
        if (mouse.button == ui::MouseLeft && mouse.x < kTileListWidth) {
            const int i = (mouse.y - 8) / kTileHeight;
            if (i >= 0 && i < kResources) {
                chosen = static_cast<Resource>(i);
                invalidate();
            }
        }
    }

    bool key_down(const ui::KeyEvent& key) override {
        int i = static_cast<int>(chosen);
        if (key.key == std::KeyUp && i > 0) {
            --i;
        } else if (key.key == std::KeyDown && i + 1 < kResources) {
            ++i;
        } else {
            return false;
        }
        chosen = static_cast<Resource>(i);
        invalidate();
        return true;
    }

    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const Sampler& s = gSampler;
        const ui::Rect all = { 0, 0, bounds().width, bounds().height };
        canvas.fill(all, t.window);
        canvas.fill({ kTileListWidth, 0, 1, all.height }, t.divider);

        // The tiles.
        for (int i = 0; i < kResources; ++i) {
            const ui::Rect tile = { 8, 8 + i * kTileHeight, kTileListWidth - 16, kTileHeight - 4 };
            const bool on = static_cast<int>(chosen) == i;
            if (on) {
                canvas.fill_rounded(tile, t.rowRadius, focused() ? t.selection : t.subtle);
            }
            const ui::Rect mini = { tile.x + 12, tile.y + 12, 64, tile.height - 24 };
            char title[48] = {};
            char value[64] = {};
            tile_text(static_cast<Resource>(i), title, sizeof(title), value, sizeof(value));
            const History* a = &s.cpuHistory;
            const History* b = nullptr;
            double scale = 1.0;
            series(static_cast<Resource>(i), &a, &b, &scale);
            draw_chart(canvas, mini, *a, b, scale, false);
            canvas.text({ mini.right() + 12, tile.y + 14, tile.right() - mini.right() - 16, 18 }, title,
                        on ? t.fontMedium() : t.font(), t.text, ui::AlignLeft | ui::AlignMiddle);
            canvas.text({ mini.right() + 12, tile.y + 34, tile.right() - mini.right() - 16, 16 }, value, t.fontSmall(),
                        t.textDim, ui::AlignLeft | ui::AlignMiddle);
        }

        // The chosen resource.
        const ui::Rect pane = { kTileListWidth + 24, 16, all.width - kTileListWidth - 48, all.height - 32 };
        if (pane.width < 120 || pane.height < 160) {
            return;
        }
        char heading[48] = {};
        char subtitle[64] = {};
        heading_text(heading, sizeof(heading), subtitle, sizeof(subtitle));
        canvas.text({ pane.x, pane.y, pane.width / 2, 28 }, heading, t.fontHeading(), t.text,
                    ui::AlignLeft | ui::AlignMiddle);
        canvas.text({ pane.x + pane.width / 2, pane.y, pane.width / 2, 28 }, subtitle, t.fontMedium(), t.textDim,
                    ui::AlignRight | ui::AlignMiddle);

        const History* a = &s.cpuHistory;
        const History* b = nullptr;
        double scale = 1.0;
        series(chosen, &a, &b, &scale);
        char caption[64] = {};
        char top[32] = {};
        caption_text(caption, sizeof(caption), top, sizeof(top), scale);
        canvas.text({ pane.x, pane.y + 40, pane.width / 2, 16 }, caption, t.fontSmall(), t.textDim,
                    ui::AlignLeft | ui::AlignMiddle);
        canvas.text({ pane.x + pane.width / 2, pane.y + 40, pane.width / 2, 16 }, top, t.fontSmall(), t.textDim,
                    ui::AlignRight | ui::AlignMiddle);
        const int graphHeight = pane.height - 40 - 22 - 150 > 120 ? pane.height - 40 - 22 - 150 : 120;
        const ui::Rect graph = { pane.x, pane.y + 60, pane.width, graphHeight };
        draw_chart(canvas, graph, *a, b, scale, true);
        canvas.text({ pane.x, graph.bottom() + 4, pane.width / 2, 16 }, "60 seconds", t.fontSmall(), t.textDim,
                    ui::AlignLeft | ui::AlignMiddle);
        canvas.text({ pane.x + pane.width / 2, graph.bottom() + 4, pane.width / 2, 16 }, "0", t.fontSmall(),
                    t.textDim, ui::AlignRight | ui::AlignMiddle);

        // Figures: label over value, in rows of three.
        const char* labels[9] = {};
        char values[9][48] = {};
        const int n = figures(labels, values);
        const int columnWidth = pane.width / 3;
        for (int i = 0; i < n; ++i) {
            const int x = pane.x + (i % 3) * columnWidth;
            const int y = graph.bottom() + 32 + (i / 3) * 46;
            if (y + 40 > all.height) {
                break;
            }
            canvas.text({ x, y, columnWidth - 12, 16 }, labels[i], t.fontSmall(), t.textDim,
                        ui::AlignLeft | ui::AlignMiddle);
            canvas.text({ x, y + 18, columnWidth - 12, 22 }, values[i], t.fontTitle(), t.text,
                        ui::AlignLeft | ui::AlignMiddle);
        }
    }

private:
    void series(Resource r, const History** a, const History** b, double* scale) const {
        const Sampler& s = gSampler;
        switch (r) {
        case Resource::Cpu: *a = &s.cpuHistory; *b = nullptr; *scale = 1.0; break;
        case Resource::Memory: *a = &s.memHistory; *b = nullptr; *scale = 1.0; break;
        case Resource::Disk: {
            *a = &s.diskRead;
            *b = &s.diskWrite;
            const double peak = s.diskRead.max() > s.diskWrite.max() ? s.diskRead.max() : s.diskWrite.max();
            *scale = nice_scale(peak, 100.0 * 1024);
            break;
        }
        case Resource::Ethernet: {
            *a = &s.netRx;
            *b = &s.netTx;
            const double peak = s.netRx.max() > s.netTx.max() ? s.netRx.max() : s.netTx.max();
            *scale = nice_scale(peak, 12.5 * 1024);   // 100 Kbps
            break;
        }
        }
    }

    void tile_text(Resource r, char* title, std::size_t ts, char* value, std::size_t vs) const {
        const Sampler& s = gSampler;
        char a[32];
        char b[32];
        switch (r) {
        case Resource::Cpu:
            copy(title, ts, "CPU");
            format_percent(a, sizeof(a), s.cpu);
            format_ghz(b, sizeof(b), s.now.tscKhz);
            std::snprintf(value, vs, "%s  %s", a, b);
            break;
        case Resource::Memory:
            copy(title, ts, "Memory");
            format_bytes(a, sizeof(a), s.memUsed());
            format_bytes(b, sizeof(b), s.now.memTotalBytes);
            std::snprintf(value, vs, "%s / %s", a, b);
            break;
        case Resource::Disk:
            copy(title, ts, "Disk");
            format_rate(a, sizeof(a), s.diskRead.last());
            format_rate(b, sizeof(b), s.diskWrite.last());
            std::snprintf(value, vs, "R %s  W %s", a, b);
            break;
        case Resource::Ethernet:
            copy(title, ts, adapter);
            format_bits(a, sizeof(a), s.netRx.last());
            format_bits(b, sizeof(b), s.netTx.last());
            std::snprintf(value, vs, "R %s  S %s", a, b);
            break;
        }
    }

    void heading_text(char* heading, std::size_t hs, char* subtitle, std::size_t ss) const {
        const Sampler& s = gSampler;
        switch (chosen) {
        case Resource::Cpu:
            copy(heading, hs, "CPU");
            copy(subtitle, ss, s.now.cpuName[0] ? s.now.cpuName : "Processor");
            break;
        case Resource::Memory: {
            copy(heading, hs, "Memory");
            char total[32];
            format_bytes(total, sizeof(total), s.now.memTotalBytes);
            copy(subtitle, ss, total);
            break;
        }
        case Resource::Disk:
            copy(heading, hs, "Disk");
            copy(subtitle, ss, "All drives");
            break;
        case Resource::Ethernet:
            copy(heading, hs, "Ethernet");
            copy(subtitle, ss, adapter);
            break;
        }
    }

    void caption_text(char* caption, std::size_t cs, char* top, std::size_t ts, double scale) const {
        switch (chosen) {
        case Resource::Cpu:
            copy(caption, cs, "% Utilization");
            copy(top, ts, "100%");
            break;
        case Resource::Memory:
            copy(caption, cs, "Memory usage");
            copy(top, ts, "100%");
            break;
        case Resource::Disk:
            copy(caption, cs, "Transfer rate (read, write)");
            format_rate(top, ts, scale);
            break;
        case Resource::Ethernet:
            copy(caption, cs, "Throughput (receive, send)");
            format_bits(top, ts, scale);
            break;
        }
    }

    int figures(const char** labels, char (*values)[48]) const {
        const Sampler& s = gSampler;
        int n = 0;
        auto add = [&](const char* label) -> char* {
            labels[n] = label;
            return values[n++];
        };
        switch (chosen) {
        case Resource::Cpu:
            format_percent(add("Utilization"), 48, s.cpu);
            format_ghz(add("Base speed"), 48, s.now.tscKhz);
            std::snprintf(add("Logical processors"), 48, "%u", s.now.cpuCount);
            std::snprintf(add("Processes"), 48, "%u", s.now.processCount);
            std::snprintf(add("Threads"), 48, "%u", s.now.threadCount);
            format_uptime(add("Up time"), 48, s.now.uptimeNs);
            break;
        case Resource::Memory: {
            format_bytes(add("In use"), 48, s.memUsed());
            format_bytes(add("Available"), 48, s.now.memFreeBytes);
            format_bytes(add("Cached files"), 48, s.now.memCachedBytes);
            format_bytes(add("Kernel heap"), 48, s.now.kernelHeapBytes);
            format_bytes(add("Total"), 48, s.now.memTotalBytes);
            format_percent(add("Usage"), 48, s.memHistory.last());
            break;
        }
        case Resource::Disk:
            format_rate(add("Read speed"), 48, s.diskRead.last());
            format_rate(add("Write speed"), 48, s.diskWrite.last());
            std::snprintf(add("Reads since boot"), 48, "%llu", static_cast<unsigned long long>(s.now.diskReads));
            format_bytes(add("Read since boot"), 48, s.now.diskReadBytes);
            format_bytes(add("Written since boot"), 48, s.now.diskWriteBytes);
            std::snprintf(add("Writes since boot"), 48, "%llu", static_cast<unsigned long long>(s.now.diskWrites));
            break;
        case Resource::Ethernet:
            format_bits(add("Receive"), 48, s.netRx.last());
            format_bits(add("Send"), 48, s.netTx.last());
            copy(add("IPv4 address"), 48, address[0] ? address : "None");
            format_bytes(add("Received since boot"), 48, s.now.netRxBytes);
            format_bytes(add("Sent since boot"), 48, s.now.netTxBytes);
            copy(add("Adapter"), 48, adapter);
            break;
        }
        return n;
    }
};

// "Run new task": a program's path, an app's name or a command in /bin.
class RunSheet : public ui::Sheet {
public:
    explicit RunSheet(ui::Window* window) : Sheet(window) {
        set_visible(false);
        title_.set_font(&ui::theme().fontTitle());
        hint_.set_color(&ui::Theme::textDim);
        status_.set_font(&ui::theme().fontSmall());
        status_.set_color(&ui::Theme::danger);
        run_.set_style(ui::Button::Style::Primary);
        run_.on_click = [this] { run(); };
        cancel_.on_click = [this] { close_sheet(); };
        name_.on_enter = [this](const char*) { run(); };
    }

    void show() {
        name_.set_text("");
        status_.set_text("");
        open_sheet({ 440, 220 });
        name_.focus();
    }

protected:
    void place() override {
        const ui::Theme& t = ui::theme();
        const ui::Rect c = card();
        const int pad = 24;
        title_.set_bounds({ c.x + pad, c.y + 20, c.width - 2 * pad, 24 });
        hint_.set_bounds({ c.x + pad, c.y + 48, c.width - 2 * pad, 20 });
        name_.set_bounds({ c.x + pad, c.y + 80, c.width - 2 * pad, t.controlHeight });
        status_.set_bounds({ c.x + pad, c.y + 80 + t.controlHeight + 4, c.width - 2 * pad, 18 });
        const int buttonsY = c.bottom() - pad - t.controlHeight;
        run_.set_bounds({ c.right() - pad - 96, buttonsY, 96, t.controlHeight });
        cancel_.set_bounds({ c.right() - pad - 96 - 8 - 96, buttonsY, 96, t.controlHeight });
        window()->set_default_button(&run_);
        window()->set_cancel_button(&cancel_);
    }

private:
    void run() {
        const char* text = name_.text();
        if (!text[0]) {
            return;
        }
        char path[256] = {};
        ui::AppManifest manifest;
        if (text[0] == '/') {
            copy(path, sizeof(path), text);
        } else if (ui::find_app(text, manifest)) {
            copy(path, sizeof(path), manifest.launch);
        } else {
            copy(path, sizeof(path), "/bin/");
            append(path, sizeof(path), text);
        }
        const char* argv[] = { path, nullptr };
        if (std::spawn(path, argv) == static_cast<std::uint64_t>(-1)) {
            char line[160];
            std::snprintf(line, sizeof(line), "Zandex cannot find \"%s\".", text);
            status_.set_text(line);
            return;
        }
        close_sheet();
    }

    ui::Label title_{ this, "Create new task" };
    ui::Label hint_{ this, "A program's path, an app's name or a command." };
    ui::TextBox name_{ this };
    ui::Label status_{ this };
    ui::Button run_{ this, "Run" };
    ui::Button cancel_{ this, "Cancel" };
};

// ---- the window ----------------------------------------------------------------

enum class Page : std::uint8_t { Processes, Performance, Details, Startup };

enum class RowKind : std::uint8_t { Group, App, Child, Process };

struct Row {
    RowKind kind;
    int index;            // a bundle (App), a process (Child, Process), or the group's count
    bool appsGroup;       // Group: Apps (else Background processes)
};

const Column kProcessColumns[] = {
    { "Name", 0, Align::Left, false },
    { "Threads", 90, Align::Right, true },
    { "CPU", 100, Align::Right, true },
    { "Memory", 130, Align::Right, true },
};
constexpr int kProcessColumnCount = 4;

const Column kDetailColumns[] = {
    { "Name", 0, Align::Left, false },
    { "PID", 72, Align::Right, false },
    { "Status", 96, Align::Left, false },
    { "User name", 104, Align::Left, false },
    { "Threads", 80, Align::Right, true },
    { "CPU", 72, Align::Right, true },
    { "CPU time", 96, Align::Right, true },
    { "Memory", 110, Align::Right, true },
};
constexpr int kDetailColumnCount = 8;

constexpr int kMaxRows = kMaxProcs + kMaxBundles + 4;

// The tabs at the top (Figma Apps 07): Medium 13, the chosen one in ink
// with a 2 px accent line under it.
class Tabs : public ui::Control {
public:
    using ui::Control::Control;
    int selected = 0;
    ui::Callback<void(int)> on_choose;
    static constexpr const char* kNames[4] = { "Processes", "Performance", "Startup", "Services" };

protected:
    int x_of(int i) const {
        int x = 24;
        for (int k = 0; k < i; ++k) x += ui::theme().fontMedium().width(kNames[k]) + 20;
        return x;
    }
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        c.fill({ 0, 0, bounds().width, bounds().height }, t.color("bg/chrome", t.canvas));
        c.fill({ 0, bounds().height - 1, bounds().width, 1 }, t.divider);
        for (int i = 0; i < 4; ++i) {
            const int w = t.fontMedium().width(kNames[i]);
            const bool on = i == selected;
            c.text({ x_of(i), 0, w + 2, bounds().height - 2 }, kNames[i], t.fontMedium(),
                   on ? t.text : t.color("text/strong", t.text), ui::AlignLeft | ui::AlignMiddle);
            if (on) c.fill({ x_of(i), bounds().height - 2, w, 2 }, t.accent);
        }
    }
    void mouse_up(const ui::MouseEvent& m) override {
        for (int i = 0; i < 4; ++i) {
            if (m.x >= x_of(i) - 6 && m.x < x_of(i) + ui::theme().fontMedium().width(kNames[i]) + 6) {
                selected = i;
                invalidate();
                if (on_choose) on_choose(i);
            }
        }
    }
};

// The four cards over the processes: processor, memory, disk, temperature
// (an icon and name, the figure large with its unit, a meter, a line).
class Summary : public ui::Control {
public:
    using ui::Control::Control;
    double cpu = 0;               // 0..1
    std::uint32_t cores = 0;
    std::uint32_t mhz = 0;
    std::uint64_t memUsed = 0, memTotal = 0;
    std::uint64_t diskUsed = 0, diskTotal = 0;

protected:
    static const ui::Font& big() {
        static ui::Font f;
        static bool tried = false;
        if (!tried) {
            tried = true;
            f.load_em(INSTANTOS_FONTS_DIR "JetBrainsMono-Medium.ttf", 40.0f);
        }
        return f.valid() ? f : ui::theme().fontHeading();
    }
    static const ui::Font& mono() {
        static ui::Font f;
        static bool tried = false;
        if (!tried) {
            tried = true;
            f.load_em(INSTANTOS_FONTS_DIR "JetBrainsMono-Regular.ttf", 12.0f);
        }
        return f.valid() ? f : ui::theme().fontMono();
    }
    void card(ui::Canvas& c, const ui::Rect& r, const char* iconName, const char* name, const char* value, const char* unit,
              int permille, const char* line, bool off) {
        const ui::Theme& t = ui::theme();
        c.fill_rounded(r, 12, t.window);
        c.frame(r, t.border, 1, 12);
        char path[96];
        std::snprintf(path, sizeof(path), "%s%s.svg", INSTANTOS_ICONS_DIR, iconName);
        ui::Image icon;
        if (icon.load_svg(path, 14, 14)) {
            icon.tint(t.color("text/strong", t.text));
            c.image(icon, ui::Point { r.x + 17, r.y + 19 });
        }
        c.text({ r.x + 40, r.y + 16, r.width - 56, 20 }, name, t.fontSmall(), t.text, ui::AlignLeft | ui::AlignMiddle);
        c.text({ r.x + 17, r.y + 42, 200, 48 }, value, big(), off ? t.textDisabled : t.text, ui::AlignLeft | ui::AlignMiddle, -2.0f);
        const int vw = big().width(value);
        c.text({ r.x + 17 + vw + 4, r.y + 66, 60, 16 }, unit, mono(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        const ui::Rect meter = { r.x + 17, r.y + 100, r.width - 34, 6 };
        c.fill_rounded(meter, 3, t.subtle);
        if (permille > 0) {
            const int w = meter.width * (permille > 1000 ? 1000 : permille) / 1000;
            c.fill_rounded({ meter.x, meter.y, w < 6 ? 6 : w, 6 }, 3, t.accent);
        }
        c.text({ r.x + 17, r.y + 116, r.width - 34, 16 }, line, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    }
    void paint(ui::Canvas& c) override {
        const int gap = 12;
        const int w = (bounds().width - 3 * gap) / 4;
        char value[24], line[64];
        std::snprintf(value, sizeof(value), "%d", static_cast<int>(cpu * 100.0 + 0.5));
        if (mhz) std::snprintf(line, sizeof(line), "%u cores \xC2\xB7 %u.%u GHz", cores, mhz / 1000, mhz % 1000 / 100);
        else std::snprintf(line, sizeof(line), "%u cores", cores);
        card(c, { 0, 0, w, 150 }, "cpu", "Processor", value, "%", static_cast<int>(cpu * 1000), line, false);
        // GB, or MB below one.
        auto amount = [](char* out, std::size_t n, std::uint64_t bytes, const char** unit) {
            const double gb = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
            if (gb >= 10) std::snprintf(out, n, "%d", static_cast<int>(gb + 0.5));
            else if (gb >= 1) std::snprintf(out, n, "%d.%d", static_cast<int>(gb), static_cast<int>(gb * 10) % 10);
            else std::snprintf(out, n, "%d", static_cast<int>(static_cast<double>(bytes) / (1024.0 * 1024.0) + 0.5));
            *unit = gb >= 1 ? "GB" : "MB";
        };
        const char* unit = "GB";
        const char* totalUnit = "GB";
        char total[24];
        amount(value, sizeof(value), memUsed, &unit);
        amount(total, sizeof(total), memTotal, &totalUnit);
        std::snprintf(line, sizeof(line), "of %s %s", total, totalUnit);
        card(c, { w + gap, 0, w, 150 }, "memory", "Memory", value, unit, memTotal ? static_cast<int>(memUsed * 1000 / memTotal) : 0,
             line, false);
        if (diskTotal) {
            amount(value, sizeof(value), diskUsed, &unit);
            amount(total, sizeof(total), diskTotal, &totalUnit);
            std::snprintf(line, sizeof(line), "used of %s %s", total, totalUnit);
            card(c, { 2 * (w + gap), 0, w, 150 }, "hard-drive", "Disk", value, unit, static_cast<int>(diskUsed * 1000 / diskTotal), line, false);
        } else {
            card(c, { 2 * (w + gap), 0, w, 150 }, "hard-drive", "Disk", "\xE2\x80\x94", "", 0, "The live image: no disk", true);
        }
        card(c, { 3 * (w + gap), 0, bounds().width - 3 * (w + gap), 150 }, "thermometer", "Temperature", "\xE2\x80\x94", "\xC2\xB0" "C", 0,
             "No sensor this system can read", true);
    }
};

class TaskManager : public ui::Window {
    // Docked: the rail, then the page's header, the status line, the page.
    ui::Panel rail_{ this };
    ui::Label railTitle_{ &rail_, "Task Manager" };
    ui::ListBox nav_{ &rail_ };
    ui::Panel railLine_{ this };
    Tabs tabs_{ this };
    ui::Panel header_{ this };
    Summary summary_{ &header_ };
    ui::Label title_{ &header_, "Processes" };
    ui::TextBox search_{ &header_ };
    ui::Button runTask_{ &header_, "Run new task" };
    ui::Button endTask_{ &header_, "End task" };
    ui::Panel headerLine_{ this };
    ui::Panel statusBar_{ this };
    ui::Label status_{ &statusBar_ };
    ui::Panel statusLine_{ this };
    ui::Panel content_{ this };
    ColumnHeader columns_{ &content_ };
    TableList list_{ &content_ };
    PerformancePage performance_{ &content_ };
    ui::Label startup_{ &content_, "Nothing starts when you sign in: the desktop starts its own services." };
    ui::MessageSheet confirm_{ this };
    RunSheet runSheet_{ this };

    Page page_ = Page::Processes;
    Row rows_[kMaxRows];
    int rowCount_ = 0;
    int sortedProcesses_ = 0;
    bool descendingProcesses_ = false;
    int sortedDetails_ = 0;
    bool descendingDetails_ = false;
    std::uint32_t pendingEnd_[kMaxProcs] = {};
    int pendingEndCount_ = 0;
    // The selected row by what it stands for, kept across refreshes.
    RowKind selectedKind_ = RowKind::Group;
    std::uint32_t selectedKey_ = ~0u;
    bool restoring_ = false;
    int timer_ = -1;

    ui::Image navIcons_[3][2];
    ui::Image appIcon_;
    ui::Image chevronRight_;
    ui::Image chevronDown_;
    ui::Image searchIcon_;
    ui::Image plusIcon_;
    ui::Image endIcon_;
    ui::Image endIconOff_;

    static void load_icon(ui::Image& image, const char* name, ui::Color colour) {
        char path[96];
        std::snprintf(path, sizeof(path), "%s%s.svg", INSTANTOS_ICONS_DIR, name);
        if (image.load_svg(path, kIconSize, kIconSize)) {
            image.tint(colour);
        }
    }

    void load_icons() {
        const ui::Theme& t = ui::theme();
        static const char* const kNavIcons[3] = { "layout-grid", "activity", "list" };
        for (int i = 0; i < 3; ++i) {
            load_icon(navIcons_[i][0], kNavIcons[i], t.text);
            load_icon(navIcons_[i][1], kNavIcons[i], t.accent);
        }
        load_icon(appIcon_, "app", t.textDim);
        load_icon(chevronRight_, "chevron", t.textDim);
        load_icon(chevronDown_, "chevron-down", t.textDim);
        load_icon(searchIcon_, "search", t.textDim);
        load_icon(plusIcon_, "plus", t.text);
        load_icon(endIcon_, "circle-x", t.text);
        load_icon(endIconOff_, "circle-x", t.textDim);
    }

    void on_theme_changed() override {
        load_icons();
        gSampler.retint_bundles();
    }

    void on_create() override {
        const ui::Theme& t = ui::theme();
        const ui::Size size = client_size();
        load_icons();

        rail_.set_bounds({ 0, 0, kNavWidth, size.height }).set_dock(ui::Dock::Left);
        rail_.set_background(&ui::Theme::panel);
        railTitle_.set_font(&t.fontTitle());
        railTitle_.set_bounds({ 20, 12, kNavWidth - 40, 28 });
        nav_.set_sidebar(true);
        nav_.set_bounds({ 0, 52, kNavWidth, size.height - 52 }).set_anchor(ui::AnchorAll);
        nav_.draw_row = [this](ui::Canvas& canvas, int row, const ui::Rect& rect, bool selected) {
            static const char* const kNames[3] = { "Processes", "Performance", "Details" };
            const ui::Theme& th = ui::theme();
            const ui::Image& icon = navIcons_[row][selected ? 1 : 0];
            if (icon.valid()) {
                canvas.image(icon, ui::Point { rect.x + 16, rect.y + (rect.height - kIconSize) / 2 });
            }
            canvas.text({ rect.x + 40, rect.y, rect.width - 48, rect.height }, kNames[row],
                        selected ? th.fontMedium() : th.font(), selected ? th.accent : th.text,
                        ui::AlignLeft | ui::AlignMiddle);
        };
        nav_.row_text = [](int row) -> const char* {
            static const char* const kNames[3] = { "Processes", "Performance", "Details" };
            return kNames[row];
        };
        nav_.set_count(3);
        nav_.set_selected(0);
        nav_.on_select = [this](int row) {
            if (row >= 0) {
                show_page(static_cast<Page>(row));
            }
        };
        railLine_.set_bounds({ 0, 0, 0, size.height }).set_dock(ui::Dock::Left);
        railLine_.set_background(&ui::Theme::divider);
        rail_.set_visible(false);
        railLine_.set_visible(false);
        tabs_.set_bounds({ 0, 0, size.width, 44 }).set_dock(ui::Dock::Top);
        tabs_.on_choose = [this](int i) {
            show_page(i == 0 ? Page::Processes : i == 1 ? Page::Performance : i == 3 ? Page::Details : Page::Startup);
        };

        header_.set_bounds({ 0, 0, size.width, kHeaderHeight }).set_dock(ui::Dock::Top);
        header_.set_background(&ui::Theme::window);
        const int w = size.width;
        title_.set_visible(false);
        summary_.set_bounds({ 24, 20, w - 48, 150 }).set_anchor(ui::AnchorLeft | ui::AnchorTop | ui::AnchorRight);
        // The filter at the left, End task (and Run new task) at the right.
        endTask_.set_style(ui::Button::Style::Danger);
        endTask_.set_icon(&endIcon_, &endIconOff_);
        endTask_.set_bounds({ w - 24 - 102, 192, 102, 32 }).set_anchor(ui::AnchorTop | ui::AnchorRight);
        runTask_.set_icon(&plusIcon_);
        runTask_.set_bounds({ w - 24 - 102 - 8 - 140, 192, 140, 32 }).set_anchor(ui::AnchorTop | ui::AnchorRight);
        search_.set_icon(&searchIcon_).set_placeholder("Filter processes");
        search_.set_bounds({ 24, 192, 280, 32 });
        search_.on_change = [this](const char*) { rebuild(); };
        runTask_.on_click = [this] { runSheet_.show(); };
        endTask_.on_click = [this] { end_selected(); };
        headerLine_.set_bounds({ 0, 0, size.width, 1 }).set_dock(ui::Dock::Top);
        headerLine_.set_background(&ui::Theme::divider);

        statusBar_.set_bounds({ 0, 0, size.width, t.statusHeight - 1 }).set_dock(ui::Dock::Bottom);
        status_.set_font(&t.fontSmall()).set_color(&ui::Theme::textDim);
        status_.set_bounds({ 16, 0, w - 32, t.statusHeight - 1 })
            .set_anchor(ui::AnchorLeft | ui::AnchorTop | ui::AnchorRight);
        statusLine_.set_bounds({ 0, 0, size.width, 1 }).set_dock(ui::Dock::Bottom);
        statusLine_.set_background(&ui::Theme::divider);
        statusBar_.set_visible(false);
        statusLine_.set_visible(false);
        headerLine_.set_visible(false);

        content_.set_dock(ui::Dock::Fill);
        content_.set_background(&ui::Theme::window);
        columns_.set_bounds({ 0, 0, w, kColumnHeaderHeight }).set_dock(ui::Dock::Top);
        list_.set_dock(ui::Dock::Fill);
        performance_.set_dock(ui::Dock::Fill);
        performance_.set_visible(false);
        columns_.on_sort = [this] {
            if (page_ == Page::Processes) {
                sortedProcesses_ = columns_.sorted;
                descendingProcesses_ = columns_.descending;
            } else {
                sortedDetails_ = columns_.sorted;
                descendingDetails_ = columns_.descending;
            }
            rebuild();
        };
        list_.draw_row = [this](ui::Canvas& canvas, int row, const ui::Rect& rect, bool selected) {
            draw_row(canvas, row, rect, selected);
        };
        list_.row_text = [this](int row) -> const char* { return row_name(row); };
        list_.on_select = [this](int row) { remember_selection(row); };
        list_.can_expand = [this](int row) {
            return row >= 0 && row < rowCount_ && rows_[row].kind == RowKind::App && bundle_process_count(rows_[row].index) > 1;
        };
        list_.on_expand = [this](int row, bool open) {
            Bundle& b = gSampler.bundles[rows_[row].index];
            // A click toggles; the keys open (Right) or close (Left).
            const bool wasKey = false;
            (void)wasKey;
            b.expanded = open ? !b.expanded || false : false;
            rebuild();
        };
        list_.on_activate = [this](int row) {
            if (row >= 0 && row < rowCount_ && rows_[row].kind == RowKind::App) {
                Bundle& b = gSampler.bundles[rows_[row].index];
                b.expanded = !b.expanded;
                rebuild();
            }
        };
        confirm_.on_choice = [this](int choice) {
            if (choice == 0) {
                for (int i = 0; i < pendingEndCount_; ++i) {
                    zdex_process_end(static_cast<std::uint32_t>(pendingEnd_[i]));
                }
            }
            pendingEndCount_ = 0;
            refresh();
        };

        adapter_name();
        show_page(Page::Processes);
        refresh();
        list_.focus();
        timer_ = set_timer(1000);
    }

    void on_timer(int id) override {
        if (id == timer_) {
            refresh();
        }
    }

    bool on_key_down(const ui::KeyEvent& key) override {
        if (key.key == std::KeyDelete && page_ != Page::Performance) {
            end_selected();
            return true;
        }
        if (key.ctrl() && key.key == std::KeyF) {
            search_.focus();
            return true;
        }
        if (key.key == std::KeyF5) {
            refresh();
            return true;
        }
        return false;
    }

    // The network adapter's driver and address, for the Ethernet page.
    void adapter_name() {
        std::NetConfig config = {};
        if (_syscall_impl(static_cast<std::uint64_t>(std::Syscall::NetGetConfig), reinterpret_cast<std::uint64_t>(&config),
                          0, 0) >= static_cast<std::uint64_t>(-4095)) {
            copy(performance_.adapter, sizeof(performance_.adapter), "No adapter");
            return;
        }
        config.device[sizeof(config.device) - 1] = '\0';
        std::snprintf(performance_.adapter, sizeof(performance_.adapter), "Ethernet (%s)",
                      config.device[0] ? config.device : "wired");
        if (config.flags & std::NetConfigUp) {
            const std::uint32_t a = config.address;
            std::snprintf(performance_.address, sizeof(performance_.address), "%u.%u.%u.%u", a & 0xFF, (a >> 8) & 0xFF,
                          (a >> 16) & 0xFF, (a >> 24) & 0xFF);
        }
    }

    void show_page(Page page) {
        page_ = page;
        tabs_.selected = page == Page::Processes ? 0 : page == Page::Performance ? 1 : page == Page::Startup ? 2 : 3;
        tabs_.invalidate();
        const bool table = page == Page::Processes || page == Page::Details;
        columns_.set_visible(table);
        list_.set_visible(table);
        performance_.set_visible(page == Page::Performance);
        startup_.set_visible(page == Page::Startup);
        startup_.set_color(&ui::Theme::textDim);
        startup_.set_bounds({ 24, 24, 700, 20 });
        search_.set_visible(table);
        endTask_.set_visible(table);
        runTask_.set_visible(table);
        // The cards over the processes; the filter row alone over the
        // services; nothing over the others.
        const bool cards = page == Page::Processes;
        summary_.set_visible(cards);
        const int filterY = cards ? 192 : 16;
        const int w = client_size().width;
        search_.set_bounds({ 24, filterY, 280, 32 });
        endTask_.set_bounds({ w - 24 - 102, filterY, 102, 32 });
        runTask_.set_bounds({ w - 24 - 102 - 8 - 140, filterY, 140, 32 });
        header_.set_bounds({ 0, 0, w, cards ? kHeaderHeight : table ? 64 : 0 });
        header_.set_visible(table);
        if (root()) root()->layout();
        if (page == Page::Processes) {
            columns_.columns = kProcessColumns;
            columns_.count = kProcessColumnCount;
            columns_.sorted = sortedProcesses_;
            columns_.descending = descendingProcesses_;
        } else if (page == Page::Details) {
            columns_.columns = kDetailColumns;
            columns_.count = kDetailColumnCount;
            columns_.sorted = sortedDetails_;
            columns_.descending = descendingDetails_;
        }
        selectedKey_ = ~0u;
        list_.clear_selection();
        content_.layout();
        rebuild();
        invalidate();
    }

    void refresh() {
        gSampler.sample();
        // The cards.
        summary_.cpu = gSampler.cpu;
        summary_.cores = gSampler.now.cpuCount;
        summary_.mhz = gSampler.now.tscKhz / 1000;
        summary_.memTotal = gSampler.now.memTotalBytes;
        summary_.memUsed = gSampler.now.memTotalBytes > gSampler.now.memFreeBytes ? gSampler.now.memTotalBytes - gSampler.now.memFreeBytes : 0;
        {
            struct { std::uint64_t blockSize, totalBlocks, freeBlocks, totalInodes, freeInodes, nameMax; std::uint32_t fsType, reserved; } fs = {};
            const std::uint64_t r = _syscall_impl(static_cast<std::uint64_t>(std::Syscall::Statfs), reinterpret_cast<std::uint64_t>("/"), 0,
                                                  reinterpret_cast<std::uint64_t>(&fs));
            if (r < static_cast<std::uint64_t>(-4095) && fs.totalBlocks > 0) {
                summary_.diskTotal = fs.totalBlocks * fs.blockSize;
                summary_.diskUsed = (fs.totalBlocks - fs.freeBlocks) * fs.blockSize;
            }
        }
        summary_.invalidate();
        rebuild();
        if (page_ == Page::Performance) {
            performance_.invalidate();
        }
        char cpu[16];
        char mem[16];
        format_percent(cpu, sizeof(cpu), gSampler.cpu);
        format_percent(mem, sizeof(mem), gSampler.memHistory.last());
        char line[160];
        std::snprintf(line, sizeof(line), "%u processes \xC2\xB7 %u threads \xC2\xB7 CPU %s \xC2\xB7 Memory %s",
                      gSampler.now.processCount, gSampler.now.threadCount, cpu, mem);
        status_.set_text(line);
    }

    // ---- rows ----

    int bundle_process_count(int bundle) const {
        int n = 0;
        for (int i = 0; i < gSampler.procCount; ++i) {
            n += gSampler.procs[i].bundle == bundle ? 1 : 0;
        }
        return n;
    }

    bool matches(const Proc& p) const {
        const char* needle = search_.text();
        if (!needle[0]) {
            return true;
        }
        char pid[16];
        std::snprintf(pid, sizeof(pid), "%u", p.stats.pid);
        if (contains_text(p.display, needle) || contains_text(pid, needle) || contains_text(p.stats.name, needle)) {
            return true;
        }
        return p.bundle >= 0 && contains_text(gSampler.bundles[p.bundle].name, needle);
    }

    struct Totals {
        double cpu;
        std::uint64_t memory;
        std::uint32_t threads;
    };

    Totals bundle_totals(int bundle) const {
        Totals t = {};
        for (int i = 0; i < gSampler.procCount; ++i) {
            const Proc& p = gSampler.procs[i];
            if (p.bundle == bundle) {
                t.cpu += p.cpu;
                t.memory += p.stats.residentBytes;
                t.threads += p.stats.threads;
            }
        }
        return t;
    }

    // Sorting: by the page's column, names breaking ties.
    int compare_procs(const Proc& a, const Proc& b, int column, bool details) const {
        auto num = [](double x, double y) { return x < y ? -1 : x > y ? 1 : 0; };
        int c = 0;
        if (!details) {
            switch (column) {
            case 1: c = num(a.stats.threads, b.stats.threads); break;
            case 2: c = num(a.cpu, b.cpu); break;
            case 3: c = num(static_cast<double>(a.stats.residentBytes), static_cast<double>(b.stats.residentBytes)); break;
            default: break;
            }
        } else {
            switch (column) {
            case 1: c = num(a.stats.pid, b.stats.pid); break;
            case 2: c = num(a.stats.state, b.stats.state); break;
            case 3: c = num(a.stats.uid, b.stats.uid); break;
            case 4: c = num(a.stats.threads, b.stats.threads); break;
            case 5: c = num(a.cpu, b.cpu); break;
            case 6: c = num(static_cast<double>(a.stats.cpuNs), static_cast<double>(b.stats.cpuNs)); break;
            case 7: c = num(static_cast<double>(a.stats.residentBytes), static_cast<double>(b.stats.residentBytes)); break;
            default: break;
            }
        }
        return c != 0 ? c : compare_text(a.display, b.display);
    }

    void sort_indices(int* items, int n, bool bundles, bool details) {
        const int column = details ? sortedDetails_ : sortedProcesses_;
        const bool descending = details ? descendingDetails_ : descendingProcesses_;
        for (int i = 1; i < n; ++i) {
            const int moving = items[i];
            int j = i;
            while (j > 0) {
                int c;
                if (bundles) {
                    const Totals a = bundle_totals(moving);
                    const Totals b = bundle_totals(items[j - 1]);
                    auto num = [](double x, double y) { return x < y ? -1 : x > y ? 1 : 0; };
                    c = column == 1 ? num(a.threads, b.threads)
                      : column == 2 ? num(a.cpu, b.cpu)
                      : column == 3 ? num(static_cast<double>(a.memory), static_cast<double>(b.memory)) : 0;
                    if (c == 0) {
                        c = compare_text(gSampler.bundles[moving].name, gSampler.bundles[items[j - 1]].name);
                    }
                } else {
                    c = compare_procs(gSampler.procs[moving], gSampler.procs[items[j - 1]], column, details);
                }
                if (descending ? c <= 0 : c >= 0) {
                    break;
                }
                items[j] = items[j - 1];
                --j;
            }
            items[j] = moving;
        }
    }

    void rebuild() {
        rowCount_ = 0;
        const Sampler& s = gSampler;
        if (page_ == Page::Processes) {
            // Apps: the bundles with a process (that matches), each folding
            // its processes in; then the rest.
            int bundles[kMaxBundles];
            int bundleCount = 0;
            for (int b = 0; b < s.bundleCount; ++b) {
                bool any = false;
                for (int i = 0; i < s.procCount && !any; ++i) {
                    any = s.procs[i].bundle == b && matches(s.procs[i]);
                }
                if (any) {
                    bundles[bundleCount++] = b;
                }
            }
            sort_indices(bundles, bundleCount, true, false);
            rows_[rowCount_++] = { RowKind::Group, bundleCount, true };
            for (int k = 0; k < bundleCount; ++k) {
                const int b = bundles[k];
                rows_[rowCount_++] = { RowKind::App, b, false };
                if (s.bundles[b].expanded && bundle_process_count(b) > 1) {
                    int children[kMaxProcs];
                    int n = 0;
                    for (int i = 0; i < s.procCount; ++i) {
                        if (s.procs[i].bundle == b) {
                            children[n++] = i;
                        }
                    }
                    sort_indices(children, n, false, false);
                    for (int i = 0; i < n && rowCount_ < kMaxRows; ++i) {
                        rows_[rowCount_++] = { RowKind::Child, children[i], false };
                    }
                }
            }
            int background[kMaxProcs];
            int n = 0;
            for (int i = 0; i < s.procCount; ++i) {
                if (s.procs[i].bundle < 0 && matches(s.procs[i])) {
                    background[n++] = i;
                }
            }
            sort_indices(background, n, false, false);
            rows_[rowCount_++] = { RowKind::Group, n, false };
            for (int i = 0; i < n && rowCount_ < kMaxRows; ++i) {
                rows_[rowCount_++] = { RowKind::Process, background[i], false };
            }
            // The header's totals.
            static char cpuTotal[16];
            static char memTotal[16];
            format_percent(cpuTotal, sizeof(cpuTotal), s.cpu);
            format_percent(memTotal, sizeof(memTotal), s.memHistory.last());
            columns_.totals[0] = nullptr;
            columns_.totals[1] = nullptr;
            columns_.totals[2] = cpuTotal;
            columns_.totals[3] = memTotal;
        } else if (page_ == Page::Details) {
            int all[kMaxProcs];
            int n = 0;
            for (int i = 0; i < s.procCount; ++i) {
                if (matches(s.procs[i])) {
                    all[n++] = i;
                }
            }
            sort_indices(all, n, false, true);
            for (int i = 0; i < n; ++i) {
                rows_[rowCount_++] = { RowKind::Process, all[i], false };
            }
            for (int i = 0; i < 8; ++i) {
                columns_.totals[i] = nullptr;
            }
        }
        columns_.listWidth = list_.bounds().width - ui::theme().scrollBarWidth;
        columns_.invalidate();
        list_.set_count(rowCount_);
        // The selection stays on what it was.
        restoring_ = true;
        int found = -1;
        for (int r = 0; r < rowCount_ && selectedKey_ != ~0u; ++r) {
            const Row& row = rows_[r];
            const std::uint32_t key = row.kind == RowKind::App ? static_cast<std::uint32_t>(row.index)
                                    : row.kind == RowKind::Group ? (row.appsGroup ? 0u : 1u)
                                    : s.procs[row.index].stats.pid;
            const RowKind kind = row.kind == RowKind::Child ? RowKind::Process : row.kind;
            if (kind == selectedKind_ && key == selectedKey_) {
                found = r;
                break;
            }
        }
        if (found >= 0) {
            list_.set_selected(found);
        } else {
            list_.clear_selection();
        }
        restoring_ = false;
        list_.invalidate();
        update_end_button();
    }

    void remember_selection(int row) {
        if (restoring_ || row < 0 || row >= rowCount_) {
            update_end_button();
            return;
        }
        const Row& r = rows_[row];
        selectedKind_ = r.kind == RowKind::Child ? RowKind::Process : r.kind;
        selectedKey_ = r.kind == RowKind::App ? static_cast<std::uint32_t>(r.index)
                     : r.kind == RowKind::Group ? (r.appsGroup ? 0u : 1u)
                     : gSampler.procs[r.index].stats.pid;
        update_end_button();
    }

    void update_end_button() {
        const int row = list_.selected();
        endTask_.set_enabled(row >= 0 && row < rowCount_ && rows_[row].kind != RowKind::Group);
    }

    const char* row_name(int row) const {
        if (row < 0 || row >= rowCount_) {
            return "";
        }
        const Row& r = rows_[row];
        switch (r.kind) {
        case RowKind::Group: return r.appsGroup ? "Apps" : "Background processes";
        case RowKind::App: return gSampler.bundles[r.index].name;
        default: return gSampler.procs[r.index].display;
        }
    }

    void draw_row(ui::Canvas& canvas, int row, const ui::Rect& rect, bool selected) {
        (void)selected;
        if (row < 0 || row >= rowCount_) {
            return;
        }
        const ui::Theme& t = ui::theme();
        const Row& r = rows_[row];
        const bool details = page_ == Page::Details;
        const Column* columns = details ? kDetailColumns : kProcessColumns;
        const int count = details ? kDetailColumnCount : kProcessColumnCount;
        int xs[8];
        int ws[8];
        layout_columns(columns, count, list_.bounds().width - t.scrollBarWidth, xs, ws);
        const int pad = 12;
        auto cell = [&](int i) {
            return ui::Rect { rect.x + xs[i] + pad, rect.y, ws[i] - 2 * pad, rect.height };
        };
        auto text = [&](int i, const char* value, bool strong = false) {
            const std::uint32_t align = (columns[i].align == Align::Right ? ui::AlignRight : ui::AlignLeft) |
                                        ui::AlignMiddle;
            canvas.text(cell(i), value, strong ? t.fontMedium() : t.font(), t.text, align);
        };
        auto heat = [&](int i, double level) {
            draw_heat(canvas, { rect.x + xs[i] + 1, rect.y + 1, ws[i] - 2, rect.height - 2 }, level);
        };

        if (r.kind == RowKind::Group) {
            char label[64];
            std::snprintf(label, sizeof(label), "%s (%d)", r.appsGroup ? "Apps" : "Background processes", r.index);
            canvas.text({ rect.x + 16, rect.y + 6, rect.width - 32, rect.height - 6 }, label, t.fontTitle(), t.text,
                        ui::AlignLeft | ui::AlignMiddle);
            return;
        }
        const std::uint64_t total = gSampler.now.memTotalBytes ? gSampler.now.memTotalBytes : 1;
        if (r.kind == RowKind::App) {
            const Bundle& b = gSampler.bundles[r.index];
            const Totals tot = bundle_totals(r.index);
            heat(2, tot.cpu * 4.0);
            heat(3, static_cast<double>(tot.memory) / static_cast<double>(total) * 4.0);
            const int processes = bundle_process_count(r.index);
            if (processes > 1) {
                const ui::Image& chevron = b.expanded ? chevronDown_ : chevronRight_;
                if (chevron.valid()) {
                    canvas.image(chevron, ui::Point { rect.x + 2, rect.y + (rect.height - kIconSize) / 2 });
                }
            }
            const ui::Image& icon = b.icon.valid() ? b.icon : appIcon_;
            if (icon.valid()) {
                canvas.image(icon, ui::Point { rect.x + 20, rect.y + (rect.height - kIconSize) / 2 });
            }
            char name[96];
            if (processes > 1) {
                std::snprintf(name, sizeof(name), "%s (%d)", b.name, processes);
            } else {
                copy(name, sizeof(name), b.name);
            }
            canvas.text({ rect.x + 44, rect.y, ws[0] - 44 - pad, rect.height }, name, t.font(), t.text,
                        ui::AlignLeft | ui::AlignMiddle);
            char value[32];
            std::snprintf(value, sizeof(value), "%u", tot.threads);
            text(1, value);
            format_percent_one(value, sizeof(value), tot.cpu);
            text(2, value);
            format_bytes(value, sizeof(value), tot.memory);
            text(3, value);
            return;
        }

        const Proc& p = gSampler.procs[r.index];
        const int indent = r.kind == RowKind::Child ? 24 : 0;
        if (!details) {
            heat(2, p.cpu * 4.0);
            heat(3, static_cast<double>(p.stats.residentBytes) / static_cast<double>(total) * 4.0);
        } else {
            heat(5, p.cpu * 4.0);
            heat(7, static_cast<double>(p.stats.residentBytes) / static_cast<double>(total) * 4.0);
        }
        const ui::Image* icon = &appIcon_;
        if (p.bundle >= 0 && gSampler.bundles[p.bundle].icon.valid()) {
            icon = &gSampler.bundles[p.bundle].icon;
        }
        if (icon->valid()) {
            canvas.image(*icon, ui::Point { rect.x + 20 + indent, rect.y + (rect.height - kIconSize) / 2 });
        }
        canvas.text({ rect.x + 44 + indent, rect.y, ws[0] - 44 - indent - pad, rect.height }, p.display, t.font(),
                    t.text, ui::AlignLeft | ui::AlignMiddle);
        char value[48];
        if (!details) {
            std::snprintf(value, sizeof(value), "%u", p.stats.threads);
            text(1, value);
            format_percent_one(value, sizeof(value), p.cpu);
            text(2, value);
            format_bytes(value, sizeof(value), p.stats.residentBytes);
            text(3, value);
        } else {
            std::snprintf(value, sizeof(value), "%u", p.stats.pid);
            text(1, value);
            // ProcessState: Ready, Running, Blocked, Terminated.
            text(2, p.stats.state == 2 ? "Waiting" : "Running");
            text(3, user_name(p.stats.uid));
            std::snprintf(value, sizeof(value), "%u", p.stats.threads);
            text(4, value);
            format_percent_one(value, sizeof(value), p.cpu);
            text(5, value);
            format_cpu_time(value, sizeof(value), p.stats.cpuNs);
            text(6, value);
            format_bytes(value, sizeof(value), p.stats.residentBytes);
            text(7, value);
        }
    }

    // "0%", "0.4%", "12.5%": one decimal, as Windows shows CPU.
    static void format_percent_one(char* out, std::size_t size, double fraction) {
        std::uint64_t tenths = static_cast<std::uint64_t>(fraction * 1000.0 + 0.5);
        tenths = tenths > 1000 ? 1000 : tenths;
        char number[16];
        format_tenths(number, sizeof(number), tenths);
        std::snprintf(out, size, "%s%%", number);
    }

    static const char* user_name(std::uint32_t uid) {
        static std::uint32_t cachedUid = ~0u;
        static char cached[32];
        if (uid != cachedUid) {
            std::UserInfo info = {};
            if (std::getuserinfo(uid, &info) == 0 && info.username[0]) {
                copy(cached, sizeof(cached), info.username);
            } else {
                std::snprintf(cached, sizeof(cached), "%u", uid);
            }
            cachedUid = uid;
        }
        return cached;
    }

    // ---- ending tasks ----

    void end_selected() {
        const int row = list_.selected();
        if (row < 0 || row >= rowCount_ || rows_[row].kind == RowKind::Group) {
            return;
        }
        const Row& r = rows_[row];
        pendingEndCount_ = 0;
        char what[96] = {};
        if (r.kind == RowKind::App) {
            for (int i = 0; i < gSampler.procCount; ++i) {
                if (gSampler.procs[i].bundle == r.index && pendingEndCount_ < kMaxProcs) {
                    pendingEnd_[pendingEndCount_++] = gSampler.procs[i].stats.pid;
                }
            }
            copy(what, sizeof(what), gSampler.bundles[r.index].name);
        } else {
            pendingEnd_[pendingEndCount_++] = gSampler.procs[r.index].stats.pid;
            copy(what, sizeof(what), gSampler.procs[r.index].display);
        }
        // With the processes they started (Terminal's shell), as Windows ends
        // a process tree.
        for (int k = 0; k < pendingEndCount_; ++k) {
            for (int i = 0; i < gSampler.procCount && pendingEndCount_ < kMaxProcs; ++i) {
                const std::ProcStatsEntry& e = gSampler.procs[i].stats;
                bool listed = false;
                for (int j = 0; j < pendingEndCount_ && !listed; ++j) {
                    listed = pendingEnd_[j] == e.pid;
                }
                if (!listed && e.parentPID == pendingEnd_[k] && e.pid != std::getpid()) {
                    pendingEnd_[pendingEndCount_++] = e.pid;
                }
            }
        }
        // An app's process ends at once, as on Windows; a background process
        // can be part of the system, so that asks first.
        const bool background = r.kind == RowKind::Process && gSampler.procs[r.index].bundle < 0;
        if (!background) {
            for (int i = 0; i < pendingEndCount_; ++i) {
                zdex_process_end(static_cast<std::uint32_t>(pendingEnd_[i]));
            }
            pendingEndCount_ = 0;
            refresh();
            return;
        }
        char title[128];
        std::snprintf(title, sizeof(title), "Do you want to end %s?", what);
        confirm_.show(title, "If it is part of Zandex, the system may stop working until you restart it.",
                      "End process", "Cancel");
    }
};

}  // namespace

int main(int, char**) {
    return ui::run<TaskManager>({ .width = 1238, .height = 766, .title = "System monitor" });
}
