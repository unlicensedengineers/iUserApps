// Calendar (Figma Apps 11 "Calendar · Week"): your events by day, week or
// month. Events are kept in ~/.local/share/calendar/events.tsv, a line each:
// date, start, end, colour and title, separated by tabs.
#include <cstdint.hpp>
#include <cstdio.hpp>
#include <cstring.hpp>
#include <fcntl.h>
#include <instantos/paths.h>
#include <stdlib.h>
#include <syscall.hpp>
#include <time.hpp>
#include <timezone.hpp>
#include <ui/app.hpp>
#include <ui/dialogs.hpp>
#include <ui/ui.hpp>

namespace {

constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);
constexpr int kMaxEvents = 512;
constexpr int kHeader = 53;        // the toolbar, its line included
constexpr int kDays = 48;          // the row of day names
constexpr int kTimes = 56;         // the column of hours
constexpr int kHour = 56;          // an hour's height
constexpr int kTones = 5;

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
const ui::Font& semi18() { static ui::Font f; static bool t = false; return em("Inter-SemiBold.ttf", 18, f, t, ui::theme().fontHeading()); }
const ui::Font& mono11() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Regular.ttf", 11, f, t, ui::theme().fontMono()); }

// ---- days ------------------------------------------------------------------

const char* const kMonths[12] = { "January", "February", "March", "April", "May", "June",
                                  "July", "August", "September", "October", "November", "December" };
const char* const kShortMonths[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
const char* const kWeekdays[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };

struct Civil {
    int year, month, day;
};
Civil civil(std::int64_t days) {
    days += 719468;
    const std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(days - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const int d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    const int m = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    return { static_cast<int>(yoe + era * 400) + (m <= 2 ? 1 : 0), m, d };
}
std::int64_t days_of(int y, int m, int d) { return std::tz::days_from_civil(y, static_cast<unsigned>(m), static_cast<unsigned>(d)); }
std::int64_t today() {
    const std::int64_t l = std::tz::local_now();
    return l >= 0 ? l / 86400 : (l - 86399) / 86400;
}
int now_minutes() {
    std::int64_t s = std::tz::local_now() % 86400;
    if (s < 0) s += 86400;
    return static_cast<int>(s / 60);
}
// The first day of the week holding `day` (Monday, or Sunday if so set).
std::int64_t week_start(std::int64_t day) {
    const int wd = std::tz::weekday(day);
    const int first = std::tz::prefs().sundayFirst ? 0 : 1;
    return day - ((wd - first + 7) % 7);
}

void time_text(char* out, std::size_t size, int minutes) {
    char t[16];
    std::tz::clock_text(t, sizeof(t), static_cast<std::int64_t>(minutes) * 60, false);
    copy(out, size, t);
}

// "09:30" or "9:30" to minutes; -1 if it is not a time.
int parse_time(const char* s) {
    int h = 0, m = 0, n = 0;
    while (*s == ' ') ++s;
    while (*s >= '0' && *s <= '9' && n < 2) h = h * 10 + (*s++ - '0'), ++n;
    if (n == 0 || (*s != ':' && *s != '.')) return -1;
    ++s;
    n = 0;
    while (*s >= '0' && *s <= '9' && n < 2) m = m * 10 + (*s++ - '0'), ++n;
    if (n != 2 || h > 24 || m > 59 || (h == 24 && m)) return -1;
    return h * 60 + m;
}
// "2026-11-27" to a day; false if it is not a date.
bool parse_date(const char* s, std::int64_t* day) {
    int v[3] = {};
    for (int part = 0; part < 3; ++part) {
        int n = 0;
        while (*s >= '0' && *s <= '9') v[part] = v[part] * 10 + (*s++ - '0'), ++n;
        if (n == 0 || (part < 2 && *s++ != '-')) return false;
    }
    if (v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31) return false;
    *day = days_of(v[0], v[1], v[2]);
    return civil(*day).day == v[2];
}

// "2026-11-27" and "09:30" (this snprintf has no zero padding).
void put_digits(char*& p, int value, int width) {
    char d[12];
    int n = 0;
    do {
        d[n++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value && n < 11);
    while (n < width) d[n++] = '0';
    while (n) *p++ = d[--n];
}
void date_text(char* out, std::int64_t day) {
    const Civil c = civil(day);
    char* p = out;
    put_digits(p, c.year, 4);
    *p++ = '-';
    put_digits(p, c.month, 2);
    *p++ = '-';
    put_digits(p, c.day, 2);
    *p = '\0';
}
void hm_text(char* out, int minutes) {
    char* p = out;
    put_digits(p, minutes / 60, 2);
    *p++ = ':';
    put_digits(p, minutes % 60, 2);
    *p = '\0';
}

// ---- the events ----------------------------------------------------------------

struct Event {
    std::int64_t day;
    int start, end;      // minutes into the day
    int tone;
    char title[80];
};
Event gEvents[kMaxEvents];
int gEventCount = 0;

void events_path(char* out, std::size_t size, bool dirOnly) {
    const char* home = getenv("HOME");
    std::snprintf(out, size, "%s/.local/share/calendar%s", home ? home : "", dirOnly ? "" : "/events.tsv");
}

void load_events() {
    gEventCount = 0;
    char path[256];
    events_path(path, sizeof(path), false);
    static char text[64 * 1024];
    const std::FileHandle f = std::open(path, O_RDONLY);
    if (f == fail) return;
    std::uint64_t total = 0;
    while (total + 1 < sizeof(text)) {
        const std::uint64_t n = std::read(f, text + total, sizeof(text) - 1 - total);
        if (n == fail || n == 0) break;
        total += n;
    }
    std::close(f);
    text[total] = '\0';
    for (char* line = text; *line && gEventCount < kMaxEvents;) {
        char* end = line;
        while (*end && *end != '\n') ++end;
        const bool more = *end != '\0';
        *end = '\0';
        char* fields[5] = {};
        int count = 0;
        for (char* p = line; count < 5;) {
            fields[count++] = p;
            while (*p && *p != '\t') ++p;
            if (!*p) break;
            *p++ = '\0';
        }
        Event e = {};
        if (count == 5 && parse_date(fields[0], &e.day) && (e.start = parse_time(fields[1])) >= 0 &&
            (e.end = parse_time(fields[2])) > e.start) {
            e.tone = (fields[3][0] - '0') % kTones;
            if (e.tone < 0) e.tone = 0;
            copy(e.title, sizeof(e.title), fields[4]);
            gEvents[gEventCount++] = e;
        }
        line = more ? end + 1 : end;
    }
}

void save_events() {
    char dir[256];
    const char* home = getenv("HOME");
    std::snprintf(dir, sizeof(dir), "%s/.local", home ? home : "");
    std::mkdir(dir, 0700);
    std::snprintf(dir, sizeof(dir), "%s/.local/share", home ? home : "");
    std::mkdir(dir, 0700);
    events_path(dir, sizeof(dir), true);
    std::mkdir(dir, 0700);
    char path[256];
    events_path(path, sizeof(path), false);
    const std::FileHandle f = std::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (f == fail) return;
    for (int i = 0; i < gEventCount; ++i) {
        const Event& e = gEvents[i];
        char date[16], from[8], to[8];
        date_text(date, e.day);
        hm_text(from, e.start);
        hm_text(to, e.end);
        char line[160];
        const int n = std::snprintf(line, sizeof(line), "%s\t%s\t%s\t%d\t%s\n", date, from, to, e.tone, e.title);
        if (n > 0) std::write(f, line, static_cast<std::uint64_t>(n));
    }
    std::close(f);
}

// An event's colours: its tone (the theme's app colours), a tint of it to
// fill, a deeper one for the words.
const char* const kToneTokens[kTones] = { "app/violet", "app/blue", "app/green", "app/yellow", "app/coral" };
Color tone_colour(int tone) {
    static const Color kFallback[kTones] = { ui::rgb(0x6d4fd1), ui::rgb(0x1d5fd6), ui::rgb(0x0f8a5a), ui::rgb(0x9a6b00), ui::rgb(0xd9534f) };
    return ui::theme().color(kToneTokens[tone], kFallback[tone]);
}
Color tone_fill(int tone) { return ui::blend(ui::theme().window, tone_colour(tone), 26); }
Color tone_ink(int tone) { return ui::blend(tone_colour(tone), ui::theme().text, 70); }

enum class View : std::uint8_t { Day, Week, Month };

// ---- the event sheet ---------------------------------------------------------

class EventSheet : public ui::Sheet {
public:
    explicit EventSheet(ui::Window* w)
        : ui::Sheet(w), heading_(this), titleLabel_(this), title_(this), dateLabel_(this), date_(this), startLabel_(this),
          start_(this), endLabel_(this), end_(this), toneLabel_(this), error_(this), remove_(this), cancel_(this), save_(this) {
        heading_.set_font(&ui::theme().fontTitle());
        titleLabel_.set_text("Title");
        dateLabel_.set_text("Date");
        startLabel_.set_text("Starts");
        endLabel_.set_text("Ends");
        toneLabel_.set_text("Colour");
        ui::Label* labels[] = { &titleLabel_, &dateLabel_, &startLabel_, &endLabel_, &toneLabel_ };
        for (ui::Label* l : labels) l->set_font(&ui::theme().fontSmallMedium());
        error_.set_color(&ui::Theme::danger);
        title_.set_placeholder("Event name");
        date_.set_placeholder("2026-11-27");
        start_.set_placeholder("09:00");
        end_.set_placeholder("10:00");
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

    // index -1: a new event.
    void show(int index, const Event& e) {
        index_ = index;
        tone_ = e.tone;
        heading_.set_text(index < 0 ? "New event" : "Edit event");
        title_.set_text(e.title);
        char text[24];
        date_text(text, e.day);
        date_.set_text(text);
        hm_text(text, e.start);
        start_.set_text(text);
        hm_text(text, e.end);
        end_.set_text(text);
        error_.set_text("");
        remove_.set_visible(index >= 0);
        ui::TextBox* boxes[] = { &title_, &date_, &start_, &end_ };
        for (ui::TextBox* b : boxes) b->set_error(false);
        open_sheet({ 440, 350 });
        window()->set_default_button(&save_);
        window()->set_cancel_button(&cancel_);
        window()->focus(&title_);
    }

    ui::Callback<void(int, const Event&)> on_save;
    ui::Callback<void(int)> on_delete;

protected:
    Rect swatch(int i) const {
        const Rect c = card();
        return { c.x + 24 + 100 + i * 32, c.y + 228, 24, 24 };
    }
    void place() override {
        const Rect c = card();
        const int x = c.x + 24, field = c.x + 24 + 100, w = c.width - 48 - 100;
        heading_.set_bounds({ x, c.y + 20, c.width - 48, 22 });
        titleLabel_.set_bounds({ x, c.y + 62, 96, 32 });
        title_.set_bounds({ field, c.y + 62, w, 32 });
        dateLabel_.set_bounds({ x, c.y + 104, 96, 32 });
        date_.set_bounds({ field, c.y + 104, w, 32 });
        startLabel_.set_bounds({ x, c.y + 146, 96, 32 });
        start_.set_bounds({ field, c.y + 146, (w - 12) / 2, 32 });
        endLabel_.set_bounds({ field + (w - 12) / 2 + 12, c.y + 146, 40, 32 });
        end_.set_bounds({ field + (w - 12) / 2 + 12 + 40, c.y + 146, (w - 12) / 2 - 40, 32 });
        error_.set_bounds({ field, c.y + 186, w, 20 });
        toneLabel_.set_bounds({ x, c.y + 224, 96, 32 });
        const int by = c.bottom() - 16 - 32;
        save_.set_bounds({ c.right() - 24 - 80, by, 80, 32 });
        cancel_.set_bounds({ c.right() - 24 - 80 - 8 - 88, by, 88, 32 });
        remove_.set_bounds({ x, by, 88, 32 });
    }
    void paint(ui::Canvas& c) override {
        ui::Sheet::paint(c);
        if (!is_open()) return;
        const ui::Theme& t = ui::theme();
        for (int i = 0; i < kTones; ++i) {
            const Rect r = swatch(i);
            c.fill_circle({ r.x + 12, r.y + 12 }, 10, tone_colour(i));
            if (i == tone_) {
                c.fill_circle({ r.x + 12, r.y + 12 }, 4, t.window);
            }
        }
    }
    void mouse_down(const ui::MouseEvent& m) override {
        for (int i = 0; i < kTones; ++i) {
            if (swatch(i).contains(m.x, m.y)) {
                tone_ = i;
                invalidate();
                return;
            }
        }
        ui::Sheet::mouse_down(m);
    }

private:
    void save() {
        Event e = {};
        e.tone = tone_;
        copy(e.title, sizeof(e.title), title_.text());
        // Tabs and newlines would break the file's lines.
        for (char* p = e.title; *p; ++p) {
            if (*p == '\t' || *p == '\n' || *p == '\r') *p = ' ';
        }
        bool ok = true;
        const bool named = e.title[0] != '\0';
        title_.set_error(!named);
        const bool dated = parse_date(date_.text(), &e.day);
        date_.set_error(!dated);
        e.start = parse_time(start_.text());
        e.end = parse_time(end_.text());
        start_.set_error(e.start < 0);
        end_.set_error(e.end < 0 || e.end <= e.start);
        if (!named) {
            error_.set_text("Give the event a name.");
            ok = false;
        } else if (!dated) {
            error_.set_text("The date is year-month-day, as 2026-11-27.");
            ok = false;
        } else if (e.start < 0 || e.end < 0) {
            error_.set_text("Times are hours:minutes, as 09:30.");
            ok = false;
        } else if (e.end <= e.start) {
            error_.set_text("The event has to end after it starts.");
            ok = false;
        }
        if (!ok) return;
        close_sheet();
        if (on_save) on_save(index_, e);
    }

    ui::Label heading_;
    ui::Label titleLabel_;
    ui::TextBox title_;
    ui::Label dateLabel_;
    ui::TextBox date_;
    ui::Label startLabel_;
    ui::TextBox start_;
    ui::Label endLabel_;
    ui::TextBox end_;
    ui::Label toneLabel_;
    ui::Label error_;
    ui::Button remove_;
    ui::Button cancel_;
    ui::Button save_;
    int index_ = -1;
    int tone_ = 1;
};

}  // namespace

// ---- the window ------------------------------------------------------------------

class CalendarApp : public ui::Window {
public:
    CalendarApp() : today_(this), newEvent_(this), sheet_(this) {}

protected:
    void on_create() override;
    void on_size(ui::Size) override { place(); }
    void on_paint(ui::Canvas& canvas, const Rect& dirty) override;
    void on_mouse_down(const ui::MouseEvent& m) override;
    void on_wheel(const ui::MouseEvent& m, int delta) override;
    void on_timer(int id) override;
    bool on_key_down(const ui::KeyEvent& key) override;

private:
    void place();
    void go(int direction);
    void set_view(View v);
    void paint_header(ui::Canvas& c);
    void paint_columns(ui::Canvas& c, std::int64_t first, int count);
    void paint_month(ui::Canvas& c);
    Rect grid() const;
    int column_width(int count) const;
    int shown_days() const { return view_ == View::Day ? 1 : 7; }
    std::int64_t first_shown() const { return view_ == View::Day ? focus_ : week_start(focus_); }
    Rect segment(int i) const;
    Rect arrow(int i) const { return { 92 + i * 38, 12, 28, 28 }; }
    void new_event_at(std::int64_t day, int minutes);
    void edit(int index);
    int event_at(int x, int y) const;
    int month_day_at(int x, int y, std::int64_t* day) const;
    std::int64_t month_first() const;

    ui::Button today_;
    ui::Button newEvent_;
    EventSheet sheet_;
    View view_ = View::Week;
    std::int64_t focus_ = 0;      // the day the view is about
    int scroll_ = 8 * kHour;      // the hours' scroll (08:00 at the top)
    int clockTimer_ = 0;
};

void CalendarApp::on_create() {
    const ui::Theme& t = ui::theme();
    focus_ = today();
    today_.set_text("Today");
    today_.on_click = [this] {
        focus_ = today();
        invalidate();
    };
    newEvent_.set_text("New event").set_style(ui::Button::Style::Primary);
    newEvent_.set_icon(icon("plus", t.accentText));
    newEvent_.on_click = [this] {
        const int m = (now_minutes() / 60 + 1) * 60;
        new_event_at(view_ == View::Month ? today() : focus_, m >= 23 * 60 ? 9 * 60 : m);
    };
    sheet_.on_save = [this](int index, const Event& e) {
        if (index >= 0 && index < gEventCount) gEvents[index] = e;
        else if (gEventCount < kMaxEvents) gEvents[gEventCount++] = e;
        save_events();
        focus_ = e.day;
        invalidate();
    };
    sheet_.on_delete = [this](int index) {
        if (index < 0 || index >= gEventCount) return;
        for (int i = index; i + 1 < gEventCount; ++i) gEvents[i] = gEvents[i + 1];
        --gEventCount;
        save_events();
        invalidate();
    };
    load_events();
    place();
    clockTimer_ = set_timer(30000, true);   // the line that is now
}

void CalendarApp::place() {
    const ui::Size s = client_size();
    today_.set_bounds({ 16, 10, 64, 32 });
    newEvent_.set_bounds({ s.width - 16 - 113, 10, 113, 32 });
    invalidate();
}

Rect CalendarApp::segment(int i) const {
    // Day, Week, Month: a well of the subtle colour, the chosen on white.
    static const int kW[3] = { 50, 60, 66 };
    int x = client_size().width - 16 - 113 - 10 - (kW[0] + kW[1] + kW[2] + 8);
    for (int k = 0; k < i; ++k) x += kW[k];
    return { x + 4, 14, kW[i], 24 };
}

Rect CalendarApp::grid() const {
    const ui::Size s = client_size();
    return { 0, kHeader, s.width, s.height - kHeader };
}
int CalendarApp::column_width(int count) const { return (client_size().width - kTimes) / count; }

void CalendarApp::go(int direction) {
    if (view_ == View::Day) focus_ += direction;
    else if (view_ == View::Week) focus_ += 7 * direction;
    else {
        Civil c = civil(focus_);
        c.month += direction;
        if (c.month < 1) c.month = 12, --c.year;
        if (c.month > 12) c.month = 1, ++c.year;
        focus_ = days_of(c.year, c.month, 1);
    }
    invalidate();
}

void CalendarApp::set_view(View v) {
    view_ = v;
    invalidate();
}

void CalendarApp::new_event_at(std::int64_t day, int minutes) {
    Event e = {};
    e.day = day;
    e.start = minutes;
    e.end = minutes + 60 > 24 * 60 ? 24 * 60 : minutes + 60;
    e.tone = 1;
    sheet_.show(-1, e);
}

void CalendarApp::edit(int index) { sheet_.show(index, gEvents[index]); }

// ---- painting ---------------------------------------------------------------------

void CalendarApp::paint_header(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    c.fill({ 0, 0, s.width, kHeader }, t.window);
    c.fill({ 0, kHeader - 1, s.width, 1 }, t.divider);
    const Color strong = t.color("text/strong", t.text);
    for (int i = 0; i < 2; ++i) {
        if (const ui::Image* im = icon(i ? "chevron-right" : "chevron-left", strong)) {
            c.image(*im, ui::Point { arrow(i).x + 6, arrow(i).y + 6 });
        }
    }
    // The title: "23 – 29 November 2026", "Friday 27 November 2026", "November 2026".
    char title[64];
    if (view_ == View::Month) {
        const Civil m = civil(focus_);
        std::snprintf(title, sizeof(title), "%s %d", kMonths[m.month - 1], m.year);
    } else if (view_ == View::Day) {
        static const char* const kLong[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
        const Civil d = civil(focus_);
        std::snprintf(title, sizeof(title), "%s %d %s %d", kLong[std::tz::weekday(focus_)], d.day, kMonths[d.month - 1], d.year);
    } else {
        const std::int64_t first = week_start(focus_);
        const Civil a = civil(first), b = civil(first + 6);
        if (a.month == b.month) {
            std::snprintf(title, sizeof(title), "%d \xE2\x80\x93 %d %s %d", a.day, b.day, kMonths[b.month - 1], b.year);
        } else if (a.year == b.year) {
            std::snprintf(title, sizeof(title), "%d %s \xE2\x80\x93 %d %s %d", a.day, kShortMonths[a.month - 1], b.day,
                          kShortMonths[b.month - 1], b.year);
        } else {
            std::snprintf(title, sizeof(title), "%d %s %d \xE2\x80\x93 %d %s %d", a.day, kShortMonths[a.month - 1], a.year, b.day,
                          kShortMonths[b.month - 1], b.year);
        }
    }
    c.text({ 168, 0, 520, kHeader - 1 }, title, semi18(), t.text, ui::AlignLeft | ui::AlignMiddle);
    // Day / Week / Month.
    const Rect well = { segment(0).x - 4, 10, segment(2).right() - segment(0).x + 8, 32 };
    c.fill_rounded(well, 8, t.subtle);
    static const char* const kNames[3] = { "Day", "Week", "Month" };
    for (int i = 0; i < 3; ++i) {
        const Rect r = segment(i);
        const bool on = static_cast<int>(view_) == i;
        if (on) {
            c.fill_rounded(r, 6, t.window);
            c.frame(r, t.border, 1, 6);
        }
        c.text(r, kNames[i], on ? t.fontMedium() : t.font(), on ? t.text : strong, ui::AlignCenter | ui::AlignMiddle);
    }
}

// Day and week: the day names, the hours, the events, the line of now.
void CalendarApp::paint_columns(ui::Canvas& c, std::int64_t first, int count) {
    const ui::Theme& t = ui::theme();
    const Rect g = grid();
    const int cw = column_width(count);
    const std::int64_t now = today();
    // The names: "Mon 23", today's number in the accent's circle.
    c.fill({ 0, g.y, g.width, kDays }, t.window);
    for (int i = 0; i < count; ++i) {
        const std::int64_t day = first + i;
        const int x = kTimes + i * cw;
        const bool isToday = day == now;
        char num[8];
        std::snprintf(num, sizeof(num), "%d", civil(day).day);
        const char* name = kWeekdays[std::tz::weekday(day)];
        const int nw = t.font().width(name), dw = t.fontMedium().width(num);
        const int total = nw + 8 + (isToday ? 26 : dw);
        const int left = x + (cw - total) / 2;
        c.text({ left, g.y, nw, kDays }, name, t.font(), isToday ? t.accent : t.textDim, ui::AlignLeft | ui::AlignMiddle);
        if (isToday) {
            c.fill_circle({ left + nw + 8 + 13, g.y + kDays / 2 }, 13, t.accent);
            c.text({ left + nw + 8, g.y, 26, kDays }, num, t.fontMedium(), t.accentText, ui::AlignCenter | ui::AlignMiddle);
        } else {
            c.text({ left + nw + 8, g.y, dw + 2, kDays }, num, t.fontMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
        }
        if (i) c.fill({ x, g.y, 1, g.height }, t.divider);
    }
    c.fill({ kTimes, g.y, 1, g.height }, t.divider);
    c.fill({ 0, g.y + kDays - 1, g.width, 1 }, t.divider);

    // The hours, scrolled.
    const Rect body = { 0, g.y + kDays, g.width, g.height - kDays };
    ui::Canvas b = c.clipped(body);
    b.fill(body, t.window);
    // The hours' names sit on their lines; the column may show the top
    // one a little into the row of day names.
    ui::Canvas names = c.clipped({ 0, body.y - 10, kTimes - 1, body.height + 10 });
    for (int h = 0; h < 24; ++h) {
        const int y = body.y + h * kHour - scroll_;
        if (y + kHour < body.y || y > body.bottom()) continue;
        b.fill({ kTimes, y, g.width - kTimes, 1 }, t.divider);
        if (h) {
            char label[16];
            time_text(label, sizeof(label), h * 60);
            names.text({ 0, y - 6, kTimes - 8, 16 }, label, mono11(), t.textDim, ui::AlignRight | ui::AlignMiddle);
        }
    }
    for (int i = 0; i <= count; ++i) b.fill({ kTimes + i * cw, body.y, 1, body.height }, t.divider);

    // The events, side by side where they meet.
    for (int i = 0; i < count; ++i) {
        const std::int64_t day = first + i;
        static int list[kMaxEvents], lane[kMaxEvents], lanes[kMaxEvents];
        int n = 0;
        for (int k = 0; k < gEventCount; ++k) {
            if (gEvents[k].day == day) list[n++] = k;
        }
        for (int a = 1; a < n; ++a) {
            const int v = list[a];
            int j = a;
            while (j > 0 && gEvents[list[j - 1]].start > gEvents[v].start) {
                list[j] = list[j - 1];
                --j;
            }
            list[j] = v;
        }
        for (int a = 0; a < n;) {
            // A group: events that overlap one another, in turn.
            int z = a, groupEnd = gEvents[list[a]].end;
            int laneEnd[8] = {};
            int used = 0;
            while (z < n && (z == a || gEvents[list[z]].start < groupEnd)) {
                const Event& e = gEvents[list[z]];
                int l = 0;
                while (l < used && laneEnd[l] > e.start) ++l;
                if (l == used && used < 8) ++used;
                if (l >= 8) l = 7;
                laneEnd[l] = e.end;
                lane[z] = l;
                if (e.end > groupEnd) groupEnd = e.end;
                ++z;
            }
            for (int k = a; k < z; ++k) lanes[k] = used;
            a = z;
        }
        const int x0 = kTimes + i * cw + 4;
        const int w = cw - 8;
        for (int k = 0; k < n; ++k) {
            const Event& e = gEvents[list[k]];
            const int lw = (w - (lanes[k] - 1) * 4) / lanes[k];
            const int height = (e.end - e.start) * kHour / 60 - 3;
            const Rect box = { x0 + lane[k] * (lw + 4), body.y + e.start * kHour / 60 - scroll_ + 1, lw, height < 22 ? 22 : height };
            b.fill_rounded(box, 4, tone_fill(e.tone));
            b.frame(box, tone_colour(e.tone), 1, 4);
            ui::Canvas inside = b.clipped({ box.x + 1, box.y + 1, box.width - 2, box.height - 2 });
            inside.text({ box.x + 9, box.y + (box.height < 30 ? 1 : 6), box.width - 14, 20 }, e.title, t.fontSmallMedium(),
                        tone_ink(e.tone), ui::AlignLeft | ui::AlignMiddle);
            if (box.height >= 44) {
                char a[16], z[16], when[40];
                time_text(a, sizeof(a), e.start);
                time_text(z, sizeof(z), e.end);
                std::snprintf(when, sizeof(when), "%s \xE2\x80\x93 %s", a, z);
                inside.text({ box.x + 9, box.y + 25, box.width - 14, 16 }, when, mono11(), tone_ink(e.tone),
                            ui::AlignLeft | ui::AlignMiddle);
            }
        }
    }

    // Now: a line across today's column, a dot at its start.
    for (int i = 0; i < count; ++i) {
        if (first + i != now) continue;
        const int y = body.y + now_minutes() * kHour / 60 - scroll_;
        const int x = kTimes + i * cw;
        b.fill({ x, y - 1, cw, 2 }, t.accent);
        b.fill_circle({ x, y }, 4, t.accent);
    }
}

std::int64_t CalendarApp::month_first() const {
    const Civil c = civil(focus_);
    return week_start(days_of(c.year, c.month, 1));
}

void CalendarApp::paint_month(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    const Rect g = grid();
    const int cw = g.width / 7;
    const int rh = (g.height - 32) / 6;
    const std::int64_t first = month_first();
    const int month = civil(focus_).month;
    const std::int64_t now = today();
    c.fill(g, t.window);
    for (int i = 0; i < 7; ++i) {
        c.text({ i * cw, g.y, cw, 32 }, kWeekdays[std::tz::weekday(first + i)], t.fontSmallMedium(), t.textDim,
               ui::AlignCenter | ui::AlignMiddle);
    }
    c.fill({ 0, g.y + 31, g.width, 1 }, t.divider);
    for (int k = 0; k < 42; ++k) {
        const std::int64_t day = first + k;
        const Rect r = { (k % 7) * cw, g.y + 32 + (k / 7) * rh, cw, rh };
        if (k % 7) c.fill({ r.x, r.y, 1, rh }, t.divider);
        c.fill({ r.x, r.bottom() - 1, r.width, 1 }, t.divider);
        const Civil d = civil(day);
        char num[8];
        std::snprintf(num, sizeof(num), "%d", d.day);
        if (day == now) {
            c.fill_circle({ r.x + 20, r.y + 18 }, 12, t.accent);
            c.text({ r.x + 8, r.y + 6, 24, 24 }, num, t.fontMedium(), t.accentText, ui::AlignCenter | ui::AlignMiddle);
        } else {
            c.text({ r.x + 8, r.y + 6, 24, 24 }, num, t.fontMedium(), d.month == month ? t.text : t.textDisabled,
                   ui::AlignCenter | ui::AlignMiddle);
        }
        // Its events, as chips; what does not fit is counted.
        int shown = 0, more = 0;
        const int room = (rh - 36) / 22;
        for (int e = 0; e < gEventCount; ++e) {
            if (gEvents[e].day != day) continue;
            if (shown < room) {
                const Rect chip = { r.x + 6, r.y + 34 + shown * 22, r.width - 12, 20 };
                c.fill_rounded(chip, 4, tone_fill(gEvents[e].tone));
                char line[100], when[16];
                time_text(when, sizeof(when), gEvents[e].start);
                std::snprintf(line, sizeof(line), "%s %s", when, gEvents[e].title);
                c.text({ chip.x + 6, chip.y, chip.width - 10, chip.height }, line, t.fontSmall(), tone_ink(gEvents[e].tone),
                       ui::AlignLeft | ui::AlignMiddle);
                ++shown;
            } else {
                ++more;
            }
        }
        if (more) {
            char line[24];
            std::snprintf(line, sizeof(line), "%d more", more);
            c.text({ r.x + 8, r.bottom() - 20, r.width - 16, 16 }, line, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        }
    }
}

void CalendarApp::on_paint(ui::Canvas& c, const Rect& dirty) {
    (void)dirty;
    paint_header(c);
    if (view_ == View::Month) paint_month(c);
    else paint_columns(c, first_shown(), shown_days());
}

// ---- the mouse and keys -----------------------------------------------------------

int CalendarApp::event_at(int x, int y) const {
    if (view_ == View::Month) return -1;
    const Rect g = grid();
    if (y < g.y + kDays || x < kTimes) return -1;
    const int count = shown_days();
    const int cw = column_width(count);
    const int col = (x - kTimes) / cw;
    if (col >= count) return -1;
    const std::int64_t day = first_shown() + col;
    const int minute = (y - g.y - kDays + scroll_) * 60 / kHour;
    int best = -1;
    for (int k = 0; k < gEventCount; ++k) {
        const Event& e = gEvents[k];
        if (e.day == day && minute >= e.start && minute < (e.end - e.start < 24 ? e.start + 24 : e.end)) best = k;
    }
    return best;
}

int CalendarApp::month_day_at(int x, int y, std::int64_t* day) const {
    const Rect g = grid();
    const int cw = g.width / 7;
    const int rh = (g.height - 32) / 6;
    if (y < g.y + 32) return -1;
    const int k = ((y - g.y - 32) / rh) * 7 + x / cw;
    if (k < 0 || k >= 42) return -1;
    *day = month_first() + k;
    return k;
}

void CalendarApp::on_mouse_down(const ui::MouseEvent& m) {
    if (m.button != ui::MouseLeft) return;
    for (int i = 0; i < 2; ++i) {
        if (arrow(i).contains(m.x, m.y)) {
            go(i ? 1 : -1);
            return;
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (segment(i).contains(m.x, m.y)) {
            set_view(static_cast<View>(i));
            return;
        }
    }
    if (m.y < kHeader) return;
    if (view_ == View::Month) {
        std::int64_t day = 0;
        if (month_day_at(m.x, m.y, &day) >= 0) {
            focus_ = day;
            set_view(View::Day);
        }
        return;
    }
    const int hit = event_at(m.x, m.y);
    if (hit >= 0) {
        edit(hit);
        return;
    }
    // An empty slot: a new event there, on the half hour.
    const Rect g = grid();
    if (m.y < g.y + kDays || m.x < kTimes) return;
    const int count = shown_days();
    const int col = (m.x - kTimes) / column_width(count);
    if (col >= count) return;
    const int minute = (m.y - g.y - kDays + scroll_) * 60 / kHour / 30 * 30;
    new_event_at(first_shown() + col, minute > 23 * 60 ? 23 * 60 : minute);
}

void CalendarApp::on_wheel(const ui::MouseEvent& m, int delta) {
    (void)m;
    if (view_ == View::Month) {
        go(delta > 0 ? -1 : 1);
        return;
    }
    const int visible = grid().height - kDays;
    const int max = 24 * kHour - visible;
    scroll_ -= delta * 40;
    if (scroll_ > max) scroll_ = max;
    if (scroll_ < 0) scroll_ = 0;
    invalidate();
}

void CalendarApp::on_timer(int id) {
    if (id == clockTimer_) invalidate();
}

bool CalendarApp::on_key_down(const ui::KeyEvent& key) {
    switch (key.key) {
        case std::KeyLeft: go(-1); return true;
        case std::KeyRight: go(1); return true;
        case std::KeyT: focus_ = today(); invalidate(); return true;
        case std::KeyD: set_view(View::Day); return true;
        case std::KeyW: set_view(View::Week); return true;
        case std::KeyM: set_view(View::Month); return true;
        case std::KeyN:
            if (key.ctrl()) {
                newEvent_.click();
                return true;
            }
            return false;
        default: return false;
    }
}

int main(int, char**) {
    return ui::run<CalendarApp>({ .width = 1238, .height = 766, .title = "Calendar" });
}
