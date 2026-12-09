// Clock (Figma Apps 12 "Calculator & Clock"): World, Alarms, Timer and
// Stopwatch. Alarms and the cities are kept in ~/.local/share/clock
// (alarms.tsv: time, days, on, name; world.txt: a zone a line). Alarms
// ring while Clock is open: a chime, a notification and a sheet.
#include <cstdint.hpp>
#include <cstdio.hpp>
#include <cstring.hpp>
#include <fcntl.h>
#include <instantos/audio.h>
#include <instantos/paths.h>
#include <stdlib.h>
#include <syscall.hpp>
#include <time.hpp>
#include <timezone.hpp>
#include <ui/app.hpp>
#include <ui/dialogs.hpp>
#include <ui/notify.hpp>
#include <ui/ui.hpp>

namespace {

constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);
constexpr int kTabs = 42;          // the strip, its line included
constexpr int kRow = 59;
constexpr int kMaxAlarms = 16;
constexpr int kMaxCities = 12;
constexpr int kMaxLaps = 99;

using ui::Color;
using ui::Rect;

void copy(char* out, std::size_t size, const char* text) {
    std::size_t i = 0;
    for (; text && text[i] && i + 1 < size; ++i) out[i] = text[i];
    if (size) out[i] = '\0';
}

const ui::Image* icon(const char* name, Color color, int size = 16) {
    struct Cached {
        char name[32];
        std::uint32_t color;
        int size;
        std::uint32_t generation;
        ui::Image image;
    };
    static Cached cache[24];
    static int next = 0;
    const std::uint32_t key = static_cast<std::uint32_t>(color.r) << 16 | static_cast<std::uint32_t>(color.g) << 8 | color.b;
    for (Cached& c : cache) {
        if (c.size == size && c.color == key && c.generation == ui::theme_generation() && std::strcmp(c.name, name) == 0) {
            return c.image.valid() ? &c.image : nullptr;
        }
    }
    Cached& c = cache[next];
    next = (next + 1) % 24;
    copy(c.name, sizeof(c.name), name);
    c.color = key;
    c.size = size;
    c.generation = ui::theme_generation();
    char path[96];
    std::snprintf(path, sizeof(path), "%s%s.svg", INSTANTOS_ICONS_DIR, name);
    c.image.reset();
    if (c.image.load_svg(path, size, size)) c.image.tint(color);
    return c.image.valid() ? &c.image : nullptr;
}

const ui::Font& em(const char* file, float size, ui::Font& f, bool& tried, const ui::Font& fallback) {
    if (!tried) {
        tried = true;
        char path[128];
        std::snprintf(path, sizeof(path), "%s%s", INSTANTOS_FONTS_DIR, file);
        f.load_em(path, size);
    }
    return f.valid() ? f : fallback;
}
const ui::Font& big() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Medium.ttf", 104, f, t, ui::theme().fontHeading()); }
const ui::Font& mid() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Medium.ttf", 64, f, t, ui::theme().fontHeading()); }
const ui::Font& mono20() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Regular.ttf", 20, f, t, ui::theme().fontMono()); }
const ui::Font& mono17() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Regular.ttf", 17, f, t, ui::theme().fontMono()); }
const ui::Font& mono13() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Regular.ttf", 13, f, t, ui::theme().fontMono()); }

std::uint64_t now_ms() {
    return _syscall_impl(static_cast<std::uint64_t>(std::Syscall::GetTimeNs)) / 1000000ULL;
}

void data_path(char* out, std::size_t size, const char* file) {
    const char* home = getenv("HOME");
    std::snprintf(out, size, "%s/.local/share/clock%s%s", home ? home : "", file ? "/" : "", file ? file : "");
}
void make_data_dir() {
    const char* home = getenv("HOME");
    char dir[256];
    std::snprintf(dir, sizeof(dir), "%s/.local", home ? home : "");
    std::mkdir(dir, 0700);
    std::snprintf(dir, sizeof(dir), "%s/.local/share", home ? home : "");
    std::mkdir(dir, 0700);
    data_path(dir, sizeof(dir), nullptr);
    std::mkdir(dir, 0700);
}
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
void write_file(const char* path, const char* text) {
    const std::FileHandle f = std::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (f == fail) return;
    std::write(f, text, std::strlen(text));
    std::close(f);
}

// "07:00" or "7:00 AM" as the clock style says.
void hm(char* out, std::size_t size, int minutes) { std::tz::clock_text(out, size, static_cast<std::int64_t>(minutes) * 60, false); }
// "04:59", "1:04:59", "00:12,4".
void duration_text(char* out, std::size_t size, std::uint64_t ms, bool tenths) {
    const std::uint64_t s = ms / 1000;
    if (tenths) {
        std::snprintf(out, size, "%02llu:%02llu,%llu", s / 60, s % 60, ms % 1000 / 100);
    } else if (s >= 3600) {
        std::snprintf(out, size, "%llu:%02llu:%02llu", s / 3600, s / 60 % 60, s % 60);
    } else {
        std::snprintf(out, size, "%02llu:%02llu", s / 60, s % 60);
    }
}
int parse_time(const char* s) {
    int h = 0, m = 0, n = 0;
    while (*s == ' ') ++s;
    while (*s >= '0' && *s <= '9' && n < 2) h = h * 10 + (*s++ - '0'), ++n;
    if (n == 0 || (*s != ':' && *s != '.')) return -1;
    ++s;
    n = 0;
    while (*s >= '0' && *s <= '9' && n < 2) m = m * 10 + (*s++ - '0'), ++n;
    if (n != 2 || h > 23 || m > 59) return -1;
    return h * 60 + m;
}

const char* const kDayShort[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
const char* const kDayLetter[7] = { "S", "M", "T", "W", "T", "F", "S" };

// "Mon – Fri", "Sat, Sun", "Every day", "Once", "Mon, Wed".
void days_text(char* out, std::size_t size, unsigned mask) {
    if (mask == 0x7F) copy(out, size, "Every day");
    else if (mask == 0x3E) copy(out, size, "Mon \xE2\x80\x93 Fri");
    else if (mask == 0x41) copy(out, size, "Sat, Sun");
    else if (mask == 0) copy(out, size, "Once");
    else {
        out[0] = '\0';
        // Monday first.
        for (int k = 0; k < 7; ++k) {
            const int d = (k + 1) % 7;
            if (!(mask & (1u << d))) continue;
            const std::size_t len = std::strlen(out);
            std::snprintf(out + len, size - len, "%s%s", len ? ", " : "", kDayShort[d]);
        }
    }
}

// ---- data ----------------------------------------------------------------------

struct Alarm {
    int minutes;
    unsigned days;       // bit 0 Sunday .. bit 6 Saturday; 0: once
    bool on;
    char name[48];
};
Alarm gAlarms[kMaxAlarms];
int gAlarmCount = 0;

const std::tz::Zone* gCities[kMaxCities];
int gCityCount = 0;

void load_data() {
    static char text[8192];
    char path[256];
    data_path(path, sizeof(path), "alarms.tsv");
    gAlarmCount = 0;
    if (read_file(path, text, sizeof(text))) {
        for (char* line = text; *line && gAlarmCount < kMaxAlarms;) {
            char* end = line;
            while (*end && *end != '\n') ++end;
            const bool more = *end != '\0';
            *end = '\0';
            char* f[4] = {};
            int n = 0;
            for (char* p = line; n < 4;) {
                f[n++] = p;
                while (*p && *p != '\t') ++p;
                if (!*p) break;
                *p++ = '\0';
            }
            Alarm a = {};
            if (n == 4 && (a.minutes = parse_time(f[0])) >= 0) {
                unsigned days = 0;
                for (const char* p = f[1]; *p >= '0' && *p <= '9'; ++p) days = days * 10 + static_cast<unsigned>(*p - '0');
                a.days = days & 0x7F;
                a.on = f[2][0] == '1';
                copy(a.name, sizeof(a.name), f[3]);
                gAlarms[gAlarmCount++] = a;
            }
            line = more ? end + 1 : end;
        }
    }
    data_path(path, sizeof(path), "world.txt");
    gCityCount = 0;
    if (read_file(path, text, sizeof(text))) {
        for (char* line = text; *line && gCityCount < kMaxCities;) {
            char* end = line;
            while (*end && *end != '\n') ++end;
            const bool more = *end != '\0';
            *end = '\0';
            if (const std::tz::Zone* z = std::tz::find(line)) gCities[gCityCount++] = z;
            line = more ? end + 1 : end;
        }
    }
}

void save_alarms() {
    make_data_dir();
    static char text[8192];
    text[0] = '\0';
    for (int i = 0; i < gAlarmCount; ++i) {
        const Alarm& a = gAlarms[i];
        const std::size_t len = std::strlen(text);
        std::snprintf(text + len, sizeof(text) - len, "%02d:%02d\t%u\t%d\t%s\n", a.minutes / 60, a.minutes % 60, a.days, a.on ? 1 : 0,
                      a.name);
    }
    char path[256];
    data_path(path, sizeof(path), "alarms.tsv");
    write_file(path, text);
}

void save_cities() {
    make_data_dir();
    static char text[2048];
    text[0] = '\0';
    for (int i = 0; i < gCityCount; ++i) {
        const std::size_t len = std::strlen(text);
        std::snprintf(text + len, sizeof(text) - len, "%s\n", gCities[i]->name);
    }
    char path[256];
    data_path(path, sizeof(path), "world.txt");
    write_file(path, text);
}

// ---- the chime ---------------------------------------------------------------------
// Two short beeps, twice (880 Hz, a sine made by its recurrence), 48 kHz mono.

constexpr int kChimeRate = 48000;
constexpr int kChimeFrames = kChimeRate * 3 / 2;
std::int16_t gChime[kChimeFrames];
bool gChimeMade = false;

void make_chime() {
    if (gChimeMade) return;
    gChimeMade = true;
    const double k = 1.98674566;              // 2 cos(2 pi 880 / 48000)
    const double s1 = 0.11493715;              // sin(2 pi 880 / 48000)
    const int beep = kChimeRate * 18 / 100, gap = kChimeRate * 7 / 100, rest = kChimeRate * 30 / 100;
    int at = 0;
    for (int round = 0; round < 2; ++round) {
        for (int b = 0; b < 2; ++b) {
            double y0 = 0, y1 = 0;
            for (int i = 0; i < beep && at < kChimeFrames; ++i) {
                double y;
                if (i == 0) y = 0;
                else if (i == 1) y = s1;
                else y = k * y1 - y0;
                y0 = y1;
                y1 = y;
                double env = 1.0;
                if (i < 240) env = i / 240.0;
                else if (i > beep - 960) env = (beep - i) / 960.0;
                gChime[at++] = static_cast<std::int16_t>(y * env * 9000);
            }
            for (int i = 0; i < gap && at < kChimeFrames; ++i) gChime[at++] = 0;
        }
        for (int i = 0; i < rest && at < kChimeFrames; ++i) gChime[at++] = 0;
    }
    while (at < kChimeFrames) gChime[at++] = 0;
}

// ---- sheets ------------------------------------------------------------------------

class AlarmSheet : public ui::Sheet {
public:
    explicit AlarmSheet(ui::Window* w)
        : ui::Sheet(w), heading_(this), timeLabel_(this), time_(this), nameLabel_(this), name_(this), daysLabel_(this), error_(this),
          remove_(this), cancel_(this), save_(this) {
        heading_.set_font(&ui::theme().fontTitle());
        timeLabel_.set_text("Time");
        nameLabel_.set_text("Name");
        daysLabel_.set_text("Repeat");
        ui::Label* labels[] = { &timeLabel_, &nameLabel_, &daysLabel_ };
        for (ui::Label* l : labels) l->set_font(&ui::theme().fontSmallMedium());
        error_.set_color(&ui::Theme::danger);
        time_.set_placeholder("07:00");
        name_.set_placeholder("Alarm");
        remove_.set_text("Delete").set_style(ui::Button::Style::Danger);
        cancel_.set_text("Cancel");
        save_.set_text("Save").set_style(ui::Button::Style::Primary);
        cancel_.on_click = [this] { close_sheet(); };
        save_.on_click = [this] { save(); };
        remove_.on_click = [this] {
            close_sheet();
            if (on_delete) on_delete(index_);
        };
        set_footer(64);
    }
    void show(int index, const Alarm& a) {
        index_ = index;
        days_ = a.days;
        heading_.set_text(index < 0 ? "New alarm" : "Edit alarm");
        char text[16];
        std::snprintf(text, sizeof(text), "%02d:%02d", a.minutes / 60, a.minutes % 60);
        time_.set_text(text);
        time_.set_error(false);
        name_.set_text(a.name);
        error_.set_text("");
        remove_.set_visible(index >= 0);
        open_sheet({ 420, 300 });
        window()->set_default_button(&save_);
        window()->set_cancel_button(&cancel_);
        window()->focus(&time_);
    }
    ui::Callback<void(int, const Alarm&)> on_save;
    ui::Callback<void(int)> on_delete;

protected:
    Rect day(int k) const {
        const Rect c = card();
        return { c.x + 24 + 90 + k * 36, c.y + 152, 30, 30 };
    }
    void place() override {
        const Rect c = card();
        const int x = c.x + 24, field = c.x + 24 + 90, w = c.width - 48 - 90;
        heading_.set_bounds({ x, c.y + 20, c.width - 48, 22 });
        timeLabel_.set_bounds({ x, c.y + 62, 86, 32 });
        time_.set_bounds({ field, c.y + 62, 100, 32 });
        nameLabel_.set_bounds({ x, c.y + 104, 86, 32 });
        name_.set_bounds({ field, c.y + 104, w, 32 });
        daysLabel_.set_bounds({ x, c.y + 151, 86, 32 });
        error_.set_bounds({ field, c.y + 192, w, 20 });
        const int by = c.bottom() - 16 - 32;
        save_.set_bounds({ c.right() - 24 - 80, by, 80, 32 });
        cancel_.set_bounds({ c.right() - 24 - 80 - 8 - 88, by, 88, 32 });
        remove_.set_bounds({ x, by, 88, 32 });
    }
    void paint(ui::Canvas& c) override {
        ui::Sheet::paint(c);
        if (!is_open()) return;
        const ui::Theme& t = ui::theme();
        // Monday first.
        for (int k = 0; k < 7; ++k) {
            const int d = (k + 1) % 7;
            const Rect r = day(k);
            const bool on = days_ & (1u << d);
            c.fill_circle({ r.x + 15, r.y + 15 }, 15, on ? t.accent : t.subtle);
            c.text(r, kDayLetter[d], t.fontMedium(), on ? t.accentText : t.text, ui::AlignCenter | ui::AlignMiddle);
        }
    }
    void mouse_down(const ui::MouseEvent& m) override {
        for (int k = 0; k < 7; ++k) {
            if (day(k).contains(m.x, m.y)) {
                days_ ^= 1u << ((k + 1) % 7);
                invalidate();
                return;
            }
        }
        ui::Sheet::mouse_down(m);
    }

private:
    void save() {
        Alarm a = {};
        a.minutes = parse_time(time_.text());
        a.days = days_;
        a.on = true;
        copy(a.name, sizeof(a.name), name_.text()[0] ? name_.text() : "Alarm");
        for (char* p = a.name; *p; ++p) {
            if (*p == '\t' || *p == '\n') *p = ' ';
        }
        time_.set_error(a.minutes < 0);
        if (a.minutes < 0) {
            error_.set_text("The time is hours:minutes, as 07:00.");
            return;
        }
        close_sheet();
        if (on_save) on_save(index_, a);
    }

    ui::Label heading_;
    ui::Label timeLabel_;
    ui::TextBox time_;
    ui::Label nameLabel_;
    ui::TextBox name_;
    ui::Label daysLabel_;
    ui::Label error_;
    ui::Button remove_;
    ui::Button cancel_;
    ui::Button save_;
    int index_ = -1;
    unsigned days_ = 0;
};

class CitySheet : public ui::Sheet {
public:
    explicit CitySheet(ui::Window* w) : ui::Sheet(w), heading_(this), list_(this), cancel_(this), add_(this) {
        heading_.set_font(&ui::theme().fontTitle());
        heading_.set_text("Add a city");
        list_.set_count(std::tz::kZoneCount);
        list_.draw_row = [](ui::Canvas& c, int row, const Rect& r, bool selected) {
            (void)selected;   // the selection is the soft accent: ink stays
            const ui::Theme& t = ui::theme();
            const std::tz::Zone& z = std::tz::kZones[row];
            c.text({ r.x + 12, r.y, r.width - 100, r.height }, z.label, t.font(), t.text,
                   ui::AlignLeft | ui::AlignMiddle);
            char off[16];
            std::tz::offset_text(off, sizeof(off), z, static_cast<std::int64_t>(std::getunixtime()));
            c.text({ r.right() - 90, r.y, 78, r.height }, off, t.fontSmall(), t.textDim,
                   ui::AlignRight | ui::AlignMiddle);
        };
        cancel_.set_text("Cancel");
        add_.set_text("Add").set_style(ui::Button::Style::Primary);
        cancel_.on_click = [this] { close_sheet(); };
        add_.on_click = [this] {
            const int row = list_.selected();
            close_sheet();
            if (row >= 0 && on_add) on_add(row);
        };
        set_footer(64);
    }
    void show() {
        list_.set_selected(0);
        open_sheet({ 420, 460 });
        window()->set_default_button(&add_);
        window()->set_cancel_button(&cancel_);
        window()->focus(&list_);
    }
    ui::Callback<void(int)> on_add;

protected:
    void place() override {
        const Rect c = card();
        heading_.set_bounds({ c.x + 24, c.y + 20, c.width - 48, 22 });
        list_.set_bounds({ c.x + 16, c.y + 54, c.width - 32, c.height - 54 - 64 - 12 });
        const int by = c.bottom() - 16 - 32;
        add_.set_bounds({ c.right() - 24 - 80, by, 80, 32 });
        cancel_.set_bounds({ c.right() - 24 - 80 - 8 - 88, by, 88, 32 });
    }

private:
    ui::Label heading_;
    ui::ListBox list_;
    ui::Button cancel_;
    ui::Button add_;
};

enum Page : int { PageWorld, PageAlarms, PageTimer, PageStopwatch };

}  // namespace

// ---- the window ------------------------------------------------------------------

class ClockApp : public ui::Window {
public:
    ClockApp()
        : startTimer_(this), plusMinute_(this), resetTimer_(this), startWatch_(this), lap_(this), resetWatch_(this), addCity_(this),
          addAlarm_(this), alarmSheet_(this), citySheet_(this), ringing_(this) {}

protected:
    void on_create() override;
    void on_size(ui::Size) override { place(); }
    void on_paint(ui::Canvas& c, const Rect& dirty) override;
    void on_mouse_down(const ui::MouseEvent& m) override;
    void on_wheel(const ui::MouseEvent& m, int delta) override;
    void on_timer(int id) override;
    bool on_key_down(const ui::KeyEvent& key) override;
    void on_destroy() override;

private:
    void place();
    void show_page(int page);
    Rect tab_rect(int i) const;
    void paint_tabs(ui::Canvas& c);
    void paint_world(ui::Canvas& c);
    void paint_alarm_rows(ui::Canvas& c, int top, int maxRows);
    void paint_timer(ui::Canvas& c);
    void paint_stopwatch(ui::Canvas& c);
    Rect alarm_switch(int top, int row) const;
    int alarms_top() const { return page_ == PageTimer ? 320 : kTabs + 44; }
    int alarm_rows_room() const;
    std::uint64_t timer_left() const;
    std::uint64_t watch_elapsed() const;
    void update_buttons();
    void ring(const char* title, const char* body, bool timer);
    void feed_chime();
    void check_alarms();

    int page_ = PageWorld;
    // The timer.
    std::uint64_t timerSet_ = 5 * 60 * 1000;     // its length
    std::uint64_t timerEnd_ = 0;                 // when running: when it ends (now_ms)
    std::uint64_t timerLeft_ = 5 * 60 * 1000;    // when paused or stopped
    bool timerRunning_ = false;
    bool timerDone_ = false;
    // The stopwatch.
    std::uint64_t watchStart_ = 0;
    std::uint64_t watchBanked_ = 0;
    bool watchRunning_ = false;
    std::uint64_t laps_[kMaxLaps] = {};
    int lapCount_ = 0;
    // Alarms are checked once a minute.
    int lastCheckedMinute_ = -1;
    std::int64_t snoozeUntil_ = 0;               // local seconds; 0: none
    char snoozeName_[48] = {};
    int chimeRounds_ = 0;
    bool ringingTimer_ = false;

    ui::Button startTimer_, plusMinute_, resetTimer_;
    ui::Button startWatch_, lap_, resetWatch_;
    ui::Button addCity_, addAlarm_;
    AlarmSheet alarmSheet_;
    CitySheet citySheet_;
    ui::MessageSheet ringing_;
    int tick_ = 0;        // a second, for clocks and alarms
    int fast_ = 0;        // a tenth, while the timer or stopwatch runs
    ia_stream chime_ = {};
    bool chimeOpen_ = false;
    int chimeAt_ = 0;
    int chimeTimer_ = 0;
};

void ClockApp::on_create() {
    const ui::Theme& t = ui::theme();
    load_data();
    startTimer_.set_style(ui::Button::Style::Primary);
    startTimer_.on_click = [this] {
        if (timerRunning_) {
            timerLeft_ = timer_left();
            timerRunning_ = false;
        } else {
            if (timerDone_ || timerLeft_ == 0) timerLeft_ = timerSet_;
            timerDone_ = false;
            timerEnd_ = now_ms() + timerLeft_;
            timerRunning_ = true;
        }
        update_buttons();
        invalidate();
    };
    plusMinute_.set_text("+1 min");
    plusMinute_.on_click = [this] {
        if (timerRunning_) timerEnd_ += 60000;
        else timerLeft_ += 60000;
        const std::uint64_t left = timer_left();
        if (left > timerSet_) timerSet_ = left;
        timerDone_ = false;
        invalidate();
    };
    resetTimer_.set_text("Reset");
    resetTimer_.set_icon(icon("rotate-ccw", t.text));
    resetTimer_.on_click = [this] {
        timerRunning_ = false;
        timerDone_ = false;
        timerLeft_ = timerSet_;
        update_buttons();
        invalidate();
    };
    startWatch_.set_style(ui::Button::Style::Primary);
    startWatch_.on_click = [this] {
        if (watchRunning_) {
            watchBanked_ = watch_elapsed();
            watchRunning_ = false;
        } else {
            watchStart_ = now_ms();
            watchRunning_ = true;
        }
        update_buttons();
        invalidate();
    };
    lap_.set_text("Lap");
    lap_.on_click = [this] {
        if (!watchRunning_ || lapCount_ >= kMaxLaps) return;
        laps_[lapCount_++] = watch_elapsed();
        invalidate();
    };
    resetWatch_.set_text("Reset");
    resetWatch_.set_icon(icon("rotate-ccw", t.text));
    resetWatch_.on_click = [this] {
        watchRunning_ = false;
        watchBanked_ = 0;
        lapCount_ = 0;
        update_buttons();
        invalidate();
    };
    addCity_.set_text("Add city");
    addCity_.set_icon(icon("plus", t.text));
    addCity_.on_click = [this] { citySheet_.show(); };
    addAlarm_.set_text("Add alarm");
    addAlarm_.set_icon(icon("plus", t.text));
    addAlarm_.on_click = [this] {
        Alarm a = {};
        a.minutes = 7 * 60;
        a.days = 0x3E;
        a.on = true;
        alarmSheet_.show(-1, a);
    };
    alarmSheet_.on_save = [this](int index, const Alarm& a) {
        if (index >= 0 && index < gAlarmCount) gAlarms[index] = a;
        else if (gAlarmCount < kMaxAlarms) gAlarms[gAlarmCount++] = a;
        save_alarms();
        invalidate();
    };
    alarmSheet_.on_delete = [this](int index) {
        if (index < 0 || index >= gAlarmCount) return;
        for (int i = index; i + 1 < gAlarmCount; ++i) gAlarms[i] = gAlarms[i + 1];
        --gAlarmCount;
        save_alarms();
        invalidate();
    };
    citySheet_.on_add = [this](int row) {
        const std::tz::Zone* z = &std::tz::kZones[row];
        for (int i = 0; i < gCityCount; ++i) {
            if (gCities[i] == z) return;
        }
        if (gCityCount < kMaxCities) gCities[gCityCount++] = z;
        save_cities();
        invalidate();
    };
    ringing_.on_choice = [this](int choice) {
        if (chimeOpen_) {
            ia_close(&chime_);
            chimeOpen_ = false;
        }
        if (chimeTimer_) {
            kill_timer(chimeTimer_);
            chimeTimer_ = 0;
        }
        if (choice != 1) return;
        if (ringingTimer_) {
            // Restart: the same length again.
            timerLeft_ = timerSet_;
            timerDone_ = false;
            timerEnd_ = now_ms() + timerSet_;
            timerRunning_ = true;
            update_buttons();
            invalidate();
        } else {
            snoozeUntil_ = (std::tz::local_now() / 60 + 5) * 60;
        }
    };
    tick_ = set_timer(1000, true);
    show_page(PageWorld);
}

void ClockApp::on_destroy() {
    if (chimeOpen_) ia_close(&chime_);
}

Rect ClockApp::tab_rect(int i) const {
    static const char* const kNames[4] = { "World", "Alarms", "Timer", "Stopwatch" };
    int x = 20;
    for (int k = 0; k < i; ++k) x += ui::theme().fontMedium().width(kNames[k]) + 21;
    return { x, 0, ui::theme().fontMedium().width(kNames[i]), kTabs };
}

void ClockApp::show_page(int page) {
    page_ = page;
    update_buttons();
    place();
    invalidate();
}

void ClockApp::update_buttons() {
    const ui::Theme& t = ui::theme();
    startTimer_.set_text(timerRunning_ ? "Pause" : timerLeft_ < timerSet_ && !timerDone_ ? "Resume" : "Start");
    startTimer_.set_icon(icon(timerRunning_ ? "pause" : "play", t.accentText));
    startWatch_.set_text(watchRunning_ ? "Pause" : watchBanked_ ? "Resume" : "Start");
    startWatch_.set_icon(icon(watchRunning_ ? "pause" : "play", t.accentText));
    lap_.set_enabled(watchRunning_);
    ui::Button* timer[] = { &startTimer_, &plusMinute_, &resetTimer_ };
    for (ui::Button* b : timer) b->set_visible(page_ == PageTimer);
    ui::Button* watch[] = { &startWatch_, &lap_, &resetWatch_ };
    for (ui::Button* b : watch) b->set_visible(page_ == PageStopwatch);
    addCity_.set_visible(page_ == PageWorld);
    addAlarm_.set_visible(page_ == PageAlarms);
    const bool fastNeeded = timerRunning_ || watchRunning_;
    if (fastNeeded && !fast_) fast_ = set_timer(100, true);
    if (!fastNeeded && fast_) {
        kill_timer(fast_);
        fast_ = 0;
    }
}

void ClockApp::place() {
    const int w = client_size().width;
    // Timer: Pause, +1 min, Reset, centred (Figma: 84, 66, 84 with 8 between).
    int x = (w - (84 + 8 + 66 + 8 + 84)) / 2;
    startTimer_.set_bounds({ x, 260, 84, 32 });
    plusMinute_.set_bounds({ x + 92, 260, 66, 32 });
    resetTimer_.set_bounds({ x + 166, 260, 84, 32 });
    x = (w - (96 + 8 + 72 + 8 + 84)) / 2;
    startWatch_.set_bounds({ x, 196, 96, 32 });
    lap_.set_bounds({ x + 104, 196, 72, 32 });
    resetWatch_.set_bounds({ x + 184, 196, 84, 32 });
    addCity_.set_bounds({ w - 16 - 104, kTabs + 12, 104, 32 });
    addAlarm_.set_bounds({ w - 16 - 112, kTabs + 6, 112, 32 });
}

std::uint64_t ClockApp::timer_left() const {
    if (!timerRunning_) return timerLeft_;
    const std::uint64_t now = now_ms();
    return timerEnd_ > now ? timerEnd_ - now : 0;
}
std::uint64_t ClockApp::watch_elapsed() const { return watchBanked_ + (watchRunning_ ? now_ms() - watchStart_ : 0); }

// ---- painting -----------------------------------------------------------------------

void ClockApp::paint_tabs(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    const int w = client_size().width;
    c.fill({ 0, 0, w, kTabs }, t.color("bg/chrome", t.canvas));
    c.fill({ 0, kTabs - 1, w, 1 }, t.divider);
    static const char* const kNames[4] = { "World", "Alarms", "Timer", "Stopwatch" };
    for (int i = 0; i < 4; ++i) {
        const Rect r = tab_rect(i);
        const bool on = i == page_;
        const ui::Font& font = on ? t.fontTitle() : t.fontMedium();
        const int w = font.width(kNames[i]);
        c.text({ r.x, 0, w + 4, kTabs - 2 }, kNames[i], font, on ? t.text : t.color("text/strong", t.text),
               ui::AlignLeft | ui::AlignMiddle);
        if (on) c.fill({ r.x, kTabs - 2, w, 2 }, t.accent);
    }
}

Rect ClockApp::alarm_switch(int top, int row) const { return { client_size().width - 16 - 36, top + row * kRow + (kRow - 20) / 2, 36, 20 }; }

int ClockApp::alarm_rows_room() const { return (client_size().height - alarms_top() + 4) / kRow; }

void ClockApp::paint_alarm_rows(ui::Canvas& c, int top, int maxRows) {
    const ui::Theme& t = ui::theme();
    const int w = client_size().width;
    if (gAlarmCount == 0) {
        c.fill({ 0, top, w, 1 }, t.divider);
        c.text({ 16, top, w - 32, kRow }, "No alarms yet", t.font(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        return;
    }
    for (int i = 0; i < gAlarmCount && i < maxRows; ++i) {
        const Alarm& a = gAlarms[i];
        const int y = top + i * kRow;
        c.fill({ 0, y, w, 1 }, t.divider);
        char time[16], days[48];
        hm(time, sizeof(time), a.minutes);
        days_text(days, sizeof(days), a.days);
        c.text({ 16, y, 80, kRow }, time, mono17(), a.on ? t.text : t.textDim, ui::AlignLeft | ui::AlignMiddle);
        c.text({ 76, y + 12, w - 200, 18 }, a.name, t.font(), t.text, ui::AlignLeft | ui::AlignMiddle);
        c.text({ 76, y + 31, w - 200, 16 }, days, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        // On / Off and the switch.
        const Rect s = alarm_switch(top, i);
        c.text({ s.x - 48, s.y, 40, s.height }, a.on ? "On" : "Off", t.fontSmall(), t.color("text/strong", t.text),
               ui::AlignRight | ui::AlignMiddle);
        if (a.on) {
            c.fill_rounded(s, 10, t.accent);
            c.fill_circle({ s.right() - 10, s.y + 10 }, 6, t.accentText);
        } else {
            c.fill_rounded(s, 10, t.window);
            c.frame(s, t.borderControl, 1, 10);
            c.fill_circle({ s.x + 10, s.y + 10 }, 6, t.color("text/strong", t.text));
        }
    }
}

void ClockApp::paint_world(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    const std::int64_t unix = static_cast<std::int64_t>(std::getunixtime());
    const std::int64_t local = std::tz::local(unix);
    char time[16];
    std::tz::clock_text(time, sizeof(time), local, false);
    c.text({ 0, kTabs + 40, s.width, 80 }, time, mid(), t.text, ui::AlignCenter | ui::AlignMiddle);
    static const char* const kLong[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static const char* const kMonths[12] = { "January", "February", "March", "April", "May", "June",
                                             "July", "August", "September", "October", "November", "December" };
    const std::Time::DateTime d = std::Time::from_unix(static_cast<std::uint64_t>(local));
    const std::int64_t day = local / 86400;
    char line[128], off[16];
    std::tz::offset_text(off, sizeof(off), *std::tz::prefs().zone, unix);
    std::snprintf(line, sizeof(line), "%s %u %s \xC2\xB7 %s \xC2\xB7 %s", kLong[std::tz::weekday(day)], d.day,
                  d.month >= 1 && d.month <= 12 ? kMonths[d.month - 1] : "", std::tz::prefs().zone->label, off);
    c.text({ 0, kTabs + 120, s.width, 20 }, line, t.font(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
    const int top = kTabs + 170;
    if (gCityCount == 0) {
        c.fill({ 0, top, s.width, 1 }, t.divider);
        c.text({ 16, top, s.width - 32, kRow }, "Add a city to see its time here.", t.font(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        return;
    }
    const int localOffset = std::tz::offset_minutes(*std::tz::prefs().zone, unix);
    for (int i = 0; i < gCityCount && top + (i + 1) * kRow <= s.height + 1; ++i) {
        const std::tz::Zone& z = *gCities[i];
        const int y = top + i * kRow;
        c.fill({ 0, y, s.width, 1 }, t.divider);
        const int offset = std::tz::offset_minutes(z, unix);
        const std::int64_t there = unix + offset * 60;
        const std::int64_t dayThere = there / 86400, dayHere = local / 86400;
        const int diff = offset - localOffset;
        char rel[64];
        const char* when = dayThere > dayHere ? "Tomorrow" : dayThere < dayHere ? "Yesterday" : "Today";
        if (diff == 0) {
            std::snprintf(rel, sizeof(rel), "%s, same time", when);
        } else {
            const int a = diff < 0 ? -diff : diff;
            if (a % 60) std::snprintf(rel, sizeof(rel), "%s, %d h %d min %s", when, a / 60, a % 60, diff < 0 ? "behind" : "ahead");
            else std::snprintf(rel, sizeof(rel), "%s, %d hour%s %s", when, a / 60, a == 60 ? "" : "s", diff < 0 ? "behind" : "ahead");
        }
        c.text({ 16, y + 12, s.width - 200, 18 }, z.label, t.font(), t.text, ui::AlignLeft | ui::AlignMiddle);
        c.text({ 16, y + 31, s.width - 200, 16 }, rel, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        std::tz::clock_text(time, sizeof(time), there, false);
        c.text({ s.width - 16 - 24 - 120, y, 120, kRow }, time, mono20(), t.text, ui::AlignRight | ui::AlignMiddle);
        if (const ui::Image* im = icon("x", t.textDim, 14)) c.image(*im, ui::Point { s.width - 16 - 14, y + (kRow - 14) / 2 });
    }
}

void ClockApp::paint_timer(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    const std::uint64_t left = timer_left();
    c.text({ 0, 69, s.width, 16 }, timerDone_ ? "Done" : "Timer", t.fontSmall(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
    char text[24];
    // Rounded up, so it shows 00:01 until the last second is over.
    duration_text(text, sizeof(text), left ? left + 999 : 0, false);
    c.text({ 0, 92, s.width, 136 }, text, big(), t.text, ui::AlignCenter | ui::AlignMiddle);
    const Rect bar = { (s.width - 420) / 2, 238, 420, 5 };
    c.fill_rounded(bar, 2, t.subtle);
    const std::uint64_t done = timerSet_ > left ? timerSet_ - left : 0;
    const int w = timerSet_ ? static_cast<int>(static_cast<std::uint64_t>(bar.width) * done / timerSet_) : 0;
    if (w > 0) c.fill_rounded({ bar.x, bar.y, w < 5 ? 5 : w, bar.height }, 2, t.accent);
    paint_alarm_rows(c, 320, (s.height - 320 + 4) / kRow);
}

void ClockApp::paint_stopwatch(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    char text[24];
    duration_text(text, sizeof(text), watch_elapsed(), true);
    c.text({ 0, kTabs + 30, s.width, 110 }, text, mid(), t.text, ui::AlignCenter | ui::AlignMiddle);
    const int top = 252;
    const int room = (s.height - top) / 36;
    for (int k = 0; k < lapCount_ && k < room; ++k) {
        const int i = lapCount_ - 1 - k;       // the newest first
        const int y = top + k * 36;
        c.fill({ 0, y, s.width, 1 }, t.divider);
        char name[16], lapText[24], total[24];
        std::snprintf(name, sizeof(name), "Lap %d", i + 1);
        duration_text(lapText, sizeof(lapText), laps_[i] - (i ? laps_[i - 1] : 0), true);
        duration_text(total, sizeof(total), laps_[i], true);
        c.text({ 16, y, 120, 36 }, name, t.font(), t.text, ui::AlignLeft | ui::AlignMiddle);
        c.text({ s.width / 2 - 60, y, 120, 36 }, lapText, mono13(), t.text, ui::AlignCenter | ui::AlignMiddle);
        c.text({ s.width - 16 - 120, y, 120, 36 }, total, mono13(), t.textDim, ui::AlignRight | ui::AlignMiddle);
    }
}

void ClockApp::on_paint(ui::Canvas& c, const Rect& dirty) {
    (void)dirty;
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    c.fill({ 0, 0, s.width, s.height }, t.window);
    paint_tabs(c);
    switch (page_) {
        case PageWorld: paint_world(c); break;
        case PageAlarms:
            c.text({ 16, kTabs, s.width - 160, 44 }, "Alarms ring while Clock is open.", t.fontSmall(), t.textDim,
                   ui::AlignLeft | ui::AlignMiddle);
            paint_alarm_rows(c, alarms_top(), alarm_rows_room());
            break;
        case PageTimer: paint_timer(c); break;
        case PageStopwatch: paint_stopwatch(c); break;
        default: break;
    }
}

// ---- input -------------------------------------------------------------------------

void ClockApp::on_mouse_down(const ui::MouseEvent& m) {
    if (m.button != ui::MouseLeft) return;
    if (m.y < kTabs) {
        for (int i = 0; i < 4; ++i) {
            const Rect r = tab_rect(i);
            if (m.x >= r.x - 8 && m.x < r.right() + 8) show_page(i);
        }
        return;
    }
    if (page_ == PageWorld) {
        const int top = kTabs + 170;
        const int row = (m.y - top) / kRow;
        if (m.y >= top && row < gCityCount && m.x >= client_size().width - 40) {
            for (int i = row; i + 1 < gCityCount; ++i) gCities[i] = gCities[i + 1];
            --gCityCount;
            save_cities();
            invalidate();
        }
        return;
    }
    if (page_ == PageAlarms || page_ == PageTimer) {
        const int top = alarms_top();
        const int row = (m.y - top) / kRow;
        const int rows = page_ == PageTimer ? (client_size().height - 320 + 4) / kRow : alarm_rows_room();
        if (m.y < top || row >= gAlarmCount || row >= rows) return;
        const Rect sw = alarm_switch(top, row);
        if (m.x >= sw.x - 52) {
            gAlarms[row].on = !gAlarms[row].on;
            save_alarms();
            invalidate();
        } else {
            alarmSheet_.show(row, gAlarms[row]);
        }
    }
}

void ClockApp::on_wheel(const ui::MouseEvent& m, int delta) {
    // Over the stopped timer: a minute a notch.
    if (page_ != PageTimer || timerRunning_ || m.y < 60 || m.y > 240) return;
    std::int64_t left = static_cast<std::int64_t>(timerDone_ ? timerSet_ : timerLeft_) + delta * 60000;
    left = left < 60000 ? 60000 : left > 99LL * 60000 ? 99LL * 60000 : left;
    timerLeft_ = timerSet_ = static_cast<std::uint64_t>(left / 60000 * 60000);
    timerDone_ = false;
    update_buttons();
    invalidate();
}

bool ClockApp::on_key_down(const ui::KeyEvent& key) {
    if (key.ctrl() && key.key == std::KeyTab) {
        show_page((page_ + (key.shift() ? 3 : 1)) % 4);
        return true;
    }
    if (key.key == std::KeySpace) {
        if (page_ == PageTimer) startTimer_.click();
        else if (page_ == PageStopwatch) startWatch_.click();
        else return false;
        return true;
    }
    return false;
}

// ---- time passing ------------------------------------------------------------------

void ClockApp::ring(const char* title, const char* body, bool timer) {
    ringingTimer_ = timer;
    ui::notify({ .app = "Clock", .icon = "clock", .title = title, .body = body });
    make_chime();
    if (chimeOpen_) ia_close(&chime_);
    chimeOpen_ = ia_open(&chime_, kChimeRate, 1, IA_FORMAT_S16, 0) == IA_OK;
    chimeAt_ = 0;
    chimeRounds_ = 0;
    if (chimeOpen_) {
        feed_chime();
        if (!chimeTimer_) chimeTimer_ = set_timer(50, true);
    }
    ringing_.show(title, body, "Stop", timer ? "Restart" : "Snooze 5 min");
}

void ClockApp::feed_chime() {
    if (!chimeOpen_) return;
    while (chimeAt_ < kChimeFrames) {
        const std::uint32_t room = ia_writable(&chime_);
        if (room == 0) return;
        const int n = static_cast<int>(room) < kChimeFrames - chimeAt_ ? static_cast<int>(room) : kChimeFrames - chimeAt_;
        const long wrote = ia_write(&chime_, gChime + chimeAt_, static_cast<std::uint32_t>(n), 0);
        if (wrote <= 0) return;
        chimeAt_ += static_cast<int>(wrote);
    }
    // Played to its end: again while the sheet is open, three times at most.
    if (ringing_.is_open() && chimeRounds_ < 2) {
        ++chimeRounds_;
        chimeAt_ = 0;
    } else if (chimeTimer_) {
        kill_timer(chimeTimer_);
        chimeTimer_ = 0;
    }
}

void ClockApp::check_alarms() {
    const std::int64_t local = std::tz::local_now();
    const int minute = static_cast<int>((local % 86400 + 86400) % 86400 / 60);
    if (minute == lastCheckedMinute_) return;
    lastCheckedMinute_ = minute;
    const int wd = std::tz::weekday(local / 86400);
    char body[96], time[16];
    for (int i = 0; i < gAlarmCount; ++i) {
        Alarm& a = gAlarms[i];
        if (!a.on || a.minutes != minute) continue;
        if (a.days && !(a.days & (1u << wd))) continue;
        if (!a.days) {
            a.on = false;      // once: done
            save_alarms();
        }
        copy(snoozeName_, sizeof(snoozeName_), a.name);
        hm(time, sizeof(time), a.minutes);
        std::snprintf(body, sizeof(body), "%s \xC2\xB7 %s", a.name, time);
        ring("Alarm", body, false);
        return;
    }
    if (snoozeUntil_ && local >= snoozeUntil_) {
        snoozeUntil_ = 0;
        std::snprintf(body, sizeof(body), "%s \xC2\xB7 snoozed", snoozeName_[0] ? snoozeName_ : "Alarm");
        ring("Alarm", body, false);
    }
}

void ClockApp::on_timer(int id) {
    if (id == chimeTimer_) {
        feed_chime();
        return;
    }
    if (id == tick_) {
        check_alarms();
        if (page_ == PageWorld || page_ == PageAlarms || page_ == PageTimer) invalidate();
    }
    if (id == fast_ || id == tick_) {
        if (timerRunning_ && timer_left() == 0) {
            timerRunning_ = false;
            timerDone_ = true;
            timerLeft_ = 0;
            update_buttons();
            char body[48], text[24];
            duration_text(text, sizeof(text), timerSet_, false);
            std::snprintf(body, sizeof(body), "%s is up", text);
            ring("Timer", body, true);
        }
        if (page_ == PageTimer || page_ == PageStopwatch) invalidate();
    }
}

int main(int, char**) {
    return ui::run<ClockApp>({ .width = 558, .height = 437, .title = "Clock" });
}
